// SPDX-License-Identifier: GPL-2.0-only
// ReelBox Avantgarde II – Totmannschaltung und Hardwarewächter (avg-watchdog).
//
// Läuft eigenständig (unabhängig von VDR, Netz und PID 1) bis zum endgültigen
// Ausschalten oder Neustart (endet niemals vorzeitig bei /run/vdr.shutdown):
//   1. Erzwingt panic=15 beim Start (Bootloader kann panic=0 übergeben).
//   2. Totmannschaltung: Wird binnen avg.totmann Sekunden (Standard 600 s,
//      monotone Uhr ab Kernelstart) nicht /run/bestaetigt angelegt, erfolgt
//      sofortiger Neustart (sync mit Zeitlimit, reboot -f, Rückfall sysrq b) –
//      auch während eines laufenden Herunterfahrens.
//   3. Herunterfahren-Frist: Sobald /run/vdr.shutdown existiert, startet eine
//      eigene Frist von avg.shutdown_wdt Sekunden (Standard 30 s). Danach
//      erzwingt avg-watchdog auch bei blockierendem sync/umount einen harten
//      Neustart (falls unbestätigt oder 'reboot' angefordert) bzw. ein hartes
//      Ausschalten (reboot POWER_OFF, Rückfall sysrq o).
//   4. Bedient /dev/watchdog (sp5100_tco oder softdog) bis zuletzt unter
//      laufender Prüfung von PID 1 (/proc/1/stat + /run/init.beat).
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/reboot.h>
#include <linux/watchdog.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/sysinfo.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define CONFIRM_PATH    "/run/bestaetigt"
#define SHUTDOWN_PATH   "/run/vdr.shutdown"
#define INIT_BEAT_PATH  "/run/init.beat"
#define STATUS_PATH     "/run/watchdog.status"
#define BOOT_LOG_PATH   "/run/log/boot.log"
#define FALLBACK_PREP   "/usr/bin/avg-fallback-prep"

static int g_wd_fd = -1;
static long g_fallback_prep_sec = 45;

static long mono_sec(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0) {
        return (long)ts.tv_sec;
    }
    struct sysinfo si;
    if (sysinfo(&si) == 0) {
        return si.uptime;
    }
    return 0;
}

static double uptime_sec(void) {
    FILE *f = fopen("/proc/uptime", "r");
    if (f) {
        double up = 0.0;
        if (fscanf(f, "%lf", &up) == 1) {
            fclose(f);
            return up;
        }
        fclose(f);
    }
    return (double)mono_sec();
}

static void write_str_file(const char *path, const char *s) {
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    if (fd < 0) return;
    ssize_t n = write(fd, s, strlen(s));
    (void)n;
    close(fd);
}

static void log_line(const char *fmt, ...) {
    char msg[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);

    char line[600];
    snprintf(line, sizeof(line), "[%.2f] avg-watchdog: %s\n", uptime_sec(), msg);

    int cfd = open("/dev/console", O_WRONLY | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
    if (cfd >= 0) {
        ssize_t n = write(cfd, line, strlen(line));
        (void)n;
        close(cfd);
    }
    int kfd = open("/dev/kmsg", O_WRONLY | O_CLOEXEC);
    if (kfd >= 0) {
        ssize_t n = write(kfd, line, strlen(line));
        (void)n;
        close(kfd);
    }
    int bfd = open(BOOT_LOG_PATH, O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC, 0644);
    if (bfd >= 0) {
        ssize_t n = write(bfd, line, strlen(line));
        (void)n;
        close(bfd);
    }
}

static long parse_cmdline_long(const char *key, long def_val, long min_val, long max_val) {
    FILE *f = fopen("/proc/cmdline", "r");
    if (!f) return def_val;
    char buf[4096];
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    buf[n] = '\0';

    size_t klen = strlen(key);
    char *p = buf;
    while ((p = strstr(p, key)) != NULL) {
        if (p == buf || p[-1] == ' ' || p[-1] == '\t') {
            char *val = p + klen;
            char *end = NULL;
            long v = strtol(val, &end, 10);
            if (end != val && (*end == '\0' || *end == ' ' || *end == '\t' || *end == '\n')) {
                if (v < min_val) v = min_val;
                if (v > max_val) v = max_val;
                return v;
            }
        }
        p += klen;
    }
    return def_val;
}

static void read_wdt_identity(char *out, size_t cap) {
    snprintf(out, cap, "none");
    FILE *f = fopen("/sys/class/watchdog/watchdog0/identity", "r");
    if (!f) return;
    if (fgets(out, (int)cap, f)) {
        size_t l = strlen(out);
        while (l > 0 && (out[l - 1] == '\n' || out[l - 1] == '\r')) out[--l] = '\0';
    }
    fclose(f);
}

static bool shutdown_wants_reboot(void) {
    FILE *f = fopen(SHUTDOWN_PATH, "r");
    if (!f) return false;
    char buf[64];
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    buf[n] = '\0';
    return strstr(buf, "reboot") != NULL;
}

static bool pid1_is_healthy(long max_beat_age, char *reason, size_t rcap) {
    FILE *f = fopen("/proc/1/stat", "r");
    if (!f) {
        snprintf(reason, rcap, "proc1-unreadable");
        return false;
    }
    char buf[512];
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    buf[n] = '\0';

    char *rparen = strrchr(buf, ')');
    if (!rparen || rparen[1] != ' ' || rparen[2] == '\0') {
        snprintf(reason, rcap, "proc1-parse");
        return false;
    }
    char st = rparen[2];
    if (st == 'T' || st == 't' || st == 'Z' || st == 'X' || st == 'x') {
        snprintf(reason, rcap, "state=%c", st);
        return false;
    }

    FILE *bf = fopen(INIT_BEAT_PATH, "r");
    if (bf) {
        double beat_up = -1.0;
        if (fscanf(bf, "%lf", &beat_up) == 1 && beat_up >= 0.0) {
            double age = uptime_sec() - beat_up;
            if (age > (double)max_beat_age) {
                fclose(bf);
                snprintf(reason, rcap, "beat_age=%.1fs", age);
                return false;
            }
        }
        fclose(bf);
    }

    snprintf(reason, rcap, "ok(state=%c)", st);
    return true;
}

static void bounded_sync(int max_sec) {
    pid_t pid = fork();
    if (pid == 0) {
        sync();
        _exit(0);
    }
    if (pid < 0) {
        return;
    }
    long deadline = mono_sec() + max_sec;
    while (mono_sec() < deadline) {
        int status = 0;
        pid_t r = waitpid(pid, &status, WNOHANG);
        if (r == pid || r < 0) return;
        struct timespec sl = {0, 100000000L};
        nanosleep(&sl, NULL);
    }
    kill(pid, SIGKILL);
    waitpid(pid, NULL, WNOHANG);
}

static void trigger_poweroff(const char *why);

static int run_fallback_prep(const char *why, long max_sec) {
    if (access(FALLBACK_PREP, X_OK) != 0) {
        return 0;
    }
    pid_t pid = fork();
    if (pid == 0) {
        execl(FALLBACK_PREP, FALLBACK_PREP, why ? why : "deadman", (char *)NULL);
        _exit(127);
    }
    if (pid < 0) {
        return 1;
    }
    long deadline = mono_sec() + max_sec;
    long last_kick = mono_sec();
    while (mono_sec() < deadline) {
        int status = 0;
        pid_t r = waitpid(pid, &status, WNOHANG);
        if (r == pid) {
            if (WIFEXITED(status)) return WEXITSTATUS(status);
            return 1;
        }
        if (r < 0) return 1;
        long now = mono_sec();
        if (g_wd_fd >= 0 && (now - last_kick >= 2)) {
            if (ioctl(g_wd_fd, WDIOC_KEEPALIVE, 0) < 0) {
                ssize_t n = write(g_wd_fd, "\0", 1);
                (void)n;
            }
            last_kick = now;
        }
        struct timespec sl = {0, 100000000L};
        nanosleep(&sl, NULL);
    }
    kill(pid, SIGKILL);
    waitpid(pid, NULL, WNOHANG);
    return 124;
}

static void trigger_reboot(const char *why) {
    int prep_rc = run_fallback_prep(why, g_fallback_prep_sec);
    if (prep_rc == 42) {
        log_line("eHD-Reset nicht sicher moeglich, 2-Min-Wecker bestaetigt -> Ausschalten statt Warmstart (%s)", why);
        trigger_poweroff(why);
    }
    log_line("Totmannschaltung ausgeloest (%s) -> sync, reboot -f, Rueckfall sysrq b", why);
    bounded_sync(2);

    pid_t backup = fork();
    if (backup == 0) {
        sleep(3);
        write_str_file("/proc/sys/kernel/sysrq", "1\n");
        write_str_file("/proc/sysrq-trigger", "b\n");
        _exit(0);
    }

    reboot(LINUX_REBOOT_CMD_RESTART);

    log_line("reboot(RESTART) fehlgeschlagen (%s) -> sysrq b", strerror(errno));
    write_str_file("/proc/sys/kernel/sysrq", "1\n");
    write_str_file("/proc/sysrq-trigger", "b\n");

    /* Never disarm /dev/watchdog; wait for hardware/softdog reset as last resort */
    for (;;) sleep(1);
}

static void trigger_poweroff(const char *why) {
    log_line("Hartes Ausschalten ausgeloest (%s) -> sync, poweroff -f, Rueckfall sysrq o", why);
    bounded_sync(2);

    pid_t backup = fork();
    if (backup == 0) {
        sleep(3);
        write_str_file("/proc/sys/kernel/sysrq", "1\n");
        write_str_file("/proc/sysrq-trigger", "o\n");
        _exit(0);
    }

    reboot(LINUX_REBOOT_CMD_POWER_OFF);

    log_line("reboot(POWER_OFF) fehlgeschlagen (%s) -> sysrq o", strerror(errno));
    write_str_file("/proc/sys/kernel/sysrq", "1\n");
    write_str_file("/proc/sysrq-trigger", "o\n");

    /* Never disarm /dev/watchdog; wait for hardware/softdog reset as last resort */
    for (;;) sleep(1);
}

static void write_status(const char *driver, int wdt_sec, long deadman_sec, long shutdown_sec,
                         bool confirmed, bool shutting_down, bool pid1_ok, const char *pid1_reason) {
    char tmp[128];
    snprintf(tmp, sizeof(tmp), "%s.tmp", STATUS_PATH);
    FILE *f = fopen(tmp, "w");
    if (!f) return;
    fprintf(f, "driver=%s\nwdt_sec=%d\ndeadman_sec=%ld\nshutdown_sec=%ld\nconfirmed=%d\nshutting_down=%d\npid1_ok=%d\npid1=%s\nuptime=%.1f\n",
            driver, wdt_sec, deadman_sec, shutdown_sec,
            confirmed ? 1 : 0, shutting_down ? 1 : 0, pid1_ok ? 1 : 0, pid1_reason, uptime_sec());
    fclose(f);
    rename(tmp, STATUS_PATH);
}

int main(void) {
    /* avg-watchdog never exits voluntarily before poweroff/reboot */
    signal(SIGTERM, SIG_IGN);
    signal(SIGINT, SIG_IGN);
    signal(SIGHUP, SIG_IGN);
    signal(SIGPIPE, SIG_IGN);

    /* Always enforce panic=15 even if bootloader passed panic=0 */
    write_str_file("/proc/sys/kernel/panic", "15\n");

    long deadman_sec = parse_cmdline_long("avg.totmann=", 600, 5, 86400);
    int wdt_sec = (int)parse_cmdline_long("avg.wdt=", 60, 10, 600);
    long shutdown_sec = parse_cmdline_long("avg.shutdown_wdt=", 30, 5, 300);
    g_fallback_prep_sec = parse_cmdline_long("avg.fallback_prep_sec=", 45, 3, 120);
    long max_beat_age = wdt_sec / 2;
    if (max_beat_age < 5) max_beat_age = 5;

    char driver[128];
    read_wdt_identity(driver, sizeof(driver));

    int wd_fd = open("/dev/watchdog", O_WRONLY | O_CLOEXEC);
    g_wd_fd = wd_fd;
    if (wd_fd >= 0) {
        int actual = wdt_sec;
        if (ioctl(wd_fd, WDIOC_SETTIMEOUT, &actual) == 0 && actual > 0) {
            wdt_sec = actual;
        }
        (void)ioctl(wd_fd, WDIOC_KEEPALIVE, 0);
        log_line("aktiv: Treiber='%s' wdt=%ds Totmann=%lds ShutdownFrist=%lds (Bestaetigung: %s)",
                 driver, wdt_sec, deadman_sec, shutdown_sec, CONFIRM_PATH);
    } else {
        log_line("Warnung: /dev/watchdog nicht verfuegbar (%s), Totmann=%lds ShutdownFrist=%lds aktiv",
                 strerror(errno), deadman_sec, shutdown_sec);
    }

    bool confirmed = false;
    bool pid1_warned = false;
    double shutdown_since = -1.0;
    long last_kick = mono_sec();

    for (;;) {
        double up = uptime_sec();

        if (!confirmed && access(CONFIRM_PATH, F_OK) == 0) {
            confirmed = true;
            log_line("Totmannschaltung bestaetigt (%s) nach %.1fs", CONFIRM_PATH, up);
        }

        /* Deadman timer ALWAYS applies while unconfirmed, even during shutdown */
        if (!confirmed && up >= (double)deadman_sec) {
            char why[128];
            snprintf(why, sizeof(why), "%.1fs >= %lds ohne %s", up, deadman_sec, CONFIRM_PATH);
            trigger_reboot(why);
        }

        /* Track orderly shutdown with bounded 30 s deadline; never disarm hardware watchdog */
        bool shutting_down = (access(SHUTDOWN_PATH, F_OK) == 0);
        if (shutting_down) {
            if (shutdown_since < 0.0) {
                shutdown_since = up;
                log_line("Herunterfahren erkannt (%s) – eigene Frist %lds, Hardwarewaechter bleibt aktiv",
                         SHUTDOWN_PATH, shutdown_sec);
            }
            double sd_el = up - shutdown_since;
            if (sd_el >= (double)shutdown_sec) {
                char why[160];
                bool do_reboot = (!confirmed) || shutdown_wants_reboot();
                snprintf(why, sizeof(why), "Herunterfahren-Frist %.1fs >= %lds (%s)",
                         sd_el, shutdown_sec, do_reboot ? "Neustart" : "hartes Ausschalten");
                if (do_reboot) {
                    trigger_reboot(why);
                } else {
                    trigger_poweroff(why);
                }
            }
        } else if (shutdown_since >= 0.0) {
            shutdown_since = -1.0;
            log_line("Herunterfahren abgebrochen (%s entfernt)", SHUTDOWN_PATH);
        }

        /* Track PID 1 health right up to the end */
        char reason[64] = "ok";
        bool pid1_ok = pid1_is_healthy(max_beat_age, reason, sizeof(reason));
        if (!pid1_ok && !pid1_warned) {
            pid1_warned = true;
            log_line("PID 1 arbeitet nicht (%s) – Hardwarewaechter wird nicht mehr bedient", reason);
        } else if (pid1_ok && pid1_warned) {
            pid1_warned = false;
            log_line("PID 1 wieder aktiv (%s) – Hardwarewaechter wird wieder bedient", reason);
        }

        long now = mono_sec();
        if (wd_fd >= 0 && pid1_ok && (now - last_kick >= 2)) {
            if (ioctl(wd_fd, WDIOC_KEEPALIVE, 0) < 0) {
                ssize_t n = write(wd_fd, "\0", 1);
                (void)n;
            }
            last_kick = now;
        }

        write_status(driver, wdt_sec, deadman_sec, shutdown_sec, confirmed, shutting_down, pid1_ok, reason);

        struct timespec sl = {0, 500000000L}; /* 0.5 s tick */
        nanosleep(&sl, NULL);
    }
}
