/* SPDX-License-Identifier: GPL-2.0-only */
#include "display_channel.h"
#include "theme.h"

#include <vdr/channels.h>
#include <vdr/device.h>
#include <vdr/epg.h>
#include <vdr/timers.h>
#include <vdr/tools.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <ctime>

namespace skinavg {

cSkinAvgDisplayChannel::cSkinAvgDisplayChannel(bool WithInfo)
    : withInfo_(WithInfo)
{
    Fonts().Ensure(OSD_H);
    if (withInfo_)
        surf_.Open(24, OSD_H - 22 - 142, OSD_W - 48, 142); /* 672 x 142 */
    else
        surf_.Open(24, OSD_H - 22 - 72, 420, 72);
}

void cSkinAvgDisplayChannel::SetChannel(const cChannel *Channel, int Number)
{
    int newChanNumberVal = 0;
    std::string newChanNum;
    std::string newChanName;
    bool newIsNumberEntry = (Number > 0);
    bool newIsGroupSep = (Channel != nullptr && Channel->GroupSep());
    bool newHasChannel = (Channel != nullptr && !Channel->GroupSep());
    bool newIsRadio = false;
    bool newIsEncrypted = false;
    bool newHasDolby = false;
    bool newHasDualAudio = false;
    bool newHasSubtitles = false;
    bool newHasTeletext = false;
    bool newIsHDHint = false;
    bool newIsHevc = false;
    bool newHasVideoPid = false;

    if (Channel) {
        if (!Channel->GroupSep()) {
            newChanNumberVal = Channel->Number();
            char nb[24];
            snprintf(nb, sizeof(nb), "%d%s", Channel->Number(), Number ? "-" : "");
            newChanNum = nb;
            newIsEncrypted = (Channel->Ca() >= CA_ENCRYPTED_MIN);
            newHasVideoPid = (Channel->Vpid() != 0);
            newIsRadio = (!newHasVideoPid && (Channel->Apid(0) != 0 || Channel->Dpid(0) != 0));
            newHasDolby = (Channel->Dpid(0) != 0);
            newHasDualAudio = (Channel->Apid(1) != 0);
            newHasSubtitles = (Channel->Spid(0) != 0);
            newHasTeletext = (Channel->Tpid() != 0);
            int vt = Channel->Vtype();
            const char *nm = Channel->Name() ? Channel->Name() : "";
            newIsHevc = (newHasVideoPid && vt == 36);
            newIsHDHint = (vt == 27 || vt == 36 || strstr(nm, "HD") != nullptr || strstr(nm, "UHD") != nullptr);
        }
        newChanName = Channel->Name() ? Channel->Name() : "";
    } else if (Number) {
        char nb[24];
        snprintf(nb, sizeof(nb), "%d-", Number);
        newChanNum = nb;
    } else {
        newChanName = *ChannelString(nullptr, 0);
    }

    if (chanNumberVal_ != newChanNumberVal || chanNum_ != newChanNum || chanName_ != newChanName ||
        isNumberEntry_ != newIsNumberEntry || isGroupSep_ != newIsGroupSep || hasChannel_ != newHasChannel ||
        isRadio_ != newIsRadio || isEncrypted_ != newIsEncrypted || hasDolby_ != newHasDolby ||
        hasDualAudio_ != newHasDualAudio || hasSubtitles_ != newHasSubtitles ||
        hasTeletext_ != newHasTeletext || isHDHint_ != newIsHDHint || isHevc_ != newIsHevc || hasVideoPid_ != newHasVideoPid) {
        chanNumberVal_ = newChanNumberVal;
        chanNum_ = std::move(newChanNum);
        chanName_ = std::move(newChanName);
        isNumberEntry_ = newIsNumberEntry;
        isGroupSep_ = newIsGroupSep;
        hasChannel_ = newHasChannel;
        isRadio_ = newIsRadio;
        isEncrypted_ = newIsEncrypted;
        hasDolby_ = newHasDolby;
        hasDualAudio_ = newHasDualAudio;
        hasSubtitles_ = newHasSubtitles;
        hasTeletext_ = newHasTeletext;
        isHDHint_ = newIsHDHint;
        isHevc_ = newIsHevc;
        hasVideoPid_ = newHasVideoPid;
        dirty_ = true;
    }
}

void cSkinAvgDisplayChannel::SetEvents(const cEvent *Present, const cEvent *Following)
{
    bool newHasPresent = (Present != nullptr);
    std::string newCurTime = Present ? FormatTimeHM(Present->StartTime()) : "";
    std::string newCurTitle = (Present && Present->Title()) ? Present->Title() : "";
    time_t newCurStart = Present ? Present->StartTime() : 0;
    int newCurDuration = Present ? Present->Duration() : 0;

    bool newHasFollowing = (Following != nullptr);
    std::string newNxtTime = Following ? FormatTimeHM(Following->StartTime()) : "";
    std::string newNxtTitle = (Following && Following->Title()) ? Following->Title() : "";

    if (hasPresent_ != newHasPresent || curTime_ != newCurTime || curTitle_ != newCurTitle ||
        curStart_ != newCurStart || curDuration_ != newCurDuration ||
        hasFollowing_ != newHasFollowing || nxtTime_ != newNxtTime || nxtTitle_ != newNxtTitle) {
        hasPresent_ = newHasPresent;
        curTime_ = std::move(newCurTime);
        curTitle_ = std::move(newCurTitle);
        curStart_ = newCurStart;
        curDuration_ = newCurDuration;
        hasFollowing_ = newHasFollowing;
        nxtTime_ = std::move(newNxtTime);
        nxtTitle_ = std::move(newNxtTitle);
        dirty_ = true;
    }
}

void cSkinAvgDisplayChannel::SetMessage(eMessageType Type, const char *Text)
{
    std::string nm = Text ? Text : "";
    if (msgType_ != Type || message_ != nm) {
        msgType_ = Type;
        message_ = std::move(nm);
        dirty_ = true;
    }
}

std::string cSkinAvgDisplayChannel::BuildTechLine() const
{
    std::vector<std::string> tags;
    bool isLiveChan = (chanNumberVal_ > 0 && chanNumberVal_ == cDevice::CurrentChannel());
    if (isRadio_) {
        tags.push_back("Radio");
    } else if (isHevc_) {
        tags.push_back("HEVC (nur Stream)");
    } else if (hasVideoPid_) {
        int vw = 0, vh = 0;
        double aspect = 0.0;
        if (isLiveChan) {
            if (cDevice *dev = cDevice::PrimaryDevice())
                dev->GetVideoSize(vw, vh, aspect);
        }
        if (vh >= 720)
            tags.push_back(vh >= 2160 ? "UHD" : "HD");
        else if (vh > 0)
            tags.push_back("SD");
        else if (isHDHint_)
            tags.push_back("HD");
        else
            tags.push_back("SD");

        if (vw > 0 && vh > 0 && aspect > 0.1)
            tags.push_back(aspect >= 1.55 ? "16:9" : "4:3");
        else if (isHDHint_)
            tags.push_back("16:9");
    }

    /* Audio track type */
    bool dolbyActive = false;
    bool audioFromDev = false;
    if (isLiveChan) {
        if (cDevice *dev = cDevice::PrimaryDevice()) {
            eTrackType at = dev->GetCurrentAudioTrack();
            if (IS_DOLBY_TRACK(at)) {
                dolbyActive = true;
                audioFromDev = true;
            } else if (IS_AUDIO_TRACK(at)) {
                audioFromDev = true;
            }
        }
    }
    if (dolbyActive || hasDolby_)
        tags.push_back("Dolby");
    else if (hasDualAudio_)
        tags.push_back("2K-Ton");
    else if (audioFromDev || isRadio_ || hasVideoPid_)
        tags.push_back("Stereo");

    /* Subtitles / Teletext / Encryption */
    bool hasSub = hasSubtitles_;
    if (!hasSub && isLiveChan && cDevice::PrimaryDevice() && cDevice::PrimaryDevice()->NumSubtitleTracks() > 0)
        hasSub = true;
    if (hasSub)
        tags.push_back("UT");
    else if (hasTeletext_)
        tags.push_back("TTX");

    if (isEncrypted_)
        tags.push_back("Verschl.");

    std::string out;
    for (size_t i = 0; i < tags.size(); i++) {
        if (i > 0) out += " · ";
        out += tags[i];
    }
    return out;
}

std::string cSkinAvgDisplayChannel::QueryActiveRecordings() const
{
    /* Called only inside Flush(), where no global VDR locks are held. */
    int count = 0;
    std::string firstChan;
    {
        LOCK_TIMERS_READ;
        for (const cTimer *t = Timers->First(); t; t = Timers->Next(t)) {
            if (t->Recording()) {
                count++;
                if (firstChan.empty() && t->Channel() && t->Channel()->ShortName(true))
                    firstChan = t->Channel()->ShortName(true);
            }
        }
    }
    if (count == 0)
        return "";
    if (count == 1) {
        if (!firstChan.empty())
            return firstChan + " wird aufgenommen";
        return "Aufnahme läuft";
    }
    char buf[48];
    snprintf(buf, sizeof(buf), "%d Aufnahmen aktiv", count);
    return buf;
}

void cSkinAvgDisplayChannel::DrawClockRegion(cPixmap *pm, const std::string &clk) const
{
    const int W = surf_.width;
    const int rightW = 196;
    const int rightX = W - 20 - rightW;
    tColor bg = ThemeColor(clrBackgroundOSD);
    pm->DrawRectangle(cRect(rightX, 16, rightW, Fonts().bannerClock->Height() + 2), bg);
    pm->DrawText(cPoint(rightX, 16), clk.c_str(), ThemeColor(clrText), bg,
                 Fonts().bannerClock, rightW, Fonts().bannerClock->Height(), taRight);
}

void cSkinAvgDisplayChannel::DrawRemainRegion(cPixmap *pm, int remainMin) const
{
    const int W = surf_.width;
    const int rightW = 196;
    const int rightX = W - 20 - rightW;
    tColor bg = ThemeColor(clrBackgroundOSD);
    pm->DrawRectangle(cRect(rightX, 46, rightW, Fonts().subReg->Height() + 2), bg);
    if (remainMin >= 0) {
        char remBuf[32];
        snprintf(remBuf, sizeof(remBuf), "noch %d Min.", remainMin);
        pm->DrawText(cPoint(rightX, 46), remBuf, ThemeColor(clrTextSoft), bg,
                     Fonts().subReg, rightW, Fonts().subReg->Height(), taRight);
    }
}

void cSkinAvgDisplayChannel::DrawTechRegion(cPixmap *pm, const std::string &tech) const
{
    const int W = surf_.width;
    const int rightW = 196;
    const int rightX = W - 20 - rightW;
    tColor bg = ThemeColor(clrBackgroundOSD);
    pm->DrawRectangle(cRect(rightX, 72, rightW, Fonts().smallReg->Height() + 2), bg);
    if (!tech.empty()) {
        std::string fitTech = FitText(tech, rightW, Fonts().smallReg);
        pm->DrawText(cPoint(rightX, 72), fitTech.c_str(), ThemeColor(clrTextSoft), bg,
                     Fonts().smallReg, rightW, Fonts().smallReg->Height(), taRight);
    }
}

void cSkinAvgDisplayChannel::DrawRecRegion(cPixmap *pm, const std::string &recText) const
{
    const int W = surf_.width;
    const int rightW = 196;
    const int rightX = W - 20 - rightW;
    tColor bg = ThemeColor(clrBackgroundOSD);
    int ry = 100;
    pm->DrawRectangle(cRect(rightX - 16, ry - 2, rightW + 18, Fonts().smallReg->Height() + 6), bg);
    if (!recText.empty()) {
        std::string fitRec = FitText(recText, rightW - 18, Fonts().smallReg);
        int rw = Fonts().smallReg->Width(fitRec.c_str());
        int tx = W - 20 - rw;
        Shapes().DrawDot(pm, tx - 10, ry + Fonts().smallReg->Height() / 2, 5, 5, ThemeColor(clrRecActive), bg);
        pm->DrawText(cPoint(tx, ry), fitRec.c_str(), ThemeColor(clrRecText), bg,
                     Fonts().smallReg, rw + 2, Fonts().smallReg->Height(), taRight);
    }
}

void cSkinAvgDisplayChannel::DrawProgressRegion(cPixmap *pm, int pct) const
{
    const int W = surf_.width;
    const int rightW = 196;
    const int rightX = W - 20 - rightW;
    const int midX = 18 + 74 + 10;
    const int midW = rightX - midX - 16;
    tColor bg = ThemeColor(clrBackgroundOSD);
    pm->DrawRectangle(cRect(midX, 75, midW, 8), bg);
    if (!SuppressEventPlaceholders()) {
        DrawProgressBar(pm, midX, 76, midW, 6, (pct >= 0) ? pct : 0,
                        ThemeColor(clrHighlight), ThemeColor(clrBorder), bg);
    }
}

void cSkinAvgDisplayChannel::RenderPixmap(const std::string &clk, int pct, int remainMin,
                                          const std::string &tech, const std::string &recText)
{
    cPixmap *pm = surf_.pm;
    const int W = surf_.width;
    const int H = surf_.height;
    tColor bg = ThemeColor(clrBackgroundOSD);

    pm->Clear();
    Shapes().FillRoundedRect(pm, 0, 0, W, H, 12, bg, clrTransparent);

    if (!withInfo_) {
        /* Compact channel-number entry banner */
        const cFont *nf = (chanNum_.size() > 3) ? Fonts().chanNumMed : Fonts().chanNumBig;
        if (!chanNum_.empty()) {
            pm->DrawText(cPoint(18, (H - nf->Height()) / 2), chanNum_.c_str(), ThemeColor(clrHighlight), bg,
                         nf, 96, nf->Height(), taLeft);
        }
        std::string nm = FitText(chanName_, W - 134, Fonts().bannerTitle);
        pm->DrawText(cPoint(118, (H - Fonts().bannerTitle->Height()) / 2), nm.c_str(), ThemeColor(clrText), bg,
                     Fonts().bannerTitle, W - 134, Fonts().bannerTitle->Height(), taLeft);
        if (!message_.empty())
            DrawMessageBanner(pm, 12, H - 36, W - 24, 28, 6, msgType_, message_, Fonts().smallBold, bg);
        return;
    }

    /* Full 3-column banner faithful to work/entwurf-skin/A-Einblendung.png */
    /* Column 1: Big lime-green channel number on left */
    const cFont *numFont = (chanNum_.size() >= 3) ? Fonts().chanNumMed : Fonts().chanNumBig;
    int col1X = 18;
    int col1W = 74;
    if (!chanNum_.empty()) {
        pm->DrawText(cPoint(col1X, 16), chanNum_.c_str(), ThemeColor(clrHighlight), bg,
                     numFont, col1W, numFont->Height(), taLeft);
    }

    /* Column 3 (right-aligned): Clock, remaining minutes, tech badges, active recording */
    int rightW = 196;
    int rightX = W - 20 - rightW;
    DrawClockRegion(pm, clk);
    DrawRemainRegion(pm, remainMin);
    DrawTechRegion(pm, tech);
    DrawRecRegion(pm, recText);

    /* Column 2 (middle): Channel name, Present title, Progress bar, Following event */
    int midX = col1X + col1W + 10;
    int midW = rightX - midX - 16;

    int chX = midX;
    if (isEncrypted_) {
        Shapes().DrawIcon(pm, IconKind::Lock, chX, 20, ThemeColor(clrTextSoft), bg);
        chX += 18;
    } else if (isRadio_) {
        Shapes().DrawIcon(pm, IconKind::Radio, chX, 20, ThemeColor(clrHighlight), bg);
        chX += 20;
    }
    std::string fitChan = FitText(chanName_, std::max(40, midX + midW - chX), Fonts().subBold);
    pm->DrawText(cPoint(chX, 18), fitChan.c_str(), ThemeColor(clrTextSoft), bg,
                 Fonts().subBold, std::max(40, midX + midW - chX), Fonts().subBold->Height(), taLeft);

    const bool suppressEvents = SuppressEventPlaceholders();
    if (hasPresent_ || !suppressEvents) {
        std::string presTitle = hasPresent_ ? curTitle_ : "Keine Programmdaten";
        tColor presCol = hasPresent_ ? ThemeColor(clrText) : ThemeColor(clrTextSoft);
        std::string fitPres = FitText(presTitle, midW, Fonts().bannerTitle);
        pm->DrawText(cPoint(midX, 42), fitPres.c_str(), presCol, bg,
                     Fonts().bannerTitle, midW, Fonts().bannerTitle->Height(), taLeft);
    }

    /* Progress bar */
    DrawProgressRegion(pm, pct);

    /* Following event */
    if (!message_.empty()) {
        DrawMessageBanner(pm, midX, 94, W - midX - 20, 32, 6, msgType_, message_, Fonts().smallBold, bg);
    } else if (hasFollowing_) {
        int tw = Fonts().subBold->Width(nxtTime_.c_str()) + 10;
        pm->DrawText(cPoint(midX, 98), nxtTime_.c_str(), ThemeColor(clrTextSoft), bg,
                     Fonts().subBold, tw, Fonts().subBold->Height(), taLeft);
        std::string fitNext = FitText(nxtTitle_, std::max(40, midW - tw), Fonts().subReg);
        pm->DrawText(cPoint(midX + tw, 98), fitNext.c_str(), ThemeColor(clrTextMuted), bg,
                     Fonts().subReg, std::max(40, midW - tw), Fonts().subReg->Height(), taLeft);
    } else if (!suppressEvents) {
        pm->DrawText(cPoint(midX, 98), "Keine Folgesendung gemeldet", ThemeColor(clrTextSoft), bg,
                     Fonts().subReg, midW, Fonts().subReg->Height(), taLeft);
    }
}

void cSkinAvgDisplayChannel::RenderBitmap(const std::string &clk)
{
    const int W = surf_.width, H = surf_.height;
    tColor bg = ThemeColor(clrBackground);
    surf_.osd->DrawRectangle(0, 0, W - 1, H - 1, bg);
    surf_.osd->DrawText(16, 16, chanNum_.c_str(), ThemeColor(clrHighlight), bg, Fonts().chanNumMed, 72, 34, taLeft);
    surf_.osd->DrawText(96, 16, chanName_.c_str(), ThemeColor(clrTextSoft), bg, Fonts().subBold, W - 210, 22, taLeft);
    surf_.osd->DrawText(W - 104, 16, clk.c_str(), ThemeColor(clrText), bg, Fonts().headClock, 88, 24, taRight);
    if (withInfo_) {
        if (hasPresent_ || !SuppressEventPlaceholders()) {
            surf_.osd->DrawText(96, 44, hasPresent_ ? curTitle_.c_str() : "Keine Programmdaten",
                                ThemeColor(clrText), bg, Fonts().bannerTitle, W - 120, 26, taLeft);
        }
        if (hasFollowing_) {
            std::string nf = nxtTime_ + "  " + nxtTitle_;
            surf_.osd->DrawText(96, 94, nf.c_str(), ThemeColor(clrTextMuted), bg, Fonts().subReg, W - 120, 22, taLeft);
        }
    }
}

void cSkinAvgDisplayChannel::Flush(void)
{
    if (!surf_.osd)
        return;

    int64_t t0 = NowMicros();
    std::string clk = NowClock();
    int pct = -1;
    int remainMin = -1;
    if (hasPresent_ && curDuration_ > 0) {
        time_t now = time(nullptr);
        if (now >= curStart_) {
            pct = std::clamp(int(100LL * (now - curStart_) / curDuration_), 0, 100);
            int remSec = static_cast<int>(curStart_ + curDuration_ - now);
            remainMin = std::max(0, (remSec + 30) / 60);
        } else {
            pct = 0;
            remainMin = curDuration_ / 60;
        }
    }
    std::string tech = withInfo_ ? BuildTechLine() : "";
    std::string recText = withInfo_ ? QueryActiveRecordings() : "";

    bool clkChanged = (clk != lastClock_);
    bool pctChanged = (pct != lastPct_);
    bool remChanged = (remainMin != lastRemainMin_);
    bool techChanged = (tech != lastTech_);
    bool recChanged = (recText != lastRecText_);

    if (!dirty_ && !clkChanged && !pctChanged && !remChanged && !techChanged && !recChanged)
        return;

    bool fullRedraw = dirty_;
    lastClock_ = clk;
    lastPct_ = pct;
    lastRemainMin_ = remainMin;
    lastTech_ = tech;
    lastRecText_ = recText;
    dirty_ = false;

    if (surf_.trueColor && surf_.pm) {
        if (fullRedraw || !withInfo_) {
            RenderPixmap(clk, pct, remainMin, tech, recText);
        } else {
            if (clkChanged)
                DrawClockRegion(surf_.pm, clk);
            if (remChanged)
                DrawRemainRegion(surf_.pm, remainMin);
            if (techChanged)
                DrawTechRegion(surf_.pm, tech);
            if (recChanged && message_.empty())
                DrawRecRegion(surf_.pm, recText);
            if (pctChanged)
                DrawProgressRegion(surf_.pm, pct);
        }
    } else {
        RenderBitmap(clk);
    }

    surf_.osd->Flush();
    if (fullRedraw) {
        double ms = (NowMicros() - t0) / 1000.0;
        isyslog("skinavg: Aufbauzeit Kanaleinblendung %.2f ms", ms);
    }
}

} // namespace skinavg
