/* SPDX-License-Identifier: GPL-2.0-only
 * Record-LED controller driven by VDR's -r script (vdr-reccmd).
 *
 * Active recordings are stored as atomic per-recording files under
 * <run_dir>/recordings/. Each file may contain "<vdr_pid> <path>\n".
 * If a recorded PID (> 1) no longer exists (e.g. VDR crashed via SIGKILL),
 * avgpanel automatically prunes the stale entry and turns the Record-LED off.
 *
 * AVR LED commands are sent asynchronously without flushing IR frames.
 */
#ifndef AVGPANEL_RECORD_LED_H
#define AVGPANEL_RECORD_LED_H

#include <dirent.h>
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "avr_proto.h"

#define REC_POLL_INTERVAL_MS 120
#define REC_ACK_TIMEOUT_MS   500
#define REC_MAX_RETRIES        3

struct record_led {
    char rec_dir[256];
    int wanted;
    int sent;
    int confirmed;
    int active_count;
    long next_scan_ms;
    long ack_deadline_ms;
    unsigned errors;
};

static inline void record_led_init(struct record_led *r, const char *run_dir)
{
    memset(r, 0, sizeof(*r));
    snprintf(r->rec_dir, sizeof(r->rec_dir), "%s/recordings", run_dir);
    mkdir(r->rec_dir, 0755);
    r->confirmed = -1;
    r->sent = -1;
}

static inline int pid_is_alive(long pid)
{
    if (pid <= 1)
        return 1; /* 0 = manual/non-PID-bound entry */
    if (kill((pid_t)pid, 0) == 0)
        return 1;
    return errno == EPERM;
}

/* Count live active recordings in rec_dir, pruning any whose VDR PID exited. */
static inline int record_led_scan_dir(struct record_led *r)
{
    DIR *d = opendir(r->rec_dir);
    if (!d)
        return 0;
    int count = 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (de->d_name[0] == '.')
            continue;
        size_t nlen = strlen(de->d_name);
        if (nlen >= 4 && strcmp(de->d_name + nlen - 4, ".tmp") == 0)
            continue;
        char full[512];
        int n = snprintf(full, sizeof(full), "%s/%s", r->rec_dir, de->d_name);
        if (n <= 0 || n >= (int)sizeof(full))
            continue;
        struct stat st;
        if (lstat(full, &st) != 0 || !S_ISREG(st.st_mode))
            continue;
        long pid = 0;
        FILE *f = fopen(full, "r");
        if (f) {
            if (fscanf(f, "%ld", &pid) != 1)
                pid = 0;
            fclose(f);
        }
        if (pid > 1 && !pid_is_alive(pid)) {
            printf("Record: verwaisten Eintrag entfernt (PID=%ld Datei=%s)\n", pid, de->d_name);
            unlink(full);
            continue;
        }
        count++;
    }
    closedir(d);
    r->active_count = count;
    return count;
}

static inline void record_led_on_ack(struct record_led *r)
{
    if (r->ack_deadline_ms == 0)
        return;
    r->confirmed = r->sent;
    r->ack_deadline_ms = 0;
    r->errors = 0;
    printf("Record: %s ACK=1 (aktiv=%d)\n", r->confirmed ? "ein" : "aus", r->active_count);
}

/* Asynchronous tick called from main event loop.
 * Returns 0 normally, -1 if UART write failed (disconnected).
 */
static inline int record_led_tick(struct record_led *r, struct avr_link *avr, long now)
{
    if (!avr->online)
        return 0;
    if (r->ack_deadline_ms > 0) {
        if (now < r->ack_deadline_ms)
            return 0;
        r->ack_deadline_ms = 0;
        r->confirmed = -1;
        r->errors++;
        if (r->errors == REC_MAX_RETRIES)
            puts("Record: AVR-Antwort fehlt");
        return 0;
    }
    if (now < r->next_scan_ms || avr->rx.used > 0)
        return 0;
    r->next_scan_ms = now + REC_POLL_INTERVAL_MS;

    int count = record_led_scan_dir(r);
    r->wanted = (count > 0) ? 1 : 0;

    if (r->wanted == r->confirmed)
        return 0;
    if (r->errors >= REC_MAX_RETRIES && r->wanted == r->sent)
        return 0;
    if (r->wanted != r->sent)
        r->errors = 0;

    uint8_t cmd[4] = { 0xa5, 0x06, r->wanted ? 0x10 : 0x20, 0x04 };
    if (avr_write(avr, cmd, sizeof(cmd)) != 0)
        return -1;
    r->sent = r->wanted;
    r->ack_deadline_ms = now + REC_ACK_TIMEOUT_MS;
    return 0;
}

#endif /* AVGPANEL_RECORD_LED_H */
