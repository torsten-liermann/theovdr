// SPDX-License-Identifier: GPL-2.0-only
// ReelBox Avantgarde II – Bootsteuerung fuer SYSLINUX 6.04 auf FAT16 (avg-bootctl).
//
// Grundprinzip (Befund 2 – keine In-Place-Ueberschreibung der Startkonfiguration):
//   - /SYSLINUX.CFG (Original 378) wird NIEMALS geaendert oder ueberschrieben.
//   - /boot/syslinux/syslinux.cfg ist die statische 378-Ersatzkopie (einmalig angelegt).
//   - /extlinux.conf (Suchprioritaet 1 in SYSLINUX 6.04 core/fs/lib/loadconfig.c:13-37
//     vor /syslinux.cfg) wird bei der Ersteinrichtung einmalig angelegt, mit ATTR_RO
//     geschuetzt und spaeter nicht mehr an Ort und Stelle ueberschrieben. Sie enthaelt
//     DEFAULT reelbox, ONTIMEOUT reelbox, ONERROR reelbox und bindet ueber INCLUDE
//     die kleinen Ein-Cluster-Slotdateien /BOOT/SLOT_A.CFG und /BOOT/SLOT_B.CFG ein.
//   - Slotwechsel (set-default) legt ausschliesslich die neue Slotdatei per
//     create+fsync+verify+rename (auf zuvor nicht existierenden Namen) an und
//     entfernt danach die alte Slotdatei (create-then-unlink, kein In-Place-Overwrite).
//   - ADV_BOOTONCE in ldlinux.sys wird zweiphasig am Platz in beide 512-B-Sektoren
//     geschrieben (ein gueltiger Sektor bleibt bei Stromausfall immer erhalten).
//
// Aufrufe:
//   avg-bootctl read-adv <pfad/ldlinux.sys>
//   avg-bootctl set-once <pfad/ldlinux.sys> <label_oder_cmdline>
//   avg-bootctl clear-once <pfad/ldlinux.sys>
//   avg-bootctl set-default <bootdir> <reelbox|vdr_a|vdr_b>
//   avg-bootctl status <bootdir>
//   avg-bootctl verify-cfg <bootdir>
//   avg-bootctl set-ro <pfad>
//   avg-bootctl clear-ro <pfad>
#define _GNU_SOURCE
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/msdos_fs.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

#define ADV_SIZE      512
#define ADV_MAGIC1    0x5A2D2FA5U
#define ADV_MAGIC2    0xA3041767U
#define ADV_MAGIC3    0xDD28BF64U
#define ADV_END       0
#define ADV_BOOTONCE  1

static uint32_t read_le32(const uint8_t *p) {
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static void write_le32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFU);
    p[1] = (uint8_t)((v >> 8) & 0xFFU);
    p[2] = (uint8_t)((v >> 16) & 0xFFU);
    p[3] = (uint8_t)((v >> 24) & 0xFFU);
}

static bool valid_once_string(const char *s) {
    if (!s || !s[0]) return false;
    size_t len = strlen(s);
    if (len > 240) return false;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c < 0x20 || c >= 0x7f) return false;
    }
    return true;
}

static bool valid_label_name(const char *s) {
    if (!s || !s[0]) return false;
    size_t len = strlen(s);
    if (len > 48) return false;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        if (!(isalnum(c) || c == '_' || c == '-' || c == '.')) return false;
    }
    return true;
}

static bool adv_sector_valid(const uint8_t sec[ADV_SIZE]) {
    if (read_le32(sec) != ADV_MAGIC1) return false;
    if (read_le32(sec + 508) != ADV_MAGIC3) return false;
    uint32_t sum = read_le32(sec + 4);
    for (size_t off = 8; off < 508; off += 4) {
        sum += read_le32(sec + off);
    }
    return sum == ADV_MAGIC2;
}

static bool adv_extract_bootonce(const uint8_t sec[ADV_SIZE], char *out, size_t cap) {
    out[0] = '\0';
    size_t i = 8;
    while (i < 508) {
        uint8_t tag = sec[i];
        if (tag == ADV_END) break;
        if (i + 1 >= 508) return false;
        uint8_t len = sec[i + 1];
        if (i + 2 + len > 508) return false;
        if (tag == ADV_BOOTONCE) {
            size_t n = len < cap - 1 ? len : cap - 1;
            memcpy(out, sec + i + 2, n);
            out[n] = '\0';
            return true;
        }
        i += 2 + len;
    }
    return false;
}

static void adv_build_sector(uint8_t sec[ADV_SIZE], const char *bootonce) {
    memset(sec, 0, ADV_SIZE);
    write_le32(sec, ADV_MAGIC1);
    if (bootonce && bootonce[0]) {
        size_t len = strlen(bootonce);
        if (len > 250) len = 250;
        sec[8] = ADV_BOOTONCE;
        sec[9] = (uint8_t)len;
        memcpy(sec + 10, bootonce, len);
    }
    uint32_t sum = 0;
    for (size_t off = 8; off < 508; off += 4) {
        sum += read_le32(sec + off);
    }
    write_le32(sec + 4, (uint32_t)(ADV_MAGIC2 - sum));
    write_le32(sec + 508, ADV_MAGIC3);
}

static bool pread_full(int fd, void *buf, size_t len, off_t off) {
    uint8_t *p = (uint8_t *)buf;
    size_t done = 0;
    while (done < len) {
        ssize_t r = pread(fd, p + done, len - done, off + (off_t)done);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) return false;
        done += (size_t)r;
    }
    return true;
}

static bool pwrite_full(int fd, const void *buf, size_t len, off_t off) {
    const uint8_t *p = (const uint8_t *)buf;
    size_t done = 0;
    while (done < len) {
        ssize_t w = pwrite(fd, p + done, len - done, off + (off_t)done);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) return false;
        done += (size_t)w;
    }
    return true;
}

static int set_fat_ro(const char *path, bool ro) {
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return -1;
    uint32_t attr = 0;
    int rc = 0;
    if (ioctl(fd, FAT_IOCTL_GET_ATTRIBUTES, &attr) == 0) {
        uint32_t next = ro ? (attr | (uint32_t)ATTR_RO) : (attr & ~(uint32_t)ATTR_RO);
        if (next != attr) {
            if (ioctl(fd, FAT_IOCTL_SET_ATTRIBUTES, &next) != 0) rc = -1;
            if (fsync(fd) != 0) rc = -1;
        }
    } else {
        struct stat st;
        if (fstat(fd, &st) == 0) {
            mode_t m = ro ? (st.st_mode & ~(mode_t)0222) : (st.st_mode | 0200);
            if (chmod(path, m) != 0) rc = -1;
        } else {
            rc = -1;
        }
    }
    if (close(fd) != 0) rc = -1;
    return rc;
}

static int find_case_file(const char *dir, const char *upper, const char *lower, char *out, size_t cap) {
    snprintf(out, cap, "%s/%s", dir, upper);
    if (access(out, F_OK) == 0) return 0;
    snprintf(out, cap, "%s/%s", dir, lower);
    if (access(out, F_OK) == 0) return 0;
    snprintf(out, cap, "%s/%s", dir, upper);
    return -1;
}

static int fsync_dir(const char *dir) {
    int dfd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dfd < 0) return -1;
    int rc = fsync(dfd);
    if (close(dfd) != 0) rc = -1;
    return rc;
}

static int read_adv_state(const char *path, int *valid_copies, char *once_out, size_t cap) {
    *valid_copies = 0;
    once_out[0] = '\0';

    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) {
        fprintf(stderr, "avg-bootctl: kann %s nicht oeffnen: %s\n", path, strerror(errno));
        return -1;
    }
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 4096 || (st.st_size % 512) != 0) {
        fprintf(stderr, "avg-bootctl: ungueltige ldlinux.sys (%s, Groesse=%lld)\n",
                path, (long long)st.st_size);
        close(fd);
        return -1;
    }
    uint8_t tail[2 * ADV_SIZE];
    if (!pread_full(fd, tail, sizeof(tail), st.st_size - (off_t)sizeof(tail))) {
        fprintf(stderr, "avg-bootctl: Lesefehler an ADV in %s\n", path);
        close(fd);
        return -1;
    }
    close(fd);

    bool ok0 = adv_sector_valid(tail);
    bool ok1 = adv_sector_valid(tail + ADV_SIZE);
    *valid_copies = (ok0 ? 1 : 0) + (ok1 ? 1 : 0);
    if (ok0) {
        adv_extract_bootonce(tail, once_out, cap);
    } else if (ok1) {
        adv_extract_bootonce(tail + ADV_SIZE, once_out, cap);
    } else {
        return -2;
    }
    return 0;
}

static int write_adv_inplace(const char *path, const char *bootonce) {
    struct stat st;
    if (lstat(path, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 4096 || (st.st_size % 512) != 0) {
        fprintf(stderr, "avg-bootctl: ungueltige ldlinux.sys (%s)\n", path);
        return 1;
    }

    int copies = 0;
    char prev[256];
    if (read_adv_state(path, &copies, prev, sizeof(prev)) != 0 || copies < 1) {
        fprintf(stderr, "avg-bootctl: kein gueltiger SYSLINUX-ADV in %s (kopien=%d)\n", path, copies);
        return 1;
    }

    bool had_fat_ro = false;
    uint32_t fat_attr = 0;
    bool had_chmod = false;
    mode_t orig_mode = st.st_mode & 07777;

    int rofd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (rofd >= 0) {
        if (ioctl(rofd, FAT_IOCTL_GET_ATTRIBUTES, &fat_attr) == 0) {
            if (fat_attr & ATTR_RO) {
                uint32_t writable = fat_attr & ~(uint32_t)ATTR_RO;
                if (ioctl(rofd, FAT_IOCTL_SET_ATTRIBUTES, &writable) == 0) {
                    had_fat_ro = true;
                }
            }
        }
        close(rofd);
    }
    if (!had_fat_ro && !(orig_mode & 0200)) {
        if (chmod(path, orig_mode | 0200) == 0) {
            had_chmod = true;
        }
    }

    int rc = 1;
    int fd = open(path, O_RDWR | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) {
        fprintf(stderr, "avg-bootctl: kann %s nicht beschreibbar oeffnen: %s\n", path, strerror(errno));
        goto restore_attr;
    }

    struct stat st2;
    if (fstat(fd, &st2) != 0 || st2.st_size != st.st_size) {
        fprintf(stderr, "avg-bootctl: Groessenaenderung bei %s\n", path);
        goto close_fd;
    }

    uint8_t sec[ADV_SIZE];
    adv_build_sector(sec, bootonce);
    if (!adv_sector_valid(sec)) {
        fprintf(stderr, "avg-bootctl: interner Pruefsummenfehler\n");
        goto close_fd;
    }

    off_t off0 = st2.st_size - 2 * ADV_SIZE;
    off_t off1 = st2.st_size - ADV_SIZE;

    if (!pwrite_full(fd, sec, ADV_SIZE, off0) || fsync(fd) != 0) {
        fprintf(stderr, "avg-bootctl: Schreibfehler ADV Kopie 0: %s\n", strerror(errno));
        goto close_fd;
    }
    if (!pwrite_full(fd, sec, ADV_SIZE, off1) || fsync(fd) != 0) {
        fprintf(stderr, "avg-bootctl: Schreibfehler ADV Kopie 1: %s\n", strerror(errno));
        goto close_fd;
    }

    uint8_t verify[2 * ADV_SIZE];
    if (!pread_full(fd, verify, sizeof(verify), off0) ||
        memcmp(verify, sec, ADV_SIZE) != 0 ||
        memcmp(verify + ADV_SIZE, sec, ADV_SIZE) != 0) {
        fprintf(stderr, "avg-bootctl: Ruecklesepruefung ADV fehlgeschlagen\n");
        goto close_fd;
    }

    rc = 0;

close_fd:
    if (close(fd) != 0) rc = 1;
restore_attr:
    if (had_fat_ro) {
        int afd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
        if (afd < 0) {
            if (rc == 0) rc = 1;
        } else {
            if (ioctl(afd, FAT_IOCTL_SET_ATTRIBUTES, &fat_attr) != 0 || fsync(afd) != 0) {
                if (rc == 0) rc = 1;
            }
            if (close(afd) != 0 && rc == 0) rc = 1;
        }
    } else if (had_chmod) {
        if (chmod(path, orig_mode) != 0 && rc == 0) rc = 1;
    }
    return rc;
}

struct cfg_label {
    char name[64];
    char kernel[128];
    char initrd[128];
};

struct syslinux_cfg {
    char def_label[64];
    char ontimeout[64];
    char onerror[64];
    struct cfg_label labels[16];
    int n_labels;
};

static void trim_ws(char *s) {
    size_t len = strlen(s);
    while (len > 0 && (s[len - 1] == '\n' || s[len - 1] == '\r' || isspace((unsigned char)s[len - 1]))) {
        s[--len] = '\0';
    }
}

static const char *skip_ws(const char *s) {
    while (*s && isspace((unsigned char)*s)) s++;
    return s;
}

static char *read_text_file(const char *path, size_t max_bytes) {
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return NULL;
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0 || (size_t)st.st_size > max_bytes) {
        close(fd);
        return NULL;
    }
    char *buf = (char *)malloc((size_t)st.st_size + 1);
    if (!buf) {
        close(fd);
        return NULL;
    }
    size_t got = 0;
    while (got < (size_t)st.st_size) {
        ssize_t r = read(fd, buf + got, (size_t)st.st_size - got);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) {
            free(buf);
            close(fd);
            return NULL;
        }
        got += (size_t)r;
    }
    close(fd);
    if (memchr(buf, '\0', got) != NULL) {
        free(buf);
        return NULL;
    }
    buf[got] = '\0';
    return buf;
}

static bool resolve_case_relpath(const char *bootdir, const char *rel, char *out, size_t cap) {
    while (*rel == '/') rel++;
    snprintf(out, cap, "%s/%s", bootdir, rel);
    if (access(out, F_OK) == 0) return true;
    char low[256];
    size_t n = strlen(rel);
    if (n < sizeof(low)) {
        for (size_t i = 0; i <= n; i++) low[i] = (char)tolower((unsigned char)rel[i]);
        snprintf(out, cap, "%s/%s", bootdir, low);
        if (access(out, F_OK) == 0) return true;
    }
    char up[256];
    if (n < sizeof(up)) {
        for (size_t i = 0; i <= n; i++) up[i] = (char)toupper((unsigned char)rel[i]);
        snprintf(out, cap, "%s/%s", bootdir, up);
        if (access(out, F_OK) == 0) return true;
    }
    return false;
}

static bool is_known_syslinux_kw(const char *s, size_t kw_len) {
    static const char *const kws[] = {
        "DEFAULT", "ONTIMEOUT", "ONERROR", "PROMPT", "TIMEOUT",
        "LABEL", "KERNEL", "LINUX", "APPEND", "INITRD",
        "INCLUDE", "CONFIG", "SERIAL", "CONSOLE", "DISPLAY",
        "SAY", "UI", "MENU", "NOESCAPE", "ALLOWOPTIONS",
        "TOTALTIMEOUT", "KBDMAP", "FONT", "IMPLICIT", "PATH",
    };
    for (size_t i = 0; i < sizeof(kws) / sizeof(kws[0]); i++) {
        if (strlen(kws[i]) == kw_len && strncasecmp(s, kws[i], kw_len) == 0) {
            return true;
        }
    }
    return false;
}

static bool parse_syslinux_cfg_into(const char *bootdir, const char *buf, struct syslinux_cfg *cfg, int depth, bool strict) {
    if (depth > 4) return !strict;
    struct cfg_label *cur = NULL;
    const char *p = buf;
    while (*p) {
        const char *nl = strchr(p, '\n');
        size_t len = nl ? (size_t)(nl - p) : strlen(p);
        if (strict && len >= 1024) return false;
        char line[1024];
        if (len >= sizeof(line)) len = sizeof(line) - 1;
        memcpy(line, p, len);
        line[len] = '\0';
        trim_ws(line);

        const char *s = skip_ws(line);
        if (*s && *s != '#') {
            size_t kw_len = 0;
            while (s[kw_len] && !isspace((unsigned char)s[kw_len])) kw_len++;
            if (strict && !is_known_syslinux_kw(s, kw_len)) {
                return false;
            }
            if (kw_len == 7 && strncasecmp(s, "DEFAULT", 7) == 0 && isspace((unsigned char)s[7])) {
                const char *v = skip_ws(s + 7);
                if (strict && !*v) return false;
                snprintf(cfg->def_label, sizeof(cfg->def_label), "%s", v);
                char *sp = strpbrk(cfg->def_label, " \t");
                if (sp) *sp = '\0';
            } else if (kw_len == 9 && strncasecmp(s, "ONTIMEOUT", 9) == 0 && isspace((unsigned char)s[9])) {
                const char *v = skip_ws(s + 9);
                if (strict && !*v) return false;
                snprintf(cfg->ontimeout, sizeof(cfg->ontimeout), "%s", v);
                char *sp = strpbrk(cfg->ontimeout, " \t");
                if (sp) *sp = '\0';
            } else if (kw_len == 7 && strncasecmp(s, "ONERROR", 7) == 0 && isspace((unsigned char)s[7])) {
                const char *v = skip_ws(s + 7);
                if (strict && !*v) return false;
                snprintf(cfg->onerror, sizeof(cfg->onerror), "%s", v);
                char *sp = strpbrk(cfg->onerror, " \t");
                if (sp) *sp = '\0';
            } else if (kw_len == 7 && strncasecmp(s, "INCLUDE", 7) == 0 && isspace((unsigned char)s[7])) {
                const char *v = skip_ws(s + 7);
                if (strict && !*v) return false;
                char inc_rel[256];
                snprintf(inc_rel, sizeof(inc_rel), "%s", v);
                char *sp = strpbrk(inc_rel, " \t");
                if (sp) *sp = '\0';
                char inc_path[512];
                if (bootdir && resolve_case_relpath(bootdir, inc_rel, inc_path, sizeof(inc_path))) {
                    char *inc_raw = read_text_file(inc_path, 32768);
                    if (inc_raw) {
                        bool ok_inc = parse_syslinux_cfg_into(bootdir, inc_raw, cfg, depth + 1, strict);
                        free(inc_raw);
                        if (strict && !ok_inc) return false;
                    } else if (strict) {
                        return false;
                    }
                }
            } else if (kw_len == 5 && strncasecmp(s, "LABEL", 5) == 0 && isspace((unsigned char)s[5])) {
                const char *v = skip_ws(s + 5);
                if (strict && !*v) return false;
                if (cfg->n_labels < 16) {
                    cur = &cfg->labels[cfg->n_labels++];
                    memset(cur, 0, sizeof(*cur));
                    snprintf(cur->name, sizeof(cur->name), "%s", v);
                    char *sp = strpbrk(cur->name, " \t");
                    if (sp) *sp = '\0';
                } else {
                    cur = NULL;
                }
            } else if ((kw_len == 6 && strncasecmp(s, "KERNEL", 6) == 0 && isspace((unsigned char)s[6])) ||
                       (kw_len == 5 && strncasecmp(s, "LINUX", 5) == 0 && isspace((unsigned char)s[5]))) {
                if (!cur) {
                    if (strict) return false;
                } else {
                    const char *v = skip_ws(s + kw_len);
                    if (strict && !*v) return false;
                    snprintf(cur->kernel, sizeof(cur->kernel), "%s", v);
                    char *sp = strpbrk(cur->kernel, " \t");
                    if (sp) *sp = '\0';
                }
            } else if (kw_len == 6 && strncasecmp(s, "APPEND", 6) == 0 && isspace((unsigned char)s[6])) {
                if (!cur) {
                    if (strict) return false;
                } else {
                    const char *ir = strstr(s + 6, "initrd=");
                    if (ir) {
                        ir += 7;
                        size_t j = 0;
                        while (ir[j] && !isspace((unsigned char)ir[j]) && j + 1 < sizeof(cur->initrd)) {
                            cur->initrd[j] = ir[j];
                            j++;
                        }
                        cur->initrd[j] = '\0';
                    }
                }
            } else if (kw_len == 6 && strncasecmp(s, "INITRD", 6) == 0 && isspace((unsigned char)s[6])) {
                if (!cur) {
                    if (strict) return false;
                } else {
                    const char *v = skip_ws(s + 6);
                    if (strict && !*v) return false;
                    snprintf(cur->initrd, sizeof(cur->initrd), "%s", v);
                    char *sp = strpbrk(cur->initrd, " \t");
                    if (sp) *sp = '\0';
                }
            } else if (strict && !isspace((unsigned char)s[kw_len])) {
                /* Directive without any argument */
                return false;
            }
        }
        if (!nl) break;
        p = nl + 1;
    }
    return true;
}

/* Follows exact SYSLINUX 6.04 search order (core/fs/lib/loadconfig.c:13-37, CurrentDirName="/") */
static bool find_active_syslinux_cfg(const char *bootdir, char *out_path, size_t cap, const char **rel_name) {
    static const char *const candidates[] = {
        "extlinux.conf",
        "SYSLINUX.CFG",
        "boot/syslinux/extlinux.conf",
        "boot/syslinux/syslinux.cfg",
        "syslinux/extlinux.conf",
        "syslinux/syslinux.cfg",
    };
    for (size_t i = 0; i < sizeof(candidates) / sizeof(candidates[0]); i++) {
        if (resolve_case_relpath(bootdir, candidates[i], out_path, cap)) {
            if (rel_name) *rel_name = candidates[i];
            return true;
        }
    }
    return false;
}

static bool boot_file_exists_nonempty(const char *bootdir, const char *fname, off_t min_bytes) {
    if (!fname || !fname[0]) return false;
    while (*fname == '/') fname++;
    if (!fname[0] || strstr(fname, "..")) return false;
    char path[512];
    if (!resolve_case_relpath(bootdir, fname, path, sizeof(path))) return false;
    struct stat st;
    return lstat(path, &st) == 0 && S_ISREG(st.st_mode) && st.st_size >= min_bytes;
}

static const struct cfg_label *find_label(const struct syslinux_cfg *cfg, const char *name) {
    for (int i = 0; i < cfg->n_labels; i++) {
        if (strcmp(cfg->labels[i].name, name) == 0) return &cfg->labels[i];
    }
    return NULL;
}

static bool load_active_cfg(const char *bootdir, struct syslinux_cfg *cfg, const char **rel_out) {
    char cfg_path[512];
    if (!find_active_syslinux_cfg(bootdir, cfg_path, sizeof(cfg_path), rel_out)) {
        return false;
    }
    char *raw = read_text_file(cfg_path, 32768);
    if (!raw) return false;
    memset(cfg, 0, sizeof(*cfg));
    bool ok = parse_syslinux_cfg_into(bootdir, raw, cfg, 0, false);
    free(raw);
    return ok && cfg->n_labels > 0 && cfg->def_label[0] != '\0';
}

static int cmd_verify_cfg_file(const char *bootdir, const char *relpath, const char *expected_default) {
    char cfg_path[512];
    if (!resolve_case_relpath(bootdir, relpath, cfg_path, sizeof(cfg_path))) {
        fprintf(stderr, "avg-bootctl: Konfigurationsdatei '%s' fehlt in %s\n", relpath, bootdir);
        return 1;
    }
    char *raw = read_text_file(cfg_path, 2048);
    if (!raw || raw[0] == '\0') {
        free(raw);
        fprintf(stderr, "avg-bootctl: Konfigurationsdatei '%s' leer, zu gross oder unlesbar\n", relpath);
        return 1;
    }
    struct syslinux_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    bool ok = parse_syslinux_cfg_into(bootdir, raw, &cfg, 0, true);
    free(raw);
    if (!ok || cfg.n_labels <= 0 || cfg.def_label[0] == '\0') {
        fprintf(stderr, "avg-bootctl: Syntax- oder Strukturfehler in '%s'\n", relpath);
        return 1;
    }
    if (expected_default && strcmp(cfg.def_label, expected_default) != 0) {
        fprintf(stderr, "avg-bootctl: DEFAULT='%s' in '%s' weicht von '%s' ab\n",
                cfg.def_label, relpath, expected_default);
        return 1;
    }
    if (cfg.ontimeout[0]) {
        if (!find_label(&cfg, cfg.ontimeout)) {
            fprintf(stderr, "avg-bootctl: ONTIMEOUT-Label '%s' nicht in '%s'\n", cfg.ontimeout, relpath);
            return 1;
        }
        if (expected_default && strcmp(cfg.ontimeout, expected_default) != 0) {
            fprintf(stderr, "avg-bootctl: ONTIMEOUT='%s' in '%s' weicht von '%s' ab\n",
                    cfg.ontimeout, relpath, expected_default);
            return 1;
        }
    }
    const struct cfg_label *def = find_label(&cfg, cfg.def_label);
    if (!def) {
        fprintf(stderr, "avg-bootctl: DEFAULT-Label '%s' nicht in '%s' gefunden\n", cfg.def_label, relpath);
        return 1;
    }
    if (!boot_file_exists_nonempty(bootdir, def->kernel, 65536)) {
        fprintf(stderr, "avg-bootctl: Kernel '%s' fuer '%s' fehlt oder leer\n", def->kernel, relpath);
        return 1;
    }
    if (!def->initrd[0] || !boot_file_exists_nonempty(bootdir, def->initrd, 65536)) {
        fprintf(stderr, "avg-bootctl: Initrd '%s' fuer '%s' fehlt oder leer\n", def->initrd, relpath);
        return 1;
    }
    if (expected_default && strcmp(expected_default, "reelbox") == 0) {
        if (strcasecmp(def->kernel, "LINUX") != 0 || strcasecmp(def->initrd, "AVGH.GZ") != 0) {
            fprintf(stderr, "avg-bootctl: '%s' zeigt nicht auf LINUX + AVGH.GZ (kernel=%s initrd=%s)\n",
                    relpath, def->kernel, def->initrd);
            return 1;
        }
    }
    return 0;
}

static int cmd_verify_cfg(const char *bootdir) {
    struct syslinux_cfg cfg;
    const char *active_rel = NULL;
    if (!load_active_cfg(bootdir, &cfg, &active_rel)) {
        fprintf(stderr, "avg-bootctl: keine gueltige SYSLINUX-Konfiguration in %s\n", bootdir);
        return 1;
    }
    const struct cfg_label *def = find_label(&cfg, cfg.def_label);
    if (!def) {
        fprintf(stderr, "avg-bootctl: DEFAULT-Label '%s' nicht in %s gefunden\n", cfg.def_label, active_rel);
        return 1;
    }
    if (!boot_file_exists_nonempty(bootdir, def->kernel, 65536)) {
        fprintf(stderr, "avg-bootctl: Kernel '%s' fuer DEFAULT fehlt oder leer\n", def->kernel);
        return 1;
    }
    if (def->initrd[0] && !boot_file_exists_nonempty(bootdir, def->initrd, 65536)) {
        fprintf(stderr, "avg-bootctl: Initrd '%s' fuer DEFAULT fehlt oder leer\n", def->initrd);
        return 1;
    }
    if (cfg.ontimeout[0] && !find_label(&cfg, cfg.ontimeout)) {
        fprintf(stderr, "avg-bootctl: ONTIMEOUT-Label '%s' nicht gefunden\n", cfg.ontimeout);
        return 1;
    }
    return 0;
}

/* Create a new slot include file WITHOUT overwriting an existing file in place */
static int create_slot_file_once(const char *boot_subdir, const char *tmp_name, const char *final_name, const char *label) {
    char final_path[512], tmp_path[512];
    snprintf(final_path, sizeof(final_path), "%s/%s", boot_subdir, final_name);
    snprintf(tmp_path, sizeof(tmp_path), "%s/%s", boot_subdir, tmp_name);

    char content[256];
    int n = snprintf(content, sizeof(content), "DEFAULT %s\nONTIMEOUT %s\n", label, label);
    if (n <= 0 || (size_t)n >= sizeof(content)) return 1;

    /* If already present with exact expected content, do NOT touch or overwrite it! */
    char *existing = read_text_file(final_path, 4096);
    if (existing) {
        bool same = (strlen(existing) == (size_t)n && memcmp(existing, content, (size_t)n) == 0);
        free(existing);
        if (same) return 0;
        /* Only if corrupted/stale: clear ro, unlink stale then create fresh */
        if (set_fat_ro(final_path, false) != 0) return 1;
        if (unlink(final_path) != 0 && errno != ENOENT) return 1;
        if (fsync_dir(boot_subdir) != 0) return 1;
    }

    if (unlink(tmp_path) != 0 && errno != ENOENT) return 1;
    int fd = open(tmp_path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
    if (fd < 0) {
        fprintf(stderr, "avg-bootctl: kann %s nicht anlegen: %s\n", tmp_path, strerror(errno));
        return 1;
    }
    size_t done = 0;
    while (done < (size_t)n) {
        ssize_t w = write(fd, content + done, (size_t)n - done);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) {
            close(fd);
            unlink(tmp_path);
            return 1;
        }
        done += (size_t)w;
    }
    if (fsync(fd) != 0 || close(fd) != 0) {
        unlink(tmp_path);
        return 1;
    }

    char *chk = read_text_file(tmp_path, 4096);
    if (!chk || strlen(chk) != (size_t)n || memcmp(chk, content, (size_t)n) != 0) {
        free(chk);
        unlink(tmp_path);
        fprintf(stderr, "avg-bootctl: Ruecklesepruefung fuer %s fehlgeschlagen\n", tmp_path);
        return 1;
    }
    free(chk);

    /* Rename onto non-existent final_path (never replaces an existing config entry!) */
    if (rename(tmp_path, final_path) != 0) {
        fprintf(stderr, "avg-bootctl: rename(%s -> %s) fehlgeschlagen: %s\n",
                tmp_path, final_path, strerror(errno));
        unlink(tmp_path);
        return 1;
    }
    if (fsync_dir(boot_subdir) != 0) return 1;
    return 0;
}

static int unlink_if_present(const char *boot_subdir, const char *name) {
    char p[512];
    if (!resolve_case_relpath(boot_subdir, name, p, sizeof(p))) return 0;
    if (set_fat_ro(p, false) != 0) {
        fprintf(stderr, "avg-bootctl: clear-ro(%s) fehlgeschlagen: %s\n", p, strerror(errno));
        return 1;
    }
    if (unlink(p) != 0 && errno != ENOENT) {
        fprintf(stderr, "avg-bootctl: unlink(%s) fehlgeschlagen: %s\n", p, strerror(errno));
        return 1;
    }
    if (fsync_dir(boot_subdir) != 0) return 1;
    return 0;
}

static int cmd_set_default(const char *bootdir, const char *target_label) {
    if (!valid_label_name(target_label)) {
        fprintf(stderr, "avg-bootctl: ungueltiger Labelname '%s'\n", target_label ? target_label : "");
        return 1;
    }
    if (strcmp(target_label, "vdr_a") != 0 &&
        strcmp(target_label, "vdr_b") != 0 &&
        strcmp(target_label, "reelbox") != 0) {
        fprintf(stderr, "avg-bootctl: nur reelbox, vdr_a oder vdr_b zulaessig (erhalten: '%s')\n", target_label);
        return 1;
    }

    struct syslinux_cfg cfg;
    const char *active_rel = NULL;
    if (!load_active_cfg(bootdir, &cfg, &active_rel)) {
        fprintf(stderr, "avg-bootctl: keine gueltige SYSLINUX-Konfiguration in %s\n", bootdir);
        return 1;
    }
    const struct cfg_label *lbl = find_label(&cfg, target_label);
    if (!lbl) {
        fprintf(stderr, "avg-bootctl: Ziel-Label '%s' nicht in %s vorhanden\n", target_label, active_rel);
        return 1;
    }
    if (!boot_file_exists_nonempty(bootdir, lbl->kernel, 65536) ||
        (lbl->initrd[0] && !boot_file_exists_nonempty(bootdir, lbl->initrd, 65536))) {
        fprintf(stderr, "avg-bootctl: Dateien fuer '%s' (kernel=%s initrd=%s) fehlen\n",
                target_label, lbl->kernel, lbl->initrd);
        return 1;
    }

    char boot_sub[512];
    if (!resolve_case_relpath(bootdir, "BOOT", boot_sub, sizeof(boot_sub))) {
        snprintf(boot_sub, sizeof(boot_sub), "%s/BOOT", bootdir);
        if (mkdir(boot_sub, 0755) != 0 && errno != EEXIST) {
            fprintf(stderr, "avg-bootctl: mkdir %s fehlgeschlagen: %s\n", boot_sub, strerror(errno));
            return 1;
        }
        if (fsync_dir(bootdir) != 0) return 1;
    }

    /* Create-then-unlink strategy: NEVER overwrite SYSLINUX.CFG, extlinux.conf or active slot in place!
     * Order in /extlinux.conf:
     *   DEFAULT reelbox
     *   INCLUDE /BOOT/SLOT_A.CFG
     *   INCLUDE /BOOT/SLOT_B.CFG
     * Switching to vdr_a: create SLOT_A.CFG -> unlink SLOT_B.CFG.
     * Switching to vdr_b: create SLOT_B.CFG -> unlink SLOT_A.CFG.
     * Switching to reelbox: unlink SLOT_A.CFG & SLOT_B.CFG.
     */
    if (strcmp(target_label, "vdr_a") == 0) {
        if (create_slot_file_once(boot_sub, "SLOTA.NEW", "SLOT_A.CFG", "vdr_a") != 0) return 1;
        if (unlink_if_present(boot_sub, "SLOT_B.CFG") != 0) return 1;
    } else if (strcmp(target_label, "vdr_b") == 0) {
        if (create_slot_file_once(boot_sub, "SLOTB.NEW", "SLOT_B.CFG", "vdr_b") != 0) return 1;
        if (unlink_if_present(boot_sub, "SLOT_A.CFG") != 0) return 1;
    } else {
        if (unlink_if_present(boot_sub, "SLOT_A.CFG") != 0) return 1;
        if (unlink_if_present(boot_sub, "SLOT_B.CFG") != 0) return 1;
    }

    if (cmd_verify_cfg(bootdir) != 0) {
        fprintf(stderr, "avg-bootctl: Abschlusspruefung nach Slotumschaltung fehlgeschlagen\n");
        return 1;
    }
    return 0;
}

static int cmd_status(const char *bootdir) {
    char ld_path[512], tmp[512];
    bool has_ld = find_case_file(bootdir, "LDLINUX.SYS", "ldlinux.sys", ld_path, sizeof(ld_path)) == 0;

    struct syslinux_cfg cfg;
    const char *active_rel = NULL;
    if (load_active_cfg(bootdir, &cfg, &active_rel)) {
        printf("active_cfg=%s\n", active_rel);
        printf("default=%s\n", cfg.def_label);
        printf("ontimeout=%s\n", cfg.ontimeout[0] ? cfg.ontimeout : cfg.def_label);
        if (cfg.onerror[0]) {
            printf("onerror=%s\n", cfg.onerror);
        }
        printf("labels=");
        for (int i = 0; i < cfg.n_labels; i++) {
            printf("%s%s", i ? "," : "", cfg.labels[i].name);
        }
        printf("\n");
        for (int i = 0; i < cfg.n_labels; i++) {
            bool k_ok = boot_file_exists_nonempty(bootdir, cfg.labels[i].kernel, 65536);
            bool i_ok = !cfg.labels[i].initrd[0] || boot_file_exists_nonempty(bootdir, cfg.labels[i].initrd, 65536);
            printf("slot.%s=%s:%s:%s\n", cfg.labels[i].name,
                   cfg.labels[i].kernel, cfg.labels[i].initrd,
                   (k_ok && i_ok) ? "ok" : "missing");
        }
    } else {
        printf("active_cfg=missing\n");
        printf("default=missing\n");
    }

    printf("orig_syslinux_cfg=%s\n",
           resolve_case_relpath(bootdir, "SYSLINUX.CFG", tmp, sizeof(tmp)) ? "ok" : "missing");
    printf("backup_syslinux_cfg=%s\n",
           resolve_case_relpath(bootdir, "boot/syslinux/syslinux.cfg", tmp, sizeof(tmp)) ? "ok" : "missing");
    printf("extlinux_conf=%s\n",
           resolve_case_relpath(bootdir, "extlinux.conf", tmp, sizeof(tmp)) ? "present" : "absent");
    printf("slot_a_cfg=%s\n",
           resolve_case_relpath(bootdir, "BOOT/SLOT_A.CFG", tmp, sizeof(tmp)) ? "present" : "absent");
    printf("slot_b_cfg=%s\n",
           resolve_case_relpath(bootdir, "BOOT/SLOT_B.CFG", tmp, sizeof(tmp)) ? "present" : "absent");

    if (has_ld) {
        int copies = 0;
        char once[256];
        if (read_adv_state(ld_path, &copies, once, sizeof(once)) == 0) {
            printf("adv_copies=%d\n", copies);
            printf("once=%s\n", once[0] ? once : "none");
        } else {
            printf("adv_copies=0\n");
            printf("once=invalid\n");
        }
    } else {
        printf("adv_copies=missing\n");
        printf("once=missing\n");
    }
    return 0;
}

static void usage(void) {
    fprintf(stderr,
            "Aufruf:\n"
            "  avg-bootctl read-adv <ldlinux.sys>\n"
            "  avg-bootctl set-once <ldlinux.sys> <label_oder_cmdline>\n"
            "  avg-bootctl clear-once <ldlinux.sys>\n"
            "  avg-bootctl set-default <bootdir> <reelbox|vdr_a|vdr_b>\n"
            "  avg-bootctl status <bootdir>\n"
            "  avg-bootctl verify-cfg <bootdir>\n"
            "  avg-bootctl verify-cfg-file <bootdir> <relpfad> [erwartetes_default]\n"
            "  avg-bootctl set-ro <pfad>\n"
            "  avg-bootctl clear-ro <pfad>\n");
}

int main(int argc, char **argv) {
    if (argc < 3) {
        usage();
        return 64;
    }
    const char *cmd = argv[1];
    if (strcmp(cmd, "read-adv") == 0 && argc == 3) {
        int copies = 0;
        char once[256];
        if (read_adv_state(argv[2], &copies, once, sizeof(once)) != 0) return 1;
        printf("adv_copies=%d\nonce=%s\n", copies, once[0] ? once : "none");
        return 0;
    }
    if (strcmp(cmd, "set-once") == 0 && argc == 4) {
        if (!valid_once_string(argv[3])) {
            fprintf(stderr, "avg-bootctl: ungueltige ADV-Angabe '%s'\n", argv[3]);
            return 64;
        }
        return write_adv_inplace(argv[2], argv[3]);
    }
    if (strcmp(cmd, "clear-once") == 0 && argc == 3) {
        return write_adv_inplace(argv[2], NULL);
    }
    if (strcmp(cmd, "set-default") == 0 && argc == 4) {
        return cmd_set_default(argv[2], argv[3]);
    }
    if (strcmp(cmd, "status") == 0 && argc == 3) {
        return cmd_status(argv[2]);
    }
    if (strcmp(cmd, "verify-cfg") == 0 && argc == 3) {
        return cmd_verify_cfg(argv[2]);
    }
    if (strcmp(cmd, "verify-cfg-file") == 0 && (argc == 4 || argc == 5)) {
        return cmd_verify_cfg_file(argv[2], argv[3], argc == 5 ? argv[4] : NULL);
    }
    if (strcmp(cmd, "set-ro") == 0 && argc == 3) {
        return set_fat_ro(argv[2], true) == 0 ? 0 : 1;
    }
    if (strcmp(cmd, "clear-ro") == 0 && argc == 3) {
        return set_fat_ro(argv[2], false) == 0 ? 0 : 1;
    }
    usage();
    return 64;
}
