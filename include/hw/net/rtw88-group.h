/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef HW_NET_RTW88_GROUP_H
#define HW_NET_RTW88_GROUP_H

#include <sys/un.h>
#include "qemu/main-loop.h"
#include "qapi/error.h"

typedef struct RtwGroup {
    char *group;
    const char *kind;
    int peer_fd;
    unsigned peer_slot;
} RtwGroup;

#define RADIO_MEMBERS 16
static socklen_t peer_address(RtwGroup *s, struct sockaddr_un *un,
                              unsigned slot)
{
    un->sun_family = AF_UNIX;
    un->sun_path[0] = 0;
    unsigned n = snprintf(un->sun_path + 1, sizeof(un->sun_path) - 1,
                          "rtw88-%s-%u-%s-%u", s->kind, geteuid(),
                          s->group, slot);
    return offsetof(struct sockaddr_un, sun_path) + 1 + n;
}

static void group_send(RtwGroup *s, const uint8_t *pkt, size_t len_pkt)
{
    if (s->peer_fd < 0) {
        return;
    }
    for (unsigned i = 0; i < RADIO_MEMBERS; i++) {
        if (i != s->peer_slot) {
            struct sockaddr_un un;
            socklen_t len = peer_address(s, &un, i);
            sendto(s->peer_fd, pkt, len_pkt, MSG_DONTWAIT,
                   (struct sockaddr *)&un, len);
        }
    }
}

static ssize_t group_read(RtwGroup *s, uint8_t *pkt, size_t capacity)
{
    struct sockaddr_un un;
    socklen_t size = sizeof(un);
    ssize_t len = recvfrom(s->peer_fd, pkt, capacity, MSG_DONTWAIT | MSG_TRUNC,
                           (struct sockaddr *)&un, &size);
    if (len <= 0 || len > capacity) {
        return -1;
    }
    for (unsigned i = 0; i < RADIO_MEMBERS; i++) {
        struct sockaddr_un src;
        if (i != s->peer_slot && size == peer_address(s, &src, i) &&
            !memcmp(src.sun_path, un.sun_path,
                    size - offsetof(struct sockaddr_un, sun_path))) {
            return len;
        }
    }
    return -1;
}

static bool group_init(RtwGroup *s, const char *kind, IOHandler *cb,
                       void *opaque, Error **errp)
{
    s->kind = kind;
    s->peer_fd = -1;
    if (!s->group) {
        return true;
    }
    if (!g_regex_match_simple("^[A-Za-z0-9_-]{1,32}$", s->group, 0, 0)) {
        error_setg(errp, "Invalid RTW88 radio group");
        return false;
    }
    s->peer_fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (s->peer_fd < 0) {
        error_setg_errno(errp, errno, "Cannot create RTW88 group socket");
        return false;
    }
    for (unsigned i = 0; i < RADIO_MEMBERS; i++) {
        struct sockaddr_un un;
        socklen_t len = peer_address(s, &un, i);
        if (!bind(s->peer_fd, (struct sockaddr *)&un, len)) {
            s->peer_slot = i;
            qemu_set_fd_handler(s->peer_fd, cb, NULL, opaque);
            return true;
        }
    }
    error_setg_errno(errp, errno, "Cannot join RTW88 radio group");
    close(s->peer_fd);
    s->peer_fd = -1;
    return false;
}

static void group_close(RtwGroup *s)
{
    if (s->peer_fd >= 0) {
        qemu_set_fd_handler(s->peer_fd, NULL, NULL, NULL);
        close(s->peer_fd);
        s->peer_fd = -1;
    }
}

#endif
