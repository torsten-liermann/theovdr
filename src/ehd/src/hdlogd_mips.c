/* SPDX-License-Identifier: GPL-2.0-only
 * Minimal freestanding MIPS-I O32 helper for the eHD card (Linux 2.6.12.6).
 * Allocates an uncached 256 KiB HDSHM area (HDID_PLAYERLOG = 0x504c4f47),
 * runs argv[1..] (hdctrld -> hdplayer) attached to a PTY slave so glibc
 * line-buffers stdout, and mirrors every output line with timestamps into
 * the HDSHM ring buffer for read-only inspection via PCI BAR1.
 */
#include <stdint.h>

#define HDID_PLAYERLOG      0x504c4f47U
#define PLAYERLOG_SIZE      (256U * 1024U)
#define PLAYERLOG_HDR_SIZE  64U
#define PLAYERLOG_CAP       (PLAYERLOG_SIZE - PLAYERLOG_HDR_SIZE)
#define HDSHM_MEM_HD        1U

/* Verified from /sbin/hdplayer disassembly on MIPS O32 */
#define IOCTL_HDSHM_GET_AREA    0xc0046401U
#define IOCTL_HDSHM_SET_ID      0xc0046402U
#define IOCTL_HDSHM_CREATE_AREA 0xc0046403U

#define TIOCGPTN   0x40045430U
#define TIOCSPTLCK 0x80045431U

#define O_RDONLY   0x0000
#define O_WRONLY   0x0001
#define O_RDWR     0x0002
#define O_NOCTTY   0x0800

#define PROT_READ  1
#define PROT_WRITE 2
#define MAP_SHARED 1

#define SYS_exit         4001
#define SYS_fork         4002
#define SYS_read         4003
#define SYS_write        4004
#define SYS_open         4005
#define SYS_close        4006
#define SYS_execve       4011
#define SYS_pipe         4042
#define SYS_ioctl        4054
#define SYS_dup2         4063
#define SYS_gettimeofday 4078
#define SYS_mmap         4090
#define SYS_nanosleep    4166

struct hdshm_area_mips {
    uint32_t id;
    uint32_t physical;
    uint32_t real_mapped;
    uint32_t mapped;
    uint32_t length;
    uint32_t real_length;
    uint32_t flags;
    uint32_t usage;
    uint32_t kernel_mem;
};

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

struct tv32 {
    int32_t tv_sec;
    int32_t tv_usec;
};

struct ts32 {
    int32_t tv_sec;
    int32_t tv_nsec;
};

static long sys1(long nr, long a0)
{
    register long v0 __asm__("$2") = nr;
    register long r4 __asm__("$4") = a0;
    register long a3 __asm__("$7");
    __asm__ volatile("syscall"
                     : "+r"(v0), "=r"(a3)
                     : "r"(r4)
                     : "$1", "$3", "$8", "$9", "$10", "$11", "$12",
                       "$13", "$14", "$15", "$24", "$25", "memory");
    return a3 ? -v0 : v0;
}

static long sys2(long nr, long a0, long a1)
{
    register long v0 __asm__("$2") = nr;
    register long r4 __asm__("$4") = a0;
    register long r5 __asm__("$5") = a1;
    register long a3 __asm__("$7");
    __asm__ volatile("syscall"
                     : "+r"(v0), "=r"(a3)
                     : "r"(r4), "r"(r5)
                     : "$1", "$3", "$8", "$9", "$10", "$11", "$12",
                       "$13", "$14", "$15", "$24", "$25", "memory");
    return a3 ? -v0 : v0;
}

static long sys3(long nr, long a0, long a1, long a2)
{
    register long v0 __asm__("$2") = nr;
    register long r4 __asm__("$4") = a0;
    register long r5 __asm__("$5") = a1;
    register long r6 __asm__("$6") = a2;
    register long a3 __asm__("$7");
    __asm__ volatile("syscall"
                     : "+r"(v0), "=r"(a3)
                     : "r"(r4), "r"(r5), "r"(r6)
                     : "$1", "$3", "$8", "$9", "$10", "$11", "$12",
                       "$13", "$14", "$15", "$24", "$25", "memory");
    return a3 ? -v0 : v0;
}

static int sys_pipe(int fds[2])
{
    register long v0 __asm__("$2") = SYS_pipe;
    register long v1 __asm__("$3");
    register long a3 __asm__("$7");
    __asm__ volatile("syscall"
                     : "+r"(v0), "=r"(v1), "=r"(a3)
                     :
                     : "$1", "$4", "$5", "$6", "$8", "$9", "$10", "$11",
                       "$12", "$13", "$14", "$15", "$24", "$25", "memory");
    if (a3)
        return (int)-v0;
    fds[0] = (int)v0;
    fds[1] = (int)v1;
    return 0;
}

/* MIPS O32 6-arg syscall: args 5 and 6 go at 16($sp) and 20($sp). */
static void *sys_mmap(void *addr, uint32_t len, int prot, int flags, int fd, uint32_t off)
{
    register long v0 __asm__("$2") = SYS_mmap;
    register long r4 __asm__("$4") = (long)addr;
    register long r5 __asm__("$5") = (long)len;
    register long r6 __asm__("$6") = (long)prot;
    register long r7 __asm__("$7") = (long)flags;
    long res;
    long err;
    __asm__ volatile(
        "addiu $sp, $sp, -32\n\t"
        "sw %6, 16($sp)\n\t"
        "sw %7, 20($sp)\n\t"
        "syscall\n\t"
        "addiu $sp, $sp, 32\n\t"
        "move %0, $2\n\t"
        "move %1, $7\n\t"
        : "=r"(res), "=r"(err), "+r"(v0), "+r"(r7)
        : "r"(r4), "r"(r5), "r"(fd), "r"(off), "r"(r6)
        : "$1", "$3", "$8", "$9", "$10", "$11", "$12",
          "$13", "$14", "$15", "$24", "$25", "memory");
    if (err)
        return (void *)-1;
    return (void *)res;
}

static void sleep_ms(int ms)
{
    struct ts32 ts;
    ts.tv_sec = ms / 1000;
    ts.tv_nsec = (ms % 1000) * 1000000;
    sys2(SYS_nanosleep, (long)&ts, 0);
}

static volatile struct playerlog_hdr *g_hdr = 0;
static volatile uint8_t *g_ring = 0;
static uint32_t g_pos = 0;
static uint32_t g_lines = 0;
static int32_t g_t0_sec = 0;
static int32_t g_t0_usec = 0;

static void ring_putc(uint8_t c)
{
    uint32_t idx = g_pos % PLAYERLOG_CAP;
    g_ring[idx] = c;
    g_pos++;
    if (c == '\n')
        g_lines++;
}

static void ring_flush(void)
{
    __asm__ volatile("" ::: "memory");
    g_hdr->lines = g_lines;
    g_hdr->write_pos = g_pos;
    __asm__ volatile("" ::: "memory");
}

static void ring_puts(const char *s)
{
    while (*s)
        ring_putc((uint8_t)*s++);
}

static void ring_put_u32(uint32_t v, int min_digits)
{
    char tmp[12];
    int n = 0;
    do {
        tmp[n++] = (char)('0' + (v % 10U));
        v /= 10U;
    } while (v > 0);
    while (n < min_digits)
        tmp[n++] = '0';
    while (n > 0)
        ring_putc((uint8_t)tmp[--n]);
}

static void ring_put_timestamp(void)
{
    struct tv32 tv;
    tv.tv_sec = 0;
    tv.tv_usec = 0;
    sys2(SYS_gettimeofday, (long)&tv, 0);
    int32_t ds = tv.tv_sec - g_t0_sec;
    int32_t du = tv.tv_usec - g_t0_usec;
    if (du < 0) {
        ds -= 1;
        du += 1000000;
    }
    if (ds < 0) {
        ds = 0;
        du = 0;
    }
    ring_putc('[');
    ring_put_u32((uint32_t)ds, 4);
    ring_putc('.');
    ring_put_u32((uint32_t)(du / 1000), 3);
    ring_putc(']');
    ring_putc(' ');
}

static int open_pty_pair(int *master_out, int *slave_out)
{
    int m = (int)sys3(SYS_open, (long)"/dev/ptmx", O_RDWR | O_NOCTTY, 0);
    if (m < 0)
        return -1;
    int unlock = 0;
    if (sys3(SYS_ioctl, m, (long)TIOCSPTLCK, (long)&unlock) < 0) {
        sys1(SYS_close, m);
        return -1;
    }
    uint32_t ptn = 0;
    if (sys3(SYS_ioctl, m, (long)TIOCGPTN, (long)&ptn) < 0) {
        sys1(SYS_close, m);
        return -1;
    }
    char path[32];
    const char *pfx = "/dev/pts/";
    int i = 0;
    while (pfx[i]) {
        path[i] = pfx[i];
        i++;
    }
    char d[12];
    int dn = 0;
    uint32_t v = ptn;
    do {
        d[dn++] = (char)('0' + (v % 10U));
        v /= 10U;
    } while (v > 0);
    while (dn > 0)
        path[i++] = d[--dn];
    path[i] = '\0';

    int s = (int)sys3(SYS_open, (long)path, O_RDWR | O_NOCTTY, 0);
    if (s < 0) {
        sys1(SYS_close, m);
        return -1;
    }
    *master_out = m;
    *slave_out = s;
    return 0;
}

static void *map_playerlog_shm(void)
{
    int fd = -1;
    for (int tries = 0; tries < 50; tries++) {
        fd = (int)sys3(SYS_open, (long)"/dev/hdshm", O_RDWR, 0);
        if (fd >= 0)
            break;
        sleep_ms(100);
    }
    if (fd < 0)
        return 0;

    struct hdshm_area_mips a;
    for (int i = 0; i < (int)sizeof(a); i++)
        ((uint8_t *)&a)[i] = 0;
    a.id = HDID_PLAYERLOG;
    a.length = PLAYERLOG_SIZE;
    a.flags = HDSHM_MEM_HD;

    /* Create area if not present yet (ignore EEXIST=-17). */
    (void)sys3(SYS_ioctl, fd, (long)IOCTL_HDSHM_CREATE_AREA, (long)&a);

    for (int i = 0; i < (int)sizeof(a); i++)
        ((uint8_t *)&a)[i] = 0;
    a.id = HDID_PLAYERLOG;
    if (sys3(SYS_ioctl, fd, (long)IOCTL_HDSHM_GET_AREA, (long)&a) < 0)
        return 0;

    if (sys3(SYS_ioctl, fd, (long)IOCTL_HDSHM_SET_ID, (long)HDID_PLAYERLOG) < 0)
        return 0;

    uint32_t off = a.physical & 0xfffU;
    uint32_t map_len = (off + a.length + 4095U) & ~4095U;
    void *p = sys_mmap(0, map_len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (p == (void *)-1 || !p)
        return 0;
    return (void *)((uint8_t *)p + off);
}

void hdlogd_main(int argc, char **argv, char **envp)
{
    if (argc < 2)
        sys1(SYS_exit, 2);

    struct tv32 tv;
    tv.tv_sec = 0;
    tv.tv_usec = 0;
    sys2(SYS_gettimeofday, (long)&tv, 0);
    g_t0_sec = tv.tv_sec;
    g_t0_usec = tv.tv_usec;

    void *shm = map_playerlog_shm();
    if (!shm) {
        /* Fallback: still exec target so card boots even if SHM log failed. */
        sys3(SYS_execve, (long)argv[1], (long)(argv + 1), (long)envp);
        sys1(SYS_exit, 127);
    }

    g_hdr = (volatile struct playerlog_hdr *)shm;
    g_ring = (volatile uint8_t *)shm + PLAYERLOG_HDR_SIZE;

    int master = -1, slave = -1;
    int pty_ok = 0;
    if (open_pty_pair(&master, &slave) == 0) {
        pty_ok = 1;
    } else {
        int pfds[2] = {-1, -1};
        if (sys_pipe(pfds) < 0) {
            sys3(SYS_execve, (long)argv[1], (long)(argv + 1), (long)envp);
            sys1(SYS_exit, 127);
        }
        master = pfds[0];
        slave = pfds[1];
    }

    g_hdr->magic = 0;
    g_hdr->version = 1;
    g_hdr->cap = PLAYERLOG_CAP;
    g_hdr->write_pos = 0;
    g_hdr->starts = 1;
    g_hdr->lines = 0;
    g_hdr->pty_ok = (uint32_t)pty_ok;
    for (int i = 0; i < 9; i++)
        g_hdr->reserved[i] = 0;
    g_hdr->magic = HDID_PLAYERLOG;

    ring_put_timestamp();
    ring_puts("hdlogd: started (");
    ring_puts(pty_ok ? "pty" : "pipe");
    ring_puts(")\n");
    ring_flush();

    long pid = sys1(SYS_fork, 0);
    if (pid == 0) {
        int devnull = (int)sys3(SYS_open, (long)"/dev/null", O_RDONLY, 0);
        if (devnull >= 0) {
            sys2(SYS_dup2, devnull, 0);
            if (devnull > 2)
                sys1(SYS_close, devnull);
        }
        sys2(SYS_dup2, slave, 1);
        sys2(SYS_dup2, slave, 2);
        if (master > 2) sys1(SYS_close, master);
        if (slave > 2) sys1(SYS_close, slave);
        sys3(SYS_execve, (long)argv[1], (long)(argv + 1), (long)envp);
        sys1(SYS_exit, 127);
    }

    /* Also mirror busybox syslogd circular buffer via logread -f into same slave fd. */
    long lpid = sys1(SYS_fork, 0);
    if (lpid == 0) {
        char *largv[3];
        largv[0] = "/sbin/logread";
        largv[1] = "-f";
        largv[2] = 0;
        int devnull = (int)sys3(SYS_open, (long)"/dev/null", O_RDONLY, 0);
        if (devnull >= 0) {
            sys2(SYS_dup2, devnull, 0);
            if (devnull > 2)
                sys1(SYS_close, devnull);
        }
        sys2(SYS_dup2, slave, 1);
        sys2(SYS_dup2, slave, 2);
        if (master > 2) sys1(SYS_close, master);
        if (slave > 2) sys1(SYS_close, slave);
        sys3(SYS_execve, (long)largv[0], (long)largv, (long)envp);
        sys1(SYS_exit, 127);
    }

    /* Keep slave open in parent? No, close it so if all children exit we notice,
     * actually hdctrld stays alive forever as daemon. Closing slave is clean. */
    sys1(SYS_close, slave);

    uint8_t buf[512];
    int at_bol = 1;
    for (;;) {
        long n = sys3(SYS_read, master, (long)buf, sizeof(buf));
        if (n > 0) {
            for (long i = 0; i < n; i++) {
                uint8_t c = buf[i];
                if (c == '\r')
                    continue;
                if (at_bol) {
                    ring_put_timestamp();
                    at_bol = 0;
                }
                ring_putc(c);
                if (c == '\n')
                    at_bol = 1;
            }
            ring_flush();
        } else if (n == 0) {
            sleep_ms(100);
        } else {
            /* EINTR = -4, EIO = -5 */
            sleep_ms(50);
        }
    }
}

/* MIPS O32 Linux entry point:
 * At _start, 0($sp) = argc, 4($sp) = argv[0], ..., argv[argc] = NULL, envp follows. */
__asm__(
    ".text\n"
    ".globl _start\n"
    ".set noreorder\n"
    "_start:\n"
    "    lw   $a0, 0($sp)\n"
    "    addiu $a1, $sp, 4\n"
    "    sll  $t0, $a0, 2\n"
    "    addu $a2, $a1, $t0\n"
    "    addiu $a2, $a2, 4\n"
    "    addiu $sp, $sp, -16\n"
    "    jal  hdlogd_main\n"
    "    nop\n"
    "    li   $v0, 4001\n"
    "    li   $a0, 0\n"
    "    syscall\n"
    ".set reorder\n"
);
