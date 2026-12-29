/* SPDX-License-Identifier: GPL-2.0-only
 * Volume bar, 4-level Message banner, and Audio/Subtitle Tracks selector.
 */
#pragma once

#include "draw.h"
#include "track_format.h"

#include <vdr/skins.h>

#include <string>
#include <vector>

namespace skinavg {

class cSkinAvgDisplayVolume : public cSkinDisplayVolume {
    Surface surf_;
    int current_ = 0;
    int total_ = 255;
    bool mute_ = false;
    bool drawnFull_ = false;
    int lastPct_ = -1;
    bool lastMute_ = false;
    bool dirtyFull_ = true;
    bool dirtyMute_ = false;
    bool dirtyBar_ = false;

    void DrawInterior(cPixmap *pm, int pct, bool barOnly) const;

public:
    cSkinAvgDisplayVolume();
    ~cSkinAvgDisplayVolume() override = default;

    void SetVolume(int Current, int Total, bool Mute) override;
    void Flush(void) override;
};

class cSkinAvgDisplayMessage : public cSkinDisplayMessage {
    Surface surf_;
    eMessageType type_ = mtInfo;
    std::string text_;
    bool dirty_ = true;

public:
    cSkinAvgDisplayMessage();
    ~cSkinAvgDisplayMessage() override = default;

    void SetMessage(eMessageType Type, const char *Text) override;
    void Flush(void) override;
};

class cSkinAvgDisplayTracks : public cSkinDisplayTracks {
    static constexpr int MAX_VIS = 9;
    static constexpr int ROW_H = 34;
    static constexpr int ROW_GAP = 4;

    struct TrackSlot {
        std::string raw;
        eTrackType type = ttNone;
        std::string lang;
        unsigned char compStream = 0;
        unsigned char compType = 0;
        FormattedTrack fmt;
    };

    Surface surf_;
    std::string title_;
    bool isSubtitleMenu_ = false;
    std::vector<TrackSlot> tracks_;
    int currentIdx_ = 0;
    int prevIdx_ = -1;
    int topIdx_ = 0;
    int visRows_ = 1;
    int audioChannel_ = -1;

    bool dirtyFull_ = true;
    bool dirtyHeader_ = false;
    bool dirtyTracks_ = false;

    void ResolveTrackMetadata();
    void RefreshTrackFormat(size_t idx);
    void DrawHeader(cPixmap *pm);
    void DrawTrackRow(cPixmap *pm, int visSlot, int trackIdx);

public:
    cSkinAvgDisplayTracks(const char *Title, int NumTracks, const char * const *Tracks);
    ~cSkinAvgDisplayTracks() override = default;

    void SetTrack(int Index, const char * const *Tracks) override;
    void SetAudioChannel(int AudioChannel) override;
    void Flush(void) override;
};

} // namespace skinavg
