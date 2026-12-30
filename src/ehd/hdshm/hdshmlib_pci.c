/* SPDX-License-Identifier: GPL-2.0-only
 * Userspace hdshmlib over PCI BAR1 (resource1), no kernel module required.
 * Keeps the hdshmlib.h API unchanged while staying 64-bit clean, strictly
 * bounded in wait time, and safe across threads and host processes.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <hdshmlib.h>
#include "hdshm_fb.h"

#ifdef PLUGIN_NAME
#include <vdr/tools.h>
#define hdshm_dbg(fmt, ...) dsyslog("%s: hdshm: " fmt, PLUGIN_NAME, ##__VA_ARGS__)
#define hdshm_err(fmt, ...) esyslog("%s: hdshm: " fmt, PLUGIN_NAME, ##__VA_ARGS__)
#else
#define hdshm_dbg(fmt, ...) do { } while (0)
#define hdshm_err(fmt, ...) fprintf(stderr, "hdshm: " fmt "\n", ##__VA_ARGS__)
#endif

/* MIPS 32-bit wire layout in shared memory (BAR1 + 0x03000000). */
typedef struct {
    uint32_t phys;
    uint32_t kernel;
    uint32_t kernel1;
    int32_t  length;
    int32_t  flags;
    int32_t  usage;
    int32_t  dummy[2];
} hdshm_entry_wire_t;

typedef struct {
    int32_t  magic;
    int32_t  running;
    int32_t  table_lock;
    int32_t  host_usage;
    int32_t  hd_usage;
    int32_t  mapped_by_hd;
    int32_t  booted;
    int32_t  dummy;
    int32_t  dummy1[8];
    int32_t  alloc_bits[HD_ALLOC_PAGES / 32];
    int32_t  ids[ENTRIES_FOR_ROOT];
    hdshm_entry_wire_t entries[ENTRIES_FOR_ROOT];
} hdshm_root_wire_t;

#ifdef __cplusplus
static_assert(sizeof(hdshm_entry_wire_t) == 32, "hdshm_entry_wire_t ABI");
static_assert(offsetof(hdshm_root_wire_t, booted) == 24, "booted offset");
static_assert(offsetof(hdshm_root_wire_t, alloc_bits) == 64, "alloc_bits offset");
static_assert(offsetof(hdshm_root_wire_t, ids) == 160, "ids offset");
static_assert(offsetof(hdshm_root_wire_t, entries) == 1056, "entries offset");
#else
_Static_assert(sizeof(hdshm_entry_wire_t) == 32, "hdshm_entry_wire_t ABI");
_Static_assert(offsetof(hdshm_root_wire_t, booted) == 24, "booted offset");
_Static_assert(offsetof(hdshm_root_wire_t, alloc_bits) == 64, "alloc_bits offset");
_Static_assert(offsetof(hdshm_root_wire_t, ids) == 160, "ids offset");
_Static_assert(offsetof(hdshm_root_wire_t, entries) == 1056, "entries offset");
#endif

/* Slot 223 crosses the 2-page root boundary (1056 + 223*32 = 8192). */
#define USABLE_ENTRIES  (ENTRIES_FOR_ROOT - 1)
#define ROOT_MAP_LEN    (PAGES_FOR_ROOT * 4096U)
#define FLOCK_TIMEOUT_MS 150
#define LOCK_TIMEOUT_MS  100

static pthread_mutex_t g_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_bar1LockMutex = PTHREAD_MUTEX_INITIALIZER;
static int g_bar_fd = -1;
static int g_lock_fd = -1;
static int g_init_refs = 0;
static int g_is_mock = 0;
static int g_lock_timeout = 0;
static size_t g_bar_size = 0;
static volatile hdshm_root_wire_t *g_root = NULL;

static int64_t hdshm_mono_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return 1000LL * t.tv_sec + t.tv_nsec / 1000000;
}

static int lock_timed(pthread_mutex_t *m, int timeout_ms)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    ts.tv_sec += timeout_ms / 1000;
    ts.tv_nsec += (long)(timeout_ms % 1000) * 1000000L;
    if (ts.tv_nsec >= 1000000000L) {
        ts.tv_sec += 1;
        ts.tv_nsec -= 1000000000L;
    }
    return pthread_mutex_clocklock(m, CLOCK_MONOTONIC, &ts);
}

static int read_hex_file(const char *path, unsigned long *out)
{
    char buf[64];
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return -1;
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0)
        return -1;
    buf[n] = '\0';
    char *end = NULL;
    unsigned long v = strtoul(buf, &end, 0);
    if (end == buf)
        return -1;
    *out = v;
    return 0;
}

/* DeCypher 8100 PCI BAR1 requires aligned 32-bit word accesses; x86_64 glibc
 * memcpy/memset uses 64/128-bit SSE and unaligned overlapping stores.
 */
void hdshm_bar_write32(volatile void *dst, const void *src, size_t bytes)
{
    if (!dst || !src || bytes == 0)
        return;

    uintptr_t daddr = (uintptr_t)dst;
    const uint8_t *s = (const uint8_t *)src;
    size_t off = 0;

    if (daddr & 3U) {
        size_t head = 4U - (size_t)(daddr & 3U);
        if (head > bytes)
            head = bytes;
        volatile uint32_t *wptr = (volatile uint32_t *)(daddr & ~(uintptr_t)3U);
        uint32_t word = *wptr;
        uint8_t tmp[4];
        memcpy(tmp, &word, 4);
        memcpy(tmp + (daddr & 3U), s, head);
        memcpy(&word, tmp, 4);
        *wptr = word;
        daddr += head;
        s += head;
        off += head;
    }

    volatile uint32_t *d = (volatile uint32_t *)daddr;
    size_t rem = bytes - off;
    size_t words = rem / 4U;
    for (size_t i = 0; i < words; i++) {
        uint32_t w;
        memcpy(&w, s + i * 4U, 4);
        d[i] = w;
    }

    size_t tail = rem & 3U;
    if (tail) {
        uint32_t w = 0;
        memcpy(&w, s + words * 4U, tail);
        d[words] = w;
    }
}

void hdshm_bar_read32(void *dst, const volatile void *src, size_t bytes)
{
    if (!dst || !src || bytes == 0)
        return;

    uintptr_t saddr = (uintptr_t)src;
    uint8_t *d = (uint8_t *)dst;
    size_t off = 0;

    if (saddr & 3U) {
        size_t head = 4U - (size_t)(saddr & 3U);
        if (head > bytes)
            head = bytes;
        const volatile uint32_t *wptr = (const volatile uint32_t *)(saddr & ~(uintptr_t)3U);
        uint32_t word = *wptr;
        uint8_t tmp[4];
        memcpy(tmp, &word, 4);
        memcpy(d, tmp + (saddr & 3U), head);
        saddr += head;
        d += head;
        off += head;
    }

    const volatile uint32_t *s = (const volatile uint32_t *)saddr;
    size_t rem = bytes - off;
    size_t words = rem / 4U;
    for (size_t i = 0; i < words; i++) {
        uint32_t w = s[i];
        memcpy(d + i * 4U, &w, 4);
    }

    size_t tail = rem & 3U;
    if (tail) {
        uint32_t w = s[words];
        memcpy(d + words * 4U, &w, tail);
    }
}

void hdshm_bar_zero32(volatile void *dst, size_t bytes)
{
    if (!dst || bytes == 0)
        return;
    volatile uint32_t *d = (volatile uint32_t *)dst;
    size_t words = (bytes + 3U) / 4U;
    for (size_t i = 0; i < words; i++)
        d[i] = 0U;
}

int hdshm_pci_find_ehd(char *bdf_out, size_t bdf_sz, uint32_t *bar1_out, int *mem_enabled_out)
{
    DIR *dir = opendir("/sys/bus/pci/devices");
    if (!dir)
        return -1;

    struct dirent *de;
    while ((de = readdir(dir)) != NULL) {
        if (de->d_name[0] == '.')
            continue;

        char p[512];
        unsigned long vendor = 0, device = 0;

        snprintf(p, sizeof(p), "/sys/bus/pci/devices/%s/vendor", de->d_name);
        if (read_hex_file(p, &vendor) != 0 || vendor != EHD_PCI_VENDOR)
            continue;

        snprintf(p, sizeof(p), "/sys/bus/pci/devices/%s/device", de->d_name);
        if (read_hex_file(p, &device) != 0 || device != EHD_PCI_DEVICE)
            continue;

        /* Refuse if a kernel driver owns the card. */
        struct stat st;
        snprintf(p, sizeof(p), "/sys/bus/pci/devices/%s/driver", de->d_name);
        if (lstat(p, &st) == 0 || errno != ENOENT) {
            closedir(dir);
            errno = EBUSY;
            return -1;
        }

        unsigned char cfg[24];
        snprintf(p, sizeof(p), "/sys/bus/pci/devices/%s/config", de->d_name);
        int cf = open(p, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
        if (cf < 0 || pread(cf, cfg, sizeof(cfg), 0) != (ssize_t)sizeof(cfg)) {
            if (cf >= 0) close(cf);
            closedir(dir);
            errno = EIO;
            return -1;
        }
        close(cf);

        uint32_t bar1 = 0;
        memcpy(&bar1, cfg + 20, 4);
        if (memcmp(cfg, "\x05\x19\x00\x81", 4) != 0) {
            closedir(dir);
            errno = ENODEV;
            return -1;
        }

        if (bdf_out && bdf_sz > 0)
            snprintf(bdf_out, bdf_sz, "%s", de->d_name);
        if (bar1_out)
            *bar1_out = bar1;
        if (mem_enabled_out)
            *mem_enabled_out = (cfg[4] & 0x02) ? 1 : 0;
        closedir(dir);
        return 0;
    }

    closedir(dir);
    errno = ENODEV;
    return -1;
}

int hdshm_pci_present(void)
{
    const char *mock = getenv("HDSHM_BAR1_FILE");
    if (mock && mock[0]) {
        struct stat st;
        if (stat(mock, &st) != 0 || !S_ISREG(st.st_mode) ||
            (uint64_t)st.st_size < EHD_BAR1_MIN_MOCK)
            return 0;
        return 1;
    }

    char bdf[64] = {0};
    uint32_t bar1 = 0;
    int mem_en = 0;
    if (hdshm_pci_find_ehd(bdf, sizeof(bdf), &bar1, &mem_en) != 0)
        return 0;
    if (!mem_en || (bar1 & 0x01U) != 0 || (bar1 & ~0x0fU) == 0)
        return 0;

    char p[512];
    struct stat st;
    snprintf(p, sizeof(p), "/sys/bus/pci/devices/%s/resource1", bdf);
    if (stat(p, &st) != 0 || (uint64_t)st.st_size != EHD_BAR1_SIZE)
        return 0;
    return 1;
}

int hdshm_pci_open_bar1(char *dev_out, size_t dev_out_sz, size_t *bar_size_out, int *is_mock_out)
{
    const char *mock = getenv("HDSHM_BAR1_FILE");
    if (mock && mock[0]) {
        int fd = open(mock, O_RDWR | O_CLOEXEC | O_NOFOLLOW);
        if (fd < 0)
            return -1;
        struct stat st;
        if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) ||
            (uint64_t)st.st_size < EHD_BAR1_MIN_MOCK) {
            close(fd);
            errno = EINVAL;
            return -1;
        }
        if (dev_out && dev_out_sz > 0)
            snprintf(dev_out, dev_out_sz, "%s", mock);
        if (bar_size_out)
            *bar_size_out = (size_t)st.st_size;
        if (is_mock_out)
            *is_mock_out = 1;
        return fd;
    }

    if (sysconf(_SC_PAGESIZE) != 4096) {
        errno = EINVAL;
        return -1;
    }

    char bdf[64] = {0};
    uint32_t bar1 = 0;
    int mem_en = 0;
    if (hdshm_pci_find_ehd(bdf, sizeof(bdf), &bar1, &mem_en) != 0)
        return -1;
    if (!mem_en || (bar1 & 0x01U) != 0 || (bar1 & ~0x0fU) == 0) {
        errno = ENODEV;
        return -1;
    }

    char p[512];
    struct stat st;
    snprintf(p, sizeof(p), "/sys/bus/pci/devices/%s/resource1", bdf);
    int fd = open(p, O_RDWR | O_SYNC | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0 || fstat(fd, &st) != 0 || (uint64_t)st.st_size != EHD_BAR1_SIZE) {
        if (fd >= 0) close(fd);
        errno = EIO;
        return -1;
    }

    if (dev_out && dev_out_sz > 0)
        snprintf(dev_out, dev_out_sz, "%s", bdf);
    if (bar_size_out)
        *bar_size_out = (size_t)st.st_size;
    if (is_mock_out)
        *is_mock_out = 0;
    return fd;
}

static int open_lock_file(void)
{
    const char *path = getenv("HDSHM_LOCK_FILE");
    if (path && path[0]) {
        int fd = open(path, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
        if (fd >= 0)
            return fd;
    }
    int fd = open("/run/vdr/hdshm.lock", O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (fd >= 0)
        return fd;
    fd = open("/run/probe/run/hdshm.lock", O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (fd >= 0)
        return fd;
    return open("/tmp/hdshm.lock", O_RDWR | O_CREAT | O_CLOEXEC, 0600);
}

/* Lock order: g_mutex -> bounded flock (host processes) -> root->table_lock (host vs MIPS). */
static int table_lock(void)
{
    if (!g_root)
        return -ENODEV;

    if (g_lock_fd >= 0) {
        int64_t deadline = hdshm_mono_ms() + FLOCK_TIMEOUT_MS;
        while (flock(g_lock_fd, LOCK_EX | LOCK_NB) < 0) {
            if (errno == EINTR)
                continue;
            if (errno != EWOULDBLOCK && errno != EAGAIN)
                return -errno;
            if (hdshm_mono_ms() >= deadline) {
                g_lock_timeout = 1;
                return -ETIMEDOUT;
            }
            usleep(1000);
        }
    }

    int64_t deadline = hdshm_mono_ms() + LOCK_TIMEOUT_MS;
    for (;;) {
        int32_t expected = 1;
        if (__atomic_compare_exchange_n(&g_root->table_lock, &expected, 0, 0,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            g_lock_timeout = 0;
            return 0;
        }
        if (hdshm_mono_ms() >= deadline)
            break;
        usleep(1000);
    }

    g_lock_timeout = 1;
    if (g_lock_fd >= 0)
        (void)flock(g_lock_fd, LOCK_UN);
    return -ETIMEDOUT;
}

static void table_unlock(void)
{
    if (g_root) {
        __atomic_store_n(&g_root->table_lock, 1, __ATOMIC_RELEASE);
        (void)g_root->table_lock;
    }
    if (g_lock_fd >= 0)
        (void)flock(g_lock_fd, LOCK_UN);
}

static int root_valid_locked(void)
{
    return g_root && g_root->magic == HDSHM_MAGIC && g_root->booted == 1;
}

int hdshm_root_valid(void)
{
    /* Never call PCI/sysfs checks while holding g_mutex (review5.md #2). */
    if (!hdshm_pci_present())
        return 0;
    if (lock_timed(&g_mutex, 250) != 0)
        return 0;
    int ok = root_valid_locked();
    pthread_mutex_unlock(&g_mutex);
    return ok;
}

static volatile hdshm_entry_wire_t *find_area_locked(int id, int *idx_out)
{
    if (!g_root || id == 0)
        return NULL;
    for (int i = 0; i < USABLE_ENTRIES; i++) {
        if (g_root->ids[i] == id) {
            if (idx_out)
                *idx_out = i;
            return &g_root->entries[i];
        }
    }
    return NULL;
}

static int validate_entry_range(uint32_t phys, int32_t length)
{
    if (length <= 0)
        return 0;
    if (phys < (uint32_t)(MAP_START + ROOT_MAP_LEN))
        return 0;
    uint64_t end = (uint64_t)phys + (uint64_t)length;
    if (end > (uint64_t)(MAP_START + MAP_SIZE))
        return 0;
    uint64_t bar_end = EHD_BAR1_DDR_BASE + ((uint64_t)phys & ~4095ULL) +
                       (((uint64_t)(phys & 4095U) + (uint64_t)length + 4095ULL) & ~4095ULL);
    if (bar_end > g_bar_size)
        return 0;
    return 1;
}

static int get_page_bit(volatile const int32_t *bits, int pnum)
{
    return ((uint32_t)bits[pnum / 32] & (1U << (pnum & 31))) != 0;
}

static void set_page_bit(volatile int32_t *bits, int pnum, int val)
{
    uint32_t mask = 1U << (pnum & 31);
    uint32_t cur = (uint32_t)bits[pnum / 32];
    if (val)
        cur |= mask;
    else
        cur &= ~mask;
    bits[pnum / 32] = (int32_t)cur;
}

static int alloc_pages_locked(int length, uint32_t *phys_out)
{
    if (length <= 0)
        return -EINVAL;
    int pages = (length + 4095) / 4096;
    if (pages <= 0 || pages > HD_ALLOC_PAGES - PAGES_FOR_ROOT)
        return -ENOMEM;

    for (int start = PAGES_FOR_ROOT; start + pages <= HD_ALLOC_PAGES; start++) {
        int busy = -1;
        for (int p = start; p < start + pages; p++) {
            if (get_page_bit(g_root->alloc_bits, p)) {
                busy = p;
                break;
            }
        }
        if (busy >= 0) {
            start = busy;
            continue;
        }
        for (int p = start; p < start + pages; p++)
            set_page_bit(g_root->alloc_bits, p, 1);
        *phys_out = (uint32_t)(MAP_START + start * 4096);
        return 0;
    }
    return -ENOMEM;
}

static void free_pages_locked(uint32_t phys, int32_t length)
{
    if (!validate_entry_range(phys, length))
        return;
    int start = (int)((phys - MAP_START) / 4096U);
    int pages = (length + 4095) / 4096;
    if (start < PAGES_FOR_ROOT || start + pages > HD_ALLOC_PAGES)
        return;
    for (int p = start; p < start + pages; p++)
        set_page_bit(g_root->alloc_bits, p, 0);
}

int hd_init(int start)
{
    (void)start;
    if (lock_timed(&g_mutex, 500) != 0)
        return -1;
    if (g_bar_fd >= 0 && g_root != NULL) {
        g_init_refs++;
        pthread_mutex_unlock(&g_mutex);
        return 0;
    }
    pthread_mutex_unlock(&g_mutex);

    /* Open BAR1 outside g_mutex so a hung PCI check never blocks shutdown. */
    char dev[256] = {0};
    size_t bar_sz = 0;
    int is_mock = 0;
    int fd = hdshm_pci_open_bar1(dev, sizeof(dev), &bar_sz, &is_mock);
    if (fd < 0) {
        hdshm_err("eHD PCI 1905:8100 nicht gefunden (%s)", strerror(errno));
        return -1;
    }

    void *r = mmap(NULL, ROOT_MAP_LEN, PROT_READ | PROT_WRITE, MAP_SHARED,
                   fd, (off_t)EHD_BAR1_SHM_OFF);
    if (r == MAP_FAILED) {
        hdshm_err("mmap SHM-Root fehlgeschlagen (%s)", strerror(errno));
        close(fd);
        return -1;
    }

    if (lock_timed(&g_mutex, 500) != 0) {
        munmap(r, ROOT_MAP_LEN);
        close(fd);
        return -1;
    }
    if (g_bar_fd >= 0 && g_root != NULL) {
        g_init_refs++;
        pthread_mutex_unlock(&g_mutex);
        munmap(r, ROOT_MAP_LEN);
        close(fd);
        return 0;
    }

    g_lock_fd = open_lock_file();
    g_bar_fd = fd;
    g_bar_size = bar_sz;
    g_is_mock = is_mock;
    g_root = (volatile hdshm_root_wire_t *)r;
    g_init_refs = 1;
    g_lock_timeout = 0;

    hdshm_dbg("verbunden mit %s (mock=%d, magic=0x%08x, booted=%d)",
              dev, g_is_mock, g_root->magic, g_root->booted);
    pthread_mutex_unlock(&g_mutex);
    return 0;
}

int hd_deinit(int wait)
{
    (void)wait;
    if (lock_timed(&g_mutex, 250) != 0)
        return -1;
    if (g_init_refs > 1) {
        g_init_refs--;
        pthread_mutex_unlock(&g_mutex);
        return 0;
    }
    if (g_root) {
        munmap((void *)g_root, ROOT_MAP_LEN);
        g_root = NULL;
    }
    if (g_bar_fd >= 0) {
        close(g_bar_fd);
        g_bar_fd = -1;
    }
    if (g_lock_fd >= 0) {
        close(g_lock_fd);
        g_lock_fd = -1;
    }
    g_init_refs = 0;
    g_bar_size = 0;
    g_lock_timeout = 0;
    pthread_mutex_unlock(&g_mutex);
    return 0;
}

hdshm_area_t *hd_get_area(int id)
{
    if (lock_timed(&g_mutex, 500) != 0)
        return NULL;
    if (g_bar_fd < 0 || !g_root) {
        pthread_mutex_unlock(&g_mutex);
        return NULL;
    }

    if (table_lock() != 0) {
        pthread_mutex_unlock(&g_mutex);
        return NULL;
    }

    if (!root_valid_locked()) {
        table_unlock();
        pthread_mutex_unlock(&g_mutex);
        return NULL;
    }

    volatile hdshm_entry_wire_t *bse = find_area_locked(id, NULL);
    if (!bse) {
        table_unlock();
        pthread_mutex_unlock(&g_mutex);
        return NULL;
    }

    uint32_t phys = bse->phys;
    int32_t length = bse->length;
    int32_t flags = bse->flags;

    if (!validate_entry_range(phys, length)) {
        hdshm_err("ungueltiger SHM-Bereich id=0x%x phys=0x%08x len=%d", id, phys, length);
        table_unlock();
        pthread_mutex_unlock(&g_mutex);
        return NULL;
    }

    uint64_t phys_page = (uint64_t)phys & ~4095ULL;
    size_t page_off = (size_t)(phys & 4095U);
    size_t real_length = (page_off + (size_t)length + 4095U) & ~4095ULL;
    off_t bar_off = (off_t)(EHD_BAR1_DDR_BASE + phys_page);

    void *p = mmap(NULL, real_length, PROT_READ | PROT_WRITE, MAP_SHARED, g_bar_fd, bar_off);
    if (p == MAP_FAILED) {
        hdshm_err("mmap Bereich id=0x%x off=0x%llx len=0x%zx fehlgeschlagen (%s)",
                  id, (unsigned long long)bar_off, real_length, strerror(errno));
        table_unlock();
        pthread_mutex_unlock(&g_mutex);
        return NULL;
    }

    bse->usage++;
    if (flags & HDSHM_MEM_HD)
        g_root->hd_usage++;
    else
        g_root->host_usage++;

    int32_t usage = bse->usage;
    table_unlock();
    pthread_mutex_unlock(&g_mutex);

    hdshm_area_t *br = (hdshm_area_t *)calloc(1, sizeof(hdshm_area_t));
    if (!br) {
        munmap(p, real_length);
        return NULL;
    }

    br->id = id;
    br->physical = (unsigned long)phys;
    br->real_mapped = (char *)p;
    br->mapped = (char *)p + page_off;
    br->length = (int)length;
    br->real_length = (int)real_length;
    br->flags = (int)flags;
    br->usage = (int)usage;
    br->kernel_mem = NULL;

    hdshm_dbg("get_area id=0x%x phys=0x%08x virt=%p len=0x%x",
              id, phys, (void *)br->mapped, length);
    return br;
}

void hd_unmap_area(hdshm_area_t *handle)
{
    if (!handle || !handle->mapped)
        return;

    if (handle->real_mapped && handle->real_length > 0)
        munmap(handle->real_mapped, (size_t)handle->real_length);
    handle->real_mapped = NULL;
    handle->mapped = NULL;

    int pci_ok = hdshm_pci_present();
    if (pci_ok && lock_timed(&g_mutex, 250) == 0) {
        if (g_root && table_lock() == 0) {
            volatile hdshm_entry_wire_t *bse = find_area_locked(handle->id, NULL);
            if (bse) {
                if (bse->usage > 0)
                    bse->usage--;
                if (bse->flags & HDSHM_MEM_HD) {
                    if (g_root->hd_usage > 0) g_root->hd_usage--;
                } else {
                    if (g_root->host_usage > 0) g_root->host_usage--;
                }
            }
            table_unlock();
        }
        pthread_mutex_unlock(&g_mutex);
    }
}

void hd_free_area(hdshm_area_t *handle)
{
    if (!handle)
        return;
    hd_unmap_area(handle);
    free(handle);
}

int hd_check_area(hdshm_area_t *bah)
{
    if (!bah || !hdshm_pci_present())
        return 1;

    if (lock_timed(&g_mutex, 250) != 0)
        return 1;
    if (!g_root || table_lock() != 0) {
        pthread_mutex_unlock(&g_mutex);
        return 1;
    }
    int changed = 1;
    if (root_valid_locked()) {
        volatile hdshm_entry_wire_t *bse = find_area_locked(bah->id, NULL);
        if (bse && (unsigned long)bse->phys == bah->physical && bse->length == bah->length)
            changed = 0;
    }
    table_unlock();
    pthread_mutex_unlock(&g_mutex);
    return changed;
}

hdshm_area_t *hd_create_area(int id, char *address, int size, int flags)
{
    (void)address;
    if (id == 0 || size <= 0 || !(flags & HDSHM_MEM_HD) || (flags & HDSHM_MEM_DMA)) {
        errno = EINVAL;
        return NULL;
    }

    if (lock_timed(&g_mutex, 500) != 0) {
        errno = ETIMEDOUT;
        return NULL;
    }
    if (g_bar_fd < 0 || !g_root) {
        pthread_mutex_unlock(&g_mutex);
        errno = ENODEV;
        return NULL;
    }

    int lrc = table_lock();
    if (lrc != 0) {
        pthread_mutex_unlock(&g_mutex);
        errno = -lrc;
        return NULL;
    }

    if (!root_valid_locked()) {
        table_unlock();
        pthread_mutex_unlock(&g_mutex);
        errno = ENODEV;
        return NULL;
    }

    if (find_area_locked(id, NULL) != NULL) {
        table_unlock();
        pthread_mutex_unlock(&g_mutex);
        return hd_get_area(id);
    }

    int slot = -1;
    for (int i = 0; i < USABLE_ENTRIES; i++) {
        if (g_root->ids[i] == 0) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {
        table_unlock();
        pthread_mutex_unlock(&g_mutex);
        errno = ENFILE;
        return NULL;
    }

    uint32_t phys = 0;
    int arc = alloc_pages_locked(size, &phys);
    if (arc != 0) {
        table_unlock();
        pthread_mutex_unlock(&g_mutex);
        errno = -arc;
        return NULL;
    }

    volatile hdshm_entry_wire_t *bse = &g_root->entries[slot];
    bse->phys = phys;
    bse->kernel = phys;
    bse->kernel1 = 0;
    bse->length = size;
    bse->flags = flags;
    bse->usage = 0;
    bse->dummy[0] = 0;
    bse->dummy[1] = 0;
    __sync_synchronize();
    g_root->ids[slot] = id;
    (void)g_root->ids[slot];

    table_unlock();
    pthread_mutex_unlock(&g_mutex);
    return hd_get_area(id);
}

int hd_destroy_area(hdshm_area_t *handle)
{
    if (!handle || handle->id == 0)
        return -ENOENT;

    if (lock_timed(&g_mutex, 500) != 0)
        return -ETIMEDOUT;
    if (!g_root) {
        pthread_mutex_unlock(&g_mutex);
        return -ENODEV;
    }
    int lrc = table_lock();
    if (lrc != 0) {
        pthread_mutex_unlock(&g_mutex);
        return lrc;
    }

    int idx = -1;
    volatile hdshm_entry_wire_t *bse = find_area_locked(handle->id, &idx);
    if (!bse) {
        table_unlock();
        pthread_mutex_unlock(&g_mutex);
        return -ENOENT;
    }
    if (bse->usage > 0) {
        table_unlock();
        pthread_mutex_unlock(&g_mutex);
        return -EBUSY;
    }

    free_pages_locked(bse->phys, bse->length);
    g_root->ids[idx] = 0;
    bse->phys = 0;
    bse->length = 0;
    bse->flags = 0;
    bse->kernel = 0;
    __sync_synchronize();

    table_unlock();
    pthread_mutex_unlock(&g_mutex);
    return 0;
}

int hdshm_get_root(void)
{
    return (g_root != NULL) ? 0 : -1;
}

int hdshm_reset(void)
{
    if (lock_timed(&g_mutex, 500) != 0)
        return -1;
    if (!g_root) {
        pthread_mutex_unlock(&g_mutex);
        return -1;
    }
    if (table_lock() == 0) {
        for (int i = 0; i < USABLE_ENTRIES; i++) {
            if (g_root->ids[i] && (g_root->entries[i].flags & HDSHM_MEM_HD)) {
                free_pages_locked(g_root->entries[i].phys, g_root->entries[i].length);
                g_root->ids[i] = 0;
            }
        }
        table_unlock();
    }
    g_lock_timeout = 0;
    pthread_mutex_unlock(&g_mutex);
    return 0;
}

int hd_status(void)
{
    int st = 0;
    int pci_ok = hdshm_pci_present();
    if (lock_timed(&g_mutex, 250) != 0)
        return HDSHM_STATUS_LOCK_TIMEOUT | HDSHM_STATUS_NOT_BOOTED;
    if (g_lock_timeout)
        st |= HDSHM_STATUS_LOCK_TIMEOUT;
    if (!g_root || !pci_ok || g_root->magic != HDSHM_MAGIC || !g_root->booted)
        st |= HDSHM_STATUS_NOT_BOOTED;
    pthread_mutex_unlock(&g_mutex);
    return st;
}

int hdshm_local_memory(void)
{
    return HDSHM_MEM_MAIN;
}

int hd_flush(void)
{
    __sync_synchronize();
    return 0;
}

static void *map_fb_internal(size_t *map_len_out, int prot)
{
    if (hdshm_bar1_use_lock(1) != 0)
        return NULL;
    int fd = -1;
    int owned = 0;
    size_t bar_sz = 0;
    if (lock_timed(&g_mutex, 250) == 0) {
        if (g_bar_fd >= 0) {
            fd = dup(g_bar_fd);
            bar_sz = g_bar_size;
            owned = (fd >= 0);
        }
        pthread_mutex_unlock(&g_mutex);
    }
    if (fd < 0) {
        fd = hdshm_pci_open_bar1(NULL, 0, &bar_sz, NULL);
        if (fd < 0) {
            (void)hdshm_bar1_use_lock(0);
            return NULL;
        }
        owned = 1;
    }
    if (EHD_BAR1_FB_OFF + EHD_FB_MAP_LEN > bar_sz) {
        if (owned) close(fd);
        (void)hdshm_bar1_use_lock(0);
        return NULL;
    }
    void *p = mmap(NULL, EHD_FB_MAP_LEN, prot, MAP_SHARED, fd, (off_t)EHD_BAR1_FB_OFF);
    if (owned)
        close(fd);
    if (p == MAP_FAILED) {
        (void)hdshm_bar1_use_lock(0);
        return NULL;
    }
    if (map_len_out)
        *map_len_out = EHD_FB_MAP_LEN;
    return p;
}

void *hdshm_map_fb(size_t *map_len_out)
{
    return map_fb_internal(map_len_out, PROT_READ | PROT_WRITE);
}

void *hdshm_map_fb_ro(size_t *map_len_out)
{
    return map_fb_internal(map_len_out, PROT_READ);
}

void hdshm_unmap_fb(void *ptr, size_t map_len)
{
    if (ptr && map_len > 0) {
        munmap(ptr, map_len);
        (void)hdshm_bar1_use_lock(0);
    }
}

static int g_bar1_use_fd = -1;
static int g_bar1_use_refs = 0;

static int resolve_lock_path(const char *env_override, const char *suffix,
                             const char *fallback_probe, const char *fallback_tmp,
                             char *out, size_t out_sz)
{
    const char *env = env_override ? getenv(env_override) : NULL;
    if (env && env[0]) {
        snprintf(out, out_sz, "%s", env);
        return 0;
    }
    const char *base = getenv("HDSHM_LOCK_FILE");
    if (base && base[0]) {
        size_t blen = strlen(base);
        size_t slen = strlen(suffix);
        if (blen + slen + 1 <= out_sz) {
            memcpy(out, base, blen);
            memcpy(out + blen, suffix, slen + 1);
            return 0;
        }
    }
    snprintf(out, out_sz, "/run/vdr/hdshm.lock%s", suffix);
    int fd = open(out, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (fd >= 0) {
        close(fd);
        return 0;
    }
    snprintf(out, out_sz, "%s", fallback_probe);
    fd = open(out, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (fd >= 0) {
        close(fd);
        return 0;
    }
    snprintf(out, out_sz, "%s", fallback_tmp);
    return 0;
}

static int open_suffixed_lock_file(const char *env_override, const char *suffix,
                                   const char *fallback_probe, const char *fallback_tmp,
                                   char *path_out, size_t path_out_sz)
{
    char pathbuf[512];
    resolve_lock_path(env_override, suffix, fallback_probe, fallback_tmp, pathbuf, sizeof(pathbuf));
    int fd = open(pathbuf, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (fd >= 0 && path_out && path_out_sz > 0)
        snprintf(path_out, path_out_sz, "%s", pathbuf);
    return fd;
}

static int open_bar1_lock_file(void)
{
    return open_suffixed_lock_file("EHD_BAR1_LOCK_FILE", ".bar1",
                                   "/run/probe/run/ehd-bar1.lock",
                                   "/tmp/ehd-bar1.lock", NULL, 0);
}

int hdshm_bar1_use_refcount(void)
{
    int refs = 0;
    if (lock_timed(&g_bar1LockMutex, 200) == 0) {
        refs = g_bar1_use_refs;
        pthread_mutex_unlock(&g_bar1LockMutex);
    }
    return refs;
}

int hdshm_bar1_use_lock(int acquire)
{
    /* Dedicated timed mutex (never shares g_mutex with PCI/SHM calls, review5.md #2).
     * Reference-counted so nested callers (EDID, FB mapping) never drop the outer lock. */
    if (lock_timed(&g_bar1LockMutex, 200) != 0) {
        errno = ETIMEDOUT;
        return -1;
    }
    if (acquire) {
        if (g_bar1_use_fd >= 0 && g_bar1_use_refs > 0) {
            g_bar1_use_refs++;
            pthread_mutex_unlock(&g_bar1LockMutex);
            return 0;
        }
        int fd = open_bar1_lock_file();
        if (fd < 0) {
            pthread_mutex_unlock(&g_bar1LockMutex);
            return -1;
        }
        if (flock(fd, LOCK_SH | LOCK_NB) != 0) {
            int saved = errno;
            close(fd);
            errno = saved;
            pthread_mutex_unlock(&g_bar1LockMutex);
            return -1;
        }
        g_bar1_use_fd = fd;
        g_bar1_use_refs = 1;
        pthread_mutex_unlock(&g_bar1LockMutex);
        return 0;
    } else {
        if (g_bar1_use_refs > 0)
            g_bar1_use_refs--;
        if (g_bar1_use_refs == 0 && g_bar1_use_fd >= 0) {
            (void)flock(g_bar1_use_fd, LOCK_UN);
            close(g_bar1_use_fd);
            g_bar1_use_fd = -1;
        }
        pthread_mutex_unlock(&g_bar1LockMutex);
        return 0;
    }
}

int ehd_reset_timeout_ms(const char *stage)
{
    int boot_ms = EHD_T_MAXBOOT_MS;
    const char *envBoot = getenv("EHD_MAXBOOT_MS");
    if (envBoot && envBoot[0]) {
        int v = atoi(envBoot);
        if (v >= 5000 && v <= 60000)
            boot_ms = v;
    }
    if (!stage || !stage[0] || strcmp(stage, "full") == 0) {
        return EHD_STAGE_CCB_MAX_MS(boot_ms) + EHD_STAGE_SYSFS_MAX_MS(boot_ms) +
               EHD_STAGE_PM_MAX_MS(boot_ms)  + EHD_STAGE_SBR_MAX_MS(boot_ms) +
               EHD_STAGE_RESCAN_MAX_MS(boot_ms) + EHD_T_RESET_MARGIN_MS;
    }
    if (strcmp(stage, "auto") == 0)
        return EHD_STAGE_PLAYER_MAX_MS + ehd_reset_timeout_ms("full");
    if (strcmp(stage, "player") == 0)
        return EHD_STAGE_PLAYER_MAX_MS + EHD_T_RESET_MARGIN_MS;
    if (strcmp(stage, "ccb") == 0)
        return EHD_STAGE_CCB_MAX_MS(boot_ms) + EHD_T_RESET_MARGIN_MS;
    if (strcmp(stage, "sysfs") == 0)
        return EHD_STAGE_SYSFS_MAX_MS(boot_ms) + EHD_T_RESET_MARGIN_MS;
    if (strcmp(stage, "pm") == 0)
        return EHD_STAGE_PM_MAX_MS(boot_ms) + EHD_T_RESET_MARGIN_MS;
    if (strcmp(stage, "sbr") == 0)
        return EHD_STAGE_SBR_MAX_MS(boot_ms) + EHD_T_RESET_MARGIN_MS;
    if (strcmp(stage, "rescan") == 0)
        return EHD_STAGE_RESCAN_MAX_MS(boot_ms) + EHD_T_RESET_MARGIN_MS;
    return EHD_RESET_FULL_MAX_MS;
}

int hdshm_bar1_reset_lock_acquire(int *fd_out)
{
    if (fd_out)
        *fd_out = -1;
    /* Refuse reset if the calling process itself still holds BAR1 refs or SHM mappings. */
    if (hdshm_bar1_use_refcount() > 0 || g_root != NULL) {
        errno = EBUSY;
        return -1;
    }
    int fd = open_bar1_lock_file();
    if (fd < 0)
        return -1;
    if (flock(fd, LOCK_EX | LOCK_NB) != 0) {
        int saved = errno;
        close(fd);
        errno = saved;
        return -1;
    }
    if (fd_out)
        *fd_out = fd;
    else
        close(fd);
    return 0;
}

void hdshm_bar1_reset_lock_release(int fd)
{
    if (fd >= 0) {
        (void)flock(fd, LOCK_UN);
        close(fd);
    }
}

int hdshm_card_owner_acquire(int *fd_out)
{
    if (fd_out)
        *fd_out = -1;
    int fd = open_suffixed_lock_file("EHD_OWNER_LOCK_FILE", ".owner",
                                     "/run/probe/run/ehd-owner.lock",
                                     "/tmp/ehd-owner.lock", NULL, 0);
    if (fd < 0)
        return -1;
    if (flock(fd, LOCK_EX | LOCK_NB) != 0) {
        int saved = errno;
        close(fd);
        errno = saved;
        return -1;
    }
    if (ftruncate(fd, 0) == 0) {
        char buf[64];
        int n = snprintf(buf, sizeof(buf), "%ld\n", (long)getpid());
        if (n > 0) {
            ssize_t w = write(fd, buf, (size_t)n);
            (void)w;
        }
    }
    if (fd_out)
        *fd_out = fd;
    else
        close(fd);
    return 0;
}

void hdshm_card_owner_release(int fd)
{
    if (fd >= 0) {
        (void)flock(fd, LOCK_UN);
        close(fd);
    }
}

int hdshm_card_owner_verify_handoff(int *fd_out)
{
    if (fd_out)
        *fd_out = -1;
    const char *env = getenv("EHD_OWNER_FD");
    if (!env || !env[0])
        return 0;
    char *end = NULL;
    long v = strtol(env, &end, 10);
    if (!end || *end != '\0' || v < 3 || v > 1024)
        return 0;
    int hfd = (int)v;

    char lock_path[512];
    resolve_lock_path("EHD_OWNER_LOCK_FILE", ".owner",
                      "/run/probe/run/ehd-owner.lock",
                      "/tmp/ehd-owner.lock", lock_path, sizeof(lock_path));
    struct stat st_fd, st_path;
    if (fstat(hfd, &st_fd) != 0 || stat(lock_path, &st_path) != 0)
        return 0;
    if (st_fd.st_dev != st_path.st_dev || st_fd.st_ino != st_path.st_ino)
        return 0;

    /* Must succeed on the inherited OFD (already holds LOCK_EX) and fail on a fresh OFD. */
    if (flock(hfd, LOCK_EX | LOCK_NB) != 0)
        return 0;
    int probe = open(lock_path, O_RDONLY | O_CLOEXEC);
    if (probe < 0)
        return 0;
    int probe_rc = flock(probe, LOCK_EX | LOCK_NB);
    if (probe_rc == 0) {
        (void)flock(probe, LOCK_UN);
        close(probe);
        return 0;
    }
    close(probe);
    if (fd_out)
        *fd_out = hfd;
    return 1;
}

int hdshm_vdr_is_running(void)
{
    const char *vdr_lock = getenv("VDR_LOCK_FILE");
    if (!vdr_lock || !vdr_lock[0])
        vdr_lock = "/run/vdr/vdr.lock";
    int fd = open(vdr_lock, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return 0;
    int rc = flock(fd, LOCK_EX | LOCK_NB);
    if (rc == 0) {
        (void)flock(fd, LOCK_UN);
        close(fd);
        return 0;
    }
    int busy = (errno == EWOULDBLOCK || errno == EAGAIN);
    close(fd);
    return busy ? 1 : 0;
}

int hdshm_i2c_lock_acquire(int *fd_out, int timeout_ms)
{
    if (fd_out)
        *fd_out = -1;
    int fd = open_suffixed_lock_file("EHD_I2C_LOCK_FILE", ".i2c",
                                     "/run/probe/run/ehd-i2c.lock",
                                     "/tmp/ehd-i2c.lock", NULL, 0);
    if (fd < 0)
        return -1;
    int64_t deadline = hdshm_mono_ms() + (timeout_ms > 0 ? timeout_ms : 0);
    for (;;) {
        if (flock(fd, LOCK_EX | LOCK_NB) == 0) {
            if (fd_out)
                *fd_out = fd;
            else
                close(fd);
            return 0;
        }
        if (errno != EWOULDBLOCK && errno != EAGAIN) {
            int saved = errno;
            close(fd);
            errno = saved;
            return -1;
        }
        if (hdshm_mono_ms() >= deadline) {
            close(fd);
            errno = ETIMEDOUT;
            return -1;
        }
        usleep(10000);
    }
}

void hdshm_i2c_lock_release(int fd)
{
    if (fd >= 0) {
        (void)flock(fd, LOCK_UN);
        close(fd);
    }
}
