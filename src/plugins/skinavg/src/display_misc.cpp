/* SPDX-License-Identifier: GPL-2.0-only */
#include "display_misc.h"
#include "theme.h"

#include <vdr/channels.h>
#include <vdr/device.h>
#include <vdr/epg.h>
#include <vdr/i18n.h>
#include <vdr/menu.h>
#include <vdr/recording.h>
#include <vdr/tools.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <strings.h>

namespace skinavg {

/* ---------- Volume Display ---------- */

cSkinAvgDisplayVolume::cSkinAvgDisplayVolume()
{
    Fonts().Ensure(OSD_H);
    surf_.Open(136, OSD_H - 28 - 60, 448, 60);
}

void cSkinAvgDisplayVolume::SetVolume(int Current, int Total, bool Mute)
{
    int newPct = (Total > 0 && Current > 0) ? std::clamp(Current * 100 / Total, 0, 100) : 0;
    current_ = Current;
    total_ = Total;
    mute_ = Mute;

    if (!drawnFull_) {
        dirtyFull_ = true;
    } else if (mute_ != lastMute_) {
        dirtyMute_ = true;
    } else if (!mute_ && newPct != lastPct_) {
        dirtyBar_ = true;
    }
}

void cSkinAvgDisplayVolume::DrawInterior(cPixmap *pm, int pct, bool barOnly) const
{
    const int W = surf_.width;
    const int H = surf_.height;
    tColor bg = ThemeColor(clrBackgroundOSD);

    if (!barOnly) {
        pm->DrawRectangle(cRect(14, 12, W - 28, H - 24), bg);
        tColor iconCol = mute_ ? ThemeColor(clrButtonRed) : ThemeColor(clrHighlight);
        Shapes().DrawIcon(pm, mute_ ? IconKind::Mute : IconKind::Speaker, 18, (H - 16) / 2, iconCol, bg);

        const char *label = mute_ ? "Stumm" : "Ton";
        pm->DrawText(cPoint(44, (H - Fonts().itemBold->Height()) / 2), label,
                     mute_ ? ThemeColor(clrRecText) : ThemeColor(clrText), bg,
                     Fonts().itemBold, 70, Fonts().itemBold->Height(), taLeft);
    } else {
        pm->DrawRectangle(cRect(116, 14, W - 130, H - 28), bg);
    }

    int bx = 118;
    int bw = W - bx - 68;
    DrawProgressBar(pm, bx, (H - 10) / 2, bw, 10, mute_ ? 0 : pct,
                    ThemeColor(clrHighlight), ThemeColor(clrBorder), bg);

    char pctBuf[16];
    if (mute_)
        snprintf(pctBuf, sizeof(pctBuf), "0 %%");
    else
        snprintf(pctBuf, sizeof(pctBuf), "%d %%", pct);
    pm->DrawText(cPoint(W - 60, (H - Fonts().subBold->Height()) / 2), pctBuf,
                 ThemeColor(clrTextSoft), bg, Fonts().subBold, 44, Fonts().subBold->Height(), taRight);
}

void cSkinAvgDisplayVolume::Flush(void)
{
    if (!surf_.osd || (!dirtyFull_ && !dirtyMute_ && !dirtyBar_))
        return;

    const int W = surf_.width;
    const int H = surf_.height;
    int pct = (total_ > 0 && current_ > 0) ? std::clamp(current_ * 100 / total_, 0, 100) : 0;

    bool doFull = dirtyFull_;
    bool doMute = dirtyMute_;
    dirtyFull_ = false;
    dirtyMute_ = false;
    dirtyBar_ = false;
    drawnFull_ = true;
    lastPct_ = pct;
    lastMute_ = mute_;

    if (surf_.trueColor && surf_.pm) {
        cPixmap *pm = surf_.pm;
        tColor bg = ThemeColor(clrBackgroundOSD);
        if (doFull) {
            pm->Clear();
            Shapes().FillRoundedRect(pm, 0, 0, W, H, 12, bg, clrTransparent);
            DrawInterior(pm, pct, false);
        } else {
            DrawInterior(pm, pct, !doMute);
        }
    } else {
        tColor bg = ThemeColor(clrBackground);
        surf_.osd->DrawRectangle(0, 0, W - 1, H - 1, bg);
        surf_.osd->DrawText(18, 18, mute_ ? "Stumm" : "Ton", ThemeColor(clrText), bg, Fonts().itemBold, 80, 24, taLeft);
    }

    surf_.osd->Flush();
}

/* ---------- 4-Level Message Display ---------- */

cSkinAvgDisplayMessage::cSkinAvgDisplayMessage()
{
    Fonts().Ensure(OSD_H);
    surf_.Open(56, OSD_H - 28 - 60, OSD_W - 112, 60); /* 608 x 60 */
}

void cSkinAvgDisplayMessage::SetMessage(eMessageType Type, const char *Text)
{
    std::string nt = Text ? Text : "";
    if (type_ != Type || text_ != nt) {
        type_ = Type;
        text_ = std::move(nt);
        dirty_ = true;
    }
}

void cSkinAvgDisplayMessage::Flush(void)
{
    if (!surf_.osd || !dirty_)
        return;
    dirty_ = false;

    const int W = surf_.width;
    const int H = surf_.height;
    if (surf_.trueColor && surf_.pm) {
        cPixmap *pm = surf_.pm;
        pm->Clear();
        DrawMessageBanner(pm, 0, 0, W, H, 12, type_, text_, Fonts().itemBold, clrTransparent);
    } else {
        tColor fg, bg, accent;
        MessageColors(type_, fg, bg, accent);
        surf_.osd->DrawRectangle(0, 0, W - 1, H - 1, bg | 0xFF000000U);
        surf_.osd->DrawText(18, 18, text_.c_str(), fg, bg | 0xFF000000U, Fonts().itemBold, W - 36, 24, taCenter);
    }

    surf_.osd->Flush();
}

/* ---------- Audio / Subtitle Track Display ---------- */

cSkinAvgDisplayTracks::cSkinAvgDisplayTracks(const char *Title, int NumTracks, const char * const *Tracks)
    : title_(Title ? Title : "Tonspur")
{
    Fonts().Ensure(OSD_H);
    isSubtitleMenu_ = (title_ == tr("Button$Subtitles") ||
                       strcasecmp(title_.c_str(), "Subtitles") == 0 ||
                       strcasecmp(title_.c_str(), "Untertitel") == 0);
    if (Tracks && NumTracks > 0) {
        tracks_.reserve(NumTracks);
        for (int i = 0; i < NumTracks; i++) {
            TrackSlot slot;
            slot.raw = Tracks[i] ? Tracks[i] : "";
            tracks_.push_back(std::move(slot));
        }
    }
    ResolveTrackMetadata();
    for (size_t i = 0; i < tracks_.size(); i++)
        RefreshTrackFormat(i);

    visRows_ = std::clamp(static_cast<int>(tracks_.size()), 1, MAX_VIS);
    int h = 64 + visRows_ * (ROW_H + ROW_GAP) - ROW_GAP + 14;
    int w = 440;
    surf_.Open((OSD_W - w) / 2, OSD_H - 36 - h, w, h);
}

void cSkinAvgDisplayTracks::ResolveTrackMetadata()
{
    cDevice *dev = cDevice::PrimaryDevice();
    if (!dev || tracks_.empty())
        return;

    bool matchedDevice = false;
    if (isSubtitleMenu_) {
        if (tracks_.size() == static_cast<size_t>(1 + dev->NumSubtitleTracks())) {
            tracks_[0].type = ttNone;
            size_t slot = 1;
            for (int i = ttSubtitleFirst; i <= ttSubtitleLast && slot < tracks_.size(); i++) {
                const tTrackId *tid = dev->GetTrack(eTrackType(i));
                if (tid && tid->id) {
                    tracks_[slot].type = eTrackType(i);
                    tracks_[slot].lang = tid->language;
                    slot++;
                }
            }
            matchedDevice = true;
        }
    } else {
        if (tracks_.size() == static_cast<size_t>(dev->NumAudioTracks())) {
            size_t slot = 0;
            for (int i = ttAudioFirst; i <= ttDolbyLast && slot < tracks_.size(); i++) {
                const tTrackId *tid = dev->GetTrack(eTrackType(i));
                if (tid && tid->id) {
                    tracks_[slot].type = eTrackType(i);
                    tracks_[slot].lang = tid->language;
                    slot++;
                }
            }
            matchedDevice = true;
        }
    }

    if (!matchedDevice) {
        for (size_t i = 0; i < tracks_.size(); i++) {
            tracks_[i].type = (isSubtitleMenu_ && i == 0) ? ttNone : (isSubtitleMenu_ ? ttSubtitle : ttAudio);
        }
        return;
    }

    /* Inspect DVB component descriptors in the exact same order as VDR SetTracksFromComponents()
     * (safe lock order: no locks are held when DisplayTracks is constructed). */
    auto applyComponents = [&](const cComponents *comps) {
        if (!comps)
            return;
        int indexAudio = 0;
        int indexDolby = 0;
        int indexSubtitle = 0;
        for (int i = 0; i < comps->NumComponents(); i++) {
            const tComponent *p = comps->Component(i);
            if (!p)
                continue;
            eTrackType target = ttNone;
            switch (p->stream) {
                case 2:
                    target = (p->type == 0x05) ? eTrackType(ttDolby + indexDolby++)
                                               : eTrackType(ttAudio + indexAudio++);
                    break;
                case 3:
                    target = eTrackType(ttSubtitle + indexSubtitle++);
                    break;
                case 4:
                    target = eTrackType(ttDolby + indexDolby++);
                    break;
                default:
                    continue;
            }
            for (auto &slot : tracks_) {
                if (slot.type == target) {
                    slot.compStream = p->stream;
                    slot.compType = p->type;
                    if (slot.lang.empty() && p->language[0])
                        slot.lang = p->language;
                    break;
                }
            }
        }
    };

    if (!dev->Replaying() || dev->Transferring()) {
        LOCK_CHANNELS_READ;
        if (const cChannel *ch = Channels->GetByNumber(cDevice::CurrentChannel())) {
            LOCK_SCHEDULES_READ;
            if (const cSchedule *sched = Schedules->GetSchedule(ch)) {
                if (const cEvent *pres = sched->GetPresentEvent())
                    applyComponents(pres->Components());
            }
        }
    } else if (cReplayControl::NowReplaying()) {
        LOCK_RECORDINGS_READ;
        if (const cRecording *rec = Recordings->GetByName(cReplayControl::NowReplaying())) {
            if (rec->Info())
                applyComponents(rec->Info()->Components());
        }
    }
}

void cSkinAvgDisplayTracks::RefreshTrackFormat(size_t idx)
{
    if (idx >= tracks_.size())
        return;
    auto &s = tracks_[idx];
    s.fmt = FormatTrackEntry(s.raw, s.type, s.lang, s.compStream, s.compType);
}

void cSkinAvgDisplayTracks::SetTrack(int Index, const char * const *Tracks)
{
    if (Tracks && !tracks_.empty()) {
        for (size_t i = 0; i < tracks_.size(); i++) {
            if (Tracks[i] && tracks_[i].raw != Tracks[i]) {
                tracks_[i].raw = Tracks[i];
                RefreshTrackFormat(i);
                dirtyFull_ = true;
            }
        }
    }
    int clamped = tracks_.empty() ? 0 : std::clamp(Index, 0, static_cast<int>(tracks_.size()) - 1);
    if (clamped != currentIdx_ || prevIdx_ < 0) {
        prevIdx_ = currentIdx_;
        currentIdx_ = clamped;
        int newTop = topIdx_;
        if (currentIdx_ < newTop)
            newTop = currentIdx_;
        else if (currentIdx_ >= newTop + visRows_)
            newTop = currentIdx_ - visRows_ + 1;
        if (newTop != topIdx_) {
            topIdx_ = newTop;
            dirtyFull_ = true;
        } else {
            dirtyTracks_ = true;
        }
    }
}

void cSkinAvgDisplayTracks::SetAudioChannel(int AudioChannel)
{
    if (audioChannel_ != AudioChannel) {
        audioChannel_ = AudioChannel;
        dirtyHeader_ = true;
    }
}

void cSkinAvgDisplayTracks::DrawHeader(cPixmap *pm)
{
    const int W = surf_.width;
    tColor bg = ThemeColor(clrBackgroundOSD);
    pm->DrawRectangle(cRect(12, 12, W - 24, 38), bg);

    Shapes().DrawIcon(pm, IconKind::Pulse, 16, 18, ThemeColor(clrHighlight), bg);

    int rightEdge = W - 16;
    if (audioChannel_ >= 0 && audioChannel_ <= 2) {
        const char *acLbl = (audioChannel_ == 0) ? "Stereo" : (audioChannel_ == 1 ? "Links" : "Rechts");
        IconKind acIcon = (audioChannel_ == 0) ? IconKind::AudioStereo
                                               : (audioChannel_ == 1 ? IconKind::AudioLeft : IconKind::AudioRight);
        int pillW = Fonts().smallBold->Width(acLbl) + 34;
        int px = rightEdge - pillW;
        Shapes().FillRoundedRect(pm, px, 15, pillW, 24, 6, ThemeColor(clrSurfaceAlt), bg);
        Shapes().DrawIcon(pm, acIcon, px + 7, 21, ThemeColor(clrHighlight), ThemeColor(clrSurfaceAlt));
        pm->DrawText(cPoint(px + 28, 15 + (24 - Fonts().smallBold->Height()) / 2), acLbl,
                     ThemeColor(clrText), ThemeColor(clrSurfaceAlt), Fonts().smallBold, pillW - 32,
                     Fonts().smallBold->Height(), taLeft);
        rightEdge = px - 10;
    }

    std::string fitTitle = FitText(title_, std::max(60, rightEdge - 48), Fonts().bannerTitle);
    pm->DrawText(cPoint(48, 14), fitTitle.c_str(), ThemeColor(clrText), bg,
                 Fonts().bannerTitle, std::max(60, rightEdge - 48), Fonts().bannerTitle->Height(), taLeft);
    pm->DrawRectangle(cRect(16, 48, W - 32, 1), ThemeColor(clrBorder));
}

void cSkinAvgDisplayTracks::DrawTrackRow(cPixmap *pm, int visSlot, int trackIdx)
{
    if (visSlot < 0 || visSlot >= visRows_)
        return;
    const int W = surf_.width;
    tColor panelBg = ThemeColor(clrBackgroundOSD);
    int rx = 16;
    int rw = W - 32 - (static_cast<int>(tracks_.size()) > visRows_ ? 10 : 0);
    int ry = 58 + visSlot * (ROW_H + ROW_GAP);

    pm->DrawRectangle(cRect(rx, ry, rw, ROW_H), panelBg);
    if (trackIdx < 0 || trackIdx >= static_cast<int>(tracks_.size()))
        return;

    const TrackSlot &slot = tracks_[trackIdx];
    bool cur = (trackIdx == currentIdx_);
    tColor bg = cur ? ThemeColor(clrHighlight) : ThemeColor(clrSurface);
    tColor fg = cur ? ThemeColor(clrTextActive) : ThemeColor(clrText);
    const cFont *f = cur ? Fonts().itemHeavy : Fonts().itemReg;

    Shapes().FillRoundedRect(pm, rx, ry, rw, ROW_H, 6, bg, panelBg);

    int labelW = rw - 24;
    if (!slot.fmt.detail.empty()) {
        int pillW = Fonts().smallBold->Width(slot.fmt.detail.c_str()) + 12;
        int maxPillW = std::max(60, rw / 2);
        std::string fitDet = (pillW > maxPillW)
                                 ? FitText(slot.fmt.detail, maxPillW - 12, Fonts().smallBold)
                                 : slot.fmt.detail;
        pillW = Fonts().smallBold->Width(fitDet.c_str()) + 12;
        int px = rx + rw - 10 - pillW;
        tColor pBg = cur ? ThemeColor(clrTextActive) : ThemeColor(clrSurfaceAlt);
        tColor pFg = cur ? ThemeColor(clrHighlight) : ThemeColor(clrTextMuted);
        DrawPill(pm, px, ry + (ROW_H - 22) / 2, 22, fitDet.c_str(), pFg, pBg, bg, Fonts().smallBold);
        labelW = std::max(60, (px - (rx + 12)) - 10);
    }

    std::string fit = FitText(slot.fmt.label, labelW, f);
    pm->DrawText(cPoint(rx + 12, ry + (ROW_H - f->Height()) / 2), fit.c_str(), fg, bg, f, labelW, f->Height(), taLeft);
}

void cSkinAvgDisplayTracks::Flush(void)
{
    if (!surf_.osd)
        return;
    if (!dirtyFull_ && !dirtyHeader_ && !dirtyTracks_)
        return;

    const int W = surf_.width;
    const int H = surf_.height;

    if (surf_.trueColor && surf_.pm) {
        cPixmap *pm = surf_.pm;
        tColor bg = ThemeColor(clrBackgroundOSD);
        if (dirtyFull_) {
            pm->Clear();
            Shapes().FillRoundedRect(pm, 0, 0, W, H, 12, bg, clrTransparent);
            DrawHeader(pm);
            for (int i = 0; i < visRows_; i++)
                DrawTrackRow(pm, i, topIdx_ + i);
            if (static_cast<int>(tracks_.size()) > visRows_) {
                int sbX = W - 12;
                int sbY = 58;
                int sbH = visRows_ * (ROW_H + ROW_GAP) - ROW_GAP;
                Shapes().FillRoundedRect(pm, sbX, sbY, 4, sbH, 2, ThemeColor(clrBorder), bg);
                int th = std::max(18, sbH * visRows_ / static_cast<int>(tracks_.size()));
                int denom = std::max(1, static_cast<int>(tracks_.size()) - visRows_);
                int ty = sbY + (sbH - th) * topIdx_ / denom;
                Shapes().FillRoundedRect(pm, sbX, ty, 4, th, 2, ThemeColor(clrHighlight), ThemeColor(clrBorder));
            }
        } else {
            if (dirtyHeader_)
                DrawHeader(pm);
            if (dirtyTracks_) {
                if (prevIdx_ >= topIdx_ && prevIdx_ < topIdx_ + visRows_)
                    DrawTrackRow(pm, prevIdx_ - topIdx_, prevIdx_);
                if (currentIdx_ >= topIdx_ && currentIdx_ < topIdx_ + visRows_)
                    DrawTrackRow(pm, currentIdx_ - topIdx_, currentIdx_);
            }
        }
    } else {
        tColor bg = ThemeColor(clrBackground);
        surf_.osd->DrawRectangle(0, 0, W - 1, H - 1, bg);
        surf_.osd->DrawText(16, 14, title_.c_str(), ThemeColor(clrText), bg, Fonts().bannerTitle, W - 32, 26, taLeft);
        for (int i = 0; i < visRows_ && topIdx_ + i < static_cast<int>(tracks_.size()); i++) {
            int ry = 56 + i * (ROW_H + ROW_GAP);
            bool cur = (topIdx_ + i == currentIdx_);
            const auto &s = tracks_[topIdx_ + i];
            std::string txt = s.fmt.detail.empty() ? s.fmt.label : (s.fmt.label + " · " + s.fmt.detail);
            surf_.osd->DrawRectangle(16, ry, W - 17, ry + ROW_H - 1, cur ? ThemeColor(clrHighlight) : ThemeColor(clrSurface));
            surf_.osd->DrawText(26, ry + 6, txt.c_str(),
                                cur ? ThemeColor(clrTextActive) : ThemeColor(clrText),
                                cur ? ThemeColor(clrHighlight) : ThemeColor(clrSurface),
                                Fonts().itemReg, W - 52, 22, taLeft);
        }
    }

    dirtyFull_ = false;
    dirtyHeader_ = false;
    dirtyTracks_ = false;
    surf_.osd->Flush();
}

} // namespace skinavg
