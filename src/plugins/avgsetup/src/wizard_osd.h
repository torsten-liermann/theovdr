/* SPDX-License-Identifier: GPL-2.0-only
 * ReelBox Signal (avg) true-color Layer-0 cPixmap OSD for:
 *   - 6-step First-Time Setup Wizard (Ersteinrichtung)
 *   - Standalone Live DVB-C Channel Scanner (Sendersuche)
 *   - Two-step Confirmed Factory Reset for Handover (Fuer Weitergabe zuruecksetzen)
 */
#pragma once

#include "dvbc_scanner.h"

#include <vdr/font.h>
#include <vdr/osd.h>
#include <vdr/osdbase.h>

#include <functional>
#include <string>
#include <vector>

namespace avgsetup {

enum class OsdMode {
    Wizard,
    StandaloneScan,
    FactoryReset,
    SoftwareUpdate,
    VideoSettings,
    AutoResOffer,
};

struct WizardCallbacks {
    std::function<void()> onWizardFinished;
    std::function<void()> onAutoResOfferDone;
    std::function<void(int step)> onStepChanged;
    std::function<void()> onClosed;
};

class cAvgSetupOsd : public cOsdObject {
public:
    cAvgSetupOsd(OsdMode mode, WizardCallbacks cb, std::string preselectProviderId = "", bool autoStartScan = false);
    ~cAvgSetupOsd() override;

    void Show() override;
    eOSState ProcessKey(eKeys Key) override;

    int CurrentStep() const { return step_; }
    OsdMode Mode() const { return mode_; }
    ScanSnapshot LastScanSnapshot() const { return scanner_.Snapshot(); }

private:
    static constexpr int kW = 720;
    static constexpr int kH = 576;

    OsdMode mode_;
    WizardCallbacks cb_;
    std::string preselectProviderId_;
    bool autoStartScan_ = false;

    cOsd *osd_ = nullptr;
    cPixmap *pm_ = nullptr;

    cFont *fHead_ = nullptr;
    cFont *fSub_ = nullptr;
    cFont *fBody_ = nullptr;
    cFont *fSmall_ = nullptr;
    cFont *fMono_ = nullptr;

    // Wizard state (steps 1..6)
    int step_ = 1;
    int cursor_ = 0;

    // Step 1: language
    struct LangOption {
        std::string locale;
        std::string label;
        std::string audioCode;
    };
    std::vector<LangOption> langs_;
    int langIdx_ = 0;

    // Step 2 / VideoSettings: video & audio + EDID-filtered resolution options
    struct ResOption {
        std::string id;         // "auto", "1080i50", "720p50", "576p50"
        std::string label;
        std::string shortLabel;
        int autoFmt = 1;
        int hdRes = 0;
        int hdInt = 1;
        int hdNorm = 0;
    };
    std::vector<ResOption> resOptions_;
    bool edidOk_ = false;
    std::string edidMonitor_;
    std::string edidUsableStr_;
    int aspectIdx_ = 0;  // 0 = 16:9, 1 = 4:3
    int scaleIdx_ = 0;   // 0 = Seitenverhaeltnis, 1 = Fuellen, 2 = Zuschneiden
    int resIdx_ = 0;     // index into resOptions_ (0 = Automatisch (wie gesendet))
    int audioIdx_ = 0;   // 0 = HDMI Stereo (PCM), 1 = HDMI Dolby Digital, 2 = Analog/Klinke

    // 15-second mode confirmation when TV EDID is missing
    bool confirmActive_ = false;
    int64_t confirmDeadlineMs_ = 0;
    std::string confirmPrevResId_;
    int confirmPrevAutoFmt_ = 0;
    int confirmPrevHdRes_ = 1;
    int confirmPrevHdInt_ = 0;
    int confirmPrevHdNorm_ = 0;
    bool confirmFinishAfter_ = false; // wizard -> step 3, else close

    // One-time auto-resolution offer for existing boxes
    int offerChoice_ = 1; // 0 = bisherige behalten, 1 = auf Automatisch umstellen
    std::string offerCurrentLabel_;

    // Step 3: tuner probe
    DvbcTunerProber prober_;
    bool probeStarted_ = false;

    // Step 4 / StandaloneScan: provider selection + channel scan
    ProviderCatalog catalog_;
    int countryIdx_ = 0;
    int providerIdx_ = 0; // 0 = "Automatisch suchen", 1..N = filtered providers for country
    int scanCursor_ = 1;  // 0 = Land, 1 = Anbieter (default focus on Anbieter)
    DvbcScanner scanner_;
    bool previewRadio_ = false;
    int previewScroll_ = 0;

    // Step 5: network & QR
    std::string lanIp_;
    std::string lanIface_;
    std::string pairPin_;
    std::string pairQrToken_;
    int64_t lastNetRefreshMs_ = 0;

    // Factory reset state
    int resetStage_ = 1; // 1 = overview + confirm 1/2, 2 = final confirm 2/2, 3 = running, 4 = error
    int resetChoice_ = 0; // 0 = Nein (Abbrechen), 1 = Ja (Endgueltig loeschen)
    std::string resetError_;

    // Software update state (TV confirmation required!)
    struct UpdateUiState {
        bool loaded = false;
        bool checking = false;
        bool available = false;
        bool canInstall = false;
        bool running = false;
        std::string currentVersion;
        std::string latestVersion;
        std::string releaseDate;
        std::string activeSlot;
        std::string freeSlot;
        std::string blockedReason;
        std::string checkState;   // "ok", "error", "unverified"
        std::string checkError;
        std::string lastCheck;
        std::string lastSuccess;
        std::string failedSince;
        std::string checkHint;
        std::vector<std::string> changes;
        int choice = 0; // 0 = Nein (Spaeter), 1 = Ja (Installieren)
        std::string statusMsg;
    };
    UpdateUiState upd_;

    int64_t lastRedrawMs_ = 0;
    bool dirty_ = true;
    ScanPhase lastDrawnScanPhase_ = ScanPhase::Idle;

    void LoadFonts();
    void FreeFonts();
    void LoadEdidAndResOptions();
    void LoadCurrentSettings();
    void LoadProviderSelection();
    void SaveProviderSelection();
    std::vector<const ProviderEntry *> CurrentCountryProviders() const;
    ScanConfig BuildSelectedScanConfig() const;
    void StartSelectedScan();
    void ApplyLanguage();
    void ApplyVideoAudio(bool saveNow = true);
    void RevertPendingVideoMode();
    bool BeginVideoApplyWithConfirm(bool fromWizard);
    void RefreshNetworkInfo(bool force);
    void EnterStep(int newStep);
    void StartFactoryReset();
    void RefreshSoftwareUpdateInfo(bool forceRefresh);
    void StartConfirmedSoftwareUpdate();

    void Draw();
    void DrawHeader(const std::string &title, const std::string &rightTag, int stepNum, int stepTotal);
    void DrawFooter(const char *red, const char *green, const char *yellow, const char *blue);
    void DrawCard(int x, int y, int w, int h, tColor fill, tColor border);
    void DrawProgressBar(int x, int y, int w, int h, int pct, tColor fillCol);
    void DrawBadge(int x, int y, const char *text, tColor fg, tColor bg);
    std::string FitText(const std::string &txt, int maxW, const cFont *font) const;

    void DrawStepLanguage();
    void DrawStepVideoAudio(bool standalone = false);
    void DrawModeConfirm();
    void DrawAutoResOffer();
    void DrawStepTunerProbe();
    void DrawStepScan(bool standalone);
    void DrawStepNetworkQr();
    void DrawStepDone();
    void DrawFactoryReset();
    void DrawSoftwareUpdate();

    eOSState ProcessWizardKey(eKeys Key);
    eOSState ProcessVideoSettingsKey(eKeys Key);
    eOSState ProcessAutoResOfferKey(eKeys Key);
    eOSState ProcessModeConfirmKey(eKeys Key);
    eOSState ProcessScanKey(eKeys Key, bool standalone);
    eOSState ProcessFactoryResetKey(eKeys Key);
    eOSState ProcessSoftwareUpdateKey(eKeys Key);
};

} // namespace avgsetup
