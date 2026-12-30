/* SPDX-License-Identifier: GPL-2.0-only
 * Channel Banner (Kanaleinblendung) following work/entwurf-skin/A-Einblendung.png.
 * Displays channel number & name, present & following events, progress bar,
 * audio/video format badges, clock, remaining time, active recordings, and 4-level messages.
 */
#pragma once

#include "draw.h"

#include <vdr/skins.h>

#include <string>

namespace skinavg {

class cSkinAvgDisplayChannel : public cSkinDisplayChannel {
    Surface surf_;
    bool withInfo_ = true;

    int chanNumberVal_ = 0;
    std::string chanNum_;
    std::string chanName_;
    bool isNumberEntry_ = false;
    bool isGroupSep_ = false;
    bool hasChannel_ = false;
    bool isRadio_ = false;
    bool isEncrypted_ = false;
    bool hasDolby_ = false;
    bool hasDualAudio_ = false;
    bool hasSubtitles_ = false;
    bool hasTeletext_ = false;
    bool isHDHint_ = false;
    bool isHevc_ = false;
    bool hasVideoPid_ = true;

    std::string curTitle_;
    std::string curTime_;
    time_t curStart_ = 0;
    int curDuration_ = 0;
    bool hasPresent_ = false;

    std::string nxtTime_;
    std::string nxtTitle_;
    bool hasFollowing_ = false;

    std::string message_;
    eMessageType msgType_ = mtInfo;

    /* Dynamic status refreshed in Flush() */
    std::string lastClock_;
    int lastPct_ = -2;
    int lastRemainMin_ = -2;
    std::string lastTech_;
    std::string lastRecText_;
    bool dirty_ = true;

    bool SuppressEventPlaceholders() const { return isNumberEntry_ || isGroupSep_ || !hasChannel_; }
    std::string BuildTechLine() const;
    std::string QueryActiveRecordings() const;
    void DrawClockRegion(cPixmap *pm, const std::string &clk) const;
    void DrawRemainRegion(cPixmap *pm, int remainMin) const;
    void DrawTechRegion(cPixmap *pm, const std::string &tech) const;
    void DrawRecRegion(cPixmap *pm, const std::string &recText) const;
    void DrawProgressRegion(cPixmap *pm, int pct) const;
    void RenderPixmap(const std::string &clk, int pct, int remainMin,
                      const std::string &tech, const std::string &recText);
    void RenderBitmap(const std::string &clk);

public:
    explicit cSkinAvgDisplayChannel(bool WithInfo);
    ~cSkinAvgDisplayChannel() override = default;

    void SetChannel(const cChannel *Channel, int Number) override;
    void SetEvents(const cEvent *Present, const cEvent *Following) override;
    void SetMessage(eMessageType Type, const char *Text) override;
    void Flush(void) override;
};

} // namespace skinavg
