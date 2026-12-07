#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>

#include "server.h"

enum command {
    CHAT, LOGIN, CREATE, JOIN, LEAVE, CONNECT, DISCONNECT, USERS, ROOMS, EXIT, LOGOUT,
};

static enum command get_command(const char *word)
{
    static const char *const names[] = {
        [LOGIN] = "login", [CREATE] = "create", [JOIN] = "join", [LEAVE] = "leave",
        [CONNECT] = "connect", [DISCONNECT] = "disconnect", [USERS] = "users",
        [ROOMS] = "rooms", [EXIT] = "exit", [LOGOUT] = "logout",
    };
    for (size_t i = LOGIN; i < sizeof names / sizeof names[0]; ++i) {
        if (strcmp(word, names[i]) == 0)
            return (enum command)i;
    }
    return CHAT;
}

static void add_connection(struct client *client, struct client *peer)
{
    if (client == peer || membership_has(client->direct, peer))
        return;
    if (membership_add(&client->direct, peer) &&
        !membership_add(&peer->direct, client))
        membership_remove(&client->direct, peer);
}

static void change_chat(struct client *client, enum command command, const char *name)
{
    switch (command) {
    case LOGIN:
        if (!find_client(name))
            strcpy(client->name, name);
        break;
    case CREATE:
        if (!find_room(name))
            create_room(name);
        break;
    case JOIN:
    case LEAVE: {
        struct room *room = find_room(name);
        if (room) {
            if (command == JOIN)
                membership_add(&room->members, client);
            else
                membership_remove(&room->members, client);
        }
        break;
    }
    case CONNECT:
    case DISCONNECT: {
        struct client *peer = find_client(name);
        if (peer) {
            if (command == CONNECT) {
                add_connection(client, peer);
            } else {
                membership_remove(&client->direct, peer);
                membership_remove(&peer->direct, client);
            }
        }
        break;
    }
    default:
        break;
    }
}

static void print_members(FILE *out, const struct membership *member,
                          const struct client *omit)
{
    for (; member; member = member->next) {
        if (member->client != omit)
            fprintf(out, "(%s)%s", member->client->name, member->next ? ", " : "");
    }
}

static void print_users(FILE *out, const struct client *client, const char *line,
                        const char *ending)
{
    if (client->direct) {
        fputs("[DM USERS<", out);
        print_members(out, client->direct, NULL);
        fputs(">]\n", out);
    } else {
        fprintf(out, "%s%s", line, ending);
    }

    for (const struct room *room = rooms; room; room = room->next) {
        if (membership_has(room->members, client)) {
            fprintf(out, "[GROUP: %s USERS<", room->name);
            print_members(out, room->members, client);
            fputs(">]\n", out);
        }
    }
}

static void print_rooms(FILE *out)
{
    fputs("[Groups: ", out);
    for (const struct room *room = rooms; room; room = room->next)
        fprintf(out, "%s%s", room->name, room->next ? ", " : "");
    fputs("]\n", out);
}

static void send_listing(struct client *client, enum command command,
                         const char *line, const char *ending)
{
    char *text = NULL;
    size_t length = 0;
    FILE *out = open_memstream(&text, &length);
    if (!out) {
        send_text(client, PROMPT);
        return;
    }
    if (command == USERS)
        print_users(out, client, line, ending);
    else
        print_rooms(out);
    fputs(PROMPT, out);
    bool written = !ferror(out);
    if (fclose(out) == 0 && written)
        send_text(client, text);
    free(text);
}

static bool can_message(const struct client *sender, const struct client *recipient)
{
    if (membership_has(sender->direct, recipient))
        return true;
    for (const struct room *room = rooms; room; room = room->next) {
        if (membership_has(room->members, sender) &&
            membership_has(room->members, recipient))
            return true;
    }
    return false;
}

static void broadcast(const struct client *sender, const char *line, const char *ending)
{
    char message[MAX_LINE + MAX_NAME + 32];
    snprintf(message, sizeof message, "\n::%s> %s%s" PROMPT, sender->name, line, ending);
    for (struct client *recipient = clients; recipient; recipient = recipient->next) {
        if (recipient != sender && can_message(sender, recipient))
            send_text(recipient, message);
    }
}

static bool handle_line(struct client *client, const char *line, const char *ending)
{
    char parsed[MAX_LINE + 1];
    strcpy(parsed, line);
    char *rest;
    char *word = strtok_r(parsed, " \t\r", &rest);
    if (!word)
        return true;

    enum command command = get_command(word);
    if (command == EXIT || command == LOGOUT)
        return false;

    if (command == CHAT || command == USERS || command == ROOMS) {
        pthread_rwlock_rdlock(&chat_lock);
        if (command == CHAT)
            broadcast(client, line, ending);
        else
            send_listing(client, command, line, ending);
        pthread_rwlock_unlock(&chat_lock);
        return true;
    }

    char *argument = strtok_r(NULL, " \t\r", &rest);
    if (argument && strlen(argument) <= MAX_NAME) {
        pthread_rwlock_wrlock(&chat_lock);
        change_chat(client, command, argument);
        pthread_rwlock_unlock(&chat_lock);
    }
    send_text(client, PROMPT);
    return true;
}

void *client_receive(void *argument)
{
    struct client *client = argument;
    char incoming[4096];
    char line[MAX_LINE + 2];
    size_t length = 0;
    bool discard = false;

    for (;;) {
        ssize_t count = recv(client->socket, incoming, sizeof incoming, 0);
        if (count < 0 && errno == EINTR)
            continue;
        if (count <= 0)
            break;

        for (ssize_t i = 0; i < count; ++i) {
            char ch = incoming[i];
            if (ch == '\n') {
                const char *ending = "\n";
                if (length && line[length - 1] == '\r') {
                    --length;
                    ending = "\r\n";
                }
                if (!discard && length <= MAX_LINE) {
                    line[length] = '\0';
                    if (!handle_line(client, line, ending))
                        goto disconnected;
                } else {
                    send_text(client, PROMPT);
                }
                length = 0;
                discard = false;
            } else if (!discard) {
                if (ch == '\0' || length == sizeof line - 1)
                    discard = true;
                else
                    line[length++] = ch;
            }
        }
    }

disconnected:
    remove_client(client);
    worker_finished();
    return NULL;
}
