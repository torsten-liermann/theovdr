/* SPDX-License-Identifier: GPL-2.0-only
 * Hardened userspace hdchannel implementation for PCI BAR1 shared memory.
 * Fixes upstream issues:
 *  - volatile MMIO access for all control/entry fields
 *  - descriptor ring full check ((wp + 1) % max_entries == rp)
 *  - full memory barrier + PCI posted-write flush before/after write_entry
 *  - 32-bit aligned BAR1 transfers (no glibc SSE/64-bit memcpy/memset on BAR1)
 *  - fixed hd_channel_free_areas (uses control_area->mapped, not control_area)
 *  - strict monotonic timeouts so a stalled eHD can never block callers
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <hdchannel.h>
#include "hdshm_fb.h"

#ifdef PLUGIN_NAME
#include <vdr/tools.h>
#define hdch_dbg(fmt, ...) dsyslog("%s: hdch: " fmt, PLUGIN_NAME, ##__VA_ARGS__)
#define hdch_err(fmt, ...) esyslog("%s: hdch: " fmt, PLUGIN_NAME, ##__VA_ARGS__)
#else
#define hdch_dbg(fmt, ...) do { } while (0)
#define hdch_err(fmt, ...) fprintf(stderr, "hdch: " fmt "\n", ##__VA_ARGS__)
#endif

#define HDCH_MAX_WAIT_MS 20

static int64_t hdch_mono_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return 1000LL * t.tv_sec + t.tv_nsec / 1000000;
}

static int clamp_timeout_ms(int timeout_ms)
{
    if (timeout_ms <= 0)
        return 0;
    if (timeout_ms > HDCH_MAX_WAIT_MS)
        return HDCH_MAX_WAIT_MS;
    return timeout_ms;
}

static int ctrl_valid(volatile hd_channel_control_t *bcc, const hd_channel_t *bsc)
{
    if (!bcc || !bsc || !bsc->data_area[0] || !bsc->data_area[0]->mapped)
        return 0;
    int max_entries = bcc->max_entries;
    int used_areas = bcc->used_areas;
    int area_sz = bcc->area_sizes[0];
    if (bcc->state != CH_STATE_RUNNING || used_areas != 1 ||
        max_entries < 2 || max_entries > CONTROL_ENTRIES ||
        area_sz <= 0 || area_sz > bsc->data_area[0]->length)
        return 0;
    return 1;
}

hd_channel_t *hd_channel_create(int channel, int bufsize, int dir)
{
    if (channel < 0 || channel > MAX_CHANNELS || bufsize <= 0)
        return NULL;

    int id = HD_CHANNEL_TO_ID(channel);
    hd_channel_t bsc;
    memset(&bsc, 0, sizeof(bsc));
    bsc.channel = channel;
    bsc.dir = dir;
    bsc.location = HDSHM_MEM_HD;

    bsc.control_area = hd_create_area(id + CH_CONTROL, NULL, HD_CONTROL_SIZE, HDSHM_MEM_HD);
    if (!bsc.control_area)
        return NULL;

    int size = (bufsize + 4095) & ~4095;
    int flags = HDSHM_MEM_HD | HDSHM_MEM_CACHEABLE;

    for (int retry = 0; retry < 2; retry++) {
        bsc.data_area[0] = hd_create_area(id + 1, NULL, size, flags);
        if (!bsc.data_area[0]) {
            hd_free_area(bsc.control_area);
            return NULL;
        }
        if (bsc.data_area[0]->length == size && bsc.data_area[0]->flags == flags)
            break;
        if (retry > 0) {
            hd_free_area(bsc.data_area[0]);
            hd_free_area(bsc.control_area);
            return NULL;
        }
        hdshm_area_t *old = bsc.data_area[0];
        hd_unmap_area(old);
        hd_destroy_area(old);
        free(old);
        bsc.data_area[0] = NULL;
    }

    volatile hd_channel_control_t *bcc = (volatile hd_channel_control_t *)bsc.control_area->mapped;
    hdshm_bar_zero32(bcc, HD_CONTROL_SIZE);
    bcc->channel = channel;
    bcc->dir = (dir == HD_CHANNEL_READ) ? HD_CHANNEL_READ : HD_CHANNEL_WRITE;
    bcc->bufsize = size;
    bcc->used_areas = 1;
    bcc->area_sizes[0] = size;
    bcc->usage = 0;
    bcc->max_entries = CONTROL_ENTRIES;
    bcc->read_entry = 0;
    bcc->write_entry = 0;
    bcc->location = HDSHM_MEM_HD;
    __sync_synchronize();
    bcc->state = CH_STATE_RUNNING;
    (void)bcc->state;

    bsc.creator = 1;
    hd_channel_t *bscr = (hd_channel_t *)malloc(sizeof(hd_channel_t));
    if (!bscr) {
        bcc->state = 0;
        hd_free_area(bsc.data_area[0]);
        hd_free_area(bsc.control_area);
        return NULL;
    }
    memcpy(bscr, &bsc, sizeof(hd_channel_t));
    return bscr;
}

static hd_channel_t *hd_channel_open_sub(hd_channel_t *bsc, int channel)
{
    if (!bsc || channel < 0 || channel > MAX_CHANNELS)
        return NULL;

    int id = HD_CHANNEL_TO_ID(channel);
    memset(bsc, 0, sizeof(*bsc));
    bsc->channel = channel;

    bsc->control_area = hd_get_area(id + CH_CONTROL);
    if (!bsc->control_area)
        return NULL;

    volatile hd_channel_control_t *bcc = (volatile hd_channel_control_t *)bsc->control_area->mapped;
    if (bcc->state != CH_STATE_RUNNING || bcc->used_areas != 1 ||
        bcc->max_entries < 2 || bcc->max_entries > CONTROL_ENTRIES) {
        hd_free_area(bsc->control_area);
        bsc->control_area = NULL;
        return NULL;
    }

    bsc->data_area[0] = hd_get_area(id + 1);
    if (!bsc->data_area[0] || !ctrl_valid(bcc, bsc)) {
        hd_free_area(bsc->data_area[0]);
        bsc->data_area[0] = NULL;
        hd_free_area(bsc->control_area);
        bsc->control_area = NULL;
        return NULL;
    }

    bsc->dir = bcc->dir;
    bsc->location = bcc->location;
    bsc->creator = 0;
    bcc->usage = bcc->usage + 1;
    __sync_synchronize();
    return bsc;
}

hd_channel_t *hd_channel_open(int channel)
{
    hd_channel_t bsc;
    if (!hd_channel_open_sub(&bsc, channel))
        return NULL;
    hd_channel_t *bscr = (hd_channel_t *)malloc(sizeof(hd_channel_t));
    if (!bscr) {
        hd_free_area(bsc.data_area[0]);
        hd_free_area(bsc.control_area);
        return NULL;
    }
    memcpy(bscr, &bsc, sizeof(hd_channel_t));
    return bscr;
}

void hd_channel_free_areas(hd_channel_t *handle)
{
    if (!handle)
        return;
    if (handle->control_area && handle->control_area->mapped) {
        volatile hd_channel_control_t *bcc = (volatile hd_channel_control_t *)handle->control_area->mapped;
        if (handle->creator) {
            bcc->state = 0;
            __sync_synchronize();
        }
    }
    hd_free_area(handle->control_area);
    handle->control_area = NULL;
    for (int n = 0; n < HD_CHANNEL_MAX_AREAS; n++) {
        if (handle->data_area[n]) {
            hd_free_area(handle->data_area[n]);
            handle->data_area[n] = NULL;
        }
    }
    handle->write_entry_set = NULL;
    handle->read_data = NULL;
    handle->read_size = 0;
}

int hd_channel_close(hd_channel_t *handle)
{
    if (!handle)
        return 0;
    hd_channel_free_areas(handle);
    free(handle);
    return 0;
}

int hd_channel_check(hd_channel_t *bsc, int timeout)
{
    if (!bsc)
        return 1;
    if (bsc->location == HDSHM_MEM_MAIN)
        return 0;

    int ch = bsc->channel;
    hd_channel_free_areas(bsc);

    int64_t deadline = hdch_mono_ms() + clamp_timeout_ms(timeout);
    for (;;) {
        if (hd_channel_open_sub(bsc, ch))
            return 0;
        if (hdch_mono_ms() >= deadline)
            return 1;
        usleep(1000);
    }
}

int hd_channel_read_start_kmem(hd_channel_t *bsc, void **buf, void **kmem, int *size, int timeout)
{
    if (!bsc || bsc->dir != HD_CHANNEL_READ || !bsc->control_area || !bsc->control_area->mapped)
        return 0;

    volatile hd_channel_control_t *bcc = (volatile hd_channel_control_t *)bsc->control_area->mapped;
    if (!ctrl_valid(bcc, bsc))
        return 0;

    if (bcc->invalidate) {
        int bwe = bcc->write_entry;
        bcc->read_entry = bwe;
        __sync_synchronize();
        bcc->invalidate = 0;
        (void)bcc->invalidate;
        bsc->read_size = 0;
        return 0;
    }

    int max_entries = bcc->max_entries;
    int64_t deadline = hdch_mono_ms() + clamp_timeout_ms(timeout);
    int rp, wp;
    for (;;) {
        rp = bcc->read_entry;
        wp = bcc->write_entry;
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if (rp < 0 || rp >= max_entries || wp < 0 || wp >= max_entries) {
            bsc->read_size = 0;
            return 0;
        }
        if (rp != wp)
            break;
        if (hdch_mono_ms() >= deadline) {
            bsc->read_size = 0;
            return 0;
        }
        usleep(1000);
    }

    volatile hd_channel_entry_t *bce = &bcc->entries[rp];
    int area_num = bce->area_num;
    int area_off = bce->area_offset;
    int entry_sz = bce->size;
    int area_len = bcc->area_sizes[0];
    if (area_num != 0 || area_off < 0 || entry_sz <= 0 ||
        (uint64_t)area_off + (uint64_t)entry_sz > (uint64_t)area_len) {
        bcc->invalidate = 1;
        __sync_synchronize();
        bsc->read_size = 0;
        return 0;
    }

    hdshm_area_t *bsa = bsc->data_area[0];
    if (buf)
        *buf = bsa->mapped + area_off;
    if (kmem)
        *kmem = bsa->kernel_mem ? (bsa->kernel_mem + area_off) : NULL;
    if (size)
        *size = entry_sz;

    bsc->read_data = bsa->mapped + area_off;
    bsc->read_size = entry_sz;
    return entry_sz;
}

int hd_channel_read_start(hd_channel_t *bsc, void **buf, int *size, int timeout)
{
    return hd_channel_read_start_kmem(bsc, buf, NULL, size, timeout);
}

int hd_channel_read_finish(hd_channel_t *bsc)
{
    if (!bsc || bsc->dir != HD_CHANNEL_READ || !bsc->control_area || !bsc->control_area->mapped)
        return 0;

    volatile hd_channel_control_t *bcc = (volatile hd_channel_control_t *)bsc->control_area->mapped;
    if (bsc->read_size) {
        bsc->read_size = 0;
        int max_entries = bcc->max_entries;
        if (max_entries >= 2 && max_entries <= CONTROL_ENTRIES) {
            __sync_synchronize();
            int next = (bcc->read_entry + 1) % max_entries;
            bcc->read_entry = next;
            (void)bcc->read_entry;
        }
    }
    return 0;
}

static volatile hd_channel_entry_t *find_space_safe(volatile hd_channel_control_t *bcc,
                                                    int rsize, int *offset_out)
{
    int max_entries = bcc->max_entries;
    int area_size0 = bcc->area_sizes[0];
    if (max_entries < 2 || max_entries > CONTROL_ENTRIES || area_size0 <= 0 || rsize <= 0 || rsize > area_size0)
        return NULL;

    int rp = bcc->read_entry;
    int wp = bcc->write_entry;
    __atomic_thread_fence(__ATOMIC_ACQUIRE);

    if (rp < 0 || rp >= max_entries || wp < 0 || wp >= max_entries)
        return NULL;

    /* Never allow wp to catch up to rp (would make a full descriptor ring look empty). */
    if (((wp + 1) % max_entries) == rp)
        return NULL;

    volatile hd_channel_entry_t *bcex = &bcc->entries[wp];
    if (rp == wp) {
        *offset_out = 0;
        return bcex;
    }

    int wpm = (wp == 0) ? (max_entries - 1) : (wp - 1);
    int r_off = bcc->entries[rp].area_offset;
    int w_off = bcc->entries[wpm].area_offset;
    int w_rsize = bcc->entries[wpm].rsize;

    if (r_off < 0 || r_off >= area_size0 || w_off < 0 || w_rsize < 0 ||
        (uint64_t)w_off + (uint64_t)w_rsize > (uint64_t)area_size0)
        return NULL;

    int w_end = w_off + w_rsize;
    if (r_off <= w_off) {
        if ((uint64_t)w_end + (uint64_t)rsize < (uint64_t)area_size0) {
            *offset_out = w_end;
            return bcex;
        }
        if (rsize < r_off) {
            *offset_out = 0;
            return bcex;
        }
        return NULL;
    } else {
        if ((uint64_t)w_end + (uint64_t)rsize < (uint64_t)r_off) {
            *offset_out = w_end;
            return bcex;
        }
        return NULL;
    }
}

int hd_channel_write_start(hd_channel_t *bsc, void **buf, int size, int timeout)
{
    if (!bsc || bsc->dir != HD_CHANNEL_WRITE || size <= 0 ||
        !bsc->control_area || !bsc->control_area->mapped)
        return 0;

    volatile hd_channel_control_t *bcc = (volatile hd_channel_control_t *)bsc->control_area->mapped;
    if (!ctrl_valid(bcc, bsc) || bcc->invalidate) {
        bsc->write_entry_set = NULL;
        return 0;
    }

    int rsize = (size + 63) & ~63;
    int64_t deadline = hdch_mono_ms() + clamp_timeout_ms(timeout);
    int offset = 0;
    volatile hd_channel_entry_t *bce = NULL;

    for (;;) {
        bce = find_space_safe(bcc, rsize, &offset);
        if (bce)
            break;
        if (hdch_mono_ms() >= deadline) {
            bsc->write_entry_set = NULL;
            return 0;
        }
        usleep(1000);
        if (!ctrl_valid(bcc, bsc) || bcc->invalidate) {
            bsc->write_entry_set = NULL;
            return 0;
        }
    }

    bce->area_num = 0;
    bce->area_offset = offset;
    bce->rsize = rsize;
    bce->size = 0;
    bsc->write_entry_set = (void *)bce;

    if (buf)
        *buf = bsc->data_area[0]->mapped + offset;
    return size;
}

int hd_channel_write_finish(hd_channel_t *bsc, int size)
{
    if (!bsc || bsc->dir != HD_CHANNEL_WRITE || !bsc->write_entry_set ||
        !bsc->control_area || !bsc->control_area->mapped)
        return 0;

    volatile hd_channel_control_t *bcc = (volatile hd_channel_control_t *)bsc->control_area->mapped;
    volatile hd_channel_entry_t *bce = (volatile hd_channel_entry_t *)bsc->write_entry_set;
    bsc->write_entry_set = NULL;

    if (!ctrl_valid(bcc, bsc))
        return 0;

    int rsize = bce->rsize;
    int final_size = (size > rsize) ? rsize : size;
    if (final_size <= 0)
        return 0;

    bce->size = final_size;
    /* Ensure payload and descriptor fields hit DDR before write_entry advances. */
    __sync_synchronize();

    int max_entries = bcc->max_entries;
    int wp = bcc->write_entry;
    if (max_entries >= 2 && max_entries <= CONTROL_ENTRIES && wp >= 0 && wp < max_entries) {
        bcc->write_entry = (wp + 1) % max_entries;
        /* Flush PCI posted write so MIPS sees write_entry immediately. */
        (void)bcc->write_entry;
    }
    return final_size;
}

int hd_channel_invalidate(hd_channel_t *bsc, int timeout)
{
    if (!bsc || !bsc->control_area || !bsc->control_area->mapped)
        return 0;

    volatile hd_channel_control_t *bcc = (volatile hd_channel_control_t *)bsc->control_area->mapped;
    if (bcc->state != CH_STATE_RUNNING)
        return 1;

    bcc->invalidate = 1;
    __sync_synchronize();
    (void)bcc->invalidate;

    int wait_ms = (timeout <= 0) ? 1 : clamp_timeout_ms(timeout);
    int64_t deadline = hdch_mono_ms() + wait_ms;
    while (bcc->invalidate) {
        if (hdch_mono_ms() >= deadline)
            return 1;
        usleep(1000);
    }
    return 0;
}

int hd_channel_write(hd_channel_t *bsc, void *buf, int size, int timeout)
{
    void *ret_buf = NULL;
    int ret_size = hd_channel_write_start(bsc, &ret_buf, size, timeout);
    if (!ret_size)
        return 0;
    hdshm_bar_write32(ret_buf, buf, (size_t)size);
    return hd_channel_write_finish(bsc, size);
}

int hd_channel_read(hd_channel_t *bsc, void *buf, int size, int timeout)
{
    void *ret_buf = NULL;
    int ret_size = 0;
    int ret = hd_channel_read_start(bsc, &ret_buf, &ret_size, timeout);
    if (ret) {
        int n = (ret_size > size) ? size : ret_size;
        hdshm_bar_read32(buf, ret_buf, (size_t)n);
        hd_channel_read_finish(bsc);
        return n;
    }
    return 0;
}

int hd_channel_empty(hd_channel_t *bsc)
{
    if (!bsc || !bsc->control_area || !bsc->control_area->mapped)
        return 1;
    volatile hd_channel_control_t *bcc = (volatile hd_channel_control_t *)bsc->control_area->mapped;
    int max_entries = bcc->max_entries;
    if (bcc->state != CH_STATE_RUNNING || max_entries < 2 || max_entries > CONTROL_ENTRIES)
        return 1;
    int rp = bcc->read_entry;
    int wp = bcc->write_entry;
    if (rp < 0 || rp >= max_entries || wp < 0 || wp >= max_entries)
        return 1;
    return (rp == wp) ? 1 : 0;
}

void hd_channel_flush_ctrl(hd_channel_t *bsc, int val)
{
    if (!bsc)
        return;
    bsc->flush_ctrl = val;
}

void hd_channel_cleanup(void)
{
}
