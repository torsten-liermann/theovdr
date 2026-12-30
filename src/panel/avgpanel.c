/* SPDX-License-Identifier: GPL-2.0-only
 * avgpanel - ReelBox Avantgarde II frontpanel daemon & wakeup control tool for VDR 2.8.4.
 *
 * Daemon responsibilities:
 *   - Reads all 56 Reel IR codes (XMP-1 + rstep, 0x5a 0xf2) and 13 frontpanel
 *     buttons (0x5a 0xf1) from /dev/ttyS1 and forwards them with <2 ms latency
 *     over a local LIRC Unix socket (<run_dir>/lircd) to VDR (--lirc=...).
 *   - Controls front keylight, standby LED (off), record LED (driven by vdr -r),
 *     and dark LCD (0xa5 0x02 0x00 0x00) with bounded timeouts on every reply.
 *   - Reads wakeup reason (0xa5 0x0e, b[4]==5 -> timer wakeup) at startup.
 *   - Serves wakeup alarm & dark-standby requests over <run_dir>/wecker for
 *     vdr-shutdown (-s), supporting relative UTC delays from 60 s up to 366 days.
 *   - If /dev/ttyS1 is missing, silent, or disconnected mid-run, transitions
 *     cleanly to degraded mode WITHOUT blocking VDR AND continues probing the
 *     front controller periodically until it responds again.
 *   - In dark-standby mode (entered when wakeup alarm verification fails),
 *     keeps front dark and wakes video/front + triggers OSD message on next keypress.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "avr_proto.h"
#include "avr_watchdog.h"
#include "key_decode.h"
#include "lirc_srv.h"
#include "record_led.h"
#include "wake_srv.h"

#define AVR_RECONNECT_INTERVAL_MS 2000L

static volatile sig_atomic_t g_stopping = 0;

static void on_signal(int sig)
{
    (void)sig;
    g_stopping = 1;
}

struct panel_ctx {
    struct avr_link avr;
    struct key_decoder dec;
    struct lirc_server lirc;
    struct wake_server wake;
    struct record_led rec;
    struct avr_wdt_state wdt;
    const char *device;
    const char *run_dir;
    char dark_flag_path[300];
    int dark_standby;
    int ever_connected;
    int offline_logged;
    int verbose;
};

static void write_text_file(const char *path, const char *text)
{
    char tmp[320];
    int n = snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    if (n <= 0 || n >= (int)sizeof(tmp))
        return;
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0)
        return;
    size_t len = strlen(text);
    ssize_t w = write(fd, text, len);
    int c = close(fd);
    if (w == (ssize_t)len && c == 0)
        (void)rename(tmp, path);
    else
        unlink(tmp);
}

static void spawn_dark_wake(struct panel_ctx *ctx)
{
    pid_t pid = fork();
    if (pid == 0) {
        setenv("AVGPANEL_RUN_DIR", ctx->run_dir, 1);
        execl("/usr/bin/avg-dark-wake", "avg-dark-wake", (char *)NULL);
        _exit(127);
    }
}

static void apply_dark_standby(struct panel_ctx *ctx, int dark)
{
    ctx->dark_standby = dark ? 1 : 0;
    if (ctx->dark_standby) {
        write_text_file(ctx->dark_flag_path, "1\n");
        if (ctx->avr.online) {
            (void)avr_set_keylight(&ctx->avr, 0);
            (void)avr_set_standby_off(&ctx->avr);
            (void)avr_set_lcd_dark(&ctx->avr);
        }
        puts("Standby: Dunkelbetrieb aktiv (Front dunkel, Meldung beim naechsten Tastendruck)");
    } else {
        unlink(ctx->dark_flag_path);
        if (ctx->avr.online) {
            (void)avr_set_keylight(&ctx->avr, 1);
            (void)avr_set_standby_off(&ctx->avr);
            (void)avr_set_lcd_dark(&ctx->avr);
        }
        puts("Standby: Dunkelbetrieb beendet (Front hell)");
    }
}

static void on_dark_cb(void *vctx, int dark)
{
    apply_dark_standby((struct panel_ctx *)vctx, dark);
}

static void on_wdt_cb(void *vctx, int disarm, uint32_t *out_flags, uint32_t *out_timeout, uint32_t *out_triggers)
{
    struct panel_ctx *ctx = (struct panel_ctx *)vctx;
    if (disarm) {
        ctx->wdt.disarmed_by_ctl = 1;
        ctx->wdt.enabled = 0;
        (void)avr_wdt_force_disarm_now(&ctx->wdt, &ctx->avr, "ctl-disarm");
    }
    if (out_flags) {
        uint32_t f = 0;
        if (ctx->wdt.enabled) f |= 1U;
        if (ctx->wdt.armed) f |= 2U;
        if (ctx->wdt.loop_locked) f |= 4U;
        if (ctx->wdt.force_disabled || ctx->wdt.disarmed_by_ctl) f |= 8U;
        *out_flags = f;
    }
    if (out_timeout)
        *out_timeout = ctx->wdt.timeout_sec;
    if (out_triggers)
        *out_triggers = (uint32_t)(ctx->wdt.triggers_1h >= 0 ? ctx->wdt.triggers_1h : 0);
}

static void on_decoded_key(void *vctx, const char *lirc_name, const char *vdr_key,
                           unsigned repeat_count, int source, long ts_ms)
{
    struct panel_ctx *ctx = (struct panel_ctx *)vctx;
    int is_dark = ctx->dark_standby || (ctx->dark_flag_path[0] && access(ctx->dark_flag_path, F_OK) == 0);
    if (is_dark) {
        if (repeat_count > 0)
            return;
        printf("Standby: Tastendruck (%s) beendet Dunkelbetrieb -> Bild/Front hell + OSD-Meldung\n",
               lirc_name);
        apply_dark_standby(ctx, 0);
        spawn_dark_wake(ctx);
        /* Forward harmless KEY_OK instead of KEY_POWER so waking a dark box never retriggers shutdown */
        (void)lirc_srv_send_key(&ctx->lirc, "KEY_OK", 0);
        return;
    }

    int n = lirc_srv_send_key(&ctx->lirc, lirc_name, repeat_count);
    if (ctx->verbose || (repeat_count == 0 && ctx->dec.accepted <= 20)) {
        printf("Taste: quelle=%s lirc=%s vdr=%s rep=%u empfaenger=%d ms=%ld\n",
               source == KEY_SRC_FP ? "front" : "ir",
               lirc_name, vdr_key, repeat_count, n, ts_ms);
    }
}

static void handle_avr_frame(struct panel_ctx *ctx, const uint8_t frame[9], unsigned size, long ts_ms)
{
    (void)size;
    if (frame[0] != 0x5a)
        return;
    if (frame[1] == 0x06) {
        record_led_on_ack(&ctx->rec);
        return;
    }
    if (frame[1] == 0xf1 || frame[1] == 0xf2) {
        key_decoder_feed(&ctx->dec, frame, ts_ms, on_decoded_key, ctx);
    }
}

static void on_unsolicited_frame(void *vctx, const uint8_t frame[9], unsigned size, long ts_ms)
{
    handle_avr_frame((struct panel_ctx *)vctx, frame, size, ts_ms);
}

static void write_wake_reason_files(const char *run_dir, int avr_online, uint8_t reason, uint32_t alarm)
{
    char path[300], buf[96];
    const char *kind = !avr_online ? "unknown\n" : (reason == 5 ? "timer\n" : "manual\n");
    snprintf(path, sizeof(path), "%s/wakeup.reason", run_dir);
    write_text_file(path, kind);
    snprintf(path, sizeof(path), "%s/wakeup.raw", run_dir);
    snprintf(buf, sizeof(buf), "avr=%d reason=%u alarm=%u\n", avr_online, (unsigned)reason, alarm);
    write_text_file(path, buf);
}

static int done_requested(const char *done1, const char *done2)
{
    if (done1 && done1[0] && access(done1, F_OK) == 0)
        return 1;
    if (done2 && done2[0] && access(done2, F_OK) == 0)
        return 1;
    return 0;
}

static int run_ctl_mode(const char *sock_path, const char *cmd, const char *arg)
{
    uint8_t rep[WAKE_PKT_LEN];
    int rc = -1;
    if (strcmp(cmd, "status") == 0) {
        rc = wake_ctl_exchange(sock_path, WAKE_OP_STATUS, 0, rep);
        if (rc < 0) {
            printf("avr=0 err=socket\n");
            return 2;
        }
        if (rc != WAKE_RC_OK) {
            printf("avr=0 err=%d wake_reason=%u\n", rc, (unsigned)rep[3]);
            return 1;
        }
        printf("avr=1 clock=%u alarm=%u wake_reason=%u version=%04x\n",
               load_be32(rep + 4), load_be32(rep + 8), (unsigned)rep[3], load_be32(rep + 12));
        return 0;
    }
    if (strcmp(cmd, "set-wakeup") == 0) {
        if (!arg || !arg[0]) {
            fprintf(stderr, "avgpanel: --set-wakeup erwartet Sekunden\n");
            return 2;
        }
        char *end = NULL;
        errno = 0;
        unsigned long long val = strtoull(arg, &end, 10);
        if (errno != 0 || !end || *end != '\0' || val > UINT32_MAX) {
            fprintf(stderr, "avgpanel: ungueltige Weckzeit '%s'\n", arg);
            return 2;
        }
        rc = wake_ctl_exchange(sock_path, WAKE_OP_SET_DELAY, (uint32_t)val, rep);
        if (rc != WAKE_RC_OK) {
            printf("wakeup=error rc=%d\n", rc);
            return 1;
        }
        printf("wakeup=ok clock=%u alarm=%u delay=%u verified=1\n",
               load_be32(rep + 4), load_be32(rep + 8), load_be32(rep + 12));
        return 0;
    }
    if (strcmp(cmd, "clear-wakeup") == 0) {
        rc = wake_ctl_exchange(sock_path, WAKE_OP_CLEAR, 0, rep);
        if (rc != WAKE_RC_OK) {
            printf("wakeup=error rc=%d\n", rc);
            return 1;
        }
        printf("wakeup=cleared clock=%u alarm=%u\n", load_be32(rep + 4), load_be32(rep + 8));
        return 0;
    }
    if (strcmp(cmd, "dark-standby") == 0) {
        uint32_t dark = (arg && strcmp(arg, "0") == 0) ? 0U : 1U;
        rc = wake_ctl_exchange(sock_path, WAKE_OP_DARK, dark, rep);
        if (rc != WAKE_RC_OK) {
            printf("dark=error rc=%d\n", rc);
            return 1;
        }
        printf("dark=%u\n", load_be32(rep + 4));
        return 0;
    }
    if (strcmp(cmd, "wdt-status") == 0) {
        rc = wake_ctl_exchange(sock_path, WAKE_OP_WDT_STATUS, 0, rep);
        if (rc != WAKE_RC_OK) {
            printf("wdt=error rc=%d\n", rc);
            return 1;
        }
        uint32_t fl = load_be32(rep + 4);
        printf("enabled=%u armed=%u locked=%u disarmed=%u timeout=%u triggers_1h=%u wake_reason=%u\n",
               (fl & 1U) ? 1U : 0U, (fl & 2U) ? 1U : 0U, (fl & 4U) ? 1U : 0U, (fl & 8U) ? 1U : 0U,
               load_be32(rep + 8), load_be32(rep + 12), (unsigned)rep[3]);
        return 0;
    }
    if (strcmp(cmd, "disarm-watchdog") == 0) {
        rc = wake_ctl_exchange(sock_path, WAKE_OP_WDT_DISARM, 0, rep);
        if (rc != WAKE_RC_OK) {
            printf("wdt=error rc=%d\n", rc);
            return 1;
        }
        printf("wdt=disarmed armed=%u\n", (load_be32(rep + 4) & 2U) ? 1U : 0U);
        return 0;
    }
    fprintf(stderr, "avgpanel: unbekannter Steuerbefehl '%s'\n", cmd);
    return 2;
}

static void avr_go_offline(struct panel_ctx *ctx, const char *reason)
{
    if (ctx->avr.online || ctx->avr.fd >= 0) {
        printf("Standby: %s – suche Frontblende weiter im Hintergrund\n", reason);
        avr_link_close(&ctx->avr);
        ctx->offline_logged = 1;
    }
}

static int avr_try_connect(struct panel_ctx *ctx, int is_boot)
{
    if (ctx->avr.online)
        return 1;

    if (avr_open_tty(&ctx->avr, ctx->device) != 0) {
        if (is_boot || !ctx->offline_logged) {
            printf("Standby: %s nicht verfuegbar (errno=%d) – suche weiter regelmaessig\n",
                   ctx->device, errno);
            ctx->offline_logged = 1;
        }
        if (is_boot)
            write_wake_reason_files(ctx->run_dir, 0, 0, 0);
        return 0;
    }

    static const uint8_t sync_seq[4] = { 0xa6, 0xa6, 0xa6, 0xa6 };
    if (avr_write(&ctx->avr, sync_seq, sizeof(sync_seq)) != 0) {
        avr_link_close(&ctx->avr);
        if (is_boot || !ctx->offline_logged) {
            puts("Standby: UART-Schreibfehler bei Sync – suche weiter regelmaessig");
            ctx->offline_logged = 1;
        }
        if (is_boot)
            write_wake_reason_files(ctx->run_dir, 0, 0, 0);
        return 0;
    }

    int tries = is_boot ? 3 : 1;
    int id = -1;
    for (int attempt = 0; attempt < tries && !g_stopping; attempt++) {
        int one = avr_query_version(&ctx->avr);
        if (one > 0 && avr_query_version(&ctx->avr) == one) {
            id = one;
            break;
        }
    }
    if (id <= 0) {
        if (is_boot || !ctx->offline_logged) {
            printf("Standby: keine wiederholbare AVR-Versionsantwort an %s (RX=%lu) – suche weiter regelmaessig\n",
                   ctx->device, ctx->avr.rx_bytes);
            ctx->offline_logged = 1;
        }
        avr_link_close(&ctx->avr);
        if (is_boot)
            write_wake_reason_files(ctx->run_dir, 0, 0, 0);
        return 0;
    }

    ctx->avr.online = 1;
    ctx->avr.version = id;
    ctx->offline_logged = 0;
    printf("Standby: AVR=%02x.%02x %s an %s\n",
           (id >> 8) & 0xff, id & 0xff,
           ctx->ever_connected ? "wiederverbunden" : "zweimal bestaetigt",
           ctx->device);
    ctx->ever_connected = 1;

    /* Query wakeup reason & stored alarm */
    uint32_t alarm = 0;
    uint8_t reason = 0;
    int r_wake = avr_read_alarm(&ctx->avr, &alarm, &reason);
    if (r_wake == 1) {
        if (is_boot || ctx->avr.boot_wake_reason == 0) {
            ctx->avr.boot_wake_reason = reason;
            ctx->avr.boot_alarm = alarm;
            if (reason == 5)
                puts("Standby: Startgrund Timer");
            else
                printf("Standby: Startgrund=%u Wecker=%u\n", (unsigned)reason, alarm);
            write_wake_reason_files(ctx->run_dir, 1, ctx->avr.boot_wake_reason, ctx->avr.boot_alarm);
        }
    } else if (r_wake < 0) {
        avr_go_offline(ctx, "UART getrennt bei Weckgrund-Abfrage");
        if (is_boot)
            write_wake_reason_files(ctx->run_dir, 0, 0, 0);
        return 0;
    }

    uint32_t clk = 0;
    if (avr_read_clock(&ctx->avr, &clk) == 1) {
        ctx->avr.boot_clock = clk;
        ctx->avr.boot_clock_ms = mono_ms();
        /* AVR 01.20 never clears its alarm register after firing and immediately
         * re-triggers wakeup_reason=5 on the next standby whenever alarm != 0
         * and clock >= alarm (panel.S 0xb8a). Clear already-expired alarms while
         * preserving any future alarm (alarm > clk) and the boot wakeup reason. */
        if (r_wake == 1 && alarm != 0 && alarm != AVR_WAKE_SENTINEL && alarm <= clk) {
            int clr_rc = avr_write_alarm(&ctx->avr, 0);
            if (clr_rc < 0) {
                avr_go_offline(ctx, "UART getrennt beim Loeschen eines abgelaufenen Weckers");
                return 0;
            }
            printf("Standby: abgelaufenen Wecker geloescht (alarm=%u <= clock=%u ok=%d)\n",
                   alarm, clk, clr_rc == 1 ? 1 : 0);
        }
    }

    int is_dark = ctx->dark_standby || (ctx->dark_flag_path[0] && access(ctx->dark_flag_path, F_OK) == 0);
    if (avr_set_keylight(&ctx->avr, is_dark ? 0 : 1) < 0) {
        avr_go_offline(ctx, "UART getrennt bei Frontlicht");
        return 0;
    }
    printf("Frontlicht: %s\n", is_dark ? "aus" : "ein");
    int st_ok = avr_set_standby_off(&ctx->avr);
    if (st_ok < 0) {
        avr_go_offline(ctx, "UART getrennt bei Standby-LED");
        return 0;
    }
    printf("Standby: LED=aus ACK=%d\n", st_ok == 1 ? 1 : 0);

    int active_recs = record_led_scan_dir(&ctx->rec);
    int rec_want = active_recs > 0 ? 1 : 0;
    int rec_ok = avr_set_record_led_sync(&ctx->avr, rec_want);
    if (rec_ok < 0) {
        avr_go_offline(ctx, "UART getrennt bei Record-LED");
        return 0;
    }
    ctx->rec.wanted = rec_want;
    ctx->rec.sent = rec_want;
    ctx->rec.confirmed = (rec_ok == 1) ? rec_want : -1;
    printf("Record: %s ACK=%d (aktiv=%d)\n", rec_want ? "ein" : "aus", rec_ok == 1 ? 1 : 0, active_recs);

    int lcd_ok = avr_set_lcd_dark(&ctx->avr);
    if (lcd_ok < 0) {
        avr_go_offline(ctx, "UART getrennt bei LCD");
        return 0;
    }
    printf("Standby: LCD Helligkeit=0 ACK=%d\n", lcd_ok == 1 ? 1 : 0);

    if (avr_wdt_on_avr_connect(&ctx->wdt, &ctx->avr) < 0) {
        avr_go_offline(ctx, "UART getrennt bei AVR-Waechter-Init");
        return 0;
    }
    return 1;
}

static int on_reconnect_cb(void *vctx)
{
    return avr_try_connect((struct panel_ctx *)vctx, 0);
}

static void avr_shutdown_sequence(struct panel_ctx *ctx)
{
    if (!ctx->avr.online)
        return;
    (void)avr_wdt_force_disarm_now(&ctx->wdt, &ctx->avr, "panel-ende");
    (void)avr_set_keylight(&ctx->avr, 0);
    int st_ok = avr_set_standby_off(&ctx->avr);
    printf("Standby: LED=aus ACK=%d\n", st_ok == 1 ? 1 : 0);
    int rec_ok = avr_set_record_led_sync(&ctx->avr, 0);
    printf("Record: aus ACK=%d\n", rec_ok == 1 ? 1 : 0);
    int lcd_ok = avr_set_lcd_dark(&ctx->avr);
    printf("Standby: LCD Helligkeit=0 ACK=%d\n", lcd_ok == 1 ? 1 : 0);
    int end_id = avr_query_version(&ctx->avr);
    if (end_id == ctx->avr.version)
        puts("Standby: AVR am Ende bestaetigt");
    else
        puts("Standby: AVR am Ende nicht bestaetigt");
    avr_link_close(&ctx->avr);
}

static void usage(void)
{
    fprintf(stderr,
            "Aufruf:\n"
            "  avgpanel [--device /dev/ttyS1] [--run-dir /run/avgpanel] [--done-file PFAD] [--retry-ms MS]\n"
            "           [--no-avr-watchdog] [--wdt-enable-file PFAD] [--wdt-state-file PFAD] [--wdt-timeout SEK] [--wdt-allow-ram] [--verbose]\n"
            "  avgpanel [--ctl-sock /run/avgpanel/wecker] --status | --set-wakeup SEK | --clear-wakeup | --dark-standby 0|1 | --wdt-status | --disarm-watchdog\n");
}

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IOLBF, 0);

    const char *device = "/dev/ttyS1";
    const char *run_dir = "/run/avgpanel";
    const char *done_extra = NULL;
    const char *ctl_sock = "/run/avgpanel/wecker";
    const char *ctl_cmd = NULL;
    const char *ctl_arg = NULL;
    const char *wdt_enable_file = NULL;
    const char *wdt_state_file = NULL;
    const char *wdt_main_beat = NULL;
    const char *wdt_rec_beat = NULL;
    const char *wdt_shutdown_flag = NULL;
    const char *wdt_ota_flag = NULL;
    int wdt_force_disabled = 0;
    int wdt_allow_ram = 0;
    unsigned int wdt_timeout = 0;
    long retry_ms = AVR_RECONNECT_INTERVAL_MS;
    int verbose = 0;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--device") == 0 && i + 1 < argc) {
            device = argv[++i];
        } else if (strcmp(argv[i], "--run-dir") == 0 && i + 1 < argc) {
            run_dir = argv[++i];
        } else if (strcmp(argv[i], "--done-file") == 0 && i + 1 < argc) {
            done_extra = argv[++i];
        } else if (strcmp(argv[i], "--retry-ms") == 0 && i + 1 < argc) {
            long v = strtol(argv[++i], NULL, 10);
            if (v >= 200 && v <= 60000) retry_ms = v;
        } else if (strcmp(argv[i], "--no-avr-watchdog") == 0) {
            wdt_force_disabled = 1;
        } else if (strcmp(argv[i], "--wdt-allow-ram") == 0) {
            wdt_allow_ram = 1;
        } else if (strcmp(argv[i], "--wdt-enable-file") == 0 && i + 1 < argc) {
            wdt_enable_file = argv[++i];
        } else if (strcmp(argv[i], "--wdt-state-file") == 0 && i + 1 < argc) {
            wdt_state_file = argv[++i];
        } else if (strcmp(argv[i], "--wdt-main-beat") == 0 && i + 1 < argc) {
            wdt_main_beat = argv[++i];
        } else if (strcmp(argv[i], "--wdt-rec-beat") == 0 && i + 1 < argc) {
            wdt_rec_beat = argv[++i];
        } else if (strcmp(argv[i], "--wdt-shutdown-flag") == 0 && i + 1 < argc) {
            wdt_shutdown_flag = argv[++i];
        } else if (strcmp(argv[i], "--wdt-ota-flag") == 0 && i + 1 < argc) {
            wdt_ota_flag = argv[++i];
        } else if (strcmp(argv[i], "--wdt-timeout") == 0 && i + 1 < argc) {
            unsigned long v = strtoul(argv[++i], NULL, 10);
            if (v >= 5 && v <= 240) wdt_timeout = (unsigned int)v;
        } else if (strcmp(argv[i], "--ctl-sock") == 0 && i + 1 < argc) {
            ctl_sock = argv[++i];
        } else if (strcmp(argv[i], "--status") == 0) {
            ctl_cmd = "status";
        } else if (strcmp(argv[i], "--set-wakeup") == 0 && i + 1 < argc) {
            ctl_cmd = "set-wakeup";
            ctl_arg = argv[++i];
        } else if (strcmp(argv[i], "--clear-wakeup") == 0) {
            ctl_cmd = "clear-wakeup";
        } else if (strcmp(argv[i], "--dark-standby") == 0 && i + 1 < argc) {
            ctl_cmd = "dark-standby";
            ctl_arg = argv[++i];
        } else if (strcmp(argv[i], "--wdt-status") == 0) {
            ctl_cmd = "wdt-status";
        } else if (strcmp(argv[i], "--disarm-watchdog") == 0) {
            ctl_cmd = "disarm-watchdog";
        } else if (strcmp(argv[i], "--verbose") == 0 || strcmp(argv[i], "-v") == 0) {
            verbose = 1;
        } else {
            usage();
            return 2;
        }
    }

    signal(SIGPIPE, SIG_IGN);

    if (!device || !run_dir || !ctl_sock)
        return 2;

    if (ctl_cmd)
        return run_ctl_mode(ctl_sock, ctl_cmd, ctl_arg);

    signal(SIGCHLD, SIG_IGN);

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGHUP, &sa, NULL);

    mkdir(run_dir, 0755);

    char pid_path[300], lirc_path[300], wake_path[300], done_path[300], reason_path[300], pid_buf[32];
    snprintf(pid_path, sizeof(pid_path), "%s/avgpanel.pid", run_dir);
    snprintf(lirc_path, sizeof(lirc_path), "%s/lircd", run_dir);
    snprintf(wake_path, sizeof(wake_path), "%s/wecker", run_dir);
    snprintf(done_path, sizeof(done_path), "%s/panel.done", run_dir);
    snprintf(reason_path, sizeof(reason_path), "%s/wakeup.reason", run_dir);
    unlink(reason_path);
    if (!done_extra && strcmp(run_dir, "/run/avgpanel") == 0)
        done_extra = "/tmp/panel.done";

    snprintf(pid_buf, sizeof(pid_buf), "%ld\n", (long)getpid());
    write_text_file(pid_path, pid_buf);

    struct panel_ctx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.verbose = verbose;
    ctx.device = device;
    ctx.run_dir = run_dir;
    snprintf(ctx.dark_flag_path, sizeof(ctx.dark_flag_path), "%s/dark_standby", run_dir);
    avr_link_init(&ctx.avr);
    ctx.avr.on_unsolicited = on_unsolicited_frame;
    ctx.avr.unsolicited_ctx = &ctx;
    key_decoder_init(&ctx.dec);
    record_led_init(&ctx.rec, run_dir);
    avr_wdt_init(&ctx.wdt, run_dir);
    ctx.wdt.force_disabled = wdt_force_disabled;
    ctx.wdt.allow_ram_mode = wdt_allow_ram;
    ctx.wdt.timeout_override = wdt_timeout;
    if (wdt_enable_file)
        snprintf(ctx.wdt.enable_file, sizeof(ctx.wdt.enable_file), "%s", wdt_enable_file);
    if (wdt_state_file)
        snprintf(ctx.wdt.history_file, sizeof(ctx.wdt.history_file), "%s", wdt_state_file);
    if (wdt_main_beat)
        snprintf(ctx.wdt.main_beat_file, sizeof(ctx.wdt.main_beat_file), "%s", wdt_main_beat);
    if (wdt_rec_beat)
        snprintf(ctx.wdt.rec_beat_file, sizeof(ctx.wdt.rec_beat_file), "%s", wdt_rec_beat);
    if (wdt_shutdown_flag)
        snprintf(ctx.wdt.shutdown_flag_file, sizeof(ctx.wdt.shutdown_flag_file), "%s", wdt_shutdown_flag);
    if (wdt_ota_flag)
        snprintf(ctx.wdt.ota_flag_file, sizeof(ctx.wdt.ota_flag_file), "%s", wdt_ota_flag);

    if (lirc_srv_open(&ctx.lirc, lirc_path) != 0) {
        fprintf(stderr, "avgpanel: LIRC-Socket %s fehlgeschlagen (%s)\n", lirc_path, strerror(errno));
        unlink(pid_path);
        return 1;
    }
    if (wake_srv_open(&ctx.wake, wake_path) != 0) {
        fprintf(stderr, "avgpanel: Wecker-Socket %s fehlgeschlagen (%s)\n", wake_path, strerror(errno));
        lirc_srv_close(&ctx.lirc);
        unlink(pid_path);
        return 1;
    }

    printf("avgpanel bereit (lirc=%s wecker=%s geraet=%s)\n", lirc_path, wake_path, device);

    if (!g_stopping && !done_requested(done_path, done_extra))
        (void)avr_try_connect(&ctx, 1);

    long last_probe_ms = mono_ms();

    while (!g_stopping && !done_requested(done_path, done_extra)) {
        struct pollfd pfds[3 + LIRC_MAX_CLIENTS];
        int map_kind[3 + LIRC_MAX_CLIENTS];
        int map_idx[3 + LIRC_MAX_CLIENTS];
        nfds_t nfds = 0;

        if (ctx.avr.online && ctx.avr.fd >= 0) {
            pfds[nfds].fd = ctx.avr.fd;
            pfds[nfds].events = POLLIN;
            map_kind[nfds] = 1;
            map_idx[nfds] = 0;
            nfds++;
        }
        if (ctx.lirc.listen_fd >= 0) {
            pfds[nfds].fd = ctx.lirc.listen_fd;
            pfds[nfds].events = POLLIN;
            map_kind[nfds] = 2;
            map_idx[nfds] = 0;
            nfds++;
        }
        if (ctx.wake.listen_fd >= 0) {
            pfds[nfds].fd = ctx.wake.listen_fd;
            pfds[nfds].events = POLLIN;
            map_kind[nfds] = 3;
            map_idx[nfds] = 0;
            nfds++;
        }
        for (int i = 0; i < LIRC_MAX_CLIENTS; i++) {
            if (ctx.lirc.clients[i] >= 0) {
                pfds[nfds].fd = ctx.lirc.clients[i];
                pfds[nfds].events = POLLIN;
                map_kind[nfds] = 4;
                map_idx[nfds] = i;
                nfds++;
            }
        }

        int rc = poll(pfds, nfds, 50);
        if (rc < 0 && errno == EINTR)
            continue;
        if (rc > 0) {
            for (nfds_t i = 0; i < nfds; i++) {
                short rev = pfds[i].revents;
                if (!rev)
                    continue;
                if (map_kind[i] == 1) {
                    if (rev & (POLLHUP | POLLERR | POLLNVAL)) {
                        avr_go_offline(&ctx, "Frontblende getrennt (UART unterbrochen)");
                        continue;
                    }
                    if (rev & POLLIN) {
                        for (int k = 0; k < 64 && ctx.avr.online; k++) {
                            uint8_t b = 0;
                            ssize_t r = read(ctx.avr.fd, &b, 1);
                            if (r == 1) {
                                ctx.avr.rx_bytes++;
                                long t = mono_ms();
                                if (avr_frame_feed(&ctx.avr.rx, b, t))
                                    handle_avr_frame(&ctx, ctx.avr.rx.bytes, ctx.avr.rx.size, t);
                            } else if (r == 0) {
                                avr_go_offline(&ctx, "Frontblende getrennt (EOF)");
                                break;
                            } else if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
                                break;
                            } else {
                                avr_go_offline(&ctx, "Frontblende Lesefehler");
                                break;
                            }
                        }
                    }
                } else if (map_kind[i] == 2 && (rev & POLLIN)) {
                    lirc_srv_accept(&ctx.lirc);
                } else if (map_kind[i] == 3 && (rev & POLLIN)) {
                    wake_srv_accept(&ctx.wake, &ctx.avr, on_reconnect_cb, on_dark_cb, on_wdt_cb, &ctx);
                } else if (map_kind[i] == 4) {
                    lirc_srv_check_client(&ctx.lirc, map_idx[i]);
                }
            }
        }

        if (ctx.avr.online) {
            long now = mono_ms();
            if (record_led_tick(&ctx.rec, &ctx.avr, now) < 0)
                avr_go_offline(&ctx, "UART-Schreibfehler bei Record-LED");
            else if (avr_wdt_tick(&ctx.wdt, &ctx.avr, now) < 0)
                avr_go_offline(&ctx, "UART-Schreibfehler bei AVR-Waechter");
        } else {
            long now = mono_ms();
            if (now - last_probe_ms >= retry_ms) {
                last_probe_ms = now;
                (void)avr_try_connect(&ctx, 0);
            }
        }
    }

    printf("IR: F2=%u F1=%u XMP=%u rstep=%u Tasten=%u Wiederholt=%u Ignoriert=%u LIRC=%lu\n",
           ctx.dec.ir_frames, ctx.dec.fp_frames, ctx.dec.xmp_preambles,
           ctx.dec.rstep_frames, ctx.dec.accepted, ctx.dec.repeats_sent,
           ctx.dec.ignored, ctx.lirc.sent_events);

    avr_shutdown_sequence(&ctx);
    wake_srv_close(&ctx.wake);
    lirc_srv_close(&ctx.lirc);
    unlink(pid_path);
    return 0;
}
