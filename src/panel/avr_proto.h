/* SPDX-License-Identifier: GPL-2.0-only
 * Bounded-timeout AVR serial protocol for ReelBox Avantgarde II (/dev/ttyS1).
 *
 * Frame sizes (ReelBoxNG frontpanel_rs232.c / tuner378/panel/ir.h):
 *   0x55 ..          -> 4 bytes (raw IR, ignored)
 *   0x5a 0xf1/f2/12  -> 6 bytes (frontpanel / IR / fan)
 *   0x5a 0x00/f3/0f/11 -> 4 bytes (version / flags)
 *   0x5a 0x0b/0e     -> 9 bytes (clock / wakeup status)
 *   0x5a other       -> 2 bytes (ACK)
 *
 * Accepts any valid AVR version (0x0001..0xfffe), never hardcoding 0x0120.
 * Every write and read obeys a monotonic deadline so avgpanel never hangs.
 */
#ifndef AVGPANEL_AVR_PROTO_H
#define AVGPANEL_AVR_PROTO_H

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#define AVR_WRITE_TIMEOUT_MS   300
#define AVR_REPLY_TIMEOUT_MS   350
#define AVR_LED_TIMEOUT_MS     450
#define AVR_KEYLIGHT_WAIT_MS   150
#define AVR_FRAME_GAP_MS        60

/* Wakeup alarm bounds: 60 s minimum, 366 days maximum (covers 10m, 8d, 40d, 1y). */
#define AVR_WAKE_MIN_DELAY_SEC 60U
#define AVR_WAKE_MAX_DELAY_SEC (366U * 86400U)
#define AVR_WAKE_SENTINEL      0x7fffffffU

static inline long mono_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return 1000L * t.tv_sec + t.tv_nsec / 1000000L;
}

static inline uint32_t load_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) |
           ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8)  |
           (uint32_t)p[3];
}

static inline uint32_t load_le32(const uint8_t *p)
{
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8)  |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static inline void store_be32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)(v & 0xffU);
}

/* Compute relative AVR alarm target from AVR 32-bit clock + UTC delay seconds.
 * Immune to local DST transitions and AVR/system epoch offset.
 * Returns 1 on success and writes *out_target, 0 on invalid/overflow.
 */
static inline int avr_compute_wakeup_target(uint32_t avr_clock, uint64_t delay_sec, uint32_t *out_target)
{
    if (!out_target)
        return 0;
    if (delay_sec < AVR_WAKE_MIN_DELAY_SEC || delay_sec > AVR_WAKE_MAX_DELAY_SEC)
        return 0;
    uint64_t raw = (uint64_t)avr_clock + delay_sec;
    if (raw >= 0x100000000ULL)
        return 0;
    uint32_t target = (uint32_t)raw;
    if (target == AVR_WAKE_SENTINEL)
        target = AVR_WAKE_SENTINEL - 1U;
    if (target == 0 || target <= avr_clock)
        return 0;
    *out_target = target;
    return 1;
}

struct avr_frame {
    uint8_t bytes[9];
    unsigned used;
    unsigned size;
    long last_ms;
};

typedef void (*avr_unsolicited_fn)(void *ctx, const uint8_t frame[9], unsigned size, long ts_ms);

struct avr_link {
    int fd;
    int online;
    int has_saved_tio;
    struct termios saved_tio;
    struct avr_frame rx;
    int version;
    uint8_t boot_wake_reason;
    uint32_t boot_alarm;
    uint32_t boot_clock;
    long boot_clock_ms;
    unsigned long rx_bytes;
    avr_unsolicited_fn on_unsolicited;
    void *unsolicited_ctx;
};

static inline void avr_link_init(struct avr_link *a)
{
    memset(a, 0, sizeof(*a));
    a->fd = -1;
    a->version = -1;
}

static inline void avr_link_close(struct avr_link *a)
{
    if (a->fd >= 0) {
        if (a->has_saved_tio)
            (void)tcsetattr(a->fd, TCSANOW, &a->saved_tio);
        (void)ioctl(a->fd, TIOCNXCL);
        close(a->fd);
        a->fd = -1;
    }
    a->online = 0;
    a->has_saved_tio = 0;
    a->rx.used = 0;
}

static inline int avr_frame_feed(struct avr_frame *f, uint8_t v, long t)
{
    if (f->used > 0 && (t - f->last_ms) > AVR_FRAME_GAP_MS)
        f->used = 0;
    f->last_ms = t;
    if (f->used == 0 && v != 0x5a && v != 0x55)
        return 0;
    f->bytes[f->used++] = v;
    if (f->used == 1)
        return 0;
    if (f->used == 2) {
        if (f->bytes[0] == 0x55) {
            f->size = 4;
        } else {
            switch (v) {
                case 0xf1: case 0xf2: case 0x12:
                    f->size = 6;
                    break;
                case 0x00: case 0xf3: case 0x0f: case 0x11:
                    f->size = 4;
                    break;
                case 0x0b: case 0x0e:
                    f->size = 9;
                    break;
                default:
                    f->size = 2;
                    break;
            }
        }
    }
    if (f->used < f->size)
        return 0;
    f->used = 0;
    return 1;
}

static inline int avr_open_tty(struct avr_link *a, const char *dev)
{
    int fd = open(dev, O_NOCTTY | O_RDWR | O_CLOEXEC | O_NONBLOCK | O_NOFOLLOW);
    if (fd < 0)
        return -1;
    struct termios tio;
    if (tcgetattr(fd, &tio) != 0) {
        close(fd);
        return -1;
    }
    (void)ioctl(fd, TIOCEXCL);
    a->saved_tio = tio;
    a->has_saved_tio = 1;

    cfmakeraw(&tio);
    tio.c_cflag = CS8 | CLOCAL | CREAD;
    tio.c_iflag = IGNBRK | IGNPAR;
    tio.c_cc[VMIN] = 1;
    tio.c_cc[VTIME] = 0;
    cfsetispeed(&tio, B115200);
    cfsetospeed(&tio, B115200);
    if (tcsetattr(fd, TCSAFLUSH, &tio) != 0) {
        close(fd);
        a->has_saved_tio = 0;
        return -1;
    }
    a->fd = fd;
    a->rx.used = 0;
    return 0;
}

static inline int avr_write(struct avr_link *a, const uint8_t *buf, size_t len)
{
    if (a->fd < 0)
        return -1;
    long until = mono_ms() + AVR_WRITE_TIMEOUT_MS;
    while (len > 0) {
        long rem = until - mono_ms();
        if (rem <= 0)
            return -1;
        struct pollfd p = { .fd = a->fd, .events = POLLOUT };
        int rc = poll(&p, 1, rem > 100 ? 100 : (int)rem);
        if (rc < 0 && errno == EINTR)
            continue;
        if (rc <= 0 || (p.revents & (POLLHUP | POLLERR | POLLNVAL)) || !(p.revents & POLLOUT))
            return -1;
        ssize_t w = write(a->fd, buf, len);
        if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR))
            continue;
        if (w <= 0)
            return -1;
        buf += (size_t)w;
        len -= (size_t)w;
    }
    return 0;
}

/* Read one complete frame before deadline 'until'.
 * Returns: 1 = frame ready in a->rx.bytes, 0 = timeout, -1 = UART disconnect/error.
 */
static inline int avr_read_frame_until(struct avr_link *a, long until)
{
    if (a->fd < 0)
        return -1;
    for (;;) {
        long rem = until - mono_ms();
        if (rem <= 0)
            return 0;
        struct pollfd p = { .fd = a->fd, .events = POLLIN };
        int rc = poll(&p, 1, rem > 25 ? 25 : (int)rem);
        if (rc < 0 && errno == EINTR)
            continue;
        if (rc < 0 || (p.revents & (POLLHUP | POLLERR | POLLNVAL)))
            return -1;
        if (rc == 0 || !(p.revents & POLLIN))
            continue;
        uint8_t v = 0;
        ssize_t r = read(a->fd, &v, 1);
        if (r == 0)
            return -1;
        if (r < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)
                continue;
            return -1;
        }
        a->rx_bytes++;
        if (avr_frame_feed(&a->rx, v, mono_ms()))
            return 1;
    }
}

/* Await a specific 0x5a <opcode> reply within timeout_ms.
 * Any unsolicited IR/frontpanel frames arriving before the ACK are forwarded
 * immediately via a->on_unsolicited so keypresses are never lost.
 * Returns: 1 = ACK received (in out_frame if non-NULL), 0 = timeout, -1 = disconnect.
 */
static inline int avr_await_reply(struct avr_link *a, uint8_t opcode, int timeout_ms,
                                  uint8_t out_frame[9])
{
    long until = mono_ms() + timeout_ms;
    for (;;) {
        int r = avr_read_frame_until(a, until);
        if (r <= 0)
            return r;
        if (a->rx.bytes[0] == 0x5a && a->rx.bytes[1] == opcode) {
            if (out_frame)
                memcpy(out_frame, a->rx.bytes, 9);
            return 1;
        }
        if (a->on_unsolicited)
            a->on_unsolicited(a->unsolicited_ctx, a->rx.bytes, a->rx.size, mono_ms());
    }
}

static inline int avr_query_version(struct avr_link *a)
{
    static const uint8_t cmd[3] = { 0xa5, 0x00, 0x00 };
    if (avr_write(a, cmd, sizeof(cmd)) != 0)
        return -1;
    uint8_t rep[9];
    int r = avr_await_reply(a, 0x00, AVR_REPLY_TIMEOUT_MS, rep);
    if (r != 1)
        return -1;
    int id = ((int)rep[2] << 8) | rep[3];
    return (id > 0 && id != 0xffff) ? id : -1;
}

static inline int avr_set_keylight(struct avr_link *a, int on)
{
    uint8_t cmd[6] = { 0xa5, 0x10, 0x08, 0x00, on ? 0x0f : 0x00, 0x00 };
    if (avr_write(a, cmd, sizeof(cmd)) != 0)
        return -1;
    /* Some AVR revisions/emulators ACK 0x10, others do not; wait briefly without failing. */
    int r = avr_await_reply(a, 0x10, AVR_KEYLIGHT_WAIT_MS, NULL);
    return (r < 0) ? -1 : 0;
}

static inline int avr_set_lcd_dark(struct avr_link *a)
{
    static const uint8_t cmd[4] = { 0xa5, 0x02, 0x00, 0x00 };
    if (avr_write(a, cmd, sizeof(cmd)) != 0)
        return -1;
    return avr_await_reply(a, 0x02, AVR_LED_TIMEOUT_MS, NULL);
}

static inline int avr_set_standby_off(struct avr_link *a)
{
    static const uint8_t cmd[4] = { 0xa5, 0x06, 0x20, 0x01 };
    if (avr_write(a, cmd, sizeof(cmd)) != 0)
        return -1;
    return avr_await_reply(a, 0x06, AVR_LED_TIMEOUT_MS, NULL);
}

static inline int avr_set_record_led_sync(struct avr_link *a, int on)
{
    uint8_t cmd[4] = { 0xa5, 0x06, on ? 0x10 : 0x20, 0x04 };
    if (avr_write(a, cmd, sizeof(cmd)) != 0)
        return -1;
    return avr_await_reply(a, 0x06, AVR_REPLY_TIMEOUT_MS, NULL);
}

static inline int avr_read_clock(struct avr_link *a, uint32_t *out_clock)
{
    static const uint8_t cmd[2] = { 0xa5, 0x0b };
    if (avr_write(a, cmd, sizeof(cmd)) != 0)
        return -1;
    uint8_t rep[9];
    int r = avr_await_reply(a, 0x0b, AVR_REPLY_TIMEOUT_MS, rep);
    if (r != 1)
        return r;
    if (out_clock)
        *out_clock = load_be32(rep + 5);
    return 1;
}

static inline int avr_read_alarm(struct avr_link *a, uint32_t *out_alarm, uint8_t *out_reason)
{
    static const uint8_t cmd[2] = { 0xa5, 0x0e };
    if (avr_write(a, cmd, sizeof(cmd)) != 0)
        return -1;
    uint8_t rep[9];
    int r = avr_await_reply(a, 0x0e, AVR_REPLY_TIMEOUT_MS, rep);
    if (r != 1)
        return r;
    if (rep[2] != 0 || rep[3] != 0)
        return 0;
    if (out_reason)
        *out_reason = rep[4];
    /* 0x0e returns the 32-bit alarm value little-endian in bytes 5..8 */
    if (out_alarm)
        *out_alarm = load_le32(rep + 5);
    return 1;
}

static inline int avr_write_alarm(struct avr_link *a, uint32_t target)
{
    uint8_t cmd[6];
    cmd[0] = 0xa5;
    cmd[1] = 0x08;
    store_be32(cmd + 2, target);
    if (avr_write(a, cmd, sizeof(cmd)) != 0)
        return -1;
    int r = avr_await_reply(a, 0x08, AVR_REPLY_TIMEOUT_MS, NULL);
    if (r != 1)
        return r;
    uint32_t verify = 0;
    r = avr_read_alarm(a, &verify, NULL);
    if (r != 1)
        return r;
    return (verify == target) ? 1 : 0;
}

/* AVR hardware watchdog protocol (verified against reelbox-control/frontpanel_rs232.c:152-162,
 * reelfpctl/README, and AVR 01.20 firmware disassembly panel.S 0x7b2..0x7ec, 0xb58..0xb86, 0x114e):
 *   Arm/refresh: 0xa5 0x0a 0x42 0x7a <sec>  with 1 <= sec <= 254 (0x01..0xfe), ACK: 0x5a 0x0a.
 *                Unit is 1 s (1 Hz ISR). sec==0 triggers IMMEDIATE reset; sec==0xff never decrements.
 *   Disarm:      0xa5 0x0a 0x00 0x00 0x00   clears mode flag (0x0061=0) AND counter (0x0128=0xff),
 *                ACK: 0x5a 0x0a.
 */
#define AVR_WDT_PROTO_MAX_SEC 254U
#define AVR_WDT_DEFAULT_SEC   180U

static inline int avr_watchdog_arm(struct avr_link *a, unsigned int seconds)
{
    if (seconds < 1U || seconds > AVR_WDT_PROTO_MAX_SEC)
        return 0;
    uint8_t cmd[5] = { 0xa5, 0x0a, 0x42, 0x7a, (uint8_t)seconds };
    if (avr_write(a, cmd, sizeof(cmd)) != 0)
        return -1;
    return avr_await_reply(a, 0x0a, AVR_REPLY_TIMEOUT_MS, NULL);
}

static inline int avr_watchdog_disarm(struct avr_link *a)
{
    static const uint8_t cmd[5] = { 0xa5, 0x0a, 0x00, 0x00, 0x00 };
    if (avr_write(a, cmd, sizeof(cmd)) != 0)
        return -1;
    return avr_await_reply(a, 0x0a, AVR_REPLY_TIMEOUT_MS, NULL);
}

#endif /* AVGPANEL_AVR_PROTO_H */
