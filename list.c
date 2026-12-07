#include <stdlib.h>

#include "list.h"

bool membership_has(const struct membership *head, const struct client *client)
{
    for (; head; head = head->next) {
        if (head->client == client)
            return true;
    }
    return false;
}

bool membership_add(struct membership **head, struct client *client)
{
    if (membership_has(*head, client))
        return true;

    struct membership *member = malloc(sizeof *member);
    if (!member)
        return false;

    member->client = client;
    member->next = *head;
    *head = member;
    return true;
}

void membership_remove(struct membership **head, const struct client *client)
{
    while (*head && (*head)->client != client)
        head = &(*head)->next;

    if (*head) {
        struct membership *member = *head;
        *head = member->next;
        free(member);
    }
}

void membership_clear(struct membership **head)
{
    while (*head) {
        struct membership *member = *head;
        *head = member->next;
        free(member);
    }
}
