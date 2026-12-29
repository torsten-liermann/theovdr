/* SPDX-License-Identifier: GPL-2.0-only
 * Decoder for ReelBox AVG II IR (XMP-1 + rstep, 0x5a 0xf2) and
 * frontpanel button frames (0x5a 0xf1).
 *
 * Repeat semantics:
 *   - Initial press emits repeat_count = 0.
 *   - Held repeatable keys emit repeat_count = 1, 2, ... for each consecutive
 *     frame within 450 ms; VDR's cLircUsrRemote handles RcRepeatDelay,
 *     RcRepeatDelta, k_Repeat, and k_Release (after 250 ms or on next key).
 *   - Non-repeatable keys (Power, Ok, Menu, Record, digits, colors, ...)
 *     suppress repeat frames so holding them never triggers duplicate actions.
 *   - No special handling for mechanically sticky keys.
 */
#ifndef AVGPANEL_KEY_DECODE_H
#define AVGPANEL_KEY_DECODE_H

#include <stdint.h>
#include <string.h>
#include "reel_keys.h"

#define KEY_SRC_NONE 0
#define KEY_SRC_IR   1
#define KEY_SRC_FP   2

#define IR_XMP_PREAMBLE_MS   300
#define KEY_REPEAT_WINDOW_MS 450
#define KEY_DEBOUNCE_MS       70

typedef void (*key_emit_fn)(void *ctx, const char *lirc_name, const char *vdr_key,
                            unsigned repeat_count, int source, long ts_ms);

struct key_decoder {
    long vendor_until;
    int last_source;
    uint16_t last_code;
    long last_press_ms;
    long latest_frame_ms;
    unsigned repeat_count;

    unsigned ir_frames;
    unsigned fp_frames;
    unsigned xmp_preambles;
    unsigned rstep_frames;
    unsigned accepted;
    unsigned repeats_sent;
    unsigned ignored;
};

static inline void key_decoder_init(struct key_decoder *d)
{
    memset(d, 0, sizeof(*d));
}

static inline void key_emit_checked(struct key_decoder *d, int source, uint16_t code,
                                    const char *lirc_name, const char *vdr_key,
                                    int repeatable, int is_repeat, long t,
                                    key_emit_fn emit, void *ctx)
{
    if (!is_repeat) {
        if (d->last_source == source && d->last_code == code &&
            d->last_press_ms > 0 && (t - d->last_press_ms) < KEY_DEBOUNCE_MS) {
            d->ignored++;
            return;
        }
        d->last_source = source;
        d->last_code = code;
        d->last_press_ms = t;
        d->latest_frame_ms = t;
        d->repeat_count = 0;
        d->accepted++;
        if (emit)
            emit(ctx, lirc_name, vdr_key, 0, source, t);
        return;
    }

    /* Repeat frame: reject orphans or gaps > 450 ms */
    if (d->last_source != source || d->last_code != code ||
        (t - d->latest_frame_ms) > KEY_REPEAT_WINDOW_MS) {
        d->ignored++;
        return;
    }
    d->latest_frame_ms = t;
    if (!repeatable) {
        d->ignored++;
        return;
    }
    if (d->repeat_count < 0xffffU)
        d->repeat_count++;
    d->repeats_sent++;
    if (emit)
        emit(ctx, lirc_name, vdr_key, d->repeat_count, source, t);
}

static inline void key_decoder_feed(struct key_decoder *d, const uint8_t b[6], long t,
                                    key_emit_fn emit, void *ctx)
{
    if (b[0] != 0x5a)
        return;

    /* Frontpanel button report: 0x5a 0xf1 <hi> <lo> <b4> <b5> */
    if (b[1] == 0xf1) {
        d->fp_frames++;
        uint16_t mask = (uint16_t)(((unsigned)b[2] << 8) | b[3]);
        if (mask == 0) {
            /* Frontpanel button released */
            if (d->last_source == KEY_SRC_FP) {
                d->last_source = KEY_SRC_NONE;
                d->last_code = 0;
            }
            return;
        }
        const reel_fp_key_t *fk = reel_find_fp_key(mask);
        if (!fk) {
            d->ignored++;
            return;
        }
        int is_repeat = (d->last_source == KEY_SRC_FP &&
                         d->last_code == mask &&
                         (t - d->latest_frame_ms) <= KEY_REPEAT_WINDOW_MS);
        key_emit_checked(d, KEY_SRC_FP, mask, fk->lirc_name, fk->vdr_key,
                         fk->repeatable, is_repeat, t, emit, ctx);
        return;
    }

    /* IR report: 0x5a 0xf2 ... */
    if (b[1] != 0xf2)
        return;
    d->ir_frames++;

    /* XMP-1 vendor preamble */
    if (b[4] == 0x44 && b[5] == 0x28) {
        unsigned mode = ((unsigned)b[2] << 8) | b[3];
        if (mode == 0x1d1f || mode == 0x1a4f) {
            d->vendor_until = t + IR_XMP_PREAMBLE_MS;
            d->xmp_preambles++;
        } else {
            /* Foreign remote mode (TV/DVD/REEL): ignore following data frame */
            d->vendor_until = 0;
        }
        return;
    }

    uint8_t code;
    int is_repeat;
    if (b[2] == 0x00 && (b[3] & 0x7f) == 0x59 && !(b[4] & 0x7e)) {
        /* rstep / Ruwido protocol */
        d->rstep_frames++;
        d->vendor_until = 0;
        code = b[5];
        is_repeat = (b[4] & 1) != 0;
    } else {
        /* XMP-1 data frame */
        int valid = (d->vendor_until > 0 && t <= d->vendor_until);
        d->vendor_until = 0;
        if (!valid || b[5] != 0x00) {
            d->ignored++;
            return;
        }
        code = b[4];
        is_repeat = (b[3] & 0x80) != 0;
    }

    const reel_ir_key_t *ik = reel_find_ir_key(code);
    if (!ik) {
        d->ignored++;
        return;
    }
    key_emit_checked(d, KEY_SRC_IR, code, ik->lirc_name, ik->vdr_key,
                     ik->repeatable, is_repeat, t, emit, ctx);
}

#endif /* AVGPANEL_KEY_DECODE_H */
