/* SPDX-License-Identifier: GPL-2.0-only
 * ReelBox Avantgarde II VDR 2.8.4 Skin ("avg" / ReelBox Signal)
 * Theme colors (identical to tvguide-reelbox.theme) and shared Lato font cache.
 */
#pragma once

#include <vdr/font.h>
#include <vdr/themes.h>

namespace skinavg {

extern cTheme Theme;

/* Color indices registered in Theme (all values match tvguide-reelbox.theme & A Signal) */
extern const int clrBackground;
extern const int clrBackgroundOSD;
extern const int clrPanelCard;
extern const int clrSurface;
extern const int clrSurfaceAlt;
extern const int clrHighlight;
extern const int clrHighlightTrack;
extern const int clrText;
extern const int clrTextActive;
extern const int clrTextActiveSoft;
extern const int clrTextSoft;
extern const int clrTextMuted;
extern const int clrBorder;
extern const int clrButtonRed;
extern const int clrButtonGreen;
extern const int clrButtonYellow;
extern const int clrButtonBlue;
extern const int clrRecActive;
extern const int clrRecText;
extern const int clrMessageStatusFg;
extern const int clrMessageStatusBg;
extern const int clrMessageStatusAccent;
extern const int clrMessageInfoFg;
extern const int clrMessageInfoBg;
extern const int clrMessageInfoAccent;
extern const int clrMessageWarningFg;
extern const int clrMessageWarningBg;
extern const int clrMessageWarningAccent;
extern const int clrMessageErrorFg;
extern const int clrMessageErrorBg;
extern const int clrMessageErrorAccent;
extern const int clrProgressSeen;
extern const int clrProgressRest;
extern const int clrProgressCut;
extern const int clrProgressMark;
extern const int clrProgressMarkCurrent;
extern const int clrProgressError;

inline tColor ThemeColor(int id)
{
    return Theme.Color(id);
}

/* Shared Lato font cache reused across all display instances (low RAM / fast Sempron). */
class cFontCache {
    int osdHeight_ = 0;

    cFont *CreateLato(int px576, int weight) const;
    cFont *CreateFixed(int px576) const;
    void Destroy();

public:
    cFont *headTitle = nullptr;      /* Lato Heavy 24 */
    cFont *headClock = nullptr;      /* Lato Bold 19 */
    cFont *chanNumBig = nullptr;     /* Lato Heavy 40 (1-2 digits) */
    cFont *chanNumMed = nullptr;     /* Lato Heavy 30 (3-4 digits) */
    cFont *bannerTitle = nullptr;    /* Lato Heavy 22 */
    cFont *bannerClock = nullptr;    /* Lato Bold 24 */
    cFont *itemReg = nullptr;        /* Lato Regular 18 */
    cFont *itemBold = nullptr;       /* Lato Bold 18 */
    cFont *itemHeavy = nullptr;      /* Lato Heavy 18 */
    cFont *subReg = nullptr;         /* Lato Regular 15 */
    cFont *subBold = nullptr;        /* Lato Bold 15 */
    cFont *smallReg = nullptr;       /* Lato Regular 14 */
    cFont *smallBold = nullptr;      /* Lato Bold 14 */
    cFont *tinyBold = nullptr;       /* Lato Bold 12 (badges: NEU, VPS) */
    cFont *detailTitle = nullptr;    /* Lato Heavy 22 */
    cFont *detailMeta = nullptr;     /* Lato Bold 16 */
    cFont *detailBody = nullptr;     /* Lato Regular 17 */
    cFont *fixedBody = nullptr;      /* Monospace 15 */
    cFont *btn[5] = {nullptr, nullptr, nullptr, nullptr, nullptr}; /* Lato Regular 16..12 */

    ~cFontCache() { Destroy(); }

    void Ensure(int osdHeight = 576);
    void Clear() { Destroy(); }
};

cFontCache &Fonts();

} // namespace skinavg
