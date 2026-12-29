/* SPDX-License-Identifier: GPL-2.0-only
 * Replay Bar (Wiedergabeleiste) & ModeOnly indicator.
 * Renders 32-bit progress bar with cut marks (SetMarks), stream errors (SetErrors),
 * remaining time, replay speed/mode pill, jump prompt, and 4-level messages.
 */
#pragma once

#include "draw.h"

#include <vdr/skins.h>

#include <string>

namespace skinavg {

class cSkinAvgDisplayReplay : public cSkinDisplayReplay {
    Surface surf_;
    bool modeOnly_ = false;
    bool play_ = true;
    bool forward_ = true;
    int speed_ = -1;

    std::string title_;
    std::string shortText_;
    std::string cur_;
    std::string tot_;
    std::string jump_;
    std::string message_;
    eMessageType msgType_ = mtInfo;

    int pCur_ = 0;
    int pTot_ = 0;
    double fps_ = DEFAULTFRAMESPERSECOND;

    bool dirtyFull_ = true;
    bool dirtyHeader_ = false;
    bool dirtyBar_ = false;
    bool dirtyFooterFull_ = false;
    bool dirtyCur_ = false;
    bool dirtyCenter_ = false;
    bool dirtyTot_ = false;

    int lastBarCurX_ = -2;
    int lastBarMarkCurPos_ = -2;
    uint64_t lastMarksSig_ = 0;
    uint64_t lastErrorsSig_ = 0;
    int lastErrorCount_ = -1;
    std::string lastRemText_;

    std::string FormatModeText() const;
    IconKind ModeIcon() const;
    std::string ComputeRemainingText() const;
    int ComputeBarCurX() const;
    int FindCurrentMarkPos() const;
    uint64_t ComputeMarksSignature(const cMarks *Marks) const;
    uint64_t ComputeErrorsSignature(const cErrors *Errors) const;
    void DrawHeaderPixmap(cPixmap *pm) const;
    void DrawBarRegionPixmap(cPixmap *pm) const;
    void DrawFooterCurPixmap(cPixmap *pm) const;
    void DrawFooterCenterPixmap(cPixmap *pm, const std::string &rem) const;
    void DrawFooterTotPixmap(cPixmap *pm) const;
    void DrawFooterAllPixmap(cPixmap *pm, const std::string &rem) const;
    void DrawReplayBarPixmap(cPixmap *pm, int x, int y, int w, int h, tColor outerBg) const;
    void RenderPixmap(const std::string &rem);
    void RenderBitmap();

public:
    explicit cSkinAvgDisplayReplay(bool ModeOnly);
    ~cSkinAvgDisplayReplay() override = default;

    void SetMarks(const cMarks *Marks) override;
    void SetErrors(const cErrors *Errors) override;
    void SetRecording(const cRecording *Recording) override;
    void SetTitle(const char *Title) override;
    void SetMode(bool Play, bool Forward, int Speed) override;
    void SetProgress(int Current, int Total) override;
    void SetCurrent(const char *Current) override;
    void SetTotal(const char *Total) override;
    void SetJump(const char *Jump) override;
    void SetMessage(eMessageType Type, const char *Text) override;
    void Flush(void) override;
};

} // namespace skinavg
