/* SPDX-License-Identifier: GPL-2.0-only
 * Complete key tables for ReelBox Avantgarde II:
 *   - All 56 IR codes (work/netboot/tuner378/menu/reelkeys.inc)
 *   - All 13 frontpanel 0xf1 buttons (ReelBoxNG frontpanel.h / rb_control.c)
 *
 * Each entry carries its LIRC symbol name (matched by etc/vdr/remote.conf)
 * and whether held-key repeat frames are forwarded to VDR.
 * No special handling for mechanically sticky keys.
 */
#ifndef AVGPANEL_REEL_KEYS_H
#define AVGPANEL_REEL_KEYS_H

#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint8_t code;
    const char *lirc_name;
    const char *vdr_key;
    int repeatable;
} reel_ir_key_t;

typedef struct {
    uint16_t mask;
    const char *lirc_name;
    const char *vdr_key;
    int repeatable;
} reel_fp_key_t;

static const reel_ir_key_t REEL_IR_KEYS[] = {
    { 0x00, "KEY_0",           "0",          0 },
    { 0x01, "KEY_1",           "1",          0 },
    { 0x02, "KEY_2",           "2",          0 },
    { 0x03, "KEY_3",           "3",          0 },
    { 0x04, "KEY_4",           "4",          0 },
    { 0x05, "KEY_5",           "5",          0 },
    { 0x06, "KEY_6",           "6",          0 },
    { 0x07, "KEY_7",           "7",          0 },
    { 0x08, "KEY_8",           "8",          0 },
    { 0x09, "KEY_9",           "9",          0 },
    { 0x0a, "KEY_VOLUMEDOWN",  "Volume-",    1 },
    { 0x0b, "KEY_VOLUMEUP",    "Volume+",    1 },
    { 0x0c, "KEY_MUTE",        "Mute",       0 },
    { 0x0d, "KEY_CHANNELDOWN", "Channel-",   1 },
    { 0x0e, "KEY_CHANNELUP",   "Channel+",   1 },
    { 0x0f, "KEY_POWER",       "Power",      0 },
    { 0x20, "KEY_MENU",        "Menu",       0 },
    { 0x21, "KEY_UP",          "Up",         1 },
    { 0x22, "KEY_DOWN",        "Down",       1 },
    { 0x23, "KEY_LEFT",        "Left",       1 },
    { 0x24, "KEY_RIGHT",       "Right",      1 },
    { 0x25, "KEY_OK",          "Ok",         0 },
    { 0x26, "KEY_EXIT",        "Back",       0 },
    { 0x30, "KEY_REWIND",      "FastRew",    1 },
    { 0x31, "KEY_PLAY",        "Play",       0 },
    { 0x32, "KEY_PAUSE",       "Pause",      0 },
    { 0x33, "KEY_FORWARD",     "FastFwd",    1 },
    { 0x34, "KEY_STOP",        "Stop",       0 },
    { 0x35, "KEY_RECORD",      "Record",     0 },
    { 0x36, "KEY_EJECTCD",     "User1",      0 },
    { 0x40, "KEY_RED",         "Red",        0 },
    { 0x41, "KEY_GREEN",       "Green",      0 },
    { 0x42, "KEY_YELLOW",      "Yellow",     0 },
    { 0x43, "KEY_BLUE",        "Blue",       0 },
    { 0x46, "KEY_EPG",         "Schedule",   0 },
    { 0x47, "KEY_MEDIA",       "User2",      0 },
    { 0x48, "KEY_AUDIO",       "Audio",      0 },
    { 0x49, "KEY_QUESTION",    "User6",      0 },
    { 0x4a, "KEY_FAVORITES",   "User9",      0 },
    { 0x4b, "KEY_SUBTITLE",    "Subtitles",  0 },
    { 0x4c, "KEY_RADIO",       "User4",      0 },
    { 0x50, "KEY_SAT",         "Channels",   0 },
    { 0x51, "KEY_TV",          "User0",      0 },
    { 0x52, "KEY_DVD",         "Commands",   0 },
    { 0x53, "KEY_PVR",         "Recordings", 0 },
    { 0x54, "KEY_VENDOR",      "User5",      0 },
    { 0x55, "KEY_RIGHTBRACE",  "Next",       1 },
    { 0x56, "KEY_LEFTBRACE",   "Audio",      0 },
    { 0x57, "KEY_SETUP",       "Setup",      0 },
    { 0x58, "KEY_MODE",        "User7",      0 },
    { 0x59, "KEY_TEXT",        "User8",      0 },
    { 0x5a, "KEY_INFO",        "Info",       0 },
    { 0x5b, "KEY_TIME",        "Timers",     0 },
    { 0x5c, "KEY_WWW",         "User3",      0 },
    { 0x60, "KEY_POWER_OFF",   "Power",      0 },
    { 0x62, "KEY_GO_STANDBY",  "Power",      0 },
};

#define REEL_IR_KEY_COUNT (sizeof(REEL_IR_KEYS) / sizeof(REEL_IR_KEYS[0]))

/* Frontpanel button masks (0x5a 0xf1 <hi> <lo> <b4> <b5>, mask = (b2<<8)|b3).
 * Source: ReelBoxNG src-reelvdr/utils/reelbox-control/{frontpanel.h,rb_control.c}.
 */
static const reel_fp_key_t REEL_FP_KEYS[] = {
    { 0x0008, "KEY_POWER",    "Power",   0 }, /* BT0: Standby */
    { 0x0002, "KEY_OK",       "Ok",      0 }, /* BT1: Ok / Red */
    { 0x0200, "KEY_UP",       "Up",      1 }, /* BT2: Up / Green */
    { 0x0020, "KEY_DOWN",     "Down",    1 }, /* BT3: Down / Yellow */
    { 0x0400, "KEY_EXIT",     "Back",    0 }, /* BT4: Back / Blue */
    { 0x0001, "KEY_EJECTCD",  "User1",   0 }, /* BT5: Eject */
    { 0x0004, "KEY_PLAY",     "Play",    0 }, /* BT6: Play */
    { 0x0080, "KEY_PAUSE",    "Pause",   0 }, /* BT7: Pause */
    { 0x0800, "KEY_STOP",     "Stop",    0 }, /* BT8: Stop */
    { 0x0040, "KEY_REWIND",   "FastRew", 1 }, /* BT9: Rev */
    { 0x0010, "KEY_FORWARD",  "FastFwd", 1 }, /* BT10: Fwd */
    { 0x0100, "KEY_RECORD",   "Record",  0 }, /* BT11: Rec */
    { 0x1000, "KEY_MENU",     "Menu",    0 }, /* BT12: Menu */
};

#define REEL_FP_KEY_COUNT (sizeof(REEL_FP_KEYS) / sizeof(REEL_FP_KEYS[0]))

static inline const reel_ir_key_t *reel_find_ir_key(uint8_t code)
{
    for (size_t i = 0; i < REEL_IR_KEY_COUNT; i++) {
        if (REEL_IR_KEYS[i].code == code)
            return &REEL_IR_KEYS[i];
    }
    return NULL;
}

static inline const reel_fp_key_t *reel_find_fp_key(uint16_t mask)
{
    for (size_t i = 0; i < REEL_FP_KEY_COUNT; i++) {
        if (REEL_FP_KEYS[i].mask == mask)
            return &REEL_FP_KEYS[i];
    }
    return NULL;
}

#endif /* AVGPANEL_REEL_KEYS_H */
