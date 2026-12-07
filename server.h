#ifndef CHAT_SERVER_H
#define CHAT_SERVER_H

#include <pthread.h>

#include "list.h"

#define PORT 8888
#define DEFAULT_ROOM "Lobby"
#define MAX_NAME 127
#define MAX_LINE 8192
#define PROMPT "\nchat>"

struct client {
    int socket;
    char name[MAX_NAME + 1];
    pthread_mutex_t output_lock;
    struct membership *direct;
    struct client *next;
};

struct room {
    char name[MAX_NAME + 1];
    struct membership *members;
    struct room *next;
};

extern pthread_rwlock_t chat_lock;
extern struct client *clients;
extern struct room *rooms;

/* Hold the chat lock when using these functions on published state. */
struct client *find_client(const char *name);
struct room *find_room(const char *name);
struct room *create_room(const char *name);
void send_text(struct client *client, const char *text);

void remove_client(struct client *client);
void worker_finished(void);
void *client_receive(void *argument);

#endif
