#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include "server.h"

pthread_rwlock_t chat_lock = PTHREAD_RWLOCK_INITIALIZER;
struct client *clients;
struct room *rooms;

static pthread_mutex_t worker_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t workers_idle = PTHREAD_COND_INITIALIZER;
static size_t worker_count;
static volatile sig_atomic_t signal_fd = -1;

static const char welcome[] =
    "Thanks for connecting to the BisonChat Server.\n" PROMPT;

struct client *find_client(const char *name)
{
    for (struct client *client = clients; client; client = client->next) {
        if (strcmp(client->name, name) == 0)
            return client;
    }
    return NULL;
}

struct room *find_room(const char *name)
{
    for (struct room *room = rooms; room; room = room->next) {
        if (strcmp(room->name, name) == 0)
            return room;
    }
    return NULL;
}

struct room *create_room(const char *name)
{
    struct room *room = calloc(1, sizeof *room);
    if (!room)
        return NULL;

    snprintf(room->name, sizeof room->name, "%s", name);
    room->next = rooms;
    rooms = room;
    return room;
}

void send_text(struct client *client, const char *text)
{
    size_t remaining = strlen(text);
    pthread_mutex_lock(&client->output_lock);
    while (remaining > 0) {
        ssize_t sent = send(client->socket, text, remaining, 0);
        if (sent < 0 && errno == EINTR)
            continue;
        if (sent <= 0) {
            shutdown(client->socket, SHUT_RDWR);
            break;
        }
        text += sent;
        remaining -= (size_t)sent;
    }
    pthread_mutex_unlock(&client->output_lock);
}

void remove_client(struct client *client)
{
    pthread_rwlock_wrlock(&chat_lock);
    for (struct room *room = rooms; room; room = room->next)
        membership_remove(&room->members, client);
    for (struct membership *peer = client->direct; peer; peer = peer->next)
        membership_remove(&peer->client->direct, client);
    membership_clear(&client->direct);

    struct client **link = &clients;
    while (*link != client)
        link = &(*link)->next;
    *link = client->next;
    pthread_rwlock_unlock(&chat_lock);

    close(client->socket);
    pthread_mutex_destroy(&client->output_lock);
    free(client);
}

void worker_finished(void)
{
    pthread_mutex_lock(&worker_lock);
    if (--worker_count == 0)
        pthread_cond_signal(&workers_idle);
    pthread_mutex_unlock(&worker_lock);
}

static void start_client(int socket, const pthread_attr_t *attributes)
{
    const struct timeval send_timeout = { .tv_sec = 1 };
    if (setsockopt(socket, SOL_SOCKET, SO_SNDTIMEO, &send_timeout,
                   sizeof send_timeout) < 0) {
        close(socket);
        return;
    }

    struct client *client = calloc(1, sizeof *client);
    if (!client || pthread_mutex_init(&client->output_lock, NULL) != 0) {
        free(client);
        close(socket);
        return;
    }
    client->socket = socket;

    pthread_rwlock_wrlock(&chat_lock);
    snprintf(client->name, sizeof client->name, "guest%d", socket);
    for (unsigned suffix = 1; find_client(client->name); ++suffix)
        snprintf(client->name, sizeof client->name, "guest%d.%u", socket, suffix);

    if (!membership_add(&find_room(DEFAULT_ROOM)->members, client)) {
        pthread_rwlock_unlock(&chat_lock);
        pthread_mutex_destroy(&client->output_lock);
        close(socket);
        free(client);
        return;
    }
    send_text(client, welcome);
    client->next = clients;
    clients = client;
    pthread_rwlock_unlock(&chat_lock);

    pthread_mutex_lock(&worker_lock);
    ++worker_count;
    pthread_mutex_unlock(&worker_lock);

    pthread_t thread;
    if (pthread_create(&thread, attributes, client_receive, client) != 0) {
        remove_client(client);
        worker_finished();
    }
}

static void sigintHandler(int signal_number)
{
    int saved_errno = errno;
    int fd = signal_fd;
    (void)signal_number;
    if (fd >= 0)
        (void)write(fd, "x", 1);
    errno = saved_errno;
}

static int open_listener(void)
{
    int listener = socket(AF_INET, SOCK_STREAM, 0);
    if (listener < 0)
        return -1;

    struct sockaddr_in address = {
        .sin_family = AF_INET,
        .sin_port = htons(PORT),
        .sin_addr.s_addr = htonl(INADDR_ANY),
    };
    int reuse = 1;
    if (setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof reuse) < 0 ||
        fcntl(listener, F_SETFL, O_NONBLOCK) < 0 ||
        bind(listener, (struct sockaddr *)&address, sizeof address) < 0 ||
        listen(listener, 32) < 0) {
        int saved_errno = errno;
        close(listener);
        errno = saved_errno;
        return -1;
    }
    return listener;
}

static bool accept_clients(int listener, int stop_pipe,
                           const pthread_attr_t *attributes)
{
    struct pollfd watch[] = {
        { .fd = stop_pipe, .events = POLLIN },
        { .fd = listener, .events = POLLIN },
    };

    for (;;) {
        if (poll(watch, 2, -1) < 0) {
            if (errno == EINTR)
                continue;
            perror("poll");
            return false;
        }
        if (watch[0].revents)
            return true;
        if (watch[1].revents & (POLLERR | POLLHUP | POLLNVAL))
            return false;
        if (watch[1].revents & POLLIN) {
            int socket = accept(listener, NULL, NULL);
            if (socket >= 0) {
                start_client(socket, attributes);
            } else if (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK &&
                       errno != ECONNABORTED) {
                perror("accept");
                return false;
            }
        }
    }
}

static void stop_clients(void)
{
    pthread_rwlock_rdlock(&chat_lock);
    for (struct client *client = clients; client; client = client->next)
        shutdown(client->socket, SHUT_RDWR);
    pthread_rwlock_unlock(&chat_lock);

    pthread_mutex_lock(&worker_lock);
    while (worker_count > 0)
        pthread_cond_wait(&workers_idle, &worker_lock);
    pthread_mutex_unlock(&worker_lock);
}

int main(void)
{
    int wakeup[2];
    if (pipe(wakeup) < 0) {
        perror("pipe");
        return EXIT_FAILURE;
    }
    signal_fd = wakeup[1];
    struct sigaction stop_action = { .sa_handler = sigintHandler };
    struct sigaction ignore_action = { .sa_handler = SIG_IGN };
    sigemptyset(&stop_action.sa_mask);
    sigemptyset(&ignore_action.sa_mask);

    int status = EXIT_FAILURE;
    if (fcntl(wakeup[1], F_SETFL, O_NONBLOCK) < 0 ||
        sigaction(SIGPIPE, &ignore_action, NULL) < 0 ||
        sigaction(SIGINT, &stop_action, NULL) < 0 ||
        sigaction(SIGTERM, &stop_action, NULL) < 0) {
        perror("signal setup");
        goto close_pipe;
    }

    pthread_attr_t attributes;
    if (pthread_attr_init(&attributes) != 0)
        goto close_pipe;
    if (pthread_attr_setdetachstate(&attributes, PTHREAD_CREATE_DETACHED) != 0 ||
        !create_room(DEFAULT_ROOM))
        goto destroy_attributes;

    int listener = open_listener();
    if (listener < 0) {
        perror("listen on port 8888");
    } else {
        printf("Server Launched! Listening on PORT: %d\n", PORT);
        fflush(stdout);
        status = accept_clients(listener, wakeup[0], &attributes)
            ? EXIT_SUCCESS : EXIT_FAILURE;
        close(listener);
        stop_clients();
    }

    while (rooms) {
        struct room *room = rooms;
        rooms = room->next;
        membership_clear(&room->members);
        free(room);
    }

destroy_attributes:
    pthread_attr_destroy(&attributes);
close_pipe:
    signal_fd = -1;
    close(wakeup[0]);
    close(wakeup[1]);
    pthread_cond_destroy(&workers_idle);
    pthread_mutex_destroy(&worker_lock);
    pthread_rwlock_destroy(&chat_lock);
    return status;
}
