/* SPDX-License-Identifier: GPL-2.0-only
 * Non-blocking LIRC Unix domain socket server for VDR 2.8.4 (--lirc=PATH).
 * VDR's native cLircUsrRemote (lirc.c) connects via AF_UNIX SOCK_STREAM and
 * reads lines "<hex> <repeat_count_hex> <keyname> <remote>\n", generating
 * k_Repeat (after Setup.RcRepeatDelay/RcRepeatDelta) and k_Release
 * (after LIRC_REPEAT_TIMEOUT = 250 ms or on next count==0 key).
 */
#ifndef AVGPANEL_LIRC_SRV_H
#define AVGPANEL_LIRC_SRV_H

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#define LIRC_MAX_CLIENTS 4

struct lirc_server {
    int listen_fd;
    int clients[LIRC_MAX_CLIENTS];
    char path[256];
    unsigned long sent_events;
    unsigned long dropped_writes;
};

static inline void lirc_srv_init(struct lirc_server *s)
{
    memset(s, 0, sizeof(*s));
    s->listen_fd = -1;
    for (int i = 0; i < LIRC_MAX_CLIENTS; i++)
        s->clients[i] = -1;
}

static inline int lirc_srv_open(struct lirc_server *s, const char *sock_path)
{
    lirc_srv_init(s);
    if (!sock_path)
        return -1;
    size_t plen = strlen(sock_path);
    if (plen == 0 || plen >= sizeof(((struct sockaddr_un *)0)->sun_path))
        return -1;
    memcpy(s->path, sock_path, plen + 1);
    unlink(s->path);

    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return -1;

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    memcpy(addr.sun_path, sock_path, plen + 1);

    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0 ||
        chmod(s->path, 0660) != 0 ||
        listen(fd, 4) != 0) {
        close(fd);
        unlink(s->path);
        return -1;
    }
    s->listen_fd = fd;
    return 0;
}

static inline void lirc_srv_close(struct lirc_server *s)
{
    for (int i = 0; i < LIRC_MAX_CLIENTS; i++) {
        if (s->clients[i] >= 0) {
            close(s->clients[i]);
            s->clients[i] = -1;
        }
    }
    if (s->listen_fd >= 0) {
        close(s->listen_fd);
        s->listen_fd = -1;
    }
    if (s->path[0]) {
        unlink(s->path);
        s->path[0] = '\0';
    }
}

static inline void lirc_srv_accept(struct lirc_server *s)
{
    if (s->listen_fd < 0)
        return;
    for (;;) {
        int c = accept4(s->listen_fd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (c < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)
                break;
            break;
        }
        int placed = 0;
        for (int i = 0; i < LIRC_MAX_CLIENTS; i++) {
            if (s->clients[i] < 0) {
                s->clients[i] = c;
                placed = 1;
                break;
            }
        }
        if (!placed) {
            /* Replace oldest client slot (slot 0) if full after rapid restarts */
            close(s->clients[0]);
            s->clients[0] = c;
        }
    }
}

static inline void lirc_srv_check_client(struct lirc_server *s, int idx)
{
    if (idx < 0 || idx >= LIRC_MAX_CLIENTS || s->clients[idx] < 0)
        return;
    char tmp[32];
    ssize_t r = recv(s->clients[idx], tmp, sizeof(tmp), MSG_DONTWAIT);
    if (r == 0 || (r < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
        close(s->clients[idx]);
        s->clients[idx] = -1;
    }
}

static inline int lirc_srv_send_key(struct lirc_server *s, const char *lirc_name, unsigned repeat_count)
{
    if (!s || !lirc_name)
        return 0;
    char line[96];
    int len = snprintf(line, sizeof(line), "0000000000000000 %02x %s reelbox\n",
                       repeat_count & 0xffU, lirc_name);
    if (len <= 0 || len >= (int)sizeof(line))
        return 0;

    int delivered = 0;
    for (int i = 0; i < LIRC_MAX_CLIENTS; i++) {
        int c = s->clients[i];
        if (c < 0)
            continue;
        ssize_t w = send(c, line, (size_t)len, MSG_DONTWAIT | MSG_NOSIGNAL);
        if (w == len) {
            delivered++;
        } else {
            s->dropped_writes++;
            if (w < 0 && (errno == EPIPE || errno == ECONNRESET || errno == EBADF)) {
                close(c);
                s->clients[i] = -1;
            }
        }
    }
    if (delivered > 0)
        s->sent_events++;
    return delivered;
}

#endif /* AVGPANEL_LIRC_SRV_H */
