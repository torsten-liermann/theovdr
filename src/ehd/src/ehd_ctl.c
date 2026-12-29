/* SPDX-License-Identifier: GPL-2.0-only
 * eHD cold/warm boot, clean stop, status, staged reset without power cycle
 * (player -> ccb -> sysfs -> pm -> sbr -> rescan), framebuffer PNG dump,
 * and latency watchers for VDR probe. Uses PCI 1905:8100 via hdshmlib_pci.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <png.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <hdchannel.h>
#include "hdshm_fb.h"

typedef uint32_t u32;
typedef volatile u32 vu;

enum {
    NBYTES      = 6581368,
    READY       = 0xb001abcdU,
    CHIP        = 0x81000011U,
    ENTRY       = 0x8027f000U,
    SLOTS       = 224,
    MAXBOOT     = EHD_T_MAXBOOT_MS,
    WARM_MAX    = 8000,
    WAIT_MS     = 100,
    CCB_CTRL_IX = 5,   /* CCB_REG_CCBCTRL = BAR1 + 0x100014 */
    CCB_CHIP_IX = 3,   /* CCB_REG_CHIPINFO = BAR1 + 0x10000c */
    SEM_SCR0_IX = 64,  /* SEM_0_SCRATCH_REG = BAR1 + 0x80100 */
    SEM_SCR3_IX = 67   /* SEM_3_SCRATCH_REG = BAR1 + 0x8010c */
};

static int64_t now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return 1000LL * t.tv_sec + t.tv_nsec / 1000000;
}

static void *map_bar(int fd, off_t pos, size_t size, int rw)
{
    void *p = mmap(NULL, size, PROT_READ | (rw ? PROT_WRITE : 0), MAP_SHARED, fd, pos);
    return (p == MAP_FAILED) ? NULL : p;
}

static int resolve_default_fw(char *out, size_t out_sz)
{
    const char *env = getenv("EHD_FW_PATH");
    if (env && env[0] && access(env, R_OK) == 0) {
        snprintf(out, out_sz, "%s", env);
        return 0;
    }
    char exe[PATH_MAX];
    ssize_t n = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
    if (n > 0) {
        exe[n] = '\0';
        char *slash = strrchr(exe, '/');
        if (slash) {
            *slash = '\0';
            char *parent = strrchr(exe, '/');
            if (parent) {
                *parent = '\0';
                size_t elen = strlen(exe);
                if (elen + 14 < out_sz) {
                    memcpy(out, exe, elen);
                    memcpy(out + elen, "/fw/karte.bin", 14);
                    if (access(out, R_OK) == 0)
                        return 0;
                }
            }
        }
    }
    snprintf(out, out_sz, "/run/probe/fw/karte.bin");
    return (access(out, R_OK) == 0) ? 0 : -1;
}

static const u32 *load_firmware(const char *path, size_t *size_out)
{
    int f = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    struct stat st;
    if (f < 0 || fstat(f, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size != NBYTES) {
        if (f >= 0) close(f);
        return NULL;
    }
    void *p = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_PRIVATE, f, 0);
    close(f);
    if (p == MAP_FAILED)
        return NULL;
    *size_out = (size_t)st.st_size;
    return (const u32 *)p;
}

struct block { u32 off, len, flags; };
struct layout { struct block data, ctrl, payload, osd, tiles; };

static int get_layout(vu *r, struct layout *l)
{
    if (r[0] != HDSHM_MAGIC || r[6] != 1 || r[2] != 1)
        return 0;
    *l = (struct layout){0};
    unsigned char pages[MAP_SIZE / 4096] = {1, 1};
    const u32 ctl = (u32)HD_CHANNEL_TO_ID(HDCH_STREAM1);
    const u32 osd = (u32)HD_CHANNEL_TO_ID(HDCH_OSD);

    for (unsigned i = 0; i < SLOTS - 1; i++) {
        u32 id = r[40 + i];
        if (!id)
            continue;
        vu *p = r + 40 + SLOTS + 8 * i;
        u32 phys = p[0], n = p[3], fl = p[4];
        if (phys < MAP_START + 8192 || phys >= MAP_START + MAP_SIZE ||
            (phys % 4096) != 0 || !n || n > MAP_START + MAP_SIZE - phys ||
            (fl != 1 && fl != 3))
            return 0;
        u32 off = phys - MAP_START;
        for (u32 j = off / 4096; j < (off + n + 4095) / 4096; j++) {
            if (pages[j])
                return 0;
            pages[j] = 1;
        }
        struct block *b = (id == HDID_HDA) ? &l->data
                        : (id == ctl)      ? &l->ctrl
                        : (id == ctl + 1)  ? &l->payload
                        : (id == osd)      ? &l->osd
                        : (id == osd + 1)  ? &l->tiles
                        : NULL;
        if (b) {
            if (b->len)
                return 0;
            *b = (struct block){off, n, fl};
        }
    }
    return r[2] == 1 &&
           l->data.len >= sizeof(hd_data_t) && l->data.flags == 1 &&
           l->ctrl.len >= HD_CONTROL_SIZE && l->ctrl.flags == 1 &&
           l->payload.len == HDCH_STREAM1_SIZE && l->payload.flags == 3 &&
           l->osd.len >= HD_CONTROL_SIZE && l->osd.flags == 1 &&
           l->tiles.len == HDCH_OSD_SIZE && l->tiles.flags == 3;
}

static int healthy_player(volatile hd_data_t *h, volatile hd_channel_control_t *q,
                          volatile hd_channel_control_t *oq)
{
    return h->hdc_running == 1 && h->hdp_enable == 1 && h->hdp_running == 1 &&
           !h->hdp_terminate && !h->hd_shutdown &&
           q->channel == HDCH_STREAM1 && q->state == CH_STATE_RUNNING &&
           q->dir == HD_CHANNEL_WRITE && q->used_areas == 1 &&
           q->bufsize == HDCH_STREAM1_SIZE && q->max_entries == CONTROL_ENTRIES &&
           oq->channel == HDCH_OSD && oq->state == CH_STATE_RUNNING &&
           oq->dir == HD_CHANNEL_WRITE && oq->used_areas == 1 &&
           oq->bufsize == HDCH_OSD_SIZE && oq->max_entries == CONTROL_ENTRIES;
}

static void configure_720p50_pcm(volatile hd_data_t *h)
{
    h->hd_shutdown = 0;
    h->osd_dont_touch = 0;
    h->osd_hidden = 0;

    h->video_mode.width = 1280;
    h->video_mode.height = 720;
    h->video_mode.interlace = 0;
    h->video_mode.framerate = 50;
    h->video_mode.norm = HD_VM_NORM_PAL;
    h->video_mode.outputd = HD_VM_OUTD_HDMI;
    h->video_mode.outputda = HD_VM_OUTDA_PCM;
    h->video_mode.outputa = HD_VM_OUTA_OFF;
    h->video_mode.deinterlacer = HD_VM_DEINT_AUTO;
    h->video_mode.auto_format = HD_VM_AUTO_OFF;
    __sync_synchronize();
    h->video_mode.changed = h->video_mode.changed + 1;

    h->aspect.w = 16;
    h->aspect.h = 9;
    h->aspect.scale = HD_VM_SCALE_F2S;
    h->aspect.overscan = 0;
    h->aspect.automatic = 0;
    __sync_synchronize();
    h->aspect.changed = h->aspect.changed + 1;

    h->plane[2].x = 0;
    h->plane[2].y = 0;
    h->plane[2].w = (int)EHD_FB_WIDTH;
    h->plane[2].h = (int)EHD_FB_HEIGHT;
    h->plane[2].ws = 0;
    h->plane[2].hs = 0;
    h->plane[2].mode = 0x41;
    h->plane[2].alpha = 255;
    h->plane[2].enable = 1;
    h->plane[2].osd_scale = HD_VM_SCALE_FB_FIT;
    h->plane[2].vx = 0;
    h->plane[2].vy = 0;
    h->plane[2].vw = (int)EHD_FB_WIDTH;
    h->plane[2].vh = (int)EHD_FB_HEIGHT;
    __sync_synchronize();
    h->plane[2].changed = h->plane[2].changed + 1;
    __sync_synchronize();
}

static void clear_fb(int fd, size_t bar_sz)
{
    if (EHD_BAR1_FB_OFF + EHD_FB_MAP_LEN > bar_sz)
        return;
    void *fb = map_bar(fd, (off_t)EHD_BAR1_FB_OFF, EHD_FB_MAP_LEN, 1);
    if (fb) {
        hdshm_bar_zero32(fb, EHD_FB_BYTES);
        __sync_synchronize();
        munmap(fb, EHD_FB_MAP_LEN);
    }
}

static int wait_card_ready(int fd, size_t bar_sz, vu *shared, int is_mock, int max_wait)
{
    int64_t t0 = now_ms();
    int stable = 0;
    int configured = 0;
    int step_ms = is_mock ? 20 : WAIT_MS;
    struct layout l;

    const char *envBoot = getenv("EHD_MAXBOOT_MS");
    if (!is_mock && envBoot && envBoot[0]) {
        int v = atoi(envBoot);
        if (v >= 5000 && v <= 60000)
            max_wait = v;
    }

    while (now_ms() - t0 < max_wait) {
        usleep((useconds_t)step_ms * 1000U);
        if (!is_mock && (now_ms() - t0) >= 16000 && shared[0] != HDSHM_MAGIC) {
            fprintf(stderr, "eHD: kein HDSHM_MAGIC nach %ld ms (Kernel nicht gestartet), breche Stufe vorzeitig ab\n",
                    (long)(now_ms() - t0));
            return 12;
        }
        if (!get_layout(shared, &l)) {
            stable = 0;
            continue;
        }
        volatile hd_data_t *h = (volatile hd_data_t *)(shared + l.data.off / 4);
        volatile hd_channel_control_t *q = (volatile hd_channel_control_t *)(shared + l.ctrl.off / 4);
        volatile hd_channel_control_t *oq = (volatile hd_channel_control_t *)(shared + l.osd.off / 4);
        if (!healthy_player(h, q, oq)) {
            if (h->hdc_running == 1 && (!h->hdp_enable || h->hd_shutdown) && !h->hdp_terminate) {
                h->hd_shutdown = 0;
                h->hdp_enable = 1;
                __sync_synchronize();
            }
            stable = 0;
            continue;
        }
        if (!configured) {
            configure_720p50_pcm(h);
            configured = 1;
            if (!is_mock) {
                /* hdctrld restarts hdplayer asynchronously on video_mode.changed++;
                 * wait for the stop transition so ready is only reported once the
                 * restarted hdplayer and its fresh HDCH_STREAM1 are stable. */
                long stop_end = now_ms() + 1000;
                while (now_ms() < stop_end) {
                    if (h->hdp_running == 0)
                        break;
                    usleep(25000);
                }
                stable = 0;
                continue;
            }
        }
        if (++stable < (is_mock ? 2 : 5))
            continue;

        clear_fb(fd, bar_sz);
        printf("eHD: bereit nach %ld ms (%dx%d i=%d fps=%d digital=%d audio=%d)\n",
               (long)(now_ms() - t0),
               h->video_mode.width, h->video_mode.height, h->video_mode.interlace,
               h->video_mode.framerate, h->video_mode.outputd, h->video_mode.outputda);
        return 0;
    }

    fprintf(stderr, "eHD: Zeitlimit nach %d ms (magic=0x%08x boot=%u lock=%u)\n",
            max_wait, shared[0], shared[6], shared[2]);
    return 11;
}

static int cold_upload_and_wait(int fd, size_t bar_sz, vu *shared, const char *dev,
                                const char *fw_path, int wait_uboot_ms)
{
    size_t fw_sz = 0;
    const u32 *img = load_firmware(fw_path, &fw_sz);
    if (!img || fw_sz != NBYTES || img[0] != 0x12345678U || img[1] != ENTRY || img[2] != 0) {
        fprintf(stderr, "eHD: ungueltige Firmware %s\n", fw_path);
        if (img) munmap((void *)img, fw_sz);
        return 4;
    }

    vu *sem = (vu *)map_bar(fd, (off_t)EHD_BAR1_SEM_OFF, 4096, 1);
    vu *cc = (vu *)map_bar(fd, (off_t)EHD_BAR1_CC_OFF, 4096, 0);
    if (!sem || !cc) {
        fprintf(stderr, "eHD: Register-Mapping fehlgeschlagen\n");
        if (sem) munmap((void *)sem, 4096);
        if (cc) munmap((void *)cc, 4096);
        munmap((void *)img, fw_sz);
        return 5;
    }

    int64_t t0 = now_ms();
    while (now_ms() - t0 < wait_uboot_ms) {
        if (sem[SEM_SCR3_IX] == READY && cc[CCB_CHIP_IX] == CHIP)
            break;
        usleep(100000);
    }

    printf("eHD: Geraet %s SEM3=0x%08x Chip=0x%08x\n", dev, sem[SEM_SCR3_IX], cc[CCB_CHIP_IX]);
    if (sem[SEM_SCR3_IX] != READY || cc[CCB_CHIP_IX] != CHIP) {
        fprintf(stderr, "eHD: kein Kaltstart-Zustand (SEM3=0x%08x Chip=0x%08x)\n",
                sem[SEM_SCR3_IX], cc[CCB_CHIP_IX]);
        munmap((void *)sem, 4096);
        munmap((void *)cc, 4096);
        munmap((void *)img, fw_sz);
        return 6;
    }
    munmap((void *)cc, 4096);

    vu *ddr = (vu *)map_bar(fd, (off_t)EHD_BAR1_IMG_OFF, fw_sz, 1);
    if (!ddr) {
        fprintf(stderr, "eHD: DDR-Mapping fehlgeschlagen\n");
        munmap((void *)sem, 4096);
        munmap((void *)img, fw_sz);
        return 7;
    }
    for (size_t i = 0; i < fw_sz / 4; i++)
        ddr[i] = img[i];
    __sync_synchronize();
    for (size_t i = 0; i < fw_sz / 4; i++) {
        if (ddr[i] != img[i]) {
            fprintf(stderr, "eHD: DDR-Vergleich fehlgeschlagen bei Wort %zu\n", i);
            munmap((void *)ddr, fw_sz);
            munmap((void *)sem, 4096);
            munmap((void *)img, fw_sz);
            return 8;
        }
    }
    munmap((void *)ddr, fw_sz);
    munmap((void *)img, fw_sz);

    if (sem[SEM_SCR3_IX] != READY) {
        fprintf(stderr, "eHD: Startsignal waehrend Ladevorgang geaendert\n");
        munmap((void *)sem, 4096);
        return 9;
    }
    puts("eHD: 6581368 Byte Firmware im Karten-RAM verifiziert.");
    sem[SEM_SCR0_IX] = ENTRY;
    __sync_synchronize();
    if (sem[SEM_SCR0_IX] != ENTRY) {
        fprintf(stderr, "eHD: Einsprungadresse konnte nicht gesetzt werden\n");
        munmap((void *)sem, 4096);
        return 10;
    }
    sem[0] = 0;
    __sync_synchronize();
    (void)sem[SEM_SCR3_IX];
    munmap((void *)sem, 4096);

    return wait_card_ready(fd, bar_sz, shared, 0, MAXBOOT);
}

/* ---- PCI config & reset helpers (strictly restricted to eHD 1905:8100) ---- */

static int write_sysfs_str(const char *path, const char *val)
{
    int fd = open(path, O_WRONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0)
        return -1;
    size_t len = strlen(val);
    ssize_t w = write(fd, val, len);
    int saved = errno;
    close(fd);
    errno = saved;
    return (w == (ssize_t)len) ? 0 : -1;
}

static int read_pci_cfg(const char *bdf, unsigned char *buf, size_t len)
{
    char p[512];
    snprintf(p, sizeof(p), "/sys/bus/pci/devices/%s/config", bdf);
    int fd = open(p, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0)
        return -1;
    ssize_t r = pread(fd, buf, len, 0);
    close(fd);
    return (r == (ssize_t)len) ? 0 : -1;
}

static int write_pci_cfg_range(const char *bdf, off_t off, const void *buf, size_t len)
{
    char p[512];
    snprintf(p, sizeof(p), "/sys/bus/pci/devices/%s/config", bdf);
    int fd = open(p, O_RDWR | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0)
        return -1;
    ssize_t w = pwrite(fd, buf, len, off);
    close(fd);
    return (w == (ssize_t)len) ? 0 : -1;
}

static int restore_pci_config(const char *bdf, const unsigned char saved[64])
{
    /* Restore BAR0..BAR5 (0x10..0x27), Latency/CacheLine (0x0c..0x0f), IntLine (0x3c..0x3f),
     * and finally Command register (0x04..0x05) with MEM space enabled.
     */
    if (write_pci_cfg_range(bdf, 0x10, saved + 0x10, 24) != 0)
        return -1;
    if (write_pci_cfg_range(bdf, 0x0c, saved + 0x0c, 4) != 0)
        return -1;
    if (write_pci_cfg_range(bdf, 0x3c, saved + 0x3c, 4) != 0)
        return -1;
    unsigned char cmd[2] = { (unsigned char)(saved[4] | 0x02U), saved[5] };
    if (write_pci_cfg_range(bdf, 0x04, cmd, 2) != 0)
        return -1;
    return 0;
}

static int verify_pci_after_reset(const char *step, uint32_t expected_bar1, int exact_bar1,
                                  char *bdf_out, size_t bdf_sz, uint32_t *bar1_out)
{
    char bdf[64] = {0};
    uint32_t bar1 = 0;
    int mem_en = 0;
    if (hdshm_pci_find_ehd(bdf, sizeof(bdf), &bar1, &mem_en) != 0) {
        fprintf(stderr, "eHD reset(%s): 1905:8100 nach Reset nicht vorhanden (%s)\n",
                step, strerror(errno));
        return -1;
    }
    if (!mem_en) {
        char en_path[512];
        snprintf(en_path, sizeof(en_path), "/sys/bus/pci/devices/%s/enable", bdf);
        (void)write_sysfs_str(en_path, "1\n");
        usleep(50000);
        if (hdshm_pci_find_ehd(bdf, sizeof(bdf), &bar1, &mem_en) != 0 || !mem_en) {
            fprintf(stderr, "eHD reset(%s): PCI Memory-Space auf %s nicht aktiv\n", step, bdf);
            return -1;
        }
    }
    if ((bar1 & 0x01U) != 0 || (bar1 & ~0x0fU) == 0) {
        fprintf(stderr, "eHD reset(%s): ungueltiges BAR1=0x%08x auf %s\n", step, bar1, bdf);
        return -1;
    }
    if (exact_bar1 && expected_bar1 && (bar1 & ~0x0fU) != (expected_bar1 & ~0x0fU)) {
        fprintf(stderr, "eHD reset(%s): BAR1 geaendert (erwartet 0x%08x, neu 0x%08x)\n",
                step, expected_bar1, bar1);
        return -1;
    }

    char r1[512];
    struct stat st;
    snprintf(r1, sizeof(r1), "/sys/bus/pci/devices/%s/resource1", bdf);
    if (stat(r1, &st) != 0 || (uint64_t)st.st_size != EHD_BAR1_SIZE) {
        fprintf(stderr, "eHD reset(%s): resource1 Groesse stimmt nicht\n", step);
        return -1;
    }
    if (bdf_out && bdf_sz > 0)
        snprintf(bdf_out, bdf_sz, "%s", bdf);
    if (bar1_out)
        *bar1_out = bar1;
    printf("eHD reset(%s): PCI 1905:8100 an %s geprueft (BAR1=0x%08x, 128 MiB).\n",
           step, bdf, bar1);
    return 0;
}

/* Locate parent PCI-to-PCI bridge of eHD and verify eHD is its SOLE downstream device. */
static int find_sole_parent_bridge(const char *ehd_bdf, char *bridge_bdf_out, size_t out_sz)
{
    char dev_link[512], dev_real[PATH_MAX];
    snprintf(dev_link, sizeof(dev_link), "/sys/bus/pci/devices/%s", ehd_bdf);
    if (!realpath(dev_link, dev_real))
        return -1;

    char *slash = strrchr(dev_real, '/');
    if (!slash)
        return -1;
    *slash = '\0'; /* parent directory */
    char *parent_name = strrchr(dev_real, '/');
    if (!parent_name)
        return -1;
    parent_name++;

    /* Parent must be a PCI BDF (xxxx:xx:xx.x) and a PCI-to-PCI bridge (header type 1, class 0x0604xx). */
    unsigned char bcfg[64];
    if (read_pci_cfg(parent_name, bcfg, sizeof(bcfg)) != 0)
        return -1;
    if ((bcfg[0x0e] & 0x7fU) != 0x01U || bcfg[0x0b] != 0x06U || bcfg[0x0a] != 0x04U) {
        fprintf(stderr, "eHD reset(sbr): Uebergeordnetes Geraet %s ist keine PCI-Bruecke.\n", parent_name);
        return -1;
    }

    /* Safety: verify NO other PCI device (never NetCeiver, never SATA!) sits behind this bridge. */
    DIR *dir = opendir("/sys/bus/pci/devices");
    if (!dir)
        return -1;
    int children = 0;
    int ehd_seen = 0;
    struct dirent *de;
    while ((de = readdir(dir)) != NULL) {
        if (de->d_name[0] == '.')
            continue;
        char cpath[512], creal[PATH_MAX];
        snprintf(cpath, sizeof(cpath), "/sys/bus/pci/devices/%s", de->d_name);
        if (!realpath(cpath, creal))
            continue;
        char *cslash = strrchr(creal, '/');
        if (!cslash)
            continue;
        *cslash = '\0';
        if (strcmp(creal, dev_real) == 0) {
            children++;
            if (strcmp(de->d_name, ehd_bdf) == 0)
                ehd_seen = 1;
            else
                fprintf(stderr, "eHD reset(sbr): Sicherheit: weiteres Geraet %s hinter Bruecke %s!\n",
                        de->d_name, parent_name);
        }
    }
    closedir(dir);

    if (children != 1 || !ehd_seen) {
        fprintf(stderr, "eHD reset(sbr): Abbruch, Bruecke %s hat %d Geraete (nur eHD erlaubt).\n",
                parent_name, children);
        return -1;
    }

    snprintf(bridge_bdf_out, out_sz, "%s", parent_name);
    return 0;
}

static int pulse_ccb_warm_reset(int fd, vu *shared, int is_mock)
{
    vu *cc = (vu *)map_bar(fd, (off_t)EHD_BAR1_CC_OFF, 4096, 1);
    vu *sem = (vu *)map_bar(fd, (off_t)EHD_BAR1_SEM_OFF, 4096, 1);
    if (!cc || !sem) {
        if (cc) munmap((void *)cc, 4096);
        if (sem) munmap((void *)sem, 4096);
        return -1;
    }

    /* Clear old SHM header so wait loop cannot mistake stale memory for a fresh boot. */
    if (shared) {
        shared[6] = 0; /* booted = 0 */
        shared[0] = 0; /* magic = 0 */
        __sync_synchronize();
    }

    sem[SEM_SCR3_IX] = 0;
    __sync_synchronize();

    u32 ctrl = cc[CCB_CTRL_IX];
    cc[CCB_CTRL_IX] = ctrl | 1U;
    __sync_synchronize();
    (void)cc[CCB_CTRL_IX];
    usleep(is_mock ? 30000 : 50000);
    cc[CCB_CTRL_IX] = ctrl & ~1U;
    __sync_synchronize();
    (void)cc[CCB_CTRL_IX];

    sem[SEM_SCR3_IX] = 0;
    __sync_synchronize();
    u32 check = sem[SEM_SCR3_IX];
    munmap((void *)cc, 4096);
    munmap((void *)sem, 4096);
    if (!is_mock && check != 0 && check != READY) {
        fprintf(stderr, "eHD reset(ccb): SEM3 nach Reset ungueltig (0x%08x)\n", check);
        return -1;
    }
    return 0;
}

/* Prove the restarted hdplayer actively consumes packets on HDCH_STREAM1
 * (not merely hdctrld setting hdp_running=1 before exec, review3.md #7).
 */
static int probe_player_reads_direct(vu *shared, const struct layout *l,
                                     volatile hd_data_t *h, int timeout_ms)
{
    volatile hd_channel_control_t *q = (volatile hd_channel_control_t *)(shared + l->ctrl.off / 4);
    unsigned char *data_base = (unsigned char *)(shared + l->payload.off / 4);
    int64_t deadline = now_ms() + timeout_ms;

    while (now_ms() < deadline) {
        if (h->hdp_running == 1 && !h->hd_shutdown &&
            q->state == CH_STATE_RUNNING && q->invalidate == 0)
            break;
        usleep(20000);
    }
    if (h->hdp_running != 1 || h->hd_shutdown ||
        q->state != CH_STATE_RUNNING || q->invalidate != 0)
        return 0;

    h->player[0].pause = 0;
    h->active_player[0] = HD_PLAYER_MODE_LIVE;
    __sync_synchronize();

    int maxe = q->max_entries;
    int area_sz = q->area_sizes[0];
    if (maxe < 2 || maxe > CONTROL_ENTRIES || area_sz < 256)
        return 0;

    for (int probe = 0; probe < 2; probe++) {
        hd_packet_clear_t pkt;
        memset(&pkt, 0, sizeof(pkt));
        pkt.header.magic = HD_PACKET_MAGIC;
        pkt.header.seq_nr = 0x71000000U + (unsigned)probe;
        pkt.header.type = HD_PACKET_CLEAR;
        pkt.header.packet_size = (int)sizeof(pkt);
        int pkt_len = (int)((sizeof(pkt) + 3U) & ~3U);
        int rsize = (pkt_len + 63) & ~63;

        int written = 0;
        int target_wp = -1;
        while (now_ms() < deadline) {
            if (h->hdp_running != 1 || h->hd_shutdown || q->state != CH_STATE_RUNNING)
                return 0;
            int rp = q->read_entry;
            int wp = q->write_entry;
            __atomic_thread_fence(__ATOMIC_ACQUIRE);
            if (rp == wp && q->invalidate == 0 && wp >= 0 && wp < maxe) {
                volatile hd_channel_entry_t *e = &q->entries[wp];
                e->area_num = 0;
                e->area_offset = 0;
                e->rsize = rsize;
                e->size = pkt_len;
                hdshm_bar_write32(data_base, &pkt, sizeof(pkt));
                __sync_synchronize();
                target_wp = (wp + 1) % maxe;
                q->write_entry = target_wp;
                (void)q->write_entry;
                written = 1;
                break;
            }
            usleep(20000);
        }
        if (!written)
            return 0;

        int consumed = 0;
        while (now_ms() < deadline) {
            if (h->hdp_running != 1 || h->hd_shutdown)
                return 0;
            if (q->read_entry == target_wp && q->invalidate == 0) {
                consumed = 1;
                break;
            }
            usleep(20000);
        }
        if (!consumed)
            return 0;
    }
    return 1;
}

/* Stage 1: restart hdplayer via hdctrld (hdp_enable 0 -> 1, never hd_shutdown=1). */
static int reset_stage_player(void)
{
    char dev[256] = {0};
    size_t bar_sz = 0;
    int is_mock = 0;
    int fd = hdshm_pci_open_bar1(dev, sizeof(dev), &bar_sz, &is_mock);
    if (fd < 0) {
        fprintf(stderr, "eHD reset(player): Karte nicht erreichbar (%s)\n", strerror(errno));
        return 1;
    }
    vu *shared = (vu *)map_bar(fd, (off_t)EHD_BAR1_SHM_OFF, MAP_SIZE, 1);
    if (!shared) {
        close(fd);
        return 2;
    }
    struct layout l;
    if (!get_layout(shared, &l)) {
        fprintf(stderr, "eHD reset(player): SHM nicht aktiv (magic=0x%08x boot=%u)\n",
                shared[0], shared[6]);
        munmap((void *)shared, MAP_SIZE);
        close(fd);
        return 3;
    }

    volatile hd_data_t *h = (volatile hd_data_t *)(shared + l.data.off / 4);
    if (h->hdc_running != 1) {
        fprintf(stderr, "eHD reset(player): hdctrld laeuft nicht (hdc=%d)\n", h->hdc_running);
        munmap((void *)shared, MAP_SIZE);
        close(fd);
        return 4;
    }

    int ev0 = h->event;
    printf("eHD reset(player): Fordere Player-Neustart bei hdctrld an (event=%d, hdp=%d)...\n",
           ev0, h->hdp_running);
    h->hd_shutdown = 0;
    h->hdp_enable = 0;
    __sync_synchronize();
    (void)h->hdp_enable;

    int64_t t0 = now_ms();
    int stopped = 0;
    int off_limit = is_mock ? 1500 : EHD_T_PLAYER_OFF_MS;
    while (now_ms() - t0 < off_limit) {
        if (h->hdp_running == 0 && !h->hdp_terminate && h->event != ev0) {
            stopped = 1;
            break;
        }
        usleep(50000);
    }

    int ev1 = h->event;
    /* Sentinel cleared to 0 by real hdplayer::init() (prevents premature hdctrld success). */
    h->osd_flush_count = -1;
    h->player[0].pause = 0;
    h->active_player[0] = HD_PLAYER_MODE_LIVE;
    h->hd_shutdown = 0;
    __sync_synchronize();
    h->hdp_enable = 1;
    __sync_synchronize();
    (void)h->hdp_enable;

    if (!stopped) {
        fprintf(stderr, "eHD reset(player): hdctrld hat Player nicht beendet (hdp=%d event=%d)\n",
                h->hdp_running, h->event);
        munmap((void *)shared, MAP_SIZE);
        close(fd);
        return 5;
    }

    int on_limit = is_mock ? 3000 : EHD_T_PLAYER_ON_MS;
    t0 = now_ms();
    int ready = 0;
    while (now_ms() - t0 < on_limit) {
        struct layout l2;
        if (get_layout(shared, &l2)) {
            volatile hd_data_t *h2 = (volatile hd_data_t *)(shared + l2.data.off / 4);
            volatile hd_channel_control_t *q2 = (volatile hd_channel_control_t *)(shared + l2.ctrl.off / 4);
            volatile hd_channel_control_t *oq2 = (volatile hd_channel_control_t *)(shared + l2.osd.off / 4);
            if (healthy_player(h2, q2, oq2) && h2->event != ev1 && h2->osd_flush_count == 0) {
                if (probe_player_reads_direct(shared, &l2, h2, is_mock ? 1500 : EHD_T_PLAYER_PROBE_MS)) {
                    configure_720p50_pcm(h2);
                    clear_fb(fd, bar_sz);
                    ready = 1;
                    break;
                }
            }
        }
        usleep(50000);
    }

    munmap((void *)shared, MAP_SIZE);
    close(fd);

    if (!ready) {
        fprintf(stderr, "eHD reset(player): Neuer Player kam nicht hoch oder liest keine Daten.\n");
        return 6;
    }
    if (!is_mock && verify_pci_after_reset("player", 0, 0, NULL, 0, NULL) != 0)
        return 7;

    puts("eHD reset(player): Player erfolgreich neu gestartet.");
    return 0;
}

/* Stage 2: DeCypher CCB_REG_CCBCTRL hardware warm reset + cold firmware upload. */
static int reset_stage_ccb(const char *fw_path)
{
    char dev[256] = {0};
    size_t bar_sz = 0;
    int is_mock = 0;
    uint32_t bar1_before = 0;
    int mem_en = 0;

    if (!getenv("HDSHM_BAR1_FILE"))
        (void)hdshm_pci_find_ehd(NULL, 0, &bar1_before, &mem_en);

    int fd = hdshm_pci_open_bar1(dev, sizeof(dev), &bar_sz, &is_mock);
    if (fd < 0) {
        fprintf(stderr, "eHD reset(ccb): Karte nicht erreichbar (%s)\n", strerror(errno));
        return 1;
    }

    if (is_mock && getenv("HDSHM_MOCK_RESET_FAIL") && strcmp(getenv("HDSHM_MOCK_RESET_FAIL"), "1") == 0) {
        fprintf(stderr, "eHD reset(ccb): Mock-Reset laut HDSHM_MOCK_RESET_FAIL blockiert.\n");
        close(fd);
        return 2;
    }

    vu *shared = (vu *)map_bar(fd, (off_t)EHD_BAR1_SHM_OFF, MAP_SIZE, 1);
    if (!shared) {
        close(fd);
        return 2;
    }

    puts("eHD reset(ccb): Loese DeCypher-Warmreset ueber CCB_REG_CCBCTRL aus...");
    if (pulse_ccb_warm_reset(fd, shared, is_mock) != 0) {
        munmap((void *)shared, MAP_SIZE);
        close(fd);
        return 3;
    }

    if (is_mock) {
        /* Mock supervisor watches CCB_REG_CCBCTRL / magic==0 and re-initializes SHM. */
        int rc = wait_card_ready(fd, bar_sz, shared, 1, 4000);
        munmap((void *)shared, MAP_SIZE);
        close(fd);
        if (rc == 0)
            puts("eHD reset(ccb): Mock-Karte nach CCB-Reset neu geladen.");
        return rc;
    }

    munmap((void *)shared, MAP_SIZE);
    close(fd);
    sleep(2);

    char bdf_after[64] = {0};
    if (verify_pci_after_reset("ccb", bar1_before, 1, bdf_after, sizeof(bdf_after), NULL) != 0)
        return 4;

    fd = hdshm_pci_open_bar1(dev, sizeof(dev), &bar_sz, &is_mock);
    if (fd < 0)
        return 5;
    shared = (vu *)map_bar(fd, (off_t)EHD_BAR1_SHM_OFF, MAP_SIZE, 1);
    if (!shared) {
        close(fd);
        return 5;
    }

    int rc = cold_upload_and_wait(fd, bar_sz, shared, dev, fw_path, EHD_T_UBOOT_CCB_MS);
    munmap((void *)shared, MAP_SIZE);
    close(fd);
    if (rc == 0)
        puts("eHD reset(ccb): Karte vollstaendig neu geladen.");
    return rc;
}

static int post_pci_reset_boot(const char *step, const char *fw_path)
{
    char dev[256] = {0};
    size_t bar_sz = 0;
    int is_mock = 0;
    int fd = hdshm_pci_open_bar1(dev, sizeof(dev), &bar_sz, &is_mock);
    if (fd < 0) {
        fprintf(stderr, "eHD reset(%s): BAR1 nach Reset nicht zu oeffnen (%s)\n", step, strerror(errno));
        return 5;
    }
    vu *shared = (vu *)map_bar(fd, (off_t)EHD_BAR1_SHM_OFF, MAP_SIZE, 1);
    if (!shared) {
        close(fd);
        return 5;
    }

    /* Check if U-Boot reached READY; if chip responds but U-Boot didn't reset (e.g. soft PM),
     * pulse CCB_REG_CCBCTRL once.
     */
    vu *sem = (vu *)map_bar(fd, (off_t)EHD_BAR1_SEM_OFF, 4096, 1);
    vu *cc = (vu *)map_bar(fd, (off_t)EHD_BAR1_CC_OFF, 4096, 0);
    int need_ccb = 0;
    if (sem && cc) {
        int64_t t0 = now_ms();
        while (now_ms() - t0 < EHD_T_POST_PCI_CHECK_MS) {
            if (sem[SEM_SCR3_IX] == READY && cc[CCB_CHIP_IX] == CHIP)
                break;
            usleep(100000);
        }
        if (sem[SEM_SCR3_IX] != READY && cc[CCB_CHIP_IX] == CHIP)
            need_ccb = 1;
    }
    if (sem) munmap((void *)sem, 4096);
    if (cc) munmap((void *)cc, 4096);

    if (need_ccb) {
        printf("eHD reset(%s): Chip erreichbar, loese zusaetzlich CCB-Reset aus...\n", step);
        (void)pulse_ccb_warm_reset(fd, shared, 0);
        sleep(2);
    }

    int rc = cold_upload_and_wait(fd, bar_sz, shared, dev, fw_path, EHD_T_UBOOT_PCI_MS);
    munmap((void *)shared, MAP_SIZE);
    close(fd);
    if (rc == 0)
        printf("eHD reset(%s): Karte vollstaendig neu geladen.\n", step);
    return rc;
}

/* Stage 3: Linux sysfs /sys/bus/pci/devices/<bdf>/reset */
static int reset_stage_sysfs(const char *fw_path)
{
    if (getenv("HDSHM_BAR1_FILE")) {
        puts("eHD reset(sysfs): im Mock-Modus uebersprungen.");
        return 1;
    }
    char bdf[64] = {0};
    uint32_t bar1 = 0;
    int mem_en = 0;
    if (hdshm_pci_find_ehd(bdf, sizeof(bdf), &bar1, &mem_en) != 0)
        return 1;

    unsigned char saved[64];
    if (read_pci_cfg(bdf, saved, sizeof(saved)) != 0)
        return 2;

    char rpath[512];
    snprintf(rpath, sizeof(rpath), "/sys/bus/pci/devices/%s/reset", bdf);
    if (access(rpath, W_OK) != 0) {
        printf("eHD reset(sysfs): %s nicht verfuegbar.\n", rpath);
        return 3;
    }

    printf("eHD reset(sysfs): Schreibe 1 nach %s...\n", rpath);
    if (write_sysfs_str(rpath, "1\n") != 0) {
        fprintf(stderr, "eHD reset(sysfs): fehlgeschlagen (%s)\n", strerror(errno));
        return 4;
    }
    usleep(500000);

    if (verify_pci_after_reset("sysfs", bar1, 1, NULL, 0, NULL) != 0) {
        (void)restore_pci_config(bdf, saved);
        usleep(100000);
        if (verify_pci_after_reset("sysfs", bar1, 1, NULL, 0, NULL) != 0)
            return 5;
    }
    return post_pci_reset_boot("sysfs", fw_path);
}

/* Stage 4: PCI Power Management D3hot -> D0 via PCI config capability 0x01 */
static int reset_stage_pm(const char *fw_path)
{
    if (getenv("HDSHM_BAR1_FILE")) {
        puts("eHD reset(pm): im Mock-Modus uebersprungen.");
        return 1;
    }
    char bdf[64] = {0};
    uint32_t bar1 = 0;
    int mem_en = 0;
    if (hdshm_pci_find_ehd(bdf, sizeof(bdf), &bar1, &mem_en) != 0)
        return 1;

    unsigned char cfg[256];
    if (read_pci_cfg(bdf, cfg, sizeof(cfg)) != 0)
        return 2;

    if (!(cfg[0x06] & 0x10U)) {
        puts("eHD reset(pm): Keine PCI-Capability-Liste vorhanden.");
        return 3;
    }

    uint8_t ptr = (uint8_t)(cfg[0x34] & 0xfcU);
    int pm_off = -1;
    for (int hop = 0; hop < 48 && ptr >= 0x40; hop++) {
        if (cfg[ptr] == 0x01U) {
            pm_off = ptr;
            break;
        }
        ptr = (uint8_t)(cfg[ptr + 1] & 0xfcU);
    }
    if (pm_off < 0) {
        puts("eHD reset(pm): Keine PCI Power-Management-Capability (ID 0x01).");
        return 3;
    }

    printf("eHD reset(pm): Schalte %s ueber PMCSR@0x%02x nach D3hot -> D0...\n",
           bdf, pm_off + 4);
    uint16_t pmcsr = (uint16_t)cfg[pm_off + 4] | ((uint16_t)cfg[pm_off + 5] << 8);
    uint16_t d3 = (uint16_t)((pmcsr & ~0x0003U) | 0x0003U);
    uint16_t d0 = (uint16_t)(pmcsr & ~0x0003U);
    unsigned char raw[2];

    raw[0] = (unsigned char)(d3 & 0xff); raw[1] = (unsigned char)(d3 >> 8);
    if (write_pci_cfg_range(bdf, pm_off + 4, raw, 2) != 0)
        return 4;
    usleep(100000);

    raw[0] = (unsigned char)(d0 & 0xff); raw[1] = (unsigned char)(d0 >> 8);
    if (write_pci_cfg_range(bdf, pm_off + 4, raw, 2) != 0)
        return 4;
    usleep(200000);

    (void)restore_pci_config(bdf, cfg);
    usleep(100000);

    if (verify_pci_after_reset("pm", bar1, 1, NULL, 0, NULL) != 0)
        return 5;
    return post_pci_reset_boot("pm", fw_path);
}

/* Stage 5: Secondary Bus Reset on parent PCI-to-PCI bridge (sole-child verified!). */
static int reset_stage_sbr(const char *fw_path)
{
    if (getenv("HDSHM_BAR1_FILE")) {
        puts("eHD reset(sbr): im Mock-Modus uebersprungen.");
        return 1;
    }
    char bdf[64] = {0}, bridge[64] = {0};
    uint32_t bar1 = 0;
    int mem_en = 0;
    if (hdshm_pci_find_ehd(bdf, sizeof(bdf), &bar1, &mem_en) != 0)
        return 1;

    if (find_sole_parent_bridge(bdf, bridge, sizeof(bridge)) != 0)
        return 2;

    unsigned char saved[64];
    if (read_pci_cfg(bdf, saved, sizeof(saved)) != 0)
        return 3;

    unsigned char bcfg[64];
    if (read_pci_cfg(bridge, bcfg, sizeof(bcfg)) != 0)
        return 3;

    uint16_t bctl = (uint16_t)bcfg[0x3e] | ((uint16_t)bcfg[0x3f] << 8);
    uint16_t bctl_rst = (uint16_t)(bctl | 0x0040U);
    uint16_t bctl_clr = (uint16_t)(bctl & ~0x0040U);
    unsigned char raw[2];

    printf("eHD reset(sbr): Sekundaerbus-Reset an Bruecke %s (nur eHD %s dahinter)...\n",
           bridge, bdf);
    raw[0] = (unsigned char)(bctl_rst & 0xff); raw[1] = (unsigned char)(bctl_rst >> 8);
    if (write_pci_cfg_range(bridge, 0x3e, raw, 2) != 0) {
        fprintf(stderr, "eHD reset(sbr): Schreiben auf Bridge Control fehlgeschlagen.\n");
        return 4;
    }
    usleep(100000);

    raw[0] = (unsigned char)(bctl_clr & 0xff); raw[1] = (unsigned char)(bctl_clr >> 8);
    if (write_pci_cfg_range(bridge, 0x3e, raw, 2) != 0) {
        fprintf(stderr, "eHD reset(sbr): Loeschen von Bridge Control Reset fehlgeschlagen.\n");
        return 4;
    }
    usleep(1000000);

    if (restore_pci_config(bdf, saved) != 0) {
        fprintf(stderr, "eHD reset(sbr): PCI-Konfiguration konnte nicht wiederhergestellt werden.\n");
        return 5;
    }
    usleep(200000);

    if (verify_pci_after_reset("sbr", bar1, 1, NULL, 0, NULL) != 0)
        return 6;
    return post_pci_reset_boot("sbr", fw_path);
}

/* Stage 6: PCI remove (only verified 1905:8100 without driver) + rescan + enable. */
static int reset_stage_rescan(const char *fw_path)
{
    if (getenv("HDSHM_BAR1_FILE")) {
        puts("eHD reset(rescan): im Mock-Modus uebersprungen.");
        return 1;
    }
    char bdf[64] = {0};
    uint32_t bar1 = 0;
    int mem_en = 0;
    if (hdshm_pci_find_ehd(bdf, sizeof(bdf), &bar1, &mem_en) == 0) {
        char rm_path[512];
        snprintf(rm_path, sizeof(rm_path), "/sys/bus/pci/devices/%s/remove", bdf);
        printf("eHD reset(rescan): Entferne eHD %s ueber %s...\n", bdf, rm_path);
        if (write_sysfs_str(rm_path, "1\n") != 0) {
            fprintf(stderr, "eHD reset(rescan): remove fehlgeschlagen (%s)\n", strerror(errno));
            return 2;
        }
        usleep(500000);
    } else {
        puts("eHD reset(rescan): eHD derzeit nicht im PCI-Baum, starte Rescan...");
    }

    if (write_sysfs_str("/sys/bus/pci/rescan", "1\n") != 0) {
        fprintf(stderr, "eHD reset(rescan): /sys/bus/pci/rescan fehlgeschlagen (%s)\n", strerror(errno));
        return 3;
    }

    int found = 0;
    for (int i = 0; i < 50; i++) {
        usleep(100000);
        if (hdshm_pci_find_ehd(bdf, sizeof(bdf), &bar1, &mem_en) == 0) {
            found = 1;
            break;
        }
    }
    if (!found) {
        fprintf(stderr, "eHD reset(rescan): 1905:8100 nach Rescan nicht wiedergefunden.\n");
        return 4;
    }

    if (verify_pci_after_reset("rescan", 0, 0, NULL, 0, NULL) != 0)
        return 5;
    return post_pci_reset_boot("rescan", fw_path);
}

static int cmd_reset(const char *stage, const char *fw_arg)
{
    char fw_path[PATH_MAX];
    if (fw_arg && fw_arg[0]) {
        snprintf(fw_path, sizeof(fw_path), "%s", fw_arg);
    } else if (resolve_default_fw(fw_path, sizeof(fw_path)) != 0 && !getenv("HDSHM_BAR1_FILE")) {
        fprintf(stderr, "eHD reset: Firmware karte.bin nicht gefunden.\n");
        return 2;
    }

    if (strcmp(stage, "player") != 0 && strcmp(stage, "ccb") != 0 &&
        strcmp(stage, "sysfs") != 0 && strcmp(stage, "pm") != 0 &&
        strcmp(stage, "sbr") != 0 && strcmp(stage, "rescan") != 0 &&
        strcmp(stage, "full") != 0 && strcmp(stage, "auto") != 0) {
        fprintf(stderr, "eHD reset: unbekannte Stufe '%s' (erlaubt: auto|full|player|ccb|sysfs|pm|sbr|rescan)\n", stage);
        return 2;
    }

    /* Refuse hardware/PCI resets while VDR (or another client) holds active BAR1 mappings (review3.md #2). */
    int lock_fd = -1;
    if (hdshm_bar1_reset_lock_acquire(&lock_fd) != 0) {
        fprintf(stderr, "eHD reset(%s): Abbruch – BAR1 ist noch durch laufenden Prozess (z.B. VDR) eingeblendet. "
                        "Reset ueber 'probe.sh reset %s' oder SVDRP 'PLUG reelbox RESET %s' ausfuehren.\n",
                stage, stage, stage);
        return 12;
    }

    int rc = 1;
    if (strcmp(stage, "player") == 0) {
        rc = reset_stage_player();
    } else if (strcmp(stage, "ccb") == 0) {
        rc = reset_stage_ccb(fw_path);
    } else if (strcmp(stage, "sysfs") == 0) {
        rc = reset_stage_sysfs(fw_path);
    } else if (strcmp(stage, "pm") == 0) {
        rc = reset_stage_pm(fw_path);
    } else if (strcmp(stage, "sbr") == 0) {
        rc = reset_stage_sbr(fw_path);
    } else if (strcmp(stage, "rescan") == 0) {
        rc = reset_stage_rescan(fw_path);
    } else if (strcmp(stage, "full") == 0) {
        if (reset_stage_ccb(fw_path) == 0 ||
            reset_stage_sysfs(fw_path) == 0 ||
            reset_stage_pm(fw_path) == 0 ||
            reset_stage_sbr(fw_path) == 0 ||
            reset_stage_rescan(fw_path) == 0) {
            rc = 0;
        } else {
            fprintf(stderr, "eHD reset(full): Alle Hardware-Stufen fehlgeschlagen.\n");
            rc = 1;
        }
    } else {
        /* auto: least disruptive first, escalating to full PCI bus reset + rescan. */
        if (reset_stage_player() == 0 ||
            reset_stage_ccb(fw_path) == 0 ||
            reset_stage_sysfs(fw_path) == 0 ||
            reset_stage_pm(fw_path) == 0 ||
            reset_stage_sbr(fw_path) == 0 ||
            reset_stage_rescan(fw_path) == 0) {
            rc = 0;
        } else {
            fprintf(stderr, "eHD reset(auto): Alle Stufen fehlgeschlagen.\n");
            rc = 1;
        }
    }

    hdshm_bar1_reset_lock_release(lock_fd);
    return rc;
}

static int cmd_boot(const char *fw_path)
{
    /* Hold exclusive BAR1 lock across boot & any hardware reset escalation (review5.md #1). */
    int lock_fd = -1;
    if (hdshm_bar1_reset_lock_acquire(&lock_fd) != 0) {
        fprintf(stderr, "eHD boot: Abbruch – BAR1 ist noch durch laufenden Prozess eingeblendet.\n");
        return 12;
    }

    char dev[256] = {0};
    size_t bar_sz = 0;
    int is_mock = 0;
    int fd = hdshm_pci_open_bar1(dev, sizeof(dev), &bar_sz, &is_mock);
    if (fd < 0) {
        fprintf(stderr, "eHD: PCI-Geraet 1905:8100 nicht gefunden (%s)\n", strerror(errno));
        hdshm_bar1_reset_lock_release(lock_fd);
        return 1;
    }

    vu *shared = (vu *)map_bar(fd, (off_t)EHD_BAR1_SHM_OFF, MAP_SIZE, 1);
    if (!shared) {
        fprintf(stderr, "eHD: SHM-Mapping fehlgeschlagen (%s)\n", strerror(errno));
        close(fd);
        hdshm_bar1_reset_lock_release(lock_fd);
        return 2;
    }

    int rc = 0;
    int warm = (shared[0] == HDSHM_MAGIC && shared[6] == 1);
    if (warm) {
        printf("eHD: Karte %s bereits gestartet (Warmstart).\n", dev);
        struct layout l;
        if (get_layout(shared, &l)) {
            volatile hd_data_t *h = (volatile hd_data_t *)(shared + l.data.off / 4);
            h->hd_shutdown = 0;
            h->hdp_enable = 1;
            configure_720p50_pcm(h);
        }
        rc = wait_card_ready(fd, bar_sz, shared, is_mock, is_mock ? 500 : WARM_MAX);
        munmap((void *)shared, MAP_SIZE);
        close(fd);
        if (rc != 0 && !is_mock) {
            puts("eHD: Warmstart fehlgeschlagen, versuche vollstaendiges Neuladen...");
            if (reset_stage_ccb(fw_path) == 0 ||
                reset_stage_sysfs(fw_path) == 0 ||
                reset_stage_pm(fw_path) == 0 ||
                reset_stage_sbr(fw_path) == 0 ||
                reset_stage_rescan(fw_path) == 0)
                rc = 0;
        }
        hdshm_bar1_reset_lock_release(lock_fd);
        return rc;
    }

    if (is_mock) {
        fprintf(stderr, "eHD: Mock-Datei nicht initialisiert (kein HDSHM_MAGIC).\n");
        munmap((void *)shared, MAP_SIZE);
        close(fd);
        hdshm_bar1_reset_lock_release(lock_fd);
        return 3;
    }

    rc = cold_upload_and_wait(fd, bar_sz, shared, dev, fw_path, 500);
    munmap((void *)shared, MAP_SIZE);
    close(fd);
    hdshm_bar1_reset_lock_release(lock_fd);
    return rc;
}

static int cmd_stop(void)
{
    size_t bar_sz = 0;
    int fd = hdshm_pci_open_bar1(NULL, 0, &bar_sz, NULL);
    if (fd < 0) {
        puts("eHD: Karte nicht verfuegbar.");
        return 0;
    }
    vu *shared = (vu *)map_bar(fd, (off_t)EHD_BAR1_SHM_OFF, MAP_SIZE, 1);
    if (!shared) {
        close(fd);
        return 0;
    }
    struct layout l;
    if (get_layout(shared, &l)) {
        volatile hd_data_t *h = (volatile hd_data_t *)(shared + l.data.off / 4);
        /* Never set hd_shutdown=1: hdctrld runs "/bin/snooze on" without a matching power-on. */
        h->hd_shutdown = 0;
        h->osd_dont_touch = 1;
        h->osd_hidden = 1;
        h->plane[2].enable = 0;
        h->plane[2].changed = h->plane[2].changed + 1;
        clear_fb(fd, bar_sz);
        h->hdp_enable = 0;
        __sync_synchronize();
        (void)h->hdp_enable;
        int64_t t0 = now_ms();
        while (h->hdp_running && now_ms() - t0 < 3500)
            usleep(50000);
        printf("eHD: Player gestoppt (hdp_running=%d nach %ld ms).\n",
               h->hdp_running, (long)(now_ms() - t0));
    } else {
        puts("eHD: SHM nicht aktiv.");
    }
    munmap((void *)shared, MAP_SIZE);
    close(fd);
    return 0;
}

static int cmd_status(void)
{
    char dev[256] = {0};
    size_t bar_sz = 0;
    int fd = hdshm_pci_open_bar1(dev, sizeof(dev), &bar_sz, NULL);
    if (fd < 0) {
        printf("eHD: nicht gefunden (%s)\n", strerror(errno));
        return 1;
    }
    vu *shared = (vu *)map_bar(fd, (off_t)EHD_BAR1_SHM_OFF, MAP_SIZE, 0);
    if (!shared) {
        close(fd);
        return 1;
    }
    if (shared[0] != HDSHM_MAGIC || shared[6] != 1) {
        printf("eHD: pci=%s booted=0 magic=0x%08x\n", dev, shared[0]);
        munmap((void *)shared, MAP_SIZE);
        close(fd);
        return 2;
    }
    struct layout l;
    if (!get_layout(shared, &l)) {
        printf("eHD: pci=%s booted=1 layout=unvollstaendig lock=%u\n", dev, shared[2]);
        munmap((void *)shared, MAP_SIZE);
        close(fd);
        return 3;
    }
    volatile hd_data_t *h = (volatile hd_data_t *)(shared + l.data.off / 4);
    volatile hd_channel_control_t *q = (volatile hd_channel_control_t *)(shared + l.ctrl.off / 4);
    volatile hd_channel_control_t *oq = (volatile hd_channel_control_t *)(shared + l.osd.off / 4);
    printf("eHD: pci=%s hdc=%d hdp=%d enable=%d shutdown=%d mode=%dx%d@%d i=%d digital=%d audio=%d "
           "pic=%dx%d pts=%d stc=%d frames=%d gen=%u osd_flush=%d dont_touch=%d "
           "stream_rw=%d/%d osd_rw=%d/%d\n",
           dev, h->hdc_running, h->hdp_running, h->hdp_enable, h->hd_shutdown,
           h->video_mode.width, h->video_mode.height, h->video_mode.framerate,
           h->video_mode.interlace, h->video_mode.outputd, h->video_mode.outputda,
           h->player_status[0].w, h->player_status[0].h,
           h->player[0].hde_last_pts, h->player[0].hde_stc,
           h->player[0].decoder_frames, h->player[0].data_generation,
           h->osd_flush_count, h->osd_dont_touch,
           q->read_entry, q->write_entry, oq->read_entry, oq->write_entry);
    munmap((void *)shared, MAP_SIZE);
    close(fd);
    return 0;
}

static uint64_t hash_fb(const volatile uint32_t *fb, size_t *nonzero_out)
{
    uint64_t h = 14695981039346656037ULL;
    size_t nz = 0;
    const size_t n = EHD_FB_WIDTH * EHD_FB_HEIGHT;
    for (size_t i = 0; i < n; i++) {
        uint32_t px = fb[i];
        if (px) nz++;
        h ^= (uint64_t)px;
        h *= 1099511628211ULL;
    }
    if (nonzero_out)
        *nonzero_out = nz;
    return h;
}

static int cmd_fb_hash(void)
{
    size_t map_len = 0;
    const volatile uint32_t *fb = (const volatile uint32_t *)hdshm_map_fb_ro(&map_len);
    if (!fb) {
        fprintf(stderr, "eHD: Framebuffer nicht verfuegbar\n");
        return 1;
    }
    size_t nz = 0;
    uint64_t h = hash_fb(fb, &nz);
    hdshm_unmap_fb((void *)fb, map_len);
    printf("%016llx %zu\n", (unsigned long long)h, nz);
    return 0;
}

static int cmd_dump_fb(const char *out_path)
{
    size_t map_len = 0;
    const volatile uint32_t *fb = (const volatile uint32_t *)hdshm_map_fb_ro(&map_len);
    if (!fb) {
        fprintf(stderr, "eHD: Framebuffer nicht verfuegbar\n");
        return 1;
    }

    FILE *fp = fopen(out_path, "wb");
    if (!fp) {
        fprintf(stderr, "eHD: kann %s nicht oeffnen (%s)\n", out_path, strerror(errno));
        hdshm_unmap_fb((void *)fb, map_len);
        return 2;
    }

    png_structp png = png_create_write_struct(PNG_LIBPNG_VER_STRING, NULL, NULL, NULL);
    png_infop info = png ? png_create_info_struct(png) : NULL;
    if (!png || !info) {
        if (png) png_destroy_write_struct(&png, info ? &info : NULL);
        fclose(fp);
        hdshm_unmap_fb((void *)fb, map_len);
        return 3;
    }

    if (setjmp(png_jmpbuf(png))) {
        png_destroy_write_struct(&png, &info);
        fclose(fp);
        hdshm_unmap_fb((void *)fb, map_len);
        return 4;
    }

    png_init_io(png, fp);
    png_set_IHDR(png, info, EHD_FB_WIDTH, EHD_FB_HEIGHT, 8,
                 PNG_COLOR_TYPE_RGBA, PNG_INTERLACE_NONE,
                 PNG_COMPRESSION_TYPE_DEFAULT, PNG_FILTER_TYPE_DEFAULT);
    png_write_info(png, info);

    unsigned char row[EHD_FB_WIDTH * 4];
    for (unsigned y = 0; y < EHD_FB_HEIGHT; y++) {
        const volatile uint32_t *src = fb + (size_t)y * EHD_FB_WIDTH;
        for (unsigned x = 0; x < EHD_FB_WIDTH; x++) {
            uint32_t px = src[x];
            row[4 * x + 0] = (unsigned char)((px >> 16) & 0xff);
            row[4 * x + 1] = (unsigned char)((px >> 8) & 0xff);
            row[4 * x + 2] = (unsigned char)(px & 0xff);
            row[4 * x + 3] = (unsigned char)((px >> 24) & 0xff);
        }
        png_write_row(png, row);
    }

    png_write_end(png, NULL);
    png_destroy_write_struct(&png, &info);
    fclose(fp);
    hdshm_unmap_fb((void *)fb, map_len);
    return 0;
}

static int cmd_watch_osd(int timeout_ms)
{
    size_t map_len = 0;
    const volatile uint32_t *fb = (const volatile uint32_t *)hdshm_map_fb_ro(&map_len);
    if (!fb) {
        puts("error");
        return 1;
    }
    uint64_t h0 = hash_fb(fb, NULL);
    int64_t t0 = now_ms();
    while (now_ms() - t0 < timeout_ms) {
        usleep(5000);
        if (hash_fb(fb, NULL) != h0) {
            printf("%ld\n", (long)(now_ms() - t0));
            hdshm_unmap_fb((void *)fb, map_len);
            return 0;
        }
    }
    hdshm_unmap_fb((void *)fb, map_len);
    puts("timeout");
    return 1;
}

static int cmd_watch_pts(int timeout_ms)
{
    int fd = hdshm_pci_open_bar1(NULL, 0, NULL, NULL);
    if (fd < 0) {
        puts("error");
        return 1;
    }
    vu *shared = (vu *)map_bar(fd, (off_t)EHD_BAR1_SHM_OFF, MAP_SIZE, 0);
    struct layout l;
    if (!shared || !get_layout(shared, &l)) {
        if (shared) munmap((void *)shared, MAP_SIZE);
        close(fd);
        puts("error");
        return 1;
    }
    volatile hd_data_t *h = (volatile hd_data_t *)(shared + l.data.off / 4);
    int pts0 = h->player[0].hde_last_pts;
    u32 gen0 = h->player[0].data_generation;
    int seen_gen = 0;
    int64_t t0 = now_ms();
    while (now_ms() - t0 < timeout_ms) {
        usleep(10000);
        u32 gen = h->player[0].data_generation;
        int pts = h->player[0].hde_last_pts;
        if (gen != gen0) {
            seen_gen = 1;
            pts0 = pts;
            gen0 = gen;
            continue;
        }
        if ((seen_gen && pts != pts0) || (!seen_gen && pts != pts0 && now_ms() - t0 >= 80)) {
            printf("%ld\n", (long)(now_ms() - t0));
            munmap((void *)shared, MAP_SIZE);
            close(fd);
            return 0;
        }
    }
    munmap((void *)shared, MAP_SIZE);
    close(fd);
    puts("timeout");
    return 1;
}

#define HDID_PLAYERLOG     0x504c4f47U
#define PLAYERLOG_HDR_SIZE 64U

struct playerlog_hdr {
    uint32_t magic;
    uint32_t version;
    uint32_t cap;
    uint32_t write_pos;
    uint32_t starts;
    uint32_t lines;
    uint32_t pty_ok;
    uint32_t reserved[9];
};

static int find_shm_area(vu *r, u32 want_id, struct block *out)
{
    if (r[0] != HDSHM_MAGIC || r[6] != 1)
        return 0;
    for (unsigned i = 0; i < SLOTS - 1; i++) {
        u32 id = r[40 + i];
        if (id != want_id)
            continue;
        vu *p = r + 40 + SLOTS + 8 * i;
        u32 phys = p[0], n = p[3], fl = p[4];
        if (phys < MAP_START + 8192 || phys >= MAP_START + MAP_SIZE ||
            (phys % 4096) != 0 || !n || n > MAP_START + MAP_SIZE - phys)
            return 0;
        *out = (struct block){phys - MAP_START, n, fl};
        return 1;
    }
    return 0;
}

static void read_ring_slice(const volatile uint8_t *ring, uint32_t cap,
                            uint32_t from_pos, uint32_t to_pos,
                            uint8_t *out)
{
    uint32_t total = to_pos - from_pos;
    uint32_t start = from_pos % cap;
    uint32_t first = cap - start;
    if (first > total)
        first = total;
    hdshm_bar_read32(out, ring + start, first);
    if (total > first)
        hdshm_bar_read32(out + first, ring, total - first);
}

static int cmd_playerlog(int argc, char **argv)
{
    int follow = 0;
    int tail_lines = 0;
    for (int i = 2; i < argc; i++) {
        if (strcmp(argv[i], "-f") == 0)
            follow = 1;
        else if (strcmp(argv[i], "-n") == 0 && i + 1 < argc)
            tail_lines = atoi(argv[++i]);
    }

    int fd = hdshm_pci_open_bar1(NULL, 0, NULL, NULL);
    if (fd < 0) {
        fprintf(stderr, "eHD playerlog: Karte nicht erreichbar (%s)\n", strerror(errno));
        return 1;
    }
    vu *shared = (vu *)map_bar(fd, (off_t)EHD_BAR1_SHM_OFF, MAP_SIZE, 0);
    if (!shared) {
        close(fd);
        return 1;
    }
    struct block blk;
    if (!find_shm_area(shared, HDID_PLAYERLOG, &blk) || blk.len <= PLAYERLOG_HDR_SIZE) {
        fprintf(stderr, "eHD playerlog: kein Diagnose-Ringpuffer (HDID 0x%08x) vorhanden; Diagnose-Firmware geladen?\n",
                HDID_PLAYERLOG);
        munmap((void *)shared, MAP_SIZE);
        close(fd);
        return 2;
    }

    const volatile uint8_t *area = (const volatile uint8_t *)shared + blk.off;
    struct playerlog_hdr hdr;
    hdshm_bar_read32(&hdr, area, sizeof(hdr));
    if (hdr.magic != HDID_PLAYERLOG || hdr.cap == 0 || hdr.cap > blk.len - PLAYERLOG_HDR_SIZE) {
        fprintf(stderr, "eHD playerlog: ungueltiger Header (magic=0x%08x cap=%u)\n",
                hdr.magic, hdr.cap);
        munmap((void *)shared, MAP_SIZE);
        close(fd);
        return 3;
    }

    const volatile uint8_t *ring = area + PLAYERLOG_HDR_SIZE;
    uint32_t cap = hdr.cap;
    uint32_t wpos = hdr.write_pos;
    uint32_t avail = (wpos > cap) ? cap : wpos;
    uint32_t rpos = wpos - avail;

    uint8_t *buf = (uint8_t *)malloc(cap + 1U);
    if (!buf) {
        munmap((void *)shared, MAP_SIZE);
        close(fd);
        return 4;
    }

    if (avail > 0) {
        read_ring_slice(ring, cap, rpos, wpos, buf);
        size_t start_off = 0;
        if (tail_lines > 0) {
            int seen = 0;
            size_t i = avail;
            if (i > 0 && buf[i - 1] == '\n')
                i--;
            while (i > 0) {
                i--;
                if (buf[i] == '\n') {
                    if (++seen >= tail_lines) {
                        start_off = i + 1;
                        break;
                    }
                }
            }
        }
        fwrite(buf + start_off, 1, avail - start_off, stdout);
        fflush(stdout);
    }

    uint32_t cursor = wpos;
    while (follow) {
        usleep(50000);
        hdshm_bar_read32(&hdr, area, sizeof(hdr));
        if (hdr.magic != HDID_PLAYERLOG)
            break;
        wpos = hdr.write_pos;
        uint32_t delta = wpos - cursor;
        if (delta == 0)
            continue;
        if (delta > cap) {
            fprintf(stdout, "\n--- [playerlog: %u Byte uebersprungen] ---\n", delta - cap);
            cursor = wpos - cap;
            delta = cap;
        }
        read_ring_slice(ring, cap, cursor, wpos, buf);
        fwrite(buf, 1, delta, stdout);
        fflush(stdout);
        cursor = wpos;
    }

    free(buf);
    munmap((void *)shared, MAP_SIZE);
    close(fd);
    return 0;
}

/* ---- Decoded TV video plane capture (DeCypher 8100 DMAC -> 4x2 field-interleaved NV12) ---- */

#define EHD_BAR1_DMAC_OFF 0x00800000ULL

struct ehd_video_frame {
    uint32_t w, h;
    uint32_t y_addr, uv_addr;
    uint32_t y_stride, uv_stride;
    uint32_t y_rows, uv_rows;
    uint8_t *y_buf;
    uint8_t *uv_buf;
    uint8_t luma_min, luma_max;
    double luma_avg;
};

static inline size_t decypher_4x2_off(uint32_t r, uint32_t col, uint32_t stride)
{
    uint32_t strip = (r >> 2) * 2U + (r & 1U);
    uint32_t half  = (r >> 1) & 1U;
    return (size_t)strip * (size_t)stride + (size_t)(col >> 2) * 8U + (size_t)half * 4U + (size_t)(col & 3U);
}

static inline uint8_t clamp_u8(int v)
{
    return (v < 0) ? 0U : ((v > 255) ? 255U : (uint8_t)v);
}

static void free_video_frame(struct ehd_video_frame *f)
{
    if (!f) return;
    free(f->y_buf);
    free(f->uv_buf);
    memset(f, 0, sizeof(*f));
}

static int read_dmac_desc_pair(int fd, size_t ddr_limit, const vu *dmac,
                               uint32_t *y_addr, uint32_t *y_w1, uint32_t *y_w2,
                               uint32_t *uv_addr, uint32_t *uv_w1, uint32_t *uv_w2)
{
    uint32_t y_desc = dmac[0x6c / 4];
    uint32_t uv_desc = dmac[0x8c / 4];
    if (y_desc == 0 || uv_desc == 0 ||
        y_desc + 16U > ddr_limit || uv_desc + 16U > ddr_limit ||
        (y_desc & 3U) != 0 || (uv_desc & 3U) != 0)
        return -1;

    uint32_t lo = (y_desc < uv_desc) ? y_desc : uv_desc;
    uint32_t hi = (y_desc > uv_desc) ? y_desc : uv_desc;
    if (hi - lo > 0x10000U)
        return -1;

    off_t page = (off_t)((EHD_BAR1_DDR_BASE + lo) & ~4095ULL);
    size_t delta_y = (size_t)((EHD_BAR1_DDR_BASE + y_desc) - (uint64_t)page);
    size_t delta_uv = (size_t)((EHD_BAR1_DDR_BASE + uv_desc) - (uint64_t)page);
    size_t mlen = (size_t)(((EHD_BAR1_DDR_BASE + hi + 16U) - (uint64_t)page + 4095ULL) & ~4095ULL);
    const vu *dm = (const vu *)map_bar(fd, page, mlen, 0);
    if (!dm)
        return -1;
    *y_addr = dm[delta_y / 4 + 0];
    *y_w1   = dm[delta_y / 4 + 1];
    *y_w2   = dm[delta_y / 4 + 2];
    *uv_addr = dm[delta_uv / 4 + 0];
    *uv_w1   = dm[delta_uv / 4 + 1];
    *uv_w2   = dm[delta_uv / 4 + 2];
    munmap((void *)dm, mlen);
    return 0;
}

static int capture_video_frame(struct ehd_video_frame *out, int wait_fresh_ms)
{
    memset(out, 0, sizeof(*out));
    size_t bar_sz = 0;
    int is_mock = 0;
    int fd = hdshm_pci_open_bar1(NULL, 0, &bar_sz, &is_mock);
    if (fd < 0)
        return -1;
    if (is_mock || bar_sz <= EHD_BAR1_DDR_BASE) {
        close(fd);
        return -2;
    }
    size_t ddr_limit = bar_sz - (size_t)EHD_BAR1_DDR_BASE;
    const vu *dmac = (const vu *)map_bar(fd, (off_t)EHD_BAR1_DMAC_OFF, 4096, 0);
    if (!dmac) {
        close(fd);
        return -3;
    }

    uint32_t y_addr = 0, y_w1 = 0, y_w2 = 0;
    uint32_t uv_addr = 0, uv_w1 = 0, uv_w2 = 0;
    if (read_dmac_desc_pair(fd, ddr_limit, dmac, &y_addr, &y_w1, &y_w2,
                            &uv_addr, &uv_w1, &uv_w2) != 0) {
        munmap((void *)dmac, 4096);
        close(fd);
        return -4;
    }

    /* Wait briefly for a fresh frame flip so Y and UV are captured at the start of their lifetime. */
    if (wait_fresh_ms > 0) {
        uint32_t start_y = y_addr;
        int64_t deadline = now_ms() + wait_fresh_ms;
        while (now_ms() < deadline) {
            usleep(2000);
            uint32_t ya, y1, y2, uva, uv1, uv2;
            if (read_dmac_desc_pair(fd, ddr_limit, dmac, &ya, &y1, &y2, &uva, &uv1, &uv2) == 0 &&
                ya != start_y) {
                y_addr = ya; y_w1 = y1; y_w2 = y2;
                uv_addr = uva; uv_w1 = uv1; uv_w2 = uv2;
                break;
            }
        }
    }

    munmap((void *)dmac, 4096);

    uint32_t y_wbytes = y_w1 & 0x3fffU;
    uint32_t y_rows   = (y_w1 >> 14) & 0x3fffU;
    uint32_t y_stride = y_w2 & 0xffffU;
    uint32_t uv_rows   = (uv_w1 >> 14) & 0x3fffU;
    uint32_t uv_stride = uv_w2 & 0xffffU;

    uint32_t w = y_wbytes / 2U;
    uint32_t h = y_rows * 2U;
    if (w < 16U || w > 1920U || h < 16U || h > 1088U ||
        y_stride < w * 2U || uv_stride < w * 2U || uv_rows < h / 4U ||
        (y_addr & 3U) != 0 || (uv_addr & 3U) != 0) {
        close(fd);
        return -5;
    }

    size_t y_bytes  = (size_t)y_stride * (size_t)y_rows;
    size_t uv_bytes = (size_t)uv_stride * (size_t)uv_rows;
    if ((size_t)y_addr + y_bytes > ddr_limit || (size_t)uv_addr + uv_bytes > ddr_limit) {
        close(fd);
        return -6;
    }

    uint8_t *y_buf  = (uint8_t *)malloc(y_bytes);
    uint8_t *uv_buf = (uint8_t *)malloc(uv_bytes);
    if (!y_buf || !uv_buf) {
        free(y_buf);
        free(uv_buf);
        close(fd);
        return -7;
    }

    /* Map Y and UV from card DDR via BAR1 and copy with aligned 32-bit reads. */
    off_t p0 = (off_t)((EHD_BAR1_DDR_BASE + y_addr) & ~4095ULL);
    size_t d0 = (size_t)((EHD_BAR1_DDR_BASE + y_addr) - (uint64_t)p0);
    size_t m0 = (d0 + y_bytes + 4095U) & ~4095U;
    const volatile uint8_t *my = (const volatile uint8_t *)map_bar(fd, p0, m0, 0);

    off_t p1 = (off_t)((EHD_BAR1_DDR_BASE + uv_addr) & ~4095ULL);
    size_t d1 = (size_t)((EHD_BAR1_DDR_BASE + uv_addr) - (uint64_t)p1);
    size_t m1 = (d1 + uv_bytes + 4095U) & ~4095U;
    const volatile uint8_t *muv = (const volatile uint8_t *)map_bar(fd, p1, m1, 0);

    if (!my || !muv) {
        if (my) munmap((void *)my, m0);
        if (muv) munmap((void *)muv, m1);
        free(y_buf);
        free(uv_buf);
        close(fd);
        return -8;
    }

    hdshm_bar_read32(y_buf, my + d0, y_bytes);
    hdshm_bar_read32(uv_buf, muv + d1, uv_bytes);
    munmap((void *)my, m0);
    munmap((void *)muv, m1);
    close(fd);

    uint8_t lmin = 255, lmax = 0;
    uint64_t lsum = 0;
    for (uint32_t r = 0; r < h; r++) {
        for (uint32_t c = 0; c < w; c++) {
            uint8_t v = y_buf[decypher_4x2_off(r, c, y_stride)];
            if (v < lmin) lmin = v;
            if (v > lmax) lmax = v;
            lsum += v;
        }
    }

    out->w = w;
    out->h = h;
    out->y_addr = y_addr;
    out->uv_addr = uv_addr;
    out->y_stride = y_stride;
    out->uv_stride = uv_stride;
    out->y_rows = y_rows;
    out->uv_rows = uv_rows;
    out->y_buf = y_buf;
    out->uv_buf = uv_buf;
    out->luma_min = lmin;
    out->luma_max = lmax;
    out->luma_avg = (double)lsum / (double)((uint64_t)w * (uint64_t)h);
    return 0;
}

static int save_video_frame_png(const struct ehd_video_frame *f, const char *png_path)
{
    FILE *fp = fopen(png_path, "wb");
    if (!fp)
        return -1;
    png_structp png = png_create_write_struct(PNG_LIBPNG_VER_STRING, NULL, NULL, NULL);
    if (!png) {
        fclose(fp);
        return -2;
    }
    png_infop info = png_create_info_struct(png);
    if (!info) {
        png_destroy_write_struct(&png, NULL);
        fclose(fp);
        return -2;
    }
    if (setjmp(png_jmpbuf(png))) {
        png_destroy_write_struct(&png, &info);
        fclose(fp);
        return -3;
    }
    png_init_io(png, fp);
    png_set_IHDR(png, info, f->w, f->h, 8, PNG_COLOR_TYPE_RGB, PNG_INTERLACE_NONE,
                 PNG_COMPRESSION_TYPE_DEFAULT, PNG_FILTER_TYPE_DEFAULT);
    png_write_info(png, info);

    uint8_t *row = (uint8_t *)malloc((size_t)f->w * 3U);
    if (!row) {
        png_destroy_write_struct(&png, &info);
        fclose(fp);
        return -4;
    }
    int is_hd = (f->w >= 1280U);
    for (uint32_t r = 0; r < f->h; r++) {
        uint32_t cr = r >> 1;
        for (uint32_t c = 0; c < f->w; c++) {
            int Y = (int)f->y_buf[decypher_4x2_off(r, c, f->y_stride)] - 16;
            uint32_t cc = c & ~1U;
            size_t uvo = decypher_4x2_off(cr, cc, f->uv_stride);
            int U = (int)f->uv_buf[uvo + 0] - 128;
            int V = (int)f->uv_buf[uvo + 1] - 128;
            int R, G, B;
            if (is_hd) {
                R = (298 * Y + 459 * V + 128) >> 8;
                G = (298 * Y - 55 * U - 136 * V + 128) >> 8;
                B = (298 * Y + 541 * U + 128) >> 8;
            } else {
                R = (298 * Y + 409 * V + 128) >> 8;
                G = (298 * Y - 100 * U - 208 * V + 128) >> 8;
                B = (298 * Y + 516 * U + 128) >> 8;
            }
            row[3U * c + 0] = clamp_u8(R);
            row[3U * c + 1] = clamp_u8(G);
            row[3U * c + 2] = clamp_u8(B);
        }
        png_write_row(png, row);
    }

    free(row);
    png_write_end(png, NULL);
    png_destroy_write_struct(&png, &info);
    fclose(fp);
    return 0;
}

static int cmd_bild(const char *png_path)
{
    struct ehd_video_frame f;
    int rc = capture_video_frame(&f, 80);
    if (rc != 0) {
        fprintf(stderr, "eHD bild: kein gueltiges Videobild im Kartenspeicher (rc=%d)\n", rc);
        return 1;
    }
    int wrc = save_video_frame_png(&f, png_path);
    if (wrc != 0) {
        fprintf(stderr, "eHD bild: PNG-Ausgabe nach %s fehlgeschlagen (rc=%d)\n", png_path, wrc);
        free_video_frame(&f);
        return 2;
    }
    printf("eHD bild: %ux%u y=0x%08x uv=0x%08x stride=%u luma=%u..%u(avg=%.1f) -> %s\n",
           f.w, f.h, f.y_addr, f.uv_addr, f.y_stride,
           f.luma_min, f.luma_max, f.luma_avg, png_path);
    free_video_frame(&f);
    return 0;
}

static int cmd_bild_bewegung(int argc, char **argv)
{
    int secs = 1;
    const char *png1 = NULL;
    const char *png2 = NULL;
    if (argc >= 3 && argv[2][0] >= '0' && argv[2][0] <= '9') {
        secs = atoi(argv[2]);
        if (secs < 1) secs = 1;
        if (secs > 30) secs = 30;
        if (argc >= 4) png1 = argv[3];
        if (argc >= 5) png2 = argv[4];
    } else {
        if (argc >= 3) png1 = argv[2];
        if (argc >= 4) png2 = argv[3];
    }

    struct ehd_video_frame f1, f2;
    if (capture_video_frame(&f1, 80) != 0) {
        fprintf(stderr, "eHD bild-bewegung: erstes Bild nicht lesbar\n");
        return 1;
    }
    if (png1)
        (void)save_video_frame_png(&f1, png1);

    sleep((unsigned)secs);

    if (capture_video_frame(&f2, 80) != 0) {
        fprintf(stderr, "eHD bild-bewegung: zweites Bild nicht lesbar\n");
        free_video_frame(&f1);
        return 1;
    }
    if (png2)
        (void)save_video_frame_png(&f2, png2);

    int ok_f1 = ((int)f1.luma_max - (int)f1.luma_min) >= 16;
    int ok_f2 = ((int)f2.luma_max - (int)f2.luma_min) >= 16;
    double changed_pct = 0.0;
    double mad = 0.0;
    if (f1.w == f2.w && f1.h == f2.h) {
        uint64_t total = (uint64_t)f1.w * (uint64_t)f1.h;
        uint64_t changed = 0, abs_sum = 0;
        for (uint32_t r = 0; r < f1.h; r++) {
            for (uint32_t c = 0; c < f1.w; c++) {
                int a = f1.y_buf[decypher_4x2_off(r, c, f1.y_stride)];
                int b = f2.y_buf[decypher_4x2_off(r, c, f2.y_stride)];
                int d = (a > b) ? (a - b) : (b - a);
                abs_sum += (uint64_t)d;
                if (d > 4)
                    changed++;
            }
        }
        changed_pct = 100.0 * (double)changed / (double)total;
        mad = (double)abs_sum / (double)total;
    } else {
        changed_pct = 100.0;
        mad = 255.0;
    }

    int moving = ok_f1 && ok_f2 && (changed_pct >= 0.5 || mad >= 1.0);
    printf("eHD bild-bewegung (%ds): %ux%u y1=0x%08x(%u..%u) y2=0x%08x(%u..%u) geaendert=%.2f%% mad=%.2f -> %s\n",
           secs, f1.w, f1.h, f1.y_addr, f1.luma_min, f1.luma_max,
           f2.y_addr, f2.luma_min, f2.luma_max, changed_pct, mad,
           moving ? "BEWEGT" : "STILLSTAND/SCHWARZ");
    free_video_frame(&f1);
    free_video_frame(&f2);
    return moving ? 0 : 1;
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr,
                "Aufruf: %s boot <karte.bin> | stop | status | reset [auto|player|ccb|sysfs|pm|sbr|rescan] [karte.bin] | "
                "playerlog [-f] [-n N] | bild <png> | bild-bewegung [sek] [png1 png2] | dump-fb <png> | fb-hash | watch-osd <ms> | watch-pts <ms>\n",
                argv[0]);
        return 2;
    }
    if (strcmp(argv[1], "boot") == 0 && argc >= 3)
        return cmd_boot(argv[2]);
    if (strcmp(argv[1], "reset") == 0) {
        const char *stage = (argc >= 3) ? argv[2] : "auto";
        const char *fw = (argc >= 4) ? argv[3] : NULL;
        return cmd_reset(stage, fw);
    }

    /* All read/diagnostic/stop commands take the shared BAR1 lock (review5.md #1). */
    int rc = 2;
    int known = (strcmp(argv[1], "stop") == 0) ||
                (strcmp(argv[1], "status") == 0) ||
                (strcmp(argv[1], "playerlog") == 0) ||
                (strcmp(argv[1], "bild") == 0 && argc >= 3) ||
                (strcmp(argv[1], "bild-bewegung") == 0) ||
                (strcmp(argv[1], "dump-fb") == 0 && argc >= 3) ||
                (strcmp(argv[1], "fb-hash") == 0) ||
                (strcmp(argv[1], "watch-osd") == 0 && argc >= 3) ||
                (strcmp(argv[1], "watch-pts") == 0 && argc >= 3);
    if (!known) {
        fprintf(stderr, "Unbekannter Befehl: %s\n", argv[1]);
        return 2;
    }
    if (hdshm_bar1_use_lock(1) != 0) {
        fprintf(stderr, "eHD %s: Abbruch – exklusiver BAR1-Reset aktiv.\n", argv[1]);
        return 12;
    }
    if (strcmp(argv[1], "stop") == 0)                rc = cmd_stop();
    else if (strcmp(argv[1], "status") == 0)         rc = cmd_status();
    else if (strcmp(argv[1], "playerlog") == 0)      rc = cmd_playerlog(argc, argv);
    else if (strcmp(argv[1], "bild") == 0)           rc = cmd_bild(argv[2]);
    else if (strcmp(argv[1], "bild-bewegung") == 0)  rc = cmd_bild_bewegung(argc, argv);
    else if (strcmp(argv[1], "dump-fb") == 0)        rc = cmd_dump_fb(argv[2]);
    else if (strcmp(argv[1], "fb-hash") == 0)        rc = cmd_fb_hash();
    else if (strcmp(argv[1], "watch-osd") == 0)      rc = cmd_watch_osd(atoi(argv[2]));
    else if (strcmp(argv[1], "watch-pts") == 0)      rc = cmd_watch_pts(atoi(argv[2]));
    (void)hdshm_bar1_use_lock(0);
    return rc;
}
