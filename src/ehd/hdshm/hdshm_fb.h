/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef HDSHM_FB_H
#define HDSHM_FB_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define EHD_PCI_VENDOR     0x1905U
#define EHD_PCI_DEVICE     0x8100U
#define EHD_BAR1_SIZE      0x08000000ULL
#define EHD_BAR1_MIN_MOCK  0x04000000ULL
#define EHD_BAR1_SEM_OFF   0x00080000ULL
#define EHD_BAR1_CC_OFF    0x00100000ULL
#define EHD_BAR1_DDR_BASE  0x02000000ULL
#define EHD_BAR1_IMG_OFF   0x02001000ULL
#define EHD_BAR1_SHM_OFF   0x03000000ULL
#define EHD_BAR1_FB_OFF    0x03600000ULL
#define EHD_FB_WIDTH       720U
#define EHD_FB_HEIGHT      576U
#define EHD_FB_BPP         4U
#define EHD_FB_BYTES       (EHD_FB_WIDTH * EHD_FB_HEIGHT * EHD_FB_BPP)
#define EHD_FB_MAP_LEN     ((EHD_FB_BYTES + 4095U) & ~4095U)

/* Find eHD PCI device (1905:8100), verify no kernel driver, return BDF and BAR1 address. */
int hdshm_pci_find_ehd(char *bdf_out, size_t bdf_sz, uint32_t *bar1_out, int *mem_enabled_out);

/* Fast check whether the eHD PCI device (or mock BAR1 file) is currently accessible. */
int hdshm_pci_present(void);

/* Open eHD BAR1 resource1 (by PCI ID 1905:8100) or HDSHM_BAR1_FILE mock. */
int hdshm_pci_open_bar1(char *dev_out, size_t dev_out_sz, size_t *bar_size_out, int *is_mock_out);

/* Return 1 if SHM root is mapped and reports HDSHM_MAGIC + booted=1. */
int hdshm_root_valid(void);

/* Aligned 32-bit volatile MMIO transfers (avoids x86_64 glibc SSE/64-bit memcpy/memset on BAR1). */
void hdshm_bar_write32(volatile void *dst, const void *src, size_t bytes);
void hdshm_bar_read32(void *dst, const volatile void *src, size_t bytes);
void hdshm_bar_zero32(volatile void *dst, size_t bytes);

/* Map the 720x576x32 ARGB OSD framebuffer directly from BAR1+0x3600000. */
void *hdshm_map_fb(size_t *map_len_out);
void *hdshm_map_fb_ro(size_t *map_len_out);
void hdshm_unmap_fb(void *ptr, size_t map_len);

/* Shared reset stage timeouts (ms): single source of truth for ehd-ctl and plugin watchdog. */
#define EHD_T_PLAYER_OFF_MS     3500
#define EHD_T_PLAYER_ON_MS      9000
#define EHD_T_PLAYER_PROBE_MS   3000
#define EHD_T_MAXBOOT_MS        38000
#define EHD_T_UBOOT_CCB_MS      10000
#define EHD_T_UBOOT_PCI_MS      12000
#define EHD_T_FW_UPLOAD_MS      5000
#define EHD_T_CCB_PULSE_WAIT_MS 2100
#define EHD_T_POST_PCI_CHECK_MS 3000
#define EHD_T_POST_PCI_CCB_MS   2100
#define EHD_T_SYSFS_RESET_MS    700
#define EHD_T_PM_RESET_MS       500
#define EHD_T_SBR_RESET_MS      1400
#define EHD_T_RESCAN_RESET_MS   5600
#define EHD_T_RESET_MARGIN_MS   5000

#define EHD_T_POST_PCI_BOOT_MS(b) \
    (EHD_T_POST_PCI_CHECK_MS + EHD_T_POST_PCI_CCB_MS + EHD_T_UBOOT_PCI_MS + EHD_T_FW_UPLOAD_MS + (b))
#define EHD_STAGE_PLAYER_MAX_MS \
    (EHD_T_PLAYER_OFF_MS + EHD_T_PLAYER_ON_MS + EHD_T_PLAYER_PROBE_MS + 1000)
#define EHD_STAGE_CCB_MAX_MS(b) \
    (EHD_T_CCB_PULSE_WAIT_MS + EHD_T_UBOOT_CCB_MS + EHD_T_FW_UPLOAD_MS + (b))
#define EHD_STAGE_SYSFS_MAX_MS(b)  (EHD_T_SYSFS_RESET_MS  + EHD_T_POST_PCI_BOOT_MS(b))
#define EHD_STAGE_PM_MAX_MS(b)     (EHD_T_PM_RESET_MS     + EHD_T_POST_PCI_BOOT_MS(b))
#define EHD_STAGE_SBR_MAX_MS(b)    (EHD_T_SBR_RESET_MS    + EHD_T_POST_PCI_BOOT_MS(b))
#define EHD_STAGE_RESCAN_MAX_MS(b) (EHD_T_RESCAN_RESET_MS + EHD_T_POST_PCI_BOOT_MS(b))

#define EHD_RESET_FULL_MAX_MS \
    (EHD_STAGE_CCB_MAX_MS(EHD_T_MAXBOOT_MS) + EHD_STAGE_SYSFS_MAX_MS(EHD_T_MAXBOOT_MS) + \
     EHD_STAGE_PM_MAX_MS(EHD_T_MAXBOOT_MS)  + EHD_STAGE_SBR_MAX_MS(EHD_T_MAXBOOT_MS) + \
     EHD_STAGE_RESCAN_MAX_MS(EHD_T_MAXBOOT_MS) + EHD_T_RESET_MARGIN_MS)
#define EHD_RESET_AUTO_MAX_MS (EHD_STAGE_PLAYER_MAX_MS + EHD_RESET_FULL_MAX_MS)

/* Compute total reset timeout (ms) from the exact sum of the requested stage(s). */
int ehd_reset_timeout_ms(const char *stage);

/* Shared/exclusive BAR1 mapping coordination between VDR plugin and ehd-ctl reset.
 * Reference-counted per process so nested helpers (e.g. EDID/FB mapping) never
 * drop the outer BAR1 shared lock. Hardware resets call hdshm_bar1_reset_lock_acquire()
 * to refuse resetting PCI/BAR1 while any client (in-process or external) still holds mappings.
 */
int hdshm_bar1_use_lock(int acquire);
int hdshm_bar1_use_refcount(void);
int hdshm_bar1_reset_lock_acquire(int *fd_out);
void hdshm_bar1_reset_lock_release(int fd);

/* Single Card Owner coordination ("EIN BESITZER DER KARTE"):
 * - While VDR runs (holding VDR_LOCK_FILE or the exclusive card owner lock),
 *   ONLY VDR may reset, reload, switch, blank/unblank, stop, or read I2C/EDID.
 * - VDR passes its held owner lock FD to its own Stage-3 child via EHD_OWNER_FD
 *   (verified by inode + OFD lock identity) while BAR1 mappings are fully unmapped.
 */
int hdshm_card_owner_acquire(int *fd_out);
void hdshm_card_owner_release(int fd);
int hdshm_card_owner_verify_handoff(int *fd_out);
int hdshm_vdr_is_running(void);

/* Exclusive PVCI-I2C / SiI9030 MDDC lock (<lockfile>.i2c). */
int hdshm_i2c_lock_acquire(int *fd_out, int timeout_ms);
void hdshm_i2c_lock_release(int fd);

#ifdef __cplusplus
}
#endif

#endif
