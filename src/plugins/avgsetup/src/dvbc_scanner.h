/* SPDX-License-Identifier: GPL-2.0-only
 * Live DVB-C channel scanner & per-tuner reception probe using standard VDR 2.8.4
 * cDevice / cFilter / libsi interfaces (works natively with mcli without /dev/dvb).
 */
#pragma once

#include "channel_order.h"

#include <vdr/thread.h>

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

namespace avgsetup {

struct CableTransponder {
    int freqKhz = 0;
    int qam = 256;
    int srate = 6900;

    bool operator==(const CableTransponder &o) const
    {
        return freqKhz == o.freqKhz && qam == o.qam && srate == o.srate;
    }
};

struct TunerProbeEntry {
    int index = 0;
    std::string name;
    std::string type;
    bool locked = false;
    int strength = -1; // 0..100 or -1
    int quality = -1;  // 0..100 or -1
    int freqKhz = 0;
    std::string statusText;
};

struct TunerProbeSnapshot {
    bool running = false;
    bool done = false;
    int totalCableTuners = 0;
    int totalSatTuners = 0;
    int lockedTuners = 0;
    std::string summary;
    std::vector<TunerProbeEntry> tuners;
};

enum class ScanPhase {
    Idle,
    Running,
    Done,
    Cancelled,
    Error,
};

struct ScanPreviewItem {
    std::string name;
    bool radio = false;
    bool encrypted = false;
    bool hd = false;
    bool hevc = false;
    int freqKhz = 0;
};

struct ScanConfig {
    std::string delivery = "dvb-c";      // "dvb-c" or "dvb-s"
    std::string orbitalPosition;         // e.g. "S19.2E" for dvb-s
    std::string providerId;              // empty = "Automatisch suchen"
    std::string providerName;            // human-readable display name
    int expectedNetworkId = 0;           // 0 = accept any NIT actual
    int defaultSymbolRate = 6900;
    std::vector<CableTransponder> startTransponders;
    std::vector<TransponderSeed> satStartTransponders;
    bool hasOrderProfile = false;
    ChannelOrderProfile orderProfile;
};

struct ScanSnapshot {
    ScanPhase phase = ScanPhase::Idle;
    bool usedNit = false;
    bool providerConfirmed = false;
    std::string providerName;
    int expectedNetworkId = 0;
    int detectedNetworkId = 0;
    std::string networkName;
    CableTransponder currentTp;
    int tpDone = 0;
    int tpTotal = 0;
    int signalStrength = -1;
    int signalQuality = -1;
    int tvFta = 0;
    int tvEncrypted = 0;
    int radioFta = 0;
    int radioEncrypted = 0;
    int hevcCount = 0;
    MergeStats mergeStats;
    std::string errorMessage;
    std::vector<ScanPreviewItem> recent;
    std::vector<ScanPreviewItem> allFound;
};

// Pure helper: builds standard German/European automatic DVB-C probe list (NIT seeds first).
std::vector<CableTransponder> BuildDefaultCableGrid();

// Pure helper: builds probe queue with provider start transponders first, then fallback grid.
std::vector<CableTransponder> BuildProviderCableGrid(const ScanConfig &cfg);

class DvbcTunerProber : private cThread {
public:
    DvbcTunerProber();
    ~DvbcTunerProber() override;

    void StartProbe();
    void StopProbe();
    TunerProbeSnapshot Snapshot() const;

protected:
    void Action() override;

private:
    mutable std::mutex mu_;
    TunerProbeSnapshot snap_;
    std::atomic<bool> cancel_{false};
};

class DvbcScanner : private cThread {
public:
    DvbcScanner();
    ~DvbcScanner() override;

    bool StartScan(const ScanConfig &cfg = ScanConfig{});
    void CancelScan();
    ScanSnapshot Snapshot() const;
    bool IsRunning() const;

protected:
    void Action() override;

private:
    mutable std::mutex mu_;
    ScanConfig cfg_;
    ScanSnapshot snap_;
    std::atomic<bool> cancel_{false};
    int lockTimeoutMs_ = 1200;
    int siTimeoutMs_ = 3500;
    int nitWaitMs_ = 2000;
};

} // namespace avgsetup
