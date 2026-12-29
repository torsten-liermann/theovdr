/* SPDX-License-Identifier: GPL-2.0-only */
#include "theme.h"

#include <vdr/config.h>
#include <vdr/tools.h>
#include <algorithm>

namespace skinavg {

cTheme Theme;

/* Exact palette from work/entwurf-skin/bau.py, auswahl.py & tvguide-reelbox.theme */
const int clrBackground           = Theme.AddColor("clrBackground",           0xFF0D1B26);
const int clrBackgroundOSD        = Theme.AddColor("clrBackgroundOSD",        0xF50D1B26);
const int clrPanelCard            = Theme.AddColor("clrPanelCard",            0xEB0D1B26);
const int clrSurface              = Theme.AddColor("clrSurface",              0xFF182C3A);
const int clrSurfaceAlt           = Theme.AddColor("clrSurfaceAlt",           0xFF26404F);
const int clrHighlight            = Theme.AddColor("clrHighlight",            0xFFC0EE69);
const int clrHighlightTrack       = Theme.AddColor("clrHighlightTrack",       0xFF8FB64A);
const int clrText                 = Theme.AddColor("clrText",                 0xFFF3F8FC);
const int clrTextActive           = Theme.AddColor("clrTextActive",           0xFF0C1820);
const int clrTextActiveSoft       = Theme.AddColor("clrTextActiveSoft",       0xFF2C3D1A);
const int clrTextSoft             = Theme.AddColor("clrTextSoft",             0xFFA9BCCB);
const int clrTextMuted            = Theme.AddColor("clrTextMuted",            0xFFD5E1EA);
const int clrBorder               = Theme.AddColor("clrBorder",               0xFF33495B);
const int clrButtonRed            = Theme.AddColor("clrButtonRed",            0xFFFF4D55);
const int clrButtonGreen          = Theme.AddColor("clrButtonGreen",          0xFF35D06F);
const int clrButtonYellow         = Theme.AddColor("clrButtonYellow",         0xFFFFD21F);
const int clrButtonBlue           = Theme.AddColor("clrButtonBlue",           0xFF3B8CFF);
const int clrRecActive            = Theme.AddColor("clrRecActive",            0xFFFF4D55);
const int clrRecText              = Theme.AddColor("clrRecText",              0xFFFFB3B6);

/* 4 distinct message levels (mtStatus, mtInfo, mtWarning, mtError) */
const int clrMessageStatusFg      = Theme.AddColor("clrMessageStatusFg",      0xFFF3F8FC);
const int clrMessageStatusBg      = Theme.AddColor("clrMessageStatusBg",      0xFF1E3445);
const int clrMessageStatusAccent  = Theme.AddColor("clrMessageStatusAccent",  0xFF3B8CFF);
const int clrMessageInfoFg        = Theme.AddColor("clrMessageInfoFg",        0xFFF3F8FC);
const int clrMessageInfoBg        = Theme.AddColor("clrMessageInfoBg",        0xFF163A2B);
const int clrMessageInfoAccent    = Theme.AddColor("clrMessageInfoAccent",    0xFF35D06F);
const int clrMessageWarningFg     = Theme.AddColor("clrMessageWarningFg",     0xFFFFF8E1);
const int clrMessageWarningBg     = Theme.AddColor("clrMessageWarningBg",     0xFF4D3B10);
const int clrMessageWarningAccent = Theme.AddColor("clrMessageWarningAccent", 0xFFFFD21F);
const int clrMessageErrorFg       = Theme.AddColor("clrMessageErrorFg",       0xFFF3F8FC);
const int clrMessageErrorBg       = Theme.AddColor("clrMessageErrorBg",       0xFF5A1A22);
const int clrMessageErrorAccent   = Theme.AddColor("clrMessageErrorAccent",   0xFFFF4D55);

/* Replay progress, cut marks & stream errors */
const int clrProgressSeen         = Theme.AddColor("clrProgressSeen",         0xFFC0EE69);
const int clrProgressRest         = Theme.AddColor("clrProgressRest",         0xFF33495B);
const int clrProgressCut          = Theme.AddColor("clrProgressCut",          0xFF3B8CFF);
const int clrProgressMark         = Theme.AddColor("clrProgressMark",         0xFFF3F8FC);
const int clrProgressMarkCurrent  = Theme.AddColor("clrProgressMarkCurrent",  0xFFFFD21F);
const int clrProgressError        = Theme.AddColor("clrProgressError",        0xFFFF4D55);

cFont *cFontCache::CreateLato(int px576, int weight) const
{
    int h = std::max(10, px576 * std::max(240, osdHeight_) / 576);
    static const char *heavyNames[] = {"Lato:Heavy", "Lato:Bold", "Sans:Bold", nullptr};
    static const char *boldNames[]  = {"Lato:Bold", "Lato:Semibold", "Sans:Bold", nullptr};
    static const char *regNames[]   = {"Lato:Regular", "Lato", "Sans", nullptr};
    const char **names = (weight >= 2) ? heavyNames : ((weight == 1) ? boldNames : regNames);
    for (int i = 0; names[i]; i++) {
        cFont *f = cFont::CreateFont(names[i], h);
        if (f && f->Height() > 0)
            return f;
        delete f;
    }
    return cFont::CreateFont(Setup.FontOsd, h);
}

cFont *cFontCache::CreateFixed(int px576) const
{
    int h = std::max(10, px576 * std::max(240, osdHeight_) / 576);
    static const char *fixNames[] = {"DejaVu Sans Mono:Book", "Liberation Mono:Regular", "Monospace", nullptr};
    for (int i = 0; fixNames[i]; i++) {
        cFont *f = cFont::CreateFont(fixNames[i], h);
        if (f && f->Height() > 0)
            return f;
        delete f;
    }
    return cFont::CreateFont(Setup.FontFix, h);
}

void cFontCache::Destroy()
{
    delete headTitle;   headTitle = nullptr;
    delete headClock;   headClock = nullptr;
    delete chanNumBig;  chanNumBig = nullptr;
    delete chanNumMed;  chanNumMed = nullptr;
    delete bannerTitle; bannerTitle = nullptr;
    delete bannerClock; bannerClock = nullptr;
    delete itemReg;     itemReg = nullptr;
    delete itemBold;    itemBold = nullptr;
    delete itemHeavy;   itemHeavy = nullptr;
    delete subReg;      subReg = nullptr;
    delete subBold;     subBold = nullptr;
    delete smallReg;    smallReg = nullptr;
    delete smallBold;   smallBold = nullptr;
    delete tinyBold;    tinyBold = nullptr;
    delete detailTitle; detailTitle = nullptr;
    delete detailMeta;  detailMeta = nullptr;
    delete detailBody;  detailBody = nullptr;
    delete fixedBody;   fixedBody = nullptr;
    for (int i = 0; i < 5; i++) {
        delete btn[i];
        btn[i] = nullptr;
    }
    osdHeight_ = 0;
}

void cFontCache::Ensure(int osdHeight)
{
    int h = (osdHeight > 0) ? osdHeight : 576;
    if (osdHeight_ == h && headTitle != nullptr)
        return;
    Destroy();
    osdHeight_  = h;
    headTitle   = CreateLato(24, 2);
    headClock   = CreateLato(19, 1);
    chanNumBig  = CreateLato(40, 2);
    chanNumMed  = CreateLato(30, 2);
    bannerTitle = CreateLato(22, 2);
    bannerClock = CreateLato(24, 1);
    itemReg     = CreateLato(18, 0);
    itemBold    = CreateLato(18, 1);
    itemHeavy   = CreateLato(18, 2);
    subReg      = CreateLato(15, 0);
    subBold     = CreateLato(15, 1);
    smallReg    = CreateLato(14, 0);
    smallBold   = CreateLato(14, 1);
    tinyBold    = CreateLato(12, 1);
    detailTitle = CreateLato(22, 2);
    detailMeta  = CreateLato(16, 1);
    detailBody  = CreateLato(17, 0);
    fixedBody   = CreateFixed(15);
    static const int btnSizes[5] = {16, 15, 14, 13, 12};
    for (int i = 0; i < 5; i++)
        btn[i] = CreateLato(btnSizes[i], 0);
}

cFontCache &Fonts()
{
    static cFontCache instance;
    return instance;
}

} // namespace skinavg
