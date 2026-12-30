/* SPDX-License-Identifier: GPL-2.0-only
 * Read TV HDMI EDID via Micronas DeCypher 8100 PVCI I2C (BAR1 + 0x00300100)
 * and Silicon Image SiI9030/9253 MDDC master (7-bit I2C addr 0x39).
 * Pure EDID parser works standalone for unit tests without hardware.
 */
#ifndef HDSHM_EDID_H
#define HDSHM_EDID_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define EHD_MODE_720P50   (1U << 0)
#define EHD_MODE_1080I50  (1U << 1)
#define EHD_MODE_1080I60  (1U << 2)
#define EHD_MODE_720P60   (1U << 3)
#define EHD_MODE_576P50   (1U << 4)
#define EHD_MODE_576I50   (1U << 5)
#define EHD_MODE_1080P50  (1U << 6)
#define EHD_MODE_1080P60  (1U << 7)
#define EHD_MODE_1080P24  (1U << 8)

/* Real HDMI modes produced by unaltered karte.bin (hdctrld + go7x8x_dspc).
 * 1080p50 and 1080p24 are intentionally excluded because karte.bin forces them to 1080i50. */
#define EHD_CARD_SUPPORTED_MODES \
    (EHD_MODE_720P50 | EHD_MODE_1080I50 | EHD_MODE_1080I60 | \
     EHD_MODE_720P60 | EHD_MODE_576P50  | EHD_MODE_576I50)

#define EHD_EDID_CACHE_PATH "/run/ehd.edid"

struct ehd_edid_info {
    int      hpd;               /* 1 if SiI9030 reports Hot-Plug Detect */
    int      edid_ok;           /* 1 if checksum-verified EDID block 0 was parsed */
    uint32_t tv_modes;          /* EHD_MODE_* bitmask offered by connected TV */
    uint32_t card_modes;        /* EHD_CARD_SUPPORTED_MODES */
    uint32_t usable_modes;      /* edid_ok ? (card_modes & tv_modes) : card_modes */
    char     manufacturer[8];   /* 3-letter PNP ID (e.g. "AOC") */
    char     monitor_name[32];  /* ASCII monitor name from descriptor 0xFC */
    uint8_t  raw[256];          /* Raw EDID block 0 (+ optional CEA-861 block 1) */
    int      raw_len;           /* 0, 128, or 256 */
};

/* Parse 128- or 256-byte raw EDID buffer into info (does not touch hardware).
 * Returns 0 on valid EDID block 0, <0 on invalid header/checksum. */
int ehd_edid_parse_bytes(const uint8_t *raw, size_t len, struct ehd_edid_info *out);

/* Read SiI9030 HPD + EDID via PCI BAR1 PVCI I2C controller (skips on mock BAR1).
 * Always acquires exclusive PVCI-I2C lock (<lockfile>.i2c).
 * If caller_holds_bar1_ex==0, also acquires refcounted shared BAR1 lock internally;
 * if caller_holds_bar1_ex!=0 (e.g. ehd-ctl boot before releasing LOCK_EX), uses
 * the caller's existing exclusive BAR1 lock without re-locking.
 * Returns 0 if hardware query completed (check out->edid_ok for valid EDID), <0 on PCI/lock error. */
int ehd_edid_read_bar1_locked(struct ehd_edid_info *out, int caller_holds_bar1_ex);
int ehd_edid_read_bar1(struct ehd_edid_info *out);

/* Format a mode bitmask as comma-separated names (e.g. "720p50,1080i50,576p50"). */
void ehd_edid_format_modes(uint32_t mask, char *buf, size_t buf_sz);

/* Atomically write EDID summary to cache file (e.g. /run/ehd.edid). */
int ehd_edid_write_cache(const char *path, const struct ehd_edid_info *info);

/* Read cached EDID summary (e.g. /run/ehd.edid). Returns 0 on success, -1 if missing. */
int ehd_edid_read_cache(const char *path, struct ehd_edid_info *out);

#ifdef __cplusplus
}
#endif

#endif /* HDSHM_EDID_H */
