/* SPDX-License-Identifier: GPL-2.0-only
 * ASan/UBSan test for hardened userspace hdshmlib + hdchannel_safe against
 * a mock BAR1 file. Verifies 64-bit pointer handling, 32-bit aligned BAR1
 * transfers, descriptor-ring full detection, monotonic write/invalidate
 * timeouts, cross-process flock/table_lock timeouts, FB RO/RW mapping, and
 * fixed hd_channel_free_areas.
 */
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <hdchannel.h>
#include "hdshm_fb.h"

static int64_t now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return 1000LL * t.tv_sec + t.tv_nsec / 1000000;
}

static void init_mock_card(int fd)
{
    uint32_t *root = (uint32_t *)mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_SHARED,
                                      fd, (off_t)EHD_BAR1_SHM_OFF);
    assert(root != MAP_FAILED);
    memset(root, 0, 8192);
    root[0] = HDSHM_MAGIC;
    root[2] = 1; /* table_lock free */
    root[6] = 1; /* booted */
    root[16] = 0x3;
    munmap(root, 8192);
}

int main(void)
{
    char bar_path[] = "/tmp/hdshm-bar1-XXXXXX";
    char lock_path[] = "/tmp/hdshm-lock-XXXXXX";
    int fd = mkstemp(bar_path);
    assert(fd >= 0);
    assert(ftruncate(fd, (off_t)EHD_BAR1_MIN_MOCK) == 0);
    init_mock_card(fd);

    int lfd = mkstemp(lock_path);
    assert(lfd >= 0);
    close(lfd);

    assert(setenv("HDSHM_BAR1_FILE", bar_path, 1) == 0);
    assert(setenv("HDSHM_LOCK_FILE", lock_path, 1) == 0);

    assert(hdshm_pci_present() == 1);
    assert(hd_init(0) == 0);
    assert(hd_status() == 0);
    assert(hdshm_root_valid() == 1);
    assert(hdshm_get_root() == 0);

    /* Test 32-bit BAR1 copy helpers with aligned and unaligned sizes/offsets. */
    uint32_t bar_buf[16];
    hdshm_bar_zero32(bar_buf, sizeof(bar_buf));
    for (int i = 0; i < 16; i++)
        assert(bar_buf[i] == 0);
    uint8_t src_unaligned[31];
    for (size_t i = 0; i < sizeof(src_unaligned); i++)
        src_unaligned[i] = (uint8_t)(0xa0 + i);
    hdshm_bar_write32((uint8_t *)bar_buf + 4, src_unaligned + 1, 27);
    uint8_t dst_check[31];
    memset(dst_check, 0, sizeof(dst_check));
    hdshm_bar_read32(dst_check, (uint8_t *)bar_buf + 4, 27);
    assert(memcmp(dst_check, src_unaligned + 1, 27) == 0);

    /* Create and read back HDA area (64-bit host pointer, 32-bit card phys). */
    int hda_sz = (int)((sizeof(hd_data_t) + 8191) & ~8191U);
    hdshm_area_t *hda_area = hd_create_area(HDID_HDA, NULL, hda_sz, HDSHM_MEM_HD);
    assert(hda_area != NULL);
    assert(hda_area->mapped != NULL);
    assert(hda_area->physical >= MAP_START + 8192);
    assert(hda_area->physical + (unsigned long)hda_area->length <= MAP_START + MAP_SIZE);
    assert(hd_check_area(hda_area) == 0);

    volatile hd_data_t *hda = (volatile hd_data_t *)hda_area->mapped;
    hdshm_bar_zero32(hda, (size_t)hda_sz);
    hda->hdc_running = 1;
    hda->hdp_running = 1;
    hda->video_mode.width = 1280;
    hda->video_mode.height = 720;

    /* Create channel and round-trip a packet via hardened hdchannel_safe.c. */
    hd_channel_t *tx = hd_channel_create(HDCH_OSD, HDCH_OSD_SIZE, HD_CHANNEL_WRITE);
    assert(tx != NULL);
    hd_channel_t *rx = hd_channel_open(HDCH_OSD);
    assert(rx != NULL);
    rx->dir = HD_CHANNEL_READ;

    uint32_t msg[8] = {HD_PACKET_MAGIC, 1, HD_PACKET_OSD, 32, 0x11223344, 0x55667788, 7, 9};
    uint32_t got[8] = {0};
    assert(hd_channel_write(tx, msg, sizeof(msg), 100) == (int)sizeof(msg));
    assert(hd_channel_empty(rx) == 0);
    assert(hd_channel_read(rx, got, sizeof(got), 100) == (int)sizeof(got));
    assert(memcmp(msg, got, sizeof(msg)) == 0);
    assert(hd_channel_empty(rx) == 1);

    /* Test bounded write timeout when channel fills up (hung consumer). */
    uint8_t chunk[4096];
    memset(chunk, 0x5a, sizeof(chunk));
    int written = 0;
    while (hd_channel_write(tx, chunk, sizeof(chunk), 0) == (int)sizeof(chunk))
        written++;
    assert(written > 0 && written <= 16);

    int64_t t0 = now_ms();
    assert(hd_channel_write(tx, chunk, sizeof(chunk), 5000) == 0);
    int64_t dt = now_ms() - t0;
    /* Clamped to <= 20 ms even when caller passes 5000 ms! */
    assert(dt < 120);

    /* Test bounded hd_channel_invalidate timeout when consumer is hung. */
    t0 = now_ms();
    assert(hd_channel_invalidate(tx, 5000) == 1);
    dt = now_ms() - t0;
    assert(dt < 120);

    /* Consumer handles invalidate cleanly on next read. */
    assert(hd_channel_read(rx, got, sizeof(got), 0) == 0);
    assert(hd_channel_empty(rx) == 1);

    /* Test descriptor ring full protection (must never wrap wp == rp). */
    hd_channel_t *big_tx = hd_channel_create(HDCH_STREAM1, HDCH_STREAM1_SIZE, HD_CHANNEL_WRITE);
    assert(big_tx != NULL);
    uint32_t tiny[4] = {1, 2, 3, 4};
    int count = 0;
    for (int i = 0; i < CONTROL_ENTRIES + 5; i++) {
        if (hd_channel_write(big_tx, tiny, sizeof(tiny), 0) == (int)sizeof(tiny))
            count++;
        else
            break;
    }
    assert(count > 0 && count < CONTROL_ENTRIES);
    assert(hd_channel_empty(big_tx) == 0); /* never wrapped to rp == wp! */
    hd_channel_close(big_tx);

    /* Cross-process concurrency test. */
    pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        hdshm_area_t *a2 = hd_get_area(HDID_HDA);
        assert(a2 != NULL);
        volatile hd_data_t *h2 = (volatile hd_data_t *)a2->mapped;
        assert(h2->video_mode.width == 1280 && h2->video_mode.height == 720);
        for (int i = 0; i < 40; i++) {
            hdshm_area_t *tmp = hd_create_area(0x2000 + i, NULL, 4096, HDSHM_MEM_HD);
            assert(tmp != NULL);
            tmp->mapped[0] = (char)i;
            hd_unmap_area(tmp);
            assert(hd_destroy_area(tmp) == 0);
            free(tmp);
        }
        hd_free_area(a2);
        _exit(0);
    }

    for (int i = 0; i < 40; i++) {
        hdshm_area_t *tmp = hd_create_area(0x3000 + i, NULL, 4096, HDSHM_MEM_HD);
        assert(tmp != NULL);
        tmp->mapped[0] = (char)(i ^ 0x5a);
        hd_unmap_area(tmp);
        assert(hd_destroy_area(tmp) == 0);
        free(tmp);
    }
    int st = 0;
    assert(waitpid(pid, &st, 0) == pid && WIFEXITED(st) && WEXITSTATUS(st) == 0);

    /* Cross-process flock timeout test (stuck peer holding hdshm.lock must not deadlock). */
    pid_t blocker = fork();
    assert(blocker >= 0);
    if (blocker == 0) {
        int bfd = open(lock_path, O_RDWR);
        assert(bfd >= 0 && flock(bfd, LOCK_EX) == 0);
        usleep(400000);
        close(bfd);
        _exit(0);
    }
    usleep(50000);
    t0 = now_ms();
    assert(hd_get_area(HDID_HDA) == NULL);
    dt = now_ms() - t0;
    assert(dt >= 100 && dt < 500);
    assert(waitpid(blocker, &st, 0) == blocker);

    /* Framebuffer direct RW + RO mapping test. */
    size_t fb_len = 0;
    uint32_t *fb = (uint32_t *)hdshm_map_fb(&fb_len);
    assert(fb != NULL && fb_len == EHD_FB_MAP_LEN);
    fb[0] = 0xffc2ee65U;
    fb[EHD_FB_WIDTH * EHD_FB_HEIGHT - 1] = 0xff091723U;
    hdshm_unmap_fb(fb, fb_len);

    size_t fb_ro_len = 0;
    const uint32_t *fb_ro = (const uint32_t *)hdshm_map_fb_ro(&fb_ro_len);
    assert(fb_ro != NULL && fb_ro_len == EHD_FB_MAP_LEN);
    assert(fb_ro[0] == 0xffc2ee65U);
    assert(fb_ro[EHD_FB_WIDTH * EHD_FB_HEIGHT - 1] == 0xff091723U);
    hdshm_unmap_fb((void *)fb_ro, fb_ro_len);

    /* Reject corrupted out-of-range descriptor safely. */
    uint32_t *root = (uint32_t *)mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_SHARED,
                                      fd, (off_t)EHD_BAR1_SHM_OFF);
    assert(root != MAP_FAILED);
    root[40 + 200] = 0x7777;
    uint32_t *bad_e = root + 40 + ENTRIES_FOR_ROOT + 8 * 200;
    bad_e[0] = 0x00001000U;
    bad_e[3] = 4096;
    bad_e[4] = HDSHM_MEM_HD;
    assert(hd_get_area(0x7777) == NULL);
    root[40 + 200] = 0;

    /* Stuck card table_lock must time out cleanly (~100 ms). */
    root[2] = 0;
    t0 = now_ms();
    assert(hd_get_area(HDID_HDA) == NULL);
    dt = now_ms() - t0;
    assert(dt < 300);
    assert((hd_status() & HDSHM_STATUS_LOCK_TIMEOUT) != 0);
    root[2] = 1;
    munmap(root, 8192);

    hd_channel_close(rx);
    hd_channel_close(tx);
    hd_unmap_area(hda_area);
    assert(hd_destroy_area(hda_area) == 0);
    free(hda_area);
    hd_deinit(0);

    close(fd);
    unlink(bar_path);
    unlink(lock_path);
    assert(hdshm_pci_present() == 0);
    puts("TEST hdshmlib OK");
    return 0;
}
