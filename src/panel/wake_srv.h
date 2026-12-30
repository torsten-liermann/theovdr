/* SPDX-License-Identifier: GPL-2.0-only
 * Unix SEQPACKET control socket for AVR wakeup alarm, dark-standby, and status.
 * Used by vdr-shutdown via `avgpanel --ctl-sock ... --set-wakeup|--clear-wakeup|--dark-standby|--status`.
 *
 * Supports wakeup delays from 60 seconds up to 366 days (>7 days, e.g. 8d, 40d),
 * calculated strictly in relative UTC seconds against the AVR's own 32-bit counter
 * so DST transitions (CET <-> CEST) and AVR clock offset never shift wakeup times.
 */
#ifndef AVGPANEL_WAKE_SRV_H
#define AVGPANEL_WAKE_SRV_H

#include <errno.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#include "avr_proto.h"

#define WAKE_PROTO_VER     1
#define WAKE_OP_STATUS     1
#define WAKE_OP_SET_DELAY  2
#define WAKE_OP_CLEAR      3
#define WAKE_OP_DARK       4
#define WAKE_OP_WDT_STATUS 5
#define WAKE_OP_WDT_DISARM 6

#define WAKE_RC_OK         0
#define WAKE_RC_NO_AVR     1
#define WAKE_RC_BAD_ARG    2
#define WAKE_RC_AVR_ERR    3
#define WAKE_RC_VERIFY_ERR 4

#define WAKE_PKT_LEN      16

typedef int (*wake_reconnect_fn)(void *cb_ctx);
typedef void (*wake_dark_fn)(void *cb_ctx, int dark);
typedef void (*wake_wdt_fn)(void *cb_ctx, int disarm, uint32_t *out_flags, uint32_t *out_timeout, uint32_t *out_triggers);

struct wake_server {
    int listen_fd;
    char path[256];
};

static inline void wake_srv_init(struct wake_server *w)
{
    memset(w, 0, sizeof(*w));
    w->listen_fd = -1;
}

static inline int wake_srv_open(struct wake_server *w, const char *sock_path)
{
    wake_srv_init(w);
    if (!sock_path)
        return -1;
    size_t plen = strlen(sock_path);
    if (plen == 0 || plen >= sizeof(((struct sockaddr_un *)0)->sun_path))
        return -1;
    memcpy(w->path, sock_path, plen + 1);
    unlink(w->path);

    int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return -1;

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    memcpy(addr.sun_path, sock_path, plen + 1);

    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0 ||
        chmod(w->path, 0660) != 0 ||
        listen(fd, 4) != 0) {
        close(fd);
        unlink(w->path);
        return -1;
    }
    w->listen_fd = fd;
    return 0;
}

static inline void wake_srv_close(struct wake_server *w)
{
    if (w->listen_fd >= 0) {
        close(w->listen_fd);
        w->listen_fd = -1;
    }
    if (w->path[0]) {
        unlink(w->path);
        w->path[0] = '\0';
    }
}

static inline void wake_handle_client(int c, struct avr_link *avr,
                                      wake_reconnect_fn reconnect_cb,
                                      wake_dark_fn dark_cb,
                                      wake_wdt_fn wdt_cb,
                                      void *cb_ctx)
{
    uint8_t req[WAKE_PKT_LEN];
    struct pollfd p = { .fd = c, .events = POLLIN };
    if (poll(&p, 1, 150) != 1 || !(p.revents & POLLIN))
        return;
    ssize_t n = recv(c, req, sizeof(req), MSG_TRUNC);
    if (n != WAKE_PKT_LEN || req[0] != WAKE_PROTO_VER)
        return;

    uint8_t op = req[1];
    uint32_t arg0 = load_be32(req + 4);

    uint8_t rep[WAKE_PKT_LEN];
    memset(rep, 0, sizeof(rep));
    rep[0] = WAKE_PROTO_VER;
    rep[1] = op;
    rep[3] = avr->boot_wake_reason;

    if (op == WAKE_OP_DARK) {
        if (dark_cb)
            dark_cb(cb_ctx, arg0 != 0);
        rep[2] = WAKE_RC_OK;
        store_be32(rep + 4, arg0 != 0 ? 1U : 0U);
        (void)send(c, rep, sizeof(rep), MSG_NOSIGNAL);
        return;
    }

    if (op == WAKE_OP_WDT_STATUS || op == WAKE_OP_WDT_DISARM) {
        uint32_t wflags = 0, wto = 0, wtrig = 0;
        if (wdt_cb)
            wdt_cb(cb_ctx, op == WAKE_OP_WDT_DISARM ? 1 : 0, &wflags, &wto, &wtrig);
        rep[2] = WAKE_RC_OK;
        store_be32(rep + 4, wflags);
        store_be32(rep + 8, wto);
        store_be32(rep + 12, wtrig);
        (void)send(c, rep, sizeof(rep), MSG_NOSIGNAL);
        return;
    }

    if (!avr->online && reconnect_cb) {
        (void)reconnect_cb(cb_ctx);
        rep[3] = avr->boot_wake_reason;
    }

    if (!avr->online) {
        rep[2] = WAKE_RC_NO_AVR;
        (void)send(c, rep, sizeof(rep), MSG_NOSIGNAL);
        return;
    }

    uint32_t clock = 0, alarm = 0;
    int rc_clk = avr_read_clock(avr, &clock);
    if (rc_clk < 0) {
        avr_link_close(avr);
        rep[2] = WAKE_RC_NO_AVR;
        (void)send(c, rep, sizeof(rep), MSG_NOSIGNAL);
        return;
    }
    if (rc_clk == 0) {
        rep[2] = WAKE_RC_AVR_ERR;
        (void)send(c, rep, sizeof(rep), MSG_NOSIGNAL);
        return;
    }

    if (op == WAKE_OP_STATUS) {
        int rc_al = avr_read_alarm(avr, &alarm, NULL);
        if (rc_al < 0) {
            avr_link_close(avr);
            rep[2] = WAKE_RC_NO_AVR;
        } else if (rc_al == 0) {
            rep[2] = WAKE_RC_AVR_ERR;
        } else {
            rep[2] = WAKE_RC_OK;
            store_be32(rep + 4, clock);
            store_be32(rep + 8, alarm);
            store_be32(rep + 12, (uint32_t)(avr->version > 0 ? avr->version : 0));
        }
    } else if (op == WAKE_OP_SET_DELAY) {
        uint32_t target = 0;
        if (!avr_compute_wakeup_target(clock, (uint64_t)arg0, &target)) {
            rep[2] = WAKE_RC_BAD_ARG;
        } else {
            /* avr_write_alarm writes target and reads it back via 0x0e for strict verification */
            int rc_wr = avr_write_alarm(avr, target);
            if (rc_wr < 0) {
                avr_link_close(avr);
                rep[2] = WAKE_RC_NO_AVR;
            } else if (rc_wr == 0) {
                rep[2] = WAKE_RC_VERIFY_ERR;
            } else {
                rep[2] = WAKE_RC_OK;
                store_be32(rep + 4, clock);
                store_be32(rep + 8, target);
                store_be32(rep + 12, arg0);
                printf("Wecker: gesetzt und zurueckgelesen Uhr=%u Ziel=%u Abstand=%us\n", clock, target, arg0);
            }
        }
    } else if (op == WAKE_OP_CLEAR) {
        int rc_wr = avr_write_alarm(avr, 0);
        if (rc_wr < 0) {
            avr_link_close(avr);
            rep[2] = WAKE_RC_NO_AVR;
        } else if (rc_wr == 0) {
            rep[2] = WAKE_RC_VERIFY_ERR;
        } else {
            rep[2] = WAKE_RC_OK;
            store_be32(rep + 4, clock);
            store_be32(rep + 8, 0);
            puts("Wecker: geloescht");
        }
    } else {
        rep[2] = WAKE_RC_BAD_ARG;
    }

    (void)send(c, rep, sizeof(rep), MSG_NOSIGNAL);
}

static inline void wake_srv_accept(struct wake_server *w, struct avr_link *avr,
                                   wake_reconnect_fn reconnect_cb,
                                   wake_dark_fn dark_cb,
                                   wake_wdt_fn wdt_cb,
                                   void *cb_ctx)
{
    if (w->listen_fd < 0)
        return;
    for (;;) {
        int c = accept4(w->listen_fd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (c < 0)
            break;
        struct ucred cred;
        socklen_t clen = sizeof(cred);
        if (getsockopt(c, SOL_SOCKET, SO_PEERCRED, &cred, &clen) == 0 &&
            clen == sizeof(cred) &&
            (cred.uid == 0 || cred.uid == geteuid())) {
            wake_handle_client(c, avr, reconnect_cb, dark_cb, wdt_cb, cb_ctx);
        }
        close(c);
    }
}

/* Client exchange used by `avgpanel --ctl-sock ...` (strict 3.0 s total timeout). */
static inline int wake_ctl_exchange(const char *sock_path, uint8_t op, uint32_t arg0,
                                    uint8_t out_rep[WAKE_PKT_LEN])
{
    if (!sock_path || strlen(sock_path) >= sizeof(((struct sockaddr_un *)0)->sun_path))
        return -1;
    int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return -1;

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", sock_path);

    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(fd);
        return -1;
    }

    uint8_t req[WAKE_PKT_LEN];
    memset(req, 0, sizeof(req));
    req[0] = WAKE_PROTO_VER;
    req[1] = op;
    store_be32(req + 4, arg0);

    long until = mono_ms() + 3000;
    struct pollfd p = { .fd = fd, .events = POLLOUT };
    if (poll(&p, 1, 500) != 1 || !(p.revents & POLLOUT) ||
        send(fd, req, sizeof(req), MSG_NOSIGNAL) != WAKE_PKT_LEN) {
        close(fd);
        return -1;
    }

    long rem = until - mono_ms();
    if (rem < 100)
        rem = 100;
    p.events = POLLIN;
    int pr = poll(&p, 1, (int)rem);
    if (pr != 1 || !(p.revents & POLLIN)) {
        close(fd);
        return -1;
    }
    ssize_t n = recv(fd, out_rep, WAKE_PKT_LEN, MSG_TRUNC);
    close(fd);
    if (n != WAKE_PKT_LEN || out_rep[0] != WAKE_PROTO_VER || out_rep[1] != op)
        return -1;
    return out_rep[2];
}

#endif /* AVGPANEL_WAKE_SRV_H */
