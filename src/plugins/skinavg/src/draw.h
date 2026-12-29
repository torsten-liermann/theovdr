/* SPDX-License-Identifier: GPL-2.0-only
 * Cached anti-aliased primitives, procedural icons, UTF-8 text fitting,
 * Surface wrapper (32-bit cPixmap / 8-bit cBitmap fallback), and timing helpers.
 */
#pragma once

#include <vdr/font.h>
#include <vdr/osd.h>
#include <vdr/skins.h>

#include <cstdint>
#include <string>
#include <vector>

namespace skinavg {

/* Layout constants matching tvguide (720x576, A Signal) */
constexpr int OSD_W = 720;
constexpr int OSD_H = 576;
constexpr int MARGIN_X = 18;
constexpr int MARGIN_TOP = 14;
constexpr int MARGIN_BOTTOM = 12;
constexpr int HEADER_H = 32;
constexpr int FOOTER_H = 34;

enum class IconKind {
    Pulse,
    Lock,
    Radio,
    Folder,
    CutMarks,
    WarnError,
    Speaker,
    Mute,
    SignalBars,
    AudioStereo,
    AudioLeft,
    AudioRight,
    TimerHollow,
    TimerHalf,
    Play,
    Pause,
    FFwd,
    FRew,
    SFwd,
    SRew,
};

/* Precomputed anti-aliased rounded corners, dots and procedural icons (no image library). */
class cShapeCache {
    struct CornerMask {
        int radius;
        std::vector<unsigned char> cov;
    };
    struct CornerSet {
        int radius;
        tColor fg;
        tColor bg;
        cImage tl, tr, bl, br;
    };
    struct DotEntry {
        int rx, ry;
        tColor fg;
        tColor bg;
        cImage img;
    };
    struct IconEntry {
        IconKind kind;
        tColor fg;
        tColor bg;
        cImage img;
    };

    std::vector<CornerMask> masks_;
    std::vector<CornerSet> corners_;
    std::vector<DotEntry> dots_;
    std::vector<IconEntry> icons_;

    const CornerMask &GetMask(int radius);
    const CornerSet &GetCorners(int radius, tColor fg, tColor bg);
    const DotEntry &GetDot(int rx, int ry, tColor fg, tColor bg);
    const IconEntry &GetIcon(IconKind kind, tColor fg, tColor bg);

public:
    void Clear();

    void FillRoundedRect(cPixmap *pm, int x, int y, int w, int h, int radius, tColor fg, tColor bg);
    void DrawDot(cPixmap *pm, int cx, int cy, int rx, int ry, tColor fg, tColor bg);
    void DrawIcon(cPixmap *pm, IconKind kind, int x, int y, tColor fg, tColor bg);
    cSize IconSize(IconKind kind) const;
};

cShapeCache &Shapes();

/* Color blending helpers */
tColor ScaleAlpha(tColor c, int cov255);
tColor BlendOver(tColor fg, tColor bg);

/* Message colors for the 4 VDR message levels */
void MessageColors(eMessageType type, tColor &fg, tColor &bg, tColor &accent);
void DrawMessageBanner(cPixmap *pm, int x, int y, int w, int h, int radius,
                       eMessageType type, const std::string &text,
                       const cFont *font, tColor outerBg);

/* UTF-8-safe text fitting with "..." ellipsis */
std::string FitText(const std::string &text, int maxWidth, const cFont *font);

/* Time / date formatting helpers (German) */
std::string NowClock();
const char *GermanWeekday(time_t t);
std::string FormatShortDate(time_t t);      /* e.g. "Sa 26.12." */
std::string FormatDayDate(time_t t);        /* e.g. "Samstag, 26.12." */
std::string FormatTimeHM(time_t t);         /* e.g. "20:15" */
std::string FormatDurationMin(int seconds); /* e.g. "90 Min." or "1:30" */
std::string FormatHMS(int seconds);         /* e.g. "1:05:45" */
int ParseTimeSeconds(const std::string &s); /* parses "h:mm:ss(.ff)" or "mm:ss" -> seconds, -1 on error */

/* Progress bar helper */
void DrawProgressBar(cPixmap *pm, int x, int y, int w, int h, int pct,
                     tColor fillCol, tColor trackCol, tColor outerBg);

/* Pill badge (e.g. "NEU", "VPS", "Stereo") */
int DrawPill(cPixmap *pm, int x, int y, int h, const char *label,
             tColor fg, tColor bg, tColor outerBg, const cFont *font);

/* Monotonic microsecond timestamp for performance logging */
int64_t NowMicros();

/* OSD surface wrapper: Layer-0 32-bit cPixmap (eHD-safe, never mixes direct DrawRectangle)
 * with clean 8-bit cBitmap fallback. */
struct Surface {
    cOsd *osd = nullptr;
    cPixmap *pm = nullptr;
    int width = 0;
    int height = 0;
    bool trueColor = false;

    bool Open(int left, int top, int w, int h);
    void Close();
    ~Surface() { Close(); }
};

} // namespace skinavg
