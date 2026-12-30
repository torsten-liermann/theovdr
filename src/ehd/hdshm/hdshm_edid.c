/* SPDX-License-Identifier: GPL-2.0-only
 * Read and parse HDMI TV EDID via Micronas DeCypher 8100 PVCI I2C
 * (BAR1 + 0x00300100) and SiI9030/9253 MDDC master (7-bit I2C addr 0x39).
 */
#define _GNU_SOURCE
#include "hdshm_edid.h"
#include "hdshm_fb.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#define EHD_BAR1_I2C_PAGE_OFF 0x00300000ULL
#define EHD_I2C_REG_OFF       0x100U

#define PVCI_ADR 0
#define PVCI_DAT 1
#define PVCI_CON 2
#define PVCI_STA 3

#define CON_AA    0x80U
#define CON_ENSIO 0x40U
#define CON_STA   0x20U
#define CON_STO   0x10U
#define CON_SI    0x08U

#define SI9030_ADDR7 0x39U

static inline uint8_t pvci_rd(volatile uint8_t *base, int reg)
{
    return base[reg * 4];
}

static inline void pvci_wr(volatile uint8_t *base, int reg, uint8_t val)
{
    base[reg * 4] = val;
    __sync_synchronize();
}

static int pvci_wait_si(volatile uint8_t *base)
{
    for (int i = 0; i < 2000; i++) {
        if (pvci_rd(base, PVCI_CON) & CON_SI)
            return 0;
        usleep(50);
    }
    return -1;
}

static void pvci_stop(volatile uint8_t *base)
{
    uint8_t con = pvci_rd(base, PVCI_CON);
    pvci_wr(base, PVCI_CON, (uint8_t)((con | CON_STO) & ~(CON_STA | CON_SI)));
    for (int i = 0; i < 200; i++) {
        if ((pvci_rd(base, PVCI_CON) & CON_STO) == 0 && pvci_rd(base, PVCI_STA) == 0xF8U)
            break;
        usleep(50);
    }
}

static int pvci_start(volatile uint8_t *base)
{
    uint8_t con = pvci_rd(base, PVCI_CON);
    pvci_wr(base, PVCI_CON, (uint8_t)((con | CON_STA) & ~(CON_STO | CON_SI)));
    if (pvci_wait_si(base) != 0)
        return -1;
    uint8_t st = pvci_rd(base, PVCI_STA);
    return (st == 0x08U || st == 0x10U) ? 0 : -(int)st;
}

static int pvci_tx(volatile uint8_t *base, uint8_t byte)
{
    pvci_wr(base, PVCI_DAT, byte);
    uint8_t con = pvci_rd(base, PVCI_CON);
    pvci_wr(base, PVCI_CON, (uint8_t)(con & ~(CON_STA | CON_STO | CON_SI)));
    if (pvci_wait_si(base) != 0)
        return -1;
    uint8_t st = pvci_rd(base, PVCI_STA);
    return (st == 0x18U || st == 0x28U || st == 0x40U) ? 0 : -(int)st;
}

static int pvci_rx(volatile uint8_t *base, int ack, uint8_t *out)
{
    uint8_t con = pvci_rd(base, PVCI_CON) & (uint8_t)~(CON_STA | CON_STO | CON_SI | CON_AA);
    if (ack)
        con |= CON_AA;
    pvci_wr(base, PVCI_CON, con);
    if (pvci_wait_si(base) != 0)
        return -1;
    uint8_t st = pvci_rd(base, PVCI_STA);
    *out = pvci_rd(base, PVCI_DAT);
    return (st == 0x50U || st == 0x58U) ? 0 : -(int)st;
}

static int si_wait_idle(volatile uint8_t *i2c)
{
    for (int t = 0; t < 40; t++) {
        if (pvci_rd(i2c, PVCI_STA) == 0xF8U)
            return 0;
        usleep(1000);
    }
    return -1;
}

static int si_read_reg(volatile uint8_t *i2c, uint8_t addr7, uint8_t reg, uint8_t *out)
{
    if (si_wait_idle(i2c) != 0)
        return -100;
    int rc;
    if ((rc = pvci_start(i2c)) != 0) { pvci_stop(i2c); return rc; }
    if ((rc = pvci_tx(i2c, (uint8_t)(addr7 << 1))) != 0) { pvci_stop(i2c); return rc; }
    if ((rc = pvci_tx(i2c, reg)) != 0) { pvci_stop(i2c); return rc; }
    if ((rc = pvci_start(i2c)) != 0) { pvci_stop(i2c); return rc; }
    if ((rc = pvci_tx(i2c, (uint8_t)((addr7 << 1) | 1U))) != 0) { pvci_stop(i2c); return rc; }
    rc = pvci_rx(i2c, 0, out);
    pvci_stop(i2c);
    return rc;
}

static int si_write_reg(volatile uint8_t *i2c, uint8_t addr7, uint8_t reg, uint8_t val)
{
    if (si_wait_idle(i2c) != 0)
        return -100;
    int rc;
    if ((rc = pvci_start(i2c)) != 0) { pvci_stop(i2c); return rc; }
    if ((rc = pvci_tx(i2c, (uint8_t)(addr7 << 1))) != 0) { pvci_stop(i2c); return rc; }
    if ((rc = pvci_tx(i2c, reg)) != 0) { pvci_stop(i2c); return rc; }
    if ((rc = pvci_tx(i2c, val)) != 0) { pvci_stop(i2c); return rc; }
    pvci_stop(i2c);
    return 0;
}

static int si_read_edid_block(volatile uint8_t *i2c, uint8_t seg, uint8_t offset, uint8_t *buf, int len)
{
    if (si_write_reg(i2c, SI9030_ADDR7, 0xF3U, 0x0FU) != 0) return -1; /* ABORT */
    usleep(3000);
    if (si_write_reg(i2c, SI9030_ADDR7, 0xF3U, 0x09U) != 0) return -2; /* CLEAR FIFO */
    usleep(1000);

    int done = 0;
    while (done < len) {
        int chunk = len - done;
        if (chunk > 16) chunk = 16;
        uint8_t off = (uint8_t)(offset + done);
        if (si_write_reg(i2c, SI9030_ADDR7, 0xF3U, 0x09U) != 0) return -3;
        if (si_write_reg(i2c, SI9030_ADDR7, 0xECU, 0x00U) != 0) return -4;
        if (si_write_reg(i2c, SI9030_ADDR7, 0xEDU, 0xA0U) != 0) return -5;
        if (si_write_reg(i2c, SI9030_ADDR7, 0xEEU, seg)   != 0) return -6;
        if (si_write_reg(i2c, SI9030_ADDR7, 0xEFU, off)   != 0) return -7;
        if (si_write_reg(i2c, SI9030_ADDR7, 0xF0U, (uint8_t)chunk) != 0) return -8;
        if (si_write_reg(i2c, SI9030_ADDR7, 0xF1U, 0x00U) != 0) return -9;
        uint8_t cmd = (seg > 0) ? 0x04U : 0x02U;
        if (si_write_reg(i2c, SI9030_ADDR7, 0xF3U, cmd) != 0) return -10;

        int ok = 0;
        for (int tries = 0; tries < 200; tries++) {
            uint8_t st = 0;
            if (si_read_reg(i2c, SI9030_ADDR7, 0xF2U, &st) != 0) return -11;
            if ((st & 0x10U) == 0) {
                /* Note: SiI9030/9253 sets status bit 3 on normal last-byte NACK of
                 * Sequential Read (cmd 0x02); rely on IN_PROG==0 + EDID header/checksum. */
                ok = 1;
                break;
            }
            usleep(1000);
        }
        if (!ok) return -12;

        for (int j = 0; j < chunk; j++) {
            if (si_read_reg(i2c, SI9030_ADDR7, 0xF4U, &buf[done + j]) != 0)
                return -13;
        }
        done += chunk;
    }
    (void)si_write_reg(i2c, SI9030_ADDR7, 0xF3U, 0x09U);
    return 0;
}

static int edid_checksum_ok(const uint8_t *blk)
{
    uint8_t sum = 0;
    for (int i = 0; i < 128; i++)
        sum = (uint8_t)(sum + blk[i]);
    return sum == 0;
}

static uint32_t vic_to_mode(uint8_t vic)
{
    switch (vic) {
    case 4:  return EHD_MODE_720P60;
    case 5:  return EHD_MODE_1080I60;
    case 16: return EHD_MODE_1080P60;
    case 17:
    case 18: return EHD_MODE_576P50;
    case 19: return EHD_MODE_720P50;
    case 20: return EHD_MODE_1080I50;
    case 21:
    case 22: return EHD_MODE_576I50;
    case 31: return EHD_MODE_1080P50;
    case 32: return EHD_MODE_1080P24;
    default: return 0U;
    }
}

static void parse_dtd(const uint8_t *d, uint32_t *modes)
{
    uint16_t pclk_10k = (uint16_t)d[0] | ((uint16_t)d[1] << 8);
    if (pclk_10k == 0)
        return;
    int h_act = (int)d[2] | (((int)(d[4] >> 4) & 0x0F) << 8);
    int h_blk = (int)d[3] | (((int)(d[4] & 0x0F)) << 8);
    int v_act = (int)d[5] | (((int)(d[7] >> 4) & 0x0F) << 8);
    int v_blk = (int)d[6] | (((int)(d[7] & 0x0F)) << 8);
    int interlace = (d[17] & 0x80U) ? 1 : 0;
    int h_tot = h_act + h_blk;
    int v_tot = v_act + v_blk;
    if (h_tot <= 0 || v_tot <= 0)
        return;
    double hz = ((double)pclk_10k * 10000.0) / ((double)h_tot * (double)v_tot);
    int fps = (int)(hz + 0.5);
    if (interlace)
        v_act *= 2;

    if (h_act == 1280 && v_act == 720 && !interlace) {
        if (fps >= 48 && fps <= 52) *modes |= EHD_MODE_720P50;
        else if (fps >= 58 && fps <= 62) *modes |= EHD_MODE_720P60;
    } else if (h_act == 1920 && v_act == 1080) {
        if (interlace) {
            if (fps >= 48 && fps <= 52) *modes |= EHD_MODE_1080I50;
            else if (fps >= 58 && fps <= 62) *modes |= EHD_MODE_1080I60;
        } else {
            if (fps >= 48 && fps <= 52) *modes |= EHD_MODE_1080P50;
            else if (fps >= 58 && fps <= 62) *modes |= EHD_MODE_1080P60;
            else if (fps >= 23 && fps <= 25) *modes |= EHD_MODE_1080P24;
        }
    } else if (h_act == 720 && v_act == 576) {
        if (fps >= 48 && fps <= 52)
            *modes |= interlace ? EHD_MODE_576I50 : EHD_MODE_576P50;
    }
}

int ehd_edid_parse_bytes(const uint8_t *raw, size_t len, struct ehd_edid_info *out)
{
    if (!out)
        return -1;
    memset(out, 0, sizeof(*out));
    out->card_modes = EHD_CARD_SUPPORTED_MODES;
    out->usable_modes = EHD_CARD_SUPPORTED_MODES;

    if (!raw || len < 128U)
        return -2;
    static const uint8_t hdr[8] = {0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00};
    if (memcmp(raw, hdr, 8) != 0 || !edid_checksum_ok(raw))
        return -3;

    size_t copy_len = (len >= 256U) ? 256U : 128U;
    memcpy(out->raw, raw, copy_len);
    out->raw_len = (int)copy_len;
    out->edid_ok = 1;

    uint16_t mfg = ((uint16_t)raw[8] << 8) | (uint16_t)raw[9];
    out->manufacturer[0] = (char)('@' + ((mfg >> 10) & 0x1FU));
    out->manufacturer[1] = (char)('@' + ((mfg >> 5) & 0x1FU));
    out->manufacturer[2] = (char)('@' + (mfg & 0x1FU));
    out->manufacturer[3] = '\0';

    uint32_t modes = 0;
    for (int i = 0; i < 4; i++) {
        const uint8_t *d = raw + 54 + i * 18;
        if (d[0] == 0 && d[1] == 0 && d[2] == 0 && d[3] == 0xFCU) {
            int k = 0;
            for (int j = 5; j < 18 && k < (int)sizeof(out->monitor_name) - 1; j++) {
                uint8_t c = d[j];
                if (c == '\n' || c == '\r' || c == '\0')
                    break;
                if (c >= 32 && c < 127)
                    out->monitor_name[k++] = (char)c;
            }
            while (k > 0 && out->monitor_name[k - 1] == ' ')
                k--;
            out->monitor_name[k] = '\0';
        } else {
            parse_dtd(d, &modes);
        }
    }

    if (len >= 256U && raw[126] >= 1U && raw[128] == 0x02U && edid_checksum_ok(raw + 128)) {
        const uint8_t *cea = raw + 128;
        int dtd_off = cea[2];
        if (dtd_off >= 4 && dtd_off <= 127) {
            int pos = 4;
            while (pos < dtd_off) {
                uint8_t tag = (cea[pos] >> 5) & 0x07U;
                int blen = cea[pos] & 0x1FU;
                pos++;
                if (pos + blen > dtd_off)
                    break;
                if (tag == 2) { /* Video Data Block */
                    for (int j = 0; j < blen; j++) {
                        uint8_t vic = cea[pos + j] & 0x7FU;
                        modes |= vic_to_mode(vic);
                    }
                }
                pos += blen;
            }
            for (int dp = dtd_off; dp + 18 <= 127; dp += 18) {
                parse_dtd(cea + dp, &modes);
            }
        }
    }

    out->tv_modes = modes;
    out->usable_modes = modes & out->card_modes;
    if (out->usable_modes == 0U)
        out->usable_modes = EHD_MODE_720P50; /* Safe fallback if EDID only had PC timings */
    return 0;
}

int ehd_edid_read_bar1_locked(struct ehd_edid_info *out, int caller_holds_bar1_ex)
{
    if (!out)
        return -1;
    memset(out, 0, sizeof(*out));
    out->card_modes = EHD_CARD_SUPPORTED_MODES;
    out->usable_modes = EHD_CARD_SUPPORTED_MODES;

    int i2c_fd = -1;
    if (hdshm_i2c_lock_acquire(&i2c_fd, 500) != 0)
        return -5;

    if (getenv("HDSHM_BAR1_FILE")) {
        hdshm_i2c_lock_release(i2c_fd);
        return 0; /* Mock mode: no physical SiI9030/I2C hardware */
    }

    if (!caller_holds_bar1_ex) {
        if (hdshm_bar1_use_lock(1) != 0) {
            hdshm_i2c_lock_release(i2c_fd);
            return -2;
        }
    }

    int is_mock = 0;
    size_t bar_sz = 0;
    int fd = hdshm_pci_open_bar1(NULL, 0, &bar_sz, &is_mock);
    if (fd < 0 || is_mock || bar_sz < EHD_BAR1_SIZE) {
        if (fd >= 0) close(fd);
        if (!caller_holds_bar1_ex)
            (void)hdshm_bar1_use_lock(0);
        hdshm_i2c_lock_release(i2c_fd);
        return -3;
    }

    volatile uint8_t *page = (volatile uint8_t *)mmap(
        NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)EHD_BAR1_I2C_PAGE_OFF);
    if (page == MAP_FAILED) {
        close(fd);
        if (!caller_holds_bar1_ex)
            (void)hdshm_bar1_use_lock(0);
        hdshm_i2c_lock_release(i2c_fd);
        return -4;
    }

    volatile uint8_t *i2c = page + EHD_I2C_REG_OFF;
    uint8_t stat = 0;
    if (si_read_reg(i2c, SI9030_ADDR7, 0x09U, &stat) == 0) {
        out->hpd = (stat & 0x02U) ? 1 : 0;
        if (out->hpd) {
            uint8_t raw[256];
            memset(raw, 0, sizeof(raw));
            if (si_read_edid_block(i2c, 0, 0, raw, 128) == 0) {
                size_t got = 128U;
                if (raw[126] >= 1U && si_read_edid_block(i2c, 0, 128, raw + 128, 128) == 0)
                    got = 256U;
                int saved_hpd = out->hpd;
                (void)ehd_edid_parse_bytes(raw, got, out);
                out->hpd = saved_hpd;
            }
        }
    }

    munmap((void *)page, 4096);
    close(fd);
    if (!caller_holds_bar1_ex)
        (void)hdshm_bar1_use_lock(0);
    hdshm_i2c_lock_release(i2c_fd);
    return 0;
}

int ehd_edid_read_bar1(struct ehd_edid_info *out)
{
    return ehd_edid_read_bar1_locked(out, 0);
}

void ehd_edid_format_modes(uint32_t mask, char *buf, size_t buf_sz)
{
    if (!buf || buf_sz == 0)
        return;
    static const struct { uint32_t bit; const char *name; } tab[] = {
        { EHD_MODE_720P50,  "720p50"  },
        { EHD_MODE_1080I50, "1080i50" },
        { EHD_MODE_1080I60, "1080i60" },
        { EHD_MODE_720P60,  "720p60"  },
        { EHD_MODE_576P50,  "576p50"  },
        { EHD_MODE_576I50,  "576i50"  },
        { EHD_MODE_1080P50, "1080p50" },
        { EHD_MODE_1080P60, "1080p60" },
        { EHD_MODE_1080P24, "1080p24" },
    };
    buf[0] = '\0';
    size_t pos = 0;
    for (size_t i = 0; i < sizeof(tab) / sizeof(tab[0]); i++) {
        if ((mask & tab[i].bit) == 0)
            continue;
        int n = snprintf(buf + pos, buf_sz - pos, "%s%s", pos ? "," : "", tab[i].name);
        if (n < 0 || (size_t)n >= buf_sz - pos)
            break;
        pos += (size_t)n;
    }
    if (pos == 0)
        snprintf(buf, buf_sz, "none");
}

int ehd_edid_write_cache(const char *path, const struct ehd_edid_info *info)
{
    if (!path || !info)
        return -1;
    char tmp[512];
    snprintf(tmp, sizeof(tmp), "%s.tmp.%d", path, (int)getpid());
    FILE *fp = fopen(tmp, "w");
    if (!fp)
        return -1;
    char tv_s[128], card_s[128], use_s[128];
    ehd_edid_format_modes(info->tv_modes, tv_s, sizeof(tv_s));
    ehd_edid_format_modes(info->card_modes, card_s, sizeof(card_s));
    ehd_edid_format_modes(info->usable_modes, use_s, sizeof(use_s));
    fprintf(fp,
            "edid_ok=%d\n"
            "hpd=%d\n"
            "manufacturer=%s\n"
            "monitor=%s\n"
            "tv_mask=0x%x\n"
            "card_mask=0x%x\n"
            "usable_mask=0x%x\n"
            "tv_modes=%s\n"
            "card_modes=%s\n"
            "usable_modes=%s\n",
            info->edid_ok, info->hpd,
            info->manufacturer, info->monitor_name,
            info->tv_modes, info->card_modes, info->usable_modes,
            tv_s, card_s, use_s);
    int rc = fclose(fp);
    if (rc != 0 || rename(tmp, path) != 0) {
        unlink(tmp);
        return -1;
    }
    return 0;
}

int ehd_edid_read_cache(const char *path, struct ehd_edid_info *out)
{
    if (!path || !out)
        return -1;
    memset(out, 0, sizeof(*out));
    out->card_modes = EHD_CARD_SUPPORTED_MODES;
    out->usable_modes = EHD_CARD_SUPPORTED_MODES;
    FILE *fp = fopen(path, "r");
    if (!fp)
        return -1;
    char line[256];
    while (fgets(line, sizeof(line), fp)) {
        size_t l = strlen(line);
        while (l > 0 && (line[l - 1] == '\n' || line[l - 1] == '\r'))
            line[--l] = '\0';
        char *eq = strchr(line, '=');
        if (!eq)
            continue;
        *eq = '\0';
        const char *k = line;
        const char *v = eq + 1;
        if (strcmp(k, "edid_ok") == 0) out->edid_ok = atoi(v) ? 1 : 0;
        else if (strcmp(k, "hpd") == 0) out->hpd = atoi(v) ? 1 : 0;
        else if (strcmp(k, "manufacturer") == 0) snprintf(out->manufacturer, sizeof(out->manufacturer), "%s", v);
        else if (strcmp(k, "monitor") == 0) snprintf(out->monitor_name, sizeof(out->monitor_name), "%s", v);
        else if (strcmp(k, "tv_mask") == 0) out->tv_modes = (uint32_t)strtoul(v, NULL, 0);
        else if (strcmp(k, "card_mask") == 0) out->card_modes = (uint32_t)strtoul(v, NULL, 0);
        else if (strcmp(k, "usable_mask") == 0) out->usable_modes = (uint32_t)strtoul(v, NULL, 0);
    }
    fclose(fp);
    if (out->card_modes == 0U)
        out->card_modes = EHD_CARD_SUPPORTED_MODES;
    if (out->usable_modes == 0U)
        out->usable_modes = out->edid_ok ? (out->tv_modes & out->card_modes) : out->card_modes;
    if (out->usable_modes == 0U)
        out->usable_modes = EHD_MODE_720P50;
    return 0;
}
