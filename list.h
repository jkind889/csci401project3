#ifndef CHAT_LIST_H
#define CHAT_LIST_H

#include <stdbool.h>

struct client;

struct membership {
    struct client *client;
    struct membership *next;
};

bool membership_has(const struct membership *head, const struct client *client);
bool membership_add(struct membership **head, struct client *client);
void membership_remove(struct membership **head, const struct client *client);
void membership_clear(struct membership **head);

#endif
