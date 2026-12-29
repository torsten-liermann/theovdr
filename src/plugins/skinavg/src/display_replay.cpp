/* SPDX-License-Identifier: GPL-2.0-only */
#include "display_replay.h"
#include "theme.h"

#include <vdr/recording.h>
#include <vdr/tools.h>

#include <algorithm>
#include <cstdio>
#include <cstring>

namespace skinavg {

cSkinAvgDisplayReplay::cSkinAvgDisplayReplay(bool ModeOnly)
    : modeOnly_(ModeOnly)
{
    Fonts().Ensure(OSD_H);
    if (modeOnly_)
        surf_.Open(OSD_W - 24 - 236, 22, 236, 46);
    else
        surf_.Open(24, OSD_H - 22 - 126, OSD_W - 48, 126); /* 672 x 126 */
}

uint64_t cSkinAvgDisplayReplay::ComputeMarksSignature(const cMarks *Marks) const
{
    if (!Marks)
        return 0;
    uint64_t h = 1469598103934665603ULL;
    uint64_t cnt = 0;
    for (const cMark *m = Marks->First(); m; m = Marks->Next(m)) {
        h ^= static_cast<uint64_t>(static_cast<uint32_t>(m->Position()));
        h *= 1099511628211ULL;
        cnt++;
    }
    return h ^ (cnt << 32);
}

uint64_t cSkinAvgDisplayReplay::ComputeErrorsSignature(const cErrors *Errors) const
{
    if (!Errors || Errors->Size() <= 0)
        return 0;
    uint64_t h = 1469598103934665603ULL;
    const int n = Errors->Size();
    for (int i = 0; i < n; i++) {
        h ^= static_cast<uint64_t>(static_cast<uint32_t>(Errors->At(i)));
        h *= 1099511628211ULL;
    }
    return h ^ (static_cast<uint64_t>(n) << 32);
}

int cSkinAvgDisplayReplay::ComputeBarCurX() const
{
    const int barW = surf_.width - 36;
    if (pTot_ <= 0 || barW <= 1)
        return -1;
    int clamped = std::clamp(pCur_, 0, pTot_);
    return static_cast<int>(int64_t(clamped) * (barW - 1) / pTot_);
}

int cSkinAvgDisplayReplay::FindCurrentMarkPos() const
{
    if (!marks)
        return -1;
    for (const cMark *m = marks->First(); m; m = marks->Next(m)) {
        if (m->Position() == pCur_)
            return pCur_;
    }
    return -1;
}

void cSkinAvgDisplayReplay::SetMarks(const cMarks *Marks)
{
    cSkinDisplayReplay::SetMarks(Marks);
    if (modeOnly_)
        return;
    uint64_t sig = ComputeMarksSignature(Marks);
    int markCur = FindCurrentMarkPos();
    if (sig != lastMarksSig_ || markCur != lastBarMarkCurPos_)
        dirtyBar_ = true;
}

void cSkinAvgDisplayReplay::SetErrors(const cErrors *Errors)
{
    cSkinDisplayReplay::SetErrors(Errors);
    if (modeOnly_)
        return;
    int cnt = Errors ? Errors->Size() : 0;
    uint64_t sig = ComputeErrorsSignature(Errors);
    if (cnt != lastErrorCount_) {
        dirtyHeader_ = true;
        dirtyBar_ = true;
    } else if (sig != lastErrorsSig_) {
        dirtyBar_ = true;
    }
}

void cSkinAvgDisplayReplay::SetRecording(const cRecording *Recording)
{
    if (!Recording)
        return;
    double newFps = (Recording->FramesPerSecond() > 1.0) ? Recording->FramesPerSecond() : DEFAULTFRAMESPERSECOND;
    const cRecordingInfo *info = Recording->Info();
    const char *t = (info && info->Title() && *info->Title()) ? info->Title() : Recording->Title();
    std::string nt = t ? t : "";
    std::string ns = (info && info->ShortText()) ? info->ShortText() : "";
    if (fps_ != newFps || title_ != nt || shortText_ != ns) {
        fps_ = newFps;
        title_ = std::move(nt);
        shortText_ = std::move(ns);
        if (!modeOnly_)
            dirtyHeader_ = true;
    }
}

void cSkinAvgDisplayReplay::SetTitle(const char *Title)
{
    std::string nt = Title ? Title : "";
    if (nt != title_) {
        title_ = std::move(nt);
        if (!modeOnly_)
            dirtyHeader_ = true;
    }
}

void cSkinAvgDisplayReplay::SetMode(bool Play, bool Forward, int Speed)
{
    if (play_ != Play || forward_ != Forward || speed_ != Speed) {
        play_ = Play;
        forward_ = Forward;
        speed_ = Speed;
        if (modeOnly_)
            dirtyFull_ = true;
        else
            dirtyHeader_ = true;
    }
}

void cSkinAvgDisplayReplay::SetProgress(int Current, int Total)
{
    if (pCur_ == Current && pTot_ == Total)
        return;
    pCur_ = Current;
    pTot_ = Total;
    if (modeOnly_)
        return;
    if (ComputeBarCurX() != lastBarCurX_ || FindCurrentMarkPos() != lastBarMarkCurPos_)
        dirtyBar_ = true;
    if (message_.empty() && jump_.empty() && ComputeRemainingText() != lastRemText_)
        dirtyCenter_ = true;
}

void cSkinAvgDisplayReplay::SetCurrent(const char *Current)
{
    std::string nc = Current ? Current : "";
    if (nc != cur_) {
        cur_ = std::move(nc);
        if (!modeOnly_ && message_.empty()) {
            dirtyCur_ = true;
            if (jump_.empty() && ComputeRemainingText() != lastRemText_)
                dirtyCenter_ = true;
        }
    }
}

void cSkinAvgDisplayReplay::SetTotal(const char *Total)
{
    std::string nt = Total ? Total : "";
    if (nt != tot_) {
        tot_ = std::move(nt);
        if (!modeOnly_ && message_.empty()) {
            dirtyTot_ = true;
            if (jump_.empty() && ComputeRemainingText() != lastRemText_)
                dirtyCenter_ = true;
        }
    }
}

void cSkinAvgDisplayReplay::SetJump(const char *Jump)
{
    std::string nj = Jump ? Jump : "";
    if (nj != jump_) {
        jump_ = std::move(nj);
        if (!modeOnly_ && message_.empty())
            dirtyCenter_ = true;
    }
}

void cSkinAvgDisplayReplay::SetMessage(eMessageType Type, const char *Text)
{
    std::string nm = Text ? Text : "";
    if (msgType_ != Type || message_ != nm) {
        msgType_ = Type;
        message_ = std::move(nm);
        if (!modeOnly_)
            dirtyFooterFull_ = true;
    }
}

std::string cSkinAvgDisplayReplay::FormatModeText() const
{
    char buf[48];
    if (play_ && speed_ < 0)
        return "Wiedergabe";
    if (!play_ && speed_ < 0)
        return "Pause";
    if (play_ && forward_) {
        if (speed_ > 0) snprintf(buf, sizeof(buf), "Vorlauf %d×", speed_);
        else snprintf(buf, sizeof(buf), "Vorlauf");
        return buf;
    }
    if (play_ && !forward_) {
        if (speed_ > 0) snprintf(buf, sizeof(buf), "Rücklauf %d×", speed_);
        else snprintf(buf, sizeof(buf), "Rücklauf");
        return buf;
    }
    if (!play_ && forward_) {
        if (speed_ > 0) snprintf(buf, sizeof(buf), "Zeitlupe %d×", speed_);
        else snprintf(buf, sizeof(buf), "Zeitlupe");
        return buf;
    }
    if (speed_ > 0) snprintf(buf, sizeof(buf), "Zeitlupe rück %d×", speed_);
    else snprintf(buf, sizeof(buf), "Zeitlupe rück");
    return buf;
}

IconKind cSkinAvgDisplayReplay::ModeIcon() const
{
    if (!play_ && speed_ < 0) return IconKind::Pause;
    if (play_ && speed_ < 0)  return IconKind::Play;
    if (play_ && forward_)    return IconKind::FFwd;
    if (play_ && !forward_)   return IconKind::FRew;
    if (!play_ && forward_)   return IconKind::SFwd;
    return IconKind::SRew;
}

std::string cSkinAvgDisplayReplay::ComputeRemainingText() const
{
    if (!tot_.empty() && tot_[0] == '-') {
        int remSec = ParseTimeSeconds(tot_.substr(1));
        if (remSec >= 0)
            return "noch " + FormatHMS(remSec);
    }
    int curSec = ParseTimeSeconds(cur_);
    int totSec = ParseTimeSeconds(tot_);
    int remSec = -1;
    if (curSec >= 0 && totSec >= curSec) {
        remSec = totSec - curSec;
    } else if (pTot_ > 0 && pCur_ >= 0 && pCur_ <= pTot_ && fps_ > 1.0) {
        remSec = static_cast<int>((pTot_ - pCur_) / fps_);
    }
    if (remSec < 0)
        return "";
    return "noch " + FormatHMS(remSec);
}

void cSkinAvgDisplayReplay::DrawReplayBarPixmap(cPixmap *pm, int x, int y, int w, int h, tColor outerBg) const
{
    tColor colSeen = ThemeColor(clrProgressSeen);
    tColor colRest = ThemeColor(clrProgressRest);
    tColor colCut  = ThemeColor(clrProgressCut);
    tColor colMark = ThemeColor(clrProgressMark);
    tColor colMarkCur = ThemeColor(clrProgressMarkCurrent);
    tColor colErr  = ThemeColor(clrProgressError);

    /* Base track (inner height inside mark triangle margins) */
    int trackY = y + 4;
    int trackH = std::max(8, h - 8);
    int r = trackH / 2;
    Shapes().FillRoundedRect(pm, x, trackY, w, trackH, r, colRest, outerBg);

    if (pTot_ <= 0)
        return;

    auto posX = [&](int frame) -> int {
        int clamped = std::clamp(frame, 0, pTot_);
        return x + static_cast<int>(int64_t(clamped) * (w - 1) / pTot_);
    };

    /* Played segment */
    int curX = posX(pCur_);
    int seenW = std::max(0, curX - x);
    if (seenW > 0)
        Shapes().FillRoundedRect(pm, x, trackY, std::max(trackH, seenW), trackH, r, colSeen, colRest);

    /* Cut mark intervals & start/end mark triangles (matches VDR cProgressBar semantics) */
    if (marks) {
        bool isStart = true;
        for (const cMark *m = marks->First(); m; m = marks->Next(m)) {
            int p1 = posX(m->Position());
            if (isStart) {
                const cMark *m2 = marks->Next(m);
                int p2 = posX(m2 ? m2->Position() : pTot_);
                if (p2 > p1) {
                    int cutY = trackY + trackH / 3;
                    int cutH = std::max(3, trackH - 2 * (trackH / 3));
                    pm->DrawRectangle(cRect(p1, cutY, p2 - p1, cutH), colCut);
                }
            }
            bool isCur = (m->Position() == pCur_);
            tColor mc = isCur ? colMarkCur : colMark;
            pm->DrawRectangle(cRect(p1, y, 2, h), mc);
            int d = isCur ? 5 : 4;
            for (int i = 0; i < d; i++) {
                int ty = isStart ? (y + i) : (y + h - 1 - i);
                int sx = std::max(x, p1 - d + i);
                int ex = std::min(x + w - 1, p1 + d - i);
                if (ex >= sx)
                    pm->DrawRectangle(cRect(sx, ty, ex - sx + 1, 1), mc);
            }
            isStart = !isStart;
        }
    }

    /* Stream errors (red diamond ticks along center of bar) */
    if (errors && errors->Size() > 0) {
        int lastPx = -100;
        int midY = trackY + trackH / 2;
        for (int i = 0; i < errors->Size(); i++) {
            int ex = posX(errors->At(i));
            if (ex == lastPx)
                continue;
            lastPx = ex;
            pm->DrawRectangle(cRect(ex, trackY - 1, 2, trackH + 2), colErr);
            for (int dy = -3; dy <= 3; dy++) {
                int half = 3 - std::abs(dy);
                int sx = std::max(x, ex - half);
                int lx = std::min(x + w - 1, ex + half);
                if (lx >= sx)
                    pm->DrawRectangle(cRect(sx, midY + dy, lx - sx + 1, 1), colErr);
            }
        }
    }

    /* Current playhead crisp marker */
    pm->DrawRectangle(cRect(std::clamp(curX - 1, x, x + w - 3), trackY - 2, 3, trackH + 4), ThemeColor(clrText));
}

void cSkinAvgDisplayReplay::DrawHeaderPixmap(cPixmap *pm) const
{
    const int W = surf_.width;
    tColor bg = ThemeColor(clrBackgroundOSD);
    pm->DrawRectangle(cRect(12, 10, W - 24, 38), bg);

    std::string modeTxt = FormatModeText();
    bool highlightMode = !(play_ && speed_ < 0);

    Shapes().DrawIcon(pm, IconKind::Pulse, 18, 16, ThemeColor(clrHighlight), bg);

    int modeW = Fonts().smallBold->Width(modeTxt.c_str());
    int pillW = std::clamp(modeW + 40, 108, 200);
    int pillX = W - 18 - pillW;
    tColor pillBg = highlightMode ? ThemeColor(clrHighlight) : ThemeColor(clrSurfaceAlt);
    tColor pillFg = highlightMode ? ThemeColor(clrTextActive) : ThemeColor(clrText);
    Shapes().FillRoundedRect(pm, pillX, 12, pillW, 28, 7, pillBg, bg);
    Shapes().DrawIcon(pm, ModeIcon(), pillX + 10, 19, pillFg, pillBg);
    pm->DrawText(cPoint(pillX + 30, 12 + (28 - Fonts().smallBold->Height()) / 2), modeTxt.c_str(),
                 pillFg, pillBg, Fonts().smallBold, pillW - 36, Fonts().smallBold->Height(), taLeft);

    int titleRight = pillX - 12;
    if (errors && errors->Size() > 0) {
        char eb[28];
        snprintf(eb, sizeof(eb), "%d Fehler", errors->Size());
        int ew = Fonts().tinyBold->Width(eb) + 12;
        titleRight -= ew;
        DrawPill(pm, titleRight, 17, 19, eb, ThemeColor(clrButtonRed), ThemeColor(clrMessageErrorBg), bg, Fonts().tinyBold);
        titleRight -= 8;
    }

    std::string fitTitle = FitText(title_, std::max(60, titleRight - 50), Fonts().bannerTitle);
    pm->DrawText(cPoint(50, 13), fitTitle.c_str(), ThemeColor(clrText), bg,
                 Fonts().bannerTitle, std::max(60, titleRight - 50), Fonts().bannerTitle->Height(), taLeft);
}

void cSkinAvgDisplayReplay::DrawBarRegionPixmap(cPixmap *pm) const
{
    const int W = surf_.width;
    tColor bg = ThemeColor(clrBackgroundOSD);
    pm->DrawRectangle(cRect(14, 53, W - 28, 30), bg);
    DrawReplayBarPixmap(pm, 18, 57, W - 36, 22, bg);
}

void cSkinAvgDisplayReplay::DrawFooterCurPixmap(cPixmap *pm) const
{
    tColor bg = ThemeColor(clrBackgroundOSD);
    const int fy = 88;
    pm->DrawRectangle(cRect(18, fy - 2, 162, 28), bg);
    pm->DrawText(cPoint(18, fy), cur_.c_str(), ThemeColor(clrHighlight), bg,
                 Fonts().itemBold, 160, Fonts().itemBold->Height(), taLeft);
}

void cSkinAvgDisplayReplay::DrawFooterCenterPixmap(cPixmap *pm, const std::string &rem) const
{
    const int W = surf_.width;
    tColor bg = ThemeColor(clrBackgroundOSD);
    const int fy = 88;
    int cx = 182;
    int cw = std::max(40, W - 364);
    pm->DrawRectangle(cRect(cx, fy - 2, cw, 28), bg);
    if (!jump_.empty()) {
        int jw = std::clamp(Fonts().subBold->Width(jump_.c_str()) + 24, 150, 260);
        int jx = (W - jw) / 2;
        Shapes().FillRoundedRect(pm, jx, fy - 2, jw, 26, 6, ThemeColor(clrSurfaceAlt), bg);
        pm->DrawText(cPoint(jx + 8, fy + (22 - Fonts().subBold->Height()) / 2), jump_.c_str(),
                     ThemeColor(clrText), ThemeColor(clrSurfaceAlt), Fonts().subBold, jw - 16,
                     Fonts().subBold->Height(), taCenter);
    } else if (!rem.empty()) {
        pm->DrawText(cPoint(W / 2 - 110, fy + 2), rem.c_str(), ThemeColor(clrTextSoft), bg,
                     Fonts().subReg, 220, Fonts().subReg->Height(), taCenter);
    }
}

void cSkinAvgDisplayReplay::DrawFooterTotPixmap(cPixmap *pm) const
{
    const int W = surf_.width;
    tColor bg = ThemeColor(clrBackgroundOSD);
    const int fy = 88;
    pm->DrawRectangle(cRect(W - 18 - 162, fy - 2, 162, 28), bg);
    pm->DrawText(cPoint(W - 18 - 160, fy), tot_.c_str(), ThemeColor(clrTextMuted), bg,
                 Fonts().itemBold, 160, Fonts().itemBold->Height(), taRight);
}

void cSkinAvgDisplayReplay::DrawFooterAllPixmap(cPixmap *pm, const std::string &rem) const
{
    const int W = surf_.width;
    tColor bg = ThemeColor(clrBackgroundOSD);
    const int fy = 88;
    pm->DrawRectangle(cRect(18, fy - 2, W - 36, 30), bg);
    if (!message_.empty()) {
        DrawMessageBanner(pm, 18, fy - 2, W - 36, 28, 6, msgType_, message_, Fonts().smallBold, bg);
    } else {
        DrawFooterCurPixmap(pm);
        DrawFooterCenterPixmap(pm, rem);
        DrawFooterTotPixmap(pm);
    }
}

void cSkinAvgDisplayReplay::RenderPixmap(const std::string &rem)
{
    cPixmap *pm = surf_.pm;
    const int W = surf_.width;
    const int H = surf_.height;
    tColor bg = ThemeColor(clrBackgroundOSD);

    pm->Clear();
    Shapes().FillRoundedRect(pm, 0, 0, W, H, 12, bg, clrTransparent);

    if (modeOnly_) {
        std::string modeTxt = FormatModeText();
        bool highlightMode = !(play_ && speed_ < 0);
        tColor pillBg = highlightMode ? ThemeColor(clrHighlight) : ThemeColor(clrSurfaceAlt);
        tColor pillFg = highlightMode ? ThemeColor(clrTextActive) : ThemeColor(clrText);
        Shapes().FillRoundedRect(pm, 6, 6, W - 12, H - 12, 8, pillBg, bg);
        Shapes().DrawIcon(pm, ModeIcon(), 16, (H - 14) / 2, pillFg, pillBg);
        std::string fit = FitText(modeTxt, W - 48, Fonts().itemBold);
        pm->DrawText(cPoint(38, (H - Fonts().itemBold->Height()) / 2), fit.c_str(), pillFg, pillBg,
                     Fonts().itemBold, W - 48, Fonts().itemBold->Height(), taLeft);
        return;
    }

    DrawHeaderPixmap(pm);
    pm->DrawRectangle(cRect(18, 48, W - 36, 1), ThemeColor(clrBorder));
    DrawBarRegionPixmap(pm);
    DrawFooterAllPixmap(pm, rem);
}

void cSkinAvgDisplayReplay::RenderBitmap()
{
    const int W = surf_.width, H = surf_.height;
    tColor bg = ThemeColor(clrBackground);
    surf_.osd->DrawRectangle(0, 0, W - 1, H - 1, bg);
    std::string modeTxt = FormatModeText();
    if (modeOnly_) {
        surf_.osd->DrawText(12, 12, modeTxt.c_str(), ThemeColor(clrHighlight), bg, Fonts().itemBold, W - 24, 24, taCenter);
        return;
    }
    surf_.osd->DrawText(18, 12, title_.c_str(), ThemeColor(clrText), bg, Fonts().bannerTitle, W - 210, 26, taLeft);
    surf_.osd->DrawText(W - 184, 14, modeTxt.c_str(), ThemeColor(clrHighlight), bg, Fonts().smallBold, 166, 22, taRight);
    cProgressBar pb(W - 36, 12, pCur_, pTot_, marks, errors,
                    ThemeColor(clrProgressSeen), ThemeColor(clrProgressRest),
                    ThemeColor(clrProgressCut), ThemeColor(clrProgressMark),
                    ThemeColor(clrProgressMarkCurrent), ThemeColor(clrProgressError));
    surf_.osd->DrawBitmap(18, 58, pb);
    surf_.osd->DrawText(18, 86, cur_.c_str(), ThemeColor(clrHighlight), bg, Fonts().itemBold, 160, 24, taLeft);
    surf_.osd->DrawText(W - 178, 86, tot_.c_str(), ThemeColor(clrTextSoft), bg, Fonts().itemBold, 160, 24, taRight);
}

void cSkinAvgDisplayReplay::Flush(void)
{
    if (!surf_.osd)
        return;

    uint64_t marksSig = modeOnly_ ? 0 : ComputeMarksSignature(marks);
    uint64_t errorsSig = modeOnly_ ? 0 : ComputeErrorsSignature(errors);
    int errorCnt = (!modeOnly_ && errors) ? errors->Size() : 0;
    int barCurX = modeOnly_ ? -1 : ComputeBarCurX();
    int barMarkCur = modeOnly_ ? -1 : FindCurrentMarkPos();

    if (!modeOnly_) {
        if (marksSig != lastMarksSig_ || barCurX != lastBarCurX_ || barMarkCur != lastBarMarkCurPos_)
            dirtyBar_ = true;
        if (errorCnt != lastErrorCount_) {
            dirtyHeader_ = true;
            dirtyBar_ = true;
        } else if (errorsSig != lastErrorsSig_) {
            dirtyBar_ = true;
        }
    }

    std::string rem = (!modeOnly_ && message_.empty() && jump_.empty()) ? ComputeRemainingText() : "";
    if (!modeOnly_ && message_.empty() && jump_.empty() && rem != lastRemText_)
        dirtyCenter_ = true;

    bool anyDirty = dirtyFull_ || (!modeOnly_ && (dirtyHeader_ || dirtyBar_ || dirtyFooterFull_ ||
                                                  dirtyCur_ || dirtyCenter_ || dirtyTot_));
    if (!anyDirty)
        return;

    bool doFull = dirtyFull_;
    bool doHeader = dirtyHeader_;
    bool doBar = dirtyBar_;
    bool doFooterFull = dirtyFooterFull_;
    bool doCur = dirtyCur_;
    bool doCenter = dirtyCenter_;
    bool doTot = dirtyTot_;

    dirtyFull_ = false;
    dirtyHeader_ = false;
    dirtyBar_ = false;
    dirtyFooterFull_ = false;
    dirtyCur_ = false;
    dirtyCenter_ = false;
    dirtyTot_ = false;

    lastMarksSig_ = marksSig;
    lastErrorsSig_ = errorsSig;
    lastErrorCount_ = errorCnt;
    lastBarCurX_ = barCurX;
    lastBarMarkCurPos_ = barMarkCur;
    lastRemText_ = rem;

    if (surf_.trueColor && surf_.pm) {
        if (doFull || modeOnly_) {
            RenderPixmap(rem);
        } else {
            if (doHeader)
                DrawHeaderPixmap(surf_.pm);
            if (doBar)
                DrawBarRegionPixmap(surf_.pm);
            if (doFooterFull) {
                DrawFooterAllPixmap(surf_.pm, rem);
            } else if (message_.empty()) {
                if (doCur)
                    DrawFooterCurPixmap(surf_.pm);
                if (doCenter)
                    DrawFooterCenterPixmap(surf_.pm, rem);
                if (doTot)
                    DrawFooterTotPixmap(surf_.pm);
            }
        }
    } else {
        RenderBitmap();
    }
    surf_.osd->Flush();
}

} // namespace skinavg
