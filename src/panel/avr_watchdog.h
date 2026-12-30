/* SPDX-License-Identifier: GPL-2.0-only
 * Optional Frontpanel AVR hardware watchdog controller for avgpanel.
 *
 * Safety invariants:
 *   1. DISABLED by default in 1.0.6: activates ONLY when enable_file exists
 *      (default /aufnahme/vdr/avr-waechter.aktiv).
 *   2. NEVER arms in USB mode, during orderly shutdown/reboot (/run/vdr.shutdown),
 *      during OTA update (/run/avg.ota_active), or after ctl --disarm-watchdog.
 *   3. Disarms explicitly on AVR connect, on shutdown/reboot/OTA/USB, on enable_file
 *      removal, and in avr_shutdown_sequence().
 *   4. Only refreshes when the system is provably healthy (PID 1 alive, VDR main.beat
 *      fresh OR active recording rec.beat writing). Never terminates a healthy recording.
 *   5. Persistent reboot-loop guard: records every boot with AVR wakeup_reason==2
 *      ("FP issued reset") in history_file (fsync'd). At >= 3 triggers within 3600 s,
 *      locks out further arming and keeps the AVR watchdog safely disarmed.
 */
#ifndef AVGPANEL_AVR_WATCHDOG_H
#define AVGPANEL_AVR_WATCHDOG_H

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "avr_proto.h"

#define AVR_WDT_MAX_TRIGGERS_PER_HOUR 3
#define AVR_WDT_WINDOW_SEC            3600L
#define AVR_WDT_MAX_HISTORY           32

struct avr_wdt_state {
    char enable_file[300];
    char history_file[300];
    char status_file[300];
    char main_beat_file[300];
    char rec_beat_file[300];
    char init_beat_file[300];
    char shutdown_flag_file[300];
    char ota_flag_file[300];
    char storage_mode_file[300];
    char storage_reason_file[300];
    char rec_dir[300];

    int force_disabled;
    int disarmed_by_ctl;
    int allow_ram_mode;
    unsigned int timeout_override;
    unsigned int timeout_sec;
    long kick_interval_ms;

    int enabled;
    int armed;
    int ever_healthy;
    int boot_reason_recorded;
    int loop_locked;
    int triggers_1h;
    long last_kick_ms;
    long last_check_ms;
    char last_reason[96];
};

static inline double avr_wdt_uptime_sec(void)
{
    FILE *f = fopen("/proc/uptime", "r");
    if (!f)
        return (double)mono_ms() / 1000.0;
    double up = 0.0;
    if (fscanf(f, "%lf", &up) != 1)
        up = (double)mono_ms() / 1000.0;
    fclose(f);
    return up;
}

static inline void avr_wdt_init(struct avr_wdt_state *w, const char *run_dir)
{
    memset(w, 0, sizeof(*w));
    snprintf(w->enable_file, sizeof(w->enable_file), "/aufnahme/vdr/avr-waechter.aktiv");
    snprintf(w->history_file, sizeof(w->history_file), "/aufnahme/vdr/avr-waechter.history");
    snprintf(w->status_file, sizeof(w->status_file), "%s/avr-waechter.status", run_dir ? run_dir : "/run/avgpanel");
    snprintf(w->main_beat_file, sizeof(w->main_beat_file), "/run/vdr/main.beat");
    snprintf(w->rec_beat_file, sizeof(w->rec_beat_file), "/run/vdr/rec.beat");
    snprintf(w->init_beat_file, sizeof(w->init_beat_file), "/run/init.beat");
    snprintf(w->shutdown_flag_file, sizeof(w->shutdown_flag_file), "/run/vdr.shutdown");
    snprintf(w->ota_flag_file, sizeof(w->ota_flag_file), "/run/avg.ota_active");
    snprintf(w->storage_mode_file, sizeof(w->storage_mode_file), "/run/storage.mode");
    snprintf(w->storage_reason_file, sizeof(w->storage_reason_file), "/run/storage.reason");
    snprintf(w->rec_dir, sizeof(w->rec_dir), "%s/recordings", run_dir ? run_dir : "/run/avgpanel");
    w->timeout_sec = AVR_WDT_DEFAULT_SEC;
    w->kick_interval_ms = 20000L;
    snprintf(w->last_reason, sizeof(w->last_reason), "deaktiviert");
}

static inline int avr_wdt_read_small_str(const char *path, char *buf, size_t cap)
{
    if (!path || !path[0] || !buf || cap == 0)
        return 0;
    buf[0] = '\0';
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return 0;
    ssize_t n = read(fd, buf, cap - 1);
    close(fd);
    if (n <= 0)
        return 0;
    buf[n] = '\0';
    while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r' || buf[n - 1] == ' '))
        buf[--n] = '\0';
    return 1;
}

static inline int avr_wdt_is_usb_or_non_hdd(const struct avr_wdt_state *w)
{
    char reason[64];
    if (avr_wdt_read_small_str(w->storage_reason_file, reason, sizeof(reason))) {
        if (strstr(reason, "usb") != NULL)
            return 1;
    }
    if (w->allow_ram_mode)
        return 0;
    char mode[64];
    if (!avr_wdt_read_small_str(w->storage_mode_file, mode, sizeof(mode)))
        return 1;
    return (strcmp(mode, "hdd") != 0);
}

static inline unsigned int avr_wdt_parse_enable_timeout(const struct avr_wdt_state *w)
{
    unsigned int sec = w->timeout_override ? w->timeout_override : AVR_WDT_DEFAULT_SEC;
    FILE *f = fopen(w->enable_file, "r");
    if (f) {
        char line[128];
        while (fgets(line, sizeof(line), f)) {
            if (strncmp(line, "timeout=", 8) == 0) {
                unsigned long v = strtoul(line + 8, NULL, 10);
                if (v >= 5 && v <= 240)
                    sec = (unsigned int)v;
            }
        }
        fclose(f);
    }
    if (w->timeout_override) {
        sec = w->timeout_override;
        if (sec < 5U) sec = 5U;
        if (sec > 240U) sec = 240U;
    } else {
        if (sec < 30U) sec = 30U;
        if (sec > 240U) sec = 240U;
    }
    return sec;
}

static inline void avr_wdt_write_status(const struct avr_wdt_state *w, uint8_t wake_reason)
{
    char tmp[320];
    int n = snprintf(tmp, sizeof(tmp), "%s.tmp", w->status_file);
    if (n <= 0 || n >= (int)sizeof(tmp))
        return;
    FILE *f = fopen(tmp, "w");
    if (!f)
        return;
    fprintf(f,
            "enabled=%d\narmed=%d\ntimeout=%u\ntriggers_1h=%d\nlocked=%d\nwake_reason=%u\nreason=%s\n",
            w->enabled, w->armed, w->timeout_sec, w->triggers_1h, w->loop_locked,
            (unsigned)wake_reason, w->last_reason);
    fclose(f);
    (void)rename(tmp, w->status_file);
}

static inline int avr_wdt_sync_history(struct avr_wdt_state *w, uint8_t boot_wake_reason)
{
    long long now_s = (long long)time(NULL);
    long long entries[AVR_WDT_MAX_HISTORY];
    int count = 0;

    FILE *f = fopen(w->history_file, "r");
    if (f) {
        char line[64];
        while (fgets(line, sizeof(line), f) && count < AVR_WDT_MAX_HISTORY - 1) {
            char *end = NULL;
            long long ts = strtoll(line, &end, 10);
            if (end == line || ts <= 0)
                continue;
            /* Keep timestamps within [now - 3600, now + 60] (tolerate minor RTC drift). */
            if (now_s >= 1704067200LL && ts >= 1704067200LL) {
                if (now_s - ts > AVR_WDT_WINDOW_SEC)
                    continue;
                if (ts - now_s > 60)
                    continue;
            }
            entries[count++] = ts;
        }
        fclose(f);
    }

    int need_write = 0;
    if (boot_wake_reason == 2 && !w->boot_reason_recorded) {
        if (count < AVR_WDT_MAX_HISTORY) {
            entries[count++] = (now_s > 0) ? now_s : 1;
        } else {
            memmove(entries, entries + 1, sizeof(entries[0]) * (AVR_WDT_MAX_HISTORY - 1));
            entries[AVR_WDT_MAX_HISTORY - 1] = (now_s > 0) ? now_s : 1;
        }
        need_write = 1;
    }

    if (need_write) {
        char tmp[340];
        int n = snprintf(tmp, sizeof(tmp), "%s.tmp.%ld", w->history_file, (long)getpid());
        if (n > 0 && n < (int)sizeof(tmp)) {
            int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
            if (fd >= 0) {
                int ok = 1;
                for (int i = 0; i < count; i++) {
                    char lbuf[40];
                    int ln = snprintf(lbuf, sizeof(lbuf), "%lld\n", entries[i]);
                    if (ln <= 0 || write(fd, lbuf, (size_t)ln) != ln) {
                        ok = 0;
                        break;
                    }
                }
                if (ok && fsync(fd) != 0)
                    ok = 0;
                if (close(fd) != 0)
                    ok = 0;
                if (ok && rename(tmp, w->history_file) == 0) {
                    w->boot_reason_recorded = 1;
                    printf("AVR-Waechter: Reset-Ausloesung (wake_reason=2) dauerhaft protokolliert (%d/%d in 1h)\n",
                           count, AVR_WDT_MAX_TRIGGERS_PER_HOUR);
                } else {
                    unlink(tmp);
                }
            }
        }
    }

    w->triggers_1h = count;
    w->loop_locked = (count >= AVR_WDT_MAX_TRIGGERS_PER_HOUR) ? 1 : 0;
    return w->loop_locked;
}

static inline int avr_wdt_has_active_rec_file(const char *rec_dir)
{
    /* Quick check via record_led directory without opening opendir every tick if absent */
    struct stat st;
    if (!rec_dir || stat(rec_dir, &st) != 0 || !S_ISDIR(st.st_mode))
        return 0;
    DIR *d = opendir(rec_dir);
    if (!d)
        return 0;
    int found = 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (de->d_name[0] == '.')
            continue;
        found = 1;
        break;
    }
    closedir(d);
    return found;
}

static inline int avr_wdt_pid1_healthy(const struct avr_wdt_state *w)
{
    char buf[512];
    int fd = open("/proc/1/stat", O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return 0;
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0)
        return 0;
    buf[n] = '\0';
    char *rp = strrchr(buf, ')');
    if (!rp || rp[1] != ' ' || rp[2] == '\0')
        return 0;
    char st = rp[2];
    if (st == 'T' || st == 't' || st == 'Z' || st == 'X' || st == 'x')
        return 0;

    char ib[64];
    if (avr_wdt_read_small_str(w->init_beat_file, ib, sizeof(ib))) {
        double b = atof(ib);
        double age = avr_wdt_uptime_sec() - b;
        if (b >= 0.0 && age > 60.0)
            return 0;
    }
    return 1;
}

static inline int avr_wdt_system_healthy(const struct avr_wdt_state *w, char *why, size_t why_sz)
{
    if (!avr_wdt_pid1_healthy(w)) {
        snprintf(why, why_sz, "pid1-unhealthy");
        return 0;
    }

    long now_s = mono_ms() / 1000L;
    /* 1. Active recording writing? NEVER terminate a healthy recording! */
    char rb[64];
    if (avr_wdt_read_small_str(w->rec_beat_file, rb, sizeof(rb))) {
        long rts = strtol(rb, NULL, 10);
        if (rts > 0 && (now_s - rts) <= 30L) {
            snprintf(why, why_sz, "ok(aufnahme-aktiv)");
            return 1;
        }
    }

    /* 2. VDR main loop heartbeat must exist and be fresh (60s normal, 120s during recording). */
    char mb[64];
    if (!avr_wdt_read_small_str(w->main_beat_file, mb, sizeof(mb))) {
        snprintf(why, why_sz, "warte-auf-vdr");
        return 0;
    }
    long bts = 0;
    int brec = 0;
    if (sscanf(mb, "%ld %d", &bts, &brec) < 1 || bts <= 0) {
        snprintf(why, why_sz, "vdr-beat-ungueltig");
        return 0;
    }
    if (!brec && avr_wdt_has_active_rec_file(w->rec_dir))
        brec = 1;
    long limit = brec ? 120L : 60L;
    long age = now_s - bts;
    if (age > limit) {
        snprintf(why, why_sz, "vdr-haengt(%lds>%lds)", age, limit);
        return 0;
    }
    snprintf(why, why_sz, brec ? "ok(vdr+aufnahme)" : "ok(vdr)");
    return 1;
}

static inline int avr_wdt_force_disarm_now(struct avr_wdt_state *w, struct avr_link *avr, const char *why)
{
    int rc = 1;
    if (avr && avr->online) {
        rc = avr_watchdog_disarm(avr);
        if (rc < 0)
            return -1;
    }
    if (w->armed) {
        printf("AVR-Waechter: ausgeschaltet (%s, ACK=%d)\n", why, rc == 1 ? 1 : 0);
    }
    w->armed = 0;
    snprintf(w->last_reason, sizeof(w->last_reason), "%s", why);
    avr_wdt_write_status(w, avr ? avr->boot_wake_reason : 0);
    return rc;
}

static inline int avr_wdt_on_avr_connect(struct avr_wdt_state *w, struct avr_link *avr)
{
    /* Always positively disarm on connect so no stale countdown can survive warm reboots. */
    int rc = avr_watchdog_disarm(avr);
    if (rc < 0)
        return -1;
    w->armed = 0;
    w->last_kick_ms = 0;
    (void)avr_wdt_sync_history(w, avr->boot_wake_reason);
    if (w->loop_locked) {
        printf("AVR-Waechter: Schutzsperre aktiv (%d/%d Ausloesungen in 1h) – bleibt aus\n",
               w->triggers_1h, AVR_WDT_MAX_TRIGGERS_PER_HOUR);
        snprintf(w->last_reason, sizeof(w->last_reason), "schutzsperre(%d/h)", w->triggers_1h);
    } else if (w->force_disabled) {
        snprintf(w->last_reason, sizeof(w->last_reason), "deaktiviert(usb/flag)");
    } else if (access(w->enable_file, F_OK) != 0) {
        snprintf(w->last_reason, sizeof(w->last_reason), "deaktiviert(standard)");
    } else {
        snprintf(w->last_reason, sizeof(w->last_reason), "bereit(warte-auf-gesund)");
    }
    avr_wdt_write_status(w, avr->boot_wake_reason);
    return 1;
}

static inline int avr_wdt_tick(struct avr_wdt_state *w, struct avr_link *avr, long now_ms)
{
    if (!avr || !avr->online)
        return 0;

    /* Fast-path check every 250 ms for shutdown/OTA/disarm so disarming is near-instant. */
    if (w->last_check_ms != 0 && (now_ms - w->last_check_ms) < 250L)
        return 0;
    w->last_check_ms = now_ms;

    /* Record wake_reason==2 once history path becomes writable */
    if (avr->boot_wake_reason == 2 && !w->boot_reason_recorded)
        (void)avr_wdt_sync_history(w, avr->boot_wake_reason);

    /* Hard inhibit conditions -> MUST disarm immediately if armed! */
    if (w->force_disabled || w->disarmed_by_ctl) {
        w->enabled = 0;
        if (w->armed)
            return avr_wdt_force_disarm_now(w, avr, w->disarmed_by_ctl ? "ctl-disarm" : "deaktiviert");
        return 0;
    }
    if (access(w->shutdown_flag_file, F_OK) == 0) {
        w->enabled = 0;
        if (w->armed)
            return avr_wdt_force_disarm_now(w, avr, "herunterfahren/neustart");
        snprintf(w->last_reason, sizeof(w->last_reason), "herunterfahren/neustart");
        return 0;
    }
    if (access(w->ota_flag_file, F_OK) == 0) {
        w->enabled = 0;
        if (w->armed)
            return avr_wdt_force_disarm_now(w, avr, "update-aktiv");
        snprintf(w->last_reason, sizeof(w->last_reason), "update-aktiv");
        return 0;
    }
    if (avr_wdt_is_usb_or_non_hdd(w)) {
        w->enabled = 0;
        if (w->armed)
            return avr_wdt_force_disarm_now(w, avr, "usb/kein-hdd");
        return 0;
    }
    if (access(w->enable_file, F_OK) != 0) {
        w->enabled = 0;
        if (w->armed)
            return avr_wdt_force_disarm_now(w, avr, "freigabedatei-entfernt");
        return 0;
    }

    /* Enable file exists! Check persistent 1-hour loop lock. */
    w->enabled = 1;
    if (avr_wdt_sync_history(w, avr->boot_wake_reason)) {
        if (w->armed)
            return avr_wdt_force_disarm_now(w, avr, "schutzsperre(3/h)");
        snprintf(w->last_reason, sizeof(w->last_reason), "schutzsperre(%d/h)", w->triggers_1h);
        avr_wdt_write_status(w, avr->boot_wake_reason);
        return 0;
    }

    w->timeout_sec = avr_wdt_parse_enable_timeout(w);
    long kick_ms = (long)(w->timeout_sec * 1000U) / 9L;
    if (kick_ms < 1000L) kick_ms = 1000L;
    if (kick_ms > 20000L) kick_ms = 20000L;
    w->kick_interval_ms = kick_ms;

    char why[96] = {0};
    int healthy = avr_wdt_system_healthy(w, why, sizeof(why));
    if (!healthy) {
        /* If not yet armed, stay disarmed until system is healthy.
         * If ALREADY armed, intentionally stop kicking so AVR resets a hung system! */
        if (strcmp(w->last_reason, why) != 0) {
            snprintf(w->last_reason, sizeof(w->last_reason), "%s", why);
            avr_wdt_write_status(w, avr->boot_wake_reason);
            if (w->armed)
                printf("AVR-Waechter: System nicht gesund (%s) – stelle nicht nach\n", why);
        }
        return 0;
    }

    w->ever_healthy = 1;
    if (!w->armed || w->last_kick_ms == 0 || (now_ms - w->last_kick_ms) >= w->kick_interval_ms) {
        int rc = avr_watchdog_arm(avr, w->timeout_sec);
        if (rc < 0)
            return -1;
        if (rc == 1) {
            if (!w->armed) {
                printf("AVR-Waechter: scharf (%us, Nachstellung alle %lds, %s)\n",
                       w->timeout_sec, w->kick_interval_ms / 1000L, why);
            }
            w->armed = 1;
            w->last_kick_ms = now_ms;
            snprintf(w->last_reason, sizeof(w->last_reason), "%s", why);
            avr_wdt_write_status(w, avr->boot_wake_reason);
        }
    }
    return 0;
}

#endif /* AVGPANEL_AVR_WATCHDOG_H */
