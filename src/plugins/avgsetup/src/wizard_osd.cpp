/* SPDX-License-Identifier: GPL-2.0-only
 * ReelBox Signal (avg) true-color Layer-0 cPixmap OSD for Ersteinrichtung,
 * Sendersuche and Fuer Weitergabe zuruecksetzen.
 */
#include "produkt_gen.h"
#include "wizard_osd.h"
#include "qr_code.h"

#include <vdr/channels.h>
#include <vdr/config.h>
#include <vdr/device.h>
#include <vdr/i18n.h>
#include <vdr/menu.h>
#include <vdr/plugin.h>
#include <vdr/skins.h>
#include <vdr/timers.h>
#include <vdr/tools.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fstream>
#include <sstream>
#include <sys/stat.h>
#include <unistd.h>

namespace avgsetup {

namespace {

// Exact ReelBox Signal palette from design/signal.json
constexpr tColor kBgOsd       = 0xF50D1B26;
constexpr tColor kBgSolid     = 0xFF0D1B26;
constexpr tColor kSurface     = 0xFF182C3A;
constexpr tColor kSurfaceAlt  = 0xFF26404F;
constexpr tColor kBorder      = 0xFF33495B;
constexpr tColor kHighlight   = 0xFFC0EE69;
constexpr tColor kText        = 0xFFF3F8FC;
constexpr tColor kTextActive  = 0xFF0C1820;
constexpr tColor kTextSoft    = 0xFFA9BCCB;
constexpr tColor kTextMuted   = 0xFFD5E1EA;
constexpr tColor clrRed        = 0xFFFF4D55;
constexpr tColor clrGreen      = 0xFF35D06F;
constexpr tColor clrYellow     = 0xFFFFD21F;
constexpr tColor clrBlue       = 0xFF3B8CFF;
constexpr tColor kInfoBg      = 0xFF163A2B;
constexpr tColor kWarnBg      = 0xFF4D3B10;
constexpr tColor kWarnFg      = 0xFFFFF8E1;
constexpr tColor kErrBg       = 0xFF5A1A22;
constexpr tColor kWhite       = 0xFFFFFFFF;
constexpr tColor kBlack       = 0xFF000000;

constexpr int kMarginX = 20;
constexpr int kHeaderH = 44;
constexpr int kFooterH = 38;

static int64_t NowMs()
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000LL + ts.tv_nsec / 1000000LL;
}

static std::string ReadFirstLine(const char *path)
{
    std::ifstream f(path);
    if (!f) return "";
    std::string line;
    std::getline(f, line);
    while (!line.empty() && (line.back() == '\r' || line.back() == '\n' || line.back() == ' '))
        line.pop_back();
    return line;
}

static cFont *CreateLatoFont(int px, int weight)
{
    static const char *heavyNames[] = {"Lato:Heavy", "Lato:Bold", "Sans:Bold", nullptr};
    static const char *boldNames[]  = {"Lato:Bold", "Lato:Semibold", "Sans:Bold", nullptr};
    static const char *regNames[]   = {"Lato:Regular", "Lato", "Sans", nullptr};
    const char **names = (weight >= 2) ? heavyNames : ((weight == 1) ? boldNames : regNames);
    for (int i = 0; names[i]; i++) {
        cFont *f = cFont::CreateFont(names[i], px);
        if (f && f->Height() > 0) return f;
        delete f;
    }
    return cFont::CreateFont(Setup.FontOsd, px);
}

static cFont *CreateMonoFont(int px)
{
    static const char *names[] = {"DejaVu Sans Mono:Bold", "DejaVu Sans Mono", "Monospace", nullptr};
    for (int i = 0; names[i]; i++) {
        cFont *f = cFont::CreateFont(names[i], px);
        if (f && f->Height() > 0) return f;
        delete f;
    }
    return cFont::CreateFont(Setup.FontFix, px);
}

static int ReadSetupInt(const char *pluginName, const char *key, int defVal)
{
    if (!pluginName || !key) return defVal;
    for (cSetupLine *line = Setup.First(); line; line = Setup.Next(line)) {
        if (line->Plugin() && strcasecmp(line->Plugin(), pluginName) == 0 &&
            line->Name() && strcasecmp(line->Name(), key) == 0 && line->Value()) {
            return atoi(line->Value());
        }
    }
    return defVal;
}

static void StorePluginParam(const char *pluginName, const char *key, int val)
{
    char buf[32];
    snprintf(buf, sizeof(buf), "%d", val);
    if (cPlugin *p = cPluginManager::GetPlugin(pluginName)) {
        p->SetupStore(key, val);
        p->SetupParse(key, buf);
    } else {
        for (cSetupLine *line = Setup.First(); line; line = Setup.Next(line)) {
            if (line->Plugin() && strcasecmp(line->Plugin(), pluginName) == 0 &&
                line->Name() && strcasecmp(line->Name(), key) == 0) {
                Setup.Del(line);
                break;
            }
        }
        Setup.Add(new cSetupLine(key, buf, pluginName));
    }
}

static std::string ReadSetupString(const char *pluginName, const char *key, const char *defVal)
{
    if (!pluginName || !key) return defVal ? defVal : "";
    for (cSetupLine *line = Setup.First(); line; line = Setup.Next(line)) {
        if (line->Plugin() && strcasecmp(line->Plugin(), pluginName) == 0 &&
            line->Name() && strcasecmp(line->Name(), key) == 0 && line->Value()) {
            return line->Value();
        }
    }
    return defVal ? defVal : "";
}

static void StorePluginString(const char *pluginName, const char *key, const std::string &val)
{
    if (cPlugin *p = cPluginManager::GetPlugin(pluginName)) {
        p->SetupStore(key, val.c_str());
        p->SetupParse(key, val.c_str());
    } else {
        for (cSetupLine *line = Setup.First(); line; line = Setup.Next(line)) {
            if (line->Plugin() && strcasecmp(line->Plugin(), pluginName) == 0 &&
                line->Name() && strcasecmp(line->Name(), key) == 0) {
                Setup.Del(line);
                break;
            }
        }
        Setup.Add(new cSetupLine(key, val.c_str(), pluginName));
    }
}

static bool HasActiveRecordings()
{
    if (cRecordControls::Active()) return true;
    LOCK_TIMERS_READ;
    for (const cTimer *t = Timers->First(); t; t = Timers->Next(t)) {
        if (t->Recording()) return true;
    }
    return false;
}

} // namespace

cAvgSetupOsd::cAvgSetupOsd(OsdMode mode, WizardCallbacks cb, std::string preselectProviderId, bool autoStartScan)
    : mode_(mode), cb_(std::move(cb)), preselectProviderId_(std::move(preselectProviderId)), autoStartScan_(autoStartScan)
{
    LoadFonts();
    LoadCurrentSettings();
    LoadProviderSelection();
}

cAvgSetupOsd::~cAvgSetupOsd()
{
    prober_.StopProbe();
    scanner_.CancelScan();
    delete osd_;
    osd_ = nullptr;
    pm_ = nullptr;
    FreeFonts();
    if (cb_.onClosed) cb_.onClosed();
}

void cAvgSetupOsd::LoadFonts()
{
    fHead_  = CreateLatoFont(22, 2);
    fSub_   = CreateLatoFont(17, 1);
    fBody_  = CreateLatoFont(16, 0);
    fSmall_ = CreateLatoFont(14, 0);
    fMono_  = CreateMonoFont(15);
}

void cAvgSetupOsd::FreeFonts()
{
    delete fHead_;  fHead_ = nullptr;
    delete fSub_;   fSub_ = nullptr;
    delete fBody_;  fBody_ = nullptr;
    delete fSmall_; fSmall_ = nullptr;
    delete fMono_;  fMono_ = nullptr;
}

void cAvgSetupOsd::LoadEdidAndResOptions()
{
    edidOk_ = false;
    edidMonitor_.clear();
    edidUsableStr_.clear();

    std::string edidMfg;
    auto parseLine = [&](const std::string &line) {
        auto eq = line.find('=');
        if (eq == std::string::npos) return;
        std::string k = line.substr(0, eq);
        std::string v = line.substr(eq + 1);
        while (!v.empty() && (v.back() == '\r' || v.back() == '\n' || v.back() == ' ')) v.pop_back();
        if (k == "edid_ok") edidOk_ = (atoi(v.c_str()) != 0);
        else if (k == "manufacturer" && v != "-") edidMfg = v;
        else if (k == "monitor" && v != "-") edidMonitor_ = v;
        else if ((k == "usable" || k == "usable_modes") && v != "none") edidUsableStr_ = v;
    };

    std::ifstream ef("/run/ehd.edid");
    if (ef) {
        std::string line;
        while (std::getline(ef, line)) parseLine(line);
    } else if (cPlugin *rb = cPluginManager::GetPlugin("reelbox")) {
        int rc = 250;
        cString reply = rb->SVDRPCommand("EDID", "", rc);
        if (*reply) {
            std::istringstream iss(*reply);
            std::string tok;
            while (iss >> tok) parseLine(tok);
        }
    }
    if (!edidMfg.empty() && !edidMonitor_.empty() && edidMonitor_.find(edidMfg) == std::string::npos) {
        edidMonitor_ = edidMfg + " " + edidMonitor_;
    } else if (edidMonitor_.empty() && !edidMfg.empty()) {
        edidMonitor_ = edidMfg;
    }

    auto hasToken = [&](const char *tok) -> bool {
        if (!edidOk_) return true; // Without EDID, offer all card-supported modes with 15s confirm
        std::string hay = "," + edidUsableStr_ + ",";
        std::string ndl = std::string(",") + tok + ",";
        return hay.find(ndl) != std::string::npos;
    };

    resOptions_.clear();
    resOptions_.push_back({"auto", "Automatisch (wie gesendet)", "Automatisch", 1, 0, 1, 0});
    if (hasToken("1080i50"))
        resOptions_.push_back({"1080i50", "1080i50 (fest)", "1080i50", 0, 0, 1, 0});
    if (hasToken("720p50"))
        resOptions_.push_back({"720p50", "720p50 (fest)", "720p50", 0, 1, 0, 0});
    if (hasToken("576p50"))
        resOptions_.push_back({"576p50", "576p50 (fest)", "576p50", 0, 2, 0, 0});

    if (resOptions_.size() == 1) {
        resOptions_.push_back({"720p50", "720p50 (fest)", "720p50", 0, 1, 0, 0});
    }
}

void cAvgSetupOsd::LoadCurrentSettings()
{
    LoadEdidAndResOptions();

    langs_.clear();
    langs_.push_back({"de_DE", "Deutsch (Deutschland)", "deu"});
    langs_.push_back({"en_US", "English", "eng"});
    langIdx_ = (Setup.OSDLanguage[0] && strncmp(Setup.OSDLanguage, "en", 2) == 0) ? 1 : 0;

    int dispType = ReadSetupInt("reelbox", "HDDisplayType", 1);
    aspectIdx_ = (dispType == 0) ? 1 : 0;

    int hdAspect = ReadSetupInt("reelbox", "HDAspect", 1);
    if (hdAspect == 0) scaleIdx_ = 1;
    else if (hdAspect == 2) scaleIdx_ = 2;
    else scaleIdx_ = 0;

    bool hasAutoKey = false;
    bool hasResKey = false;
    for (cSetupLine *line = Setup.First(); line; line = Setup.Next(line)) {
        if (!line->Plugin() || strcasecmp(line->Plugin(), "reelbox") != 0 || !line->Name()) continue;
        if (strcasecmp(line->Name(), "HDauto_format") == 0) hasAutoKey = true;
        if (strcasecmp(line->Name(), "HDResolution") == 0) hasResKey = true;
    }
    int hdAuto = hasAutoKey ? ReadSetupInt("reelbox", "HDauto_format", 1) : (hasResKey ? 0 : 1);
    int hdRes = ReadSetupInt("reelbox", "HDResolution", 0);
    int hdInt = ReadSetupInt("reelbox", "HDintProg", 1);
    int hdNorm = ReadSetupInt("reelbox", "HDnorm", 0);

    std::string curId = "auto";
    if (!hdAuto) {
        if (hdRes == 0) curId = "1080i50";
        else if (hdRes == 2) curId = "576p50";
        else curId = "720p50";
    }
    offerCurrentLabel_ = (curId == "auto") ? "Automatisch (wie gesendet)" : curId;
    confirmPrevResId_ = curId;
    confirmPrevAutoFmt_ = hdAuto;
    confirmPrevHdRes_ = hdRes;
    confirmPrevHdInt_ = hdInt;
    confirmPrevHdNorm_ = hdNorm;

    resIdx_ = 0;
    for (size_t i = 0; i < resOptions_.size(); i++) {
        if (resOptions_[i].id == curId) {
            resIdx_ = static_cast<int>(i);
            break;
        }
    }

    int overHdmi = ReadSetupInt("reelbox", "AudioOverHDMI", 1);
    int ac3 = ReadSetupInt("reelbox", "Ac3", 0);
    if (!overHdmi) audioIdx_ = 2;
    else if (ac3) audioIdx_ = 1;
    else audioIdx_ = 0;
}

void cAvgSetupOsd::LoadProviderSelection()
{
    catalog_ = LoadActiveProviderCatalog();
    countryIdx_ = 0;
    providerIdx_ = 0;
    scanCursor_ = 1;

    std::string savedCountry = ReadSetupString("avgsetup", "Country", "DE");
    std::string savedProv = preselectProviderId_.empty()
        ? ReadSetupString("avgsetup", "Provider", "")
        : preselectProviderId_;

    // If a specific provider ID was passed, jump straight to its country + index
    if (!savedProv.empty() && savedProv != "auto") {
        if (const ProviderEntry *pe = catalog_.FindProvider(savedProv)) {
            savedCountry = pe->country;
        }
    }

    for (size_t i = 0; i < catalog_.countries.size(); i++) {
        if (catalog_.countries[i].code == savedCountry) {
            countryIdx_ = static_cast<int>(i);
            break;
        }
    }

    auto provs = CurrentCountryProviders();
    if (!savedProv.empty() && savedProv != "auto") {
        for (size_t i = 0; i < provs.size(); i++) {
            if (provs[i]->id == savedProv) {
                providerIdx_ = static_cast<int>(i + 1); // 0 is "Automatisch suchen"
                break;
            }
        }
    }
}

void cAvgSetupOsd::SaveProviderSelection()
{
    std::string ccode = "DE";
    if (!catalog_.countries.empty() && countryIdx_ >= 0 &&
        countryIdx_ < static_cast<int>(catalog_.countries.size())) {
        ccode = catalog_.countries[static_cast<size_t>(countryIdx_)].code;
    }
    auto provs = CurrentCountryProviders();
    std::string pid = "auto";
    if (providerIdx_ > 0 && providerIdx_ <= static_cast<int>(provs.size())) {
        pid = provs[static_cast<size_t>(providerIdx_ - 1)]->id;
    }
    StorePluginString("avgsetup", "Country", ccode);
    StorePluginString("avgsetup", "Provider", pid);
    Setup.Save();
}

std::vector<const ProviderEntry *> cAvgSetupOsd::CurrentCountryProviders() const
{
    std::string ccode;
    if (!catalog_.countries.empty() && countryIdx_ >= 0 &&
        countryIdx_ < static_cast<int>(catalog_.countries.size())) {
        ccode = catalog_.countries[static_cast<size_t>(countryIdx_)].code;
    }
    auto out = catalog_.ProvidersFor(ccode, "dvb-c");
    // Also expose prepared DVB-S/S2 satellite profiles when Sat tuners exist or a Sat ID was requested
    bool hasSat = (prober_.Snapshot().totalSatTuners > 0) ||
                  (preselectProviderId_.rfind("sat-", 0) == 0);
    if (!hasSat) {
        int s192 = cSource::FromString("S19.2E");
        for (int i = 0; i < cDevice::NumDevices(); i++) {
            cDevice *d = cDevice::GetDevice(i);
            if (d && d->ProvidesSource(s192)) { hasSat = true; break; }
        }
    }
    if (hasSat) {
        auto sats = catalog_.ProvidersFor("", "dvb-s");
        out.insert(out.end(), sats.begin(), sats.end());
    }
    return out;
}

ScanConfig cAvgSetupOsd::BuildSelectedScanConfig() const
{
    ScanConfig cfg;
    std::string ccode = "DE";
    if (!catalog_.countries.empty() && countryIdx_ >= 0 &&
        countryIdx_ < static_cast<int>(catalog_.countries.size())) {
        ccode = catalog_.countries[static_cast<size_t>(countryIdx_)].code;
    }

    auto provs = CurrentCountryProviders();
    if (providerIdx_ > 0 && providerIdx_ <= static_cast<int>(provs.size())) {
        const ProviderEntry *pe = provs[static_cast<size_t>(providerIdx_ - 1)];
        cfg.delivery = pe->delivery;
        cfg.orbitalPosition = pe->orbitalPosition;
        cfg.providerId = pe->id;
        cfg.providerName = pe->name;
        cfg.expectedNetworkId = pe->networkId;
        cfg.defaultSymbolRate = pe->symbolRate;
        if (pe->delivery == "dvb-s") {
            cfg.satStartTransponders = pe->startFrequencies;
        } else {
            for (const auto &sf : pe->startFrequencies) {
                if (sf.qam > 0) {
                    cfg.startTransponders.push_back(CableTransponder{sf.freqKhz, sf.qam, sf.srate});
                }
            }
        }
        if (const ChannelOrderProfile *ord = catalog_.FindOrder(pe->orderId)) {
            cfg.hasOrderProfile = true;
            cfg.orderProfile = *ord;
        }
    } else {
        cfg.providerId.clear();
        cfg.providerName = "Automatisch suchen";
        cfg.expectedNetworkId = 0;
        cfg.defaultSymbolRate = 6900;
        std::string orderId = (ccode == "AT") ? "at-standard" : ((ccode == "CH") ? "ch-standard" : "de-standard");
        if (const ChannelOrderProfile *ord = catalog_.FindOrder(orderId)) {
            cfg.hasOrderProfile = true;
            cfg.orderProfile = *ord;
        }
    }
    return cfg;
}

void cAvgSetupOsd::StartSelectedScan()
{
    SaveProviderSelection();
    ScanConfig cfg = BuildSelectedScanConfig();
    scanner_.StartScan(cfg);
    dirty_ = true;
}

void cAvgSetupOsd::ApplyLanguage()
{
    if (langIdx_ < 0 || langIdx_ >= static_cast<int>(langs_.size())) return;
    const auto &sel = langs_[static_cast<size_t>(langIdx_)];
    strn0cpy(Setup.OSDLanguage, sel.locale.c_str(), sizeof(Setup.OSDLanguage));
    I18nSetLocale(Setup.OSDLanguage);
    int langCodeIdx = I18nLanguageIndex(sel.audioCode.c_str());
    if (langCodeIdx >= 0) {
        Setup.AudioLanguages[0] = langCodeIdx;
        Setup.AudioLanguages[1] = -1;
        Setup.EPGLanguages[0] = langCodeIdx;
        Setup.EPGLanguages[1] = -1;
    }
    Setup.Save();
    isyslog("avgsetup: Sprache gesetzt auf %s (%s)", sel.locale.c_str(), sel.label.c_str());
}

void cAvgSetupOsd::ApplyVideoAudio(bool saveNow)
{
    if (resOptions_.empty()) LoadEdidAndResOptions();
    const ResOption &opt = resOptions_[static_cast<size_t>(std::clamp(resIdx_, 0, static_cast<int>(resOptions_.size()) - 1))];

    int dispType = (aspectIdx_ == 1) ? 0 : 1; // 1=16:9, 0=4:3
    int hdAspect = (scaleIdx_ == 1) ? 0 : ((scaleIdx_ == 2) ? 2 : 1);

    int overHdmi = (audioIdx_ == 2) ? 0 : 1;
    int overHd = 1;
    int ac3 = (audioIdx_ == 1) ? 1 : 0;

    StorePluginParam("reelbox", "HDDisplayType", dispType);
    StorePluginParam("reelbox", "HDAspect", hdAspect);
    StorePluginParam("reelbox", "HDauto_format", opt.autoFmt);
    StorePluginParam("reelbox", "HDResolution", opt.hdRes);
    StorePluginParam("reelbox", "HDintProg", opt.hdInt);
    StorePluginParam("reelbox", "HDnorm", opt.hdNorm);
    StorePluginParam("reelbox", "AudioOverHDMI", overHdmi);
    StorePluginParam("reelbox", "AudioOverHD", overHd);
    StorePluginParam("reelbox", "Ac3", ac3);
    if (cPlugin *rb = cPluginManager::GetPlugin("reelbox")) {
        char modeBuf[32];
        snprintf(modeBuf, sizeof(modeBuf), "%s", opt.id.c_str());
        rb->Service("SetVideoMode", modeBuf);
    }
    if (saveNow) Setup.Save();
    isyslog("avgsetup: Bild/Ton gesetzt: disp=%d aspect=%d mode=%s (auto=%d res=%d int=%d) hdmi=%d ac3=%d",
            dispType, hdAspect, opt.id.c_str(), opt.autoFmt, opt.hdRes, opt.hdInt, overHdmi, ac3);
}

void cAvgSetupOsd::RevertPendingVideoMode()
{
    StorePluginParam("reelbox", "HDauto_format", confirmPrevAutoFmt_);
    StorePluginParam("reelbox", "HDResolution", confirmPrevHdRes_);
    StorePluginParam("reelbox", "HDintProg", confirmPrevHdInt_);
    StorePluginParam("reelbox", "HDnorm", confirmPrevHdNorm_);
    if (cPlugin *rb = cPluginManager::GetPlugin("reelbox")) {
        char modeBuf[32];
        snprintf(modeBuf, sizeof(modeBuf), "%s", confirmPrevResId_.empty() ? "720p50" : confirmPrevResId_.c_str());
        rb->Service("SetVideoMode", modeBuf);
    }
    for (size_t i = 0; i < resOptions_.size(); i++) {
        if (resOptions_[i].id == confirmPrevResId_) {
            resIdx_ = static_cast<int>(i);
            break;
        }
    }
    confirmActive_ = false;
    dirty_ = true;
    isyslog("avgsetup: Rueckfall auf vorherigen HDMI-Modus %s", confirmPrevResId_.c_str());
}

bool cAvgSetupOsd::BeginVideoApplyWithConfirm(bool fromWizard)
{
    if (resOptions_.empty()) LoadEdidAndResOptions();
    const ResOption &opt = resOptions_[static_cast<size_t>(std::clamp(resIdx_, 0, static_cast<int>(resOptions_.size()) - 1))];
    bool changedMode = (opt.id != confirmPrevResId_);
    if (!edidOk_ && changedMode) {
        ApplyVideoAudio(false);
        confirmActive_ = true;
        confirmFinishAfter_ = fromWizard;
        confirmDeadlineMs_ = NowMs() + 15000;
        dirty_ = true;
        return true; // waiting for 15s confirmation
    }
    ApplyVideoAudio(true);
    confirmPrevResId_ = opt.id;
    confirmPrevAutoFmt_ = opt.autoFmt;
    confirmPrevHdRes_ = opt.hdRes;
    confirmPrevHdInt_ = opt.hdInt;
    confirmPrevHdNorm_ = opt.hdNorm;
    return false;
}

void cAvgSetupOsd::RefreshNetworkInfo(bool force)
{
    int64_t now = NowMs();
    if (!force && (now - lastNetRefreshMs_) < 1000) return;
    lastNetRefreshMs_ = now;

    std::string cidr = ReadFirstLine("/run/avg.address");
    auto slash = cidr.find('/');
    lanIp_ = (slash != std::string::npos) ? cidr.substr(0, slash) : cidr;
    lanIface_ = ReadFirstLine("/run/net.lan");
    pairPin_ = ReadFirstLine("/run/avgphone/pair.pin");
    pairQrToken_ = ReadFirstLine("/run/avgphone/pair.qr");
}

void cAvgSetupOsd::EnterStep(int newStep)
{
    if (step_ == 3 && newStep != 3) prober_.StopProbe();
    if (step_ == 4 && newStep != 4 && scanner_.IsRunning()) scanner_.CancelScan();

    step_ = std::clamp(newStep, 1, 6);
    cursor_ = 0;
    previewScroll_ = 0;
    dirty_ = true;

    if (step_ == 1) {
        cursor_ = langIdx_;
    } else if (step_ == 3) {
        probeStarted_ = true;
        prober_.StartProbe();
    } else if (step_ == 5) {
        RefreshNetworkInfo(true);
    }

    if (cb_.onStepChanged) cb_.onStepChanged(step_);
    isyslog("avgsetup: Ersteinrichtung Schritt %d von 6", step_);
}

void cAvgSetupOsd::Show()
{
    delete osd_;
    osd_ = cOsdProvider::NewOsd(0, 0);
    if (!osd_) {
        esyslog("avgsetup: Konnte OSD nicht oeffnen");
        return;
    }
    tArea area = {0, 0, kW - 1, kH - 1, 32};
    if (osd_->SetAreas(&area, 1) != oeOk) {
        tArea area8 = {0, 0, kW - 1, kH - 1, 8};
        osd_->SetAreas(&area8, 1);
    }
    pm_ = osd_->CreatePixmap(0, cRect(0, 0, kW, kH));

    if (mode_ == OsdMode::Wizard) {
        EnterStep(1);
    } else if (mode_ == OsdMode::StandaloneScan) {
        if (autoStartScan_) {
            StartSelectedScan();
        } else {
            dirty_ = true;
        }
    } else if (mode_ == OsdMode::FactoryReset) {
        resetStage_ = 1;
        resetChoice_ = 0;
        resetError_.clear();
        dirty_ = true;
    } else if (mode_ == OsdMode::SoftwareUpdate) {
        RefreshSoftwareUpdateInfo(false);
        dirty_ = true;
    } else if (mode_ == OsdMode::VideoSettings) {
        cursor_ = 2; // focus HDMI resolution
        dirty_ = true;
    } else if (mode_ == OsdMode::AutoResOffer) {
        offerChoice_ = 1;
        dirty_ = true;
    }
    Draw();
}

std::string cAvgSetupOsd::FitText(const std::string &txt, int maxW, const cFont *font) const
{
    if (!font || maxW <= 8) return "";
    if (font->Width(txt.c_str()) <= maxW) return txt;
    std::string out = txt;
    while (out.size() > 3) {
        // UTF-8 safe pop of one code point
        do {
            out.pop_back();
        } while (!out.empty() && ((static_cast<unsigned char>(out.back()) & 0xC0) == 0x80));
        std::string cand = out + "...";
        if (font->Width(cand.c_str()) <= maxW) return cand;
    }
    return "...";
}

void cAvgSetupOsd::DrawCard(int x, int y, int w, int h, tColor fill, tColor border)
{
    if (!pm_) return;
    pm_->DrawRectangle(cRect(x, y, w, h), border);
    if (w > 2 && h > 2) {
        pm_->DrawRectangle(cRect(x + 1, y + 1, w - 2, h - 2), fill);
    }
}

void cAvgSetupOsd::DrawProgressBar(int x, int y, int w, int h, int pct, tColor fillCol)
{
    if (!pm_) return;
    pct = std::clamp(pct, 0, 100);
    pm_->DrawRectangle(cRect(x, y, w, h), kBorder);
    if (w > 2 && h > 2) {
        pm_->DrawRectangle(cRect(x + 1, y + 1, w - 2, h - 2), kBgSolid);
        int fw = (w - 2) * pct / 100;
        if (fw > 0) {
            pm_->DrawRectangle(cRect(x + 1, y + 1, fw, h - 2), fillCol);
        }
    }
}

void cAvgSetupOsd::DrawBadge(int x, int y, const char *text, tColor fg, tColor bg)
{
    if (!pm_ || !fSmall_ || !text || !*text) return;
    int tw = fSmall_->Width(text);
    int bw = tw + 12;
    int bh = 20;
    pm_->DrawRectangle(cRect(x, y, bw, bh), bg);
    pm_->DrawText(cPoint(x + 6, y + (bh - fSmall_->Height()) / 2), text, fg, bg, fSmall_);
}

void cAvgSetupOsd::DrawHeader(const std::string &title, const std::string &rightTag, int stepNum, int stepTotal)
{
    pm_->DrawRectangle(cRect(0, 0, kW, kHeaderH), kSurface);
    pm_->DrawRectangle(cRect(0, kHeaderH - 2, kW, 2), kHighlight);
    pm_->DrawText(cPoint(kMarginX, (kHeaderH - fHead_->Height()) / 2), title.c_str(), kText, kSurface, fHead_);

    int rx = kW - kMarginX;
    if (stepTotal > 0) {
        int dotW = 14, dotGap = 5;
        int totalDotsW = stepTotal * dotW + (stepTotal - 1) * dotGap;
        int dx = rx - totalDotsW;
        int dy = (kHeaderH - 8) / 2;
        for (int i = 1; i <= stepTotal; i++) {
            tColor col = (i < stepNum) ? clrGreen : ((i == stepNum) ? kHighlight : kBorder);
            pm_->DrawRectangle(cRect(dx + (i - 1) * (dotW + dotGap), dy, dotW, 8), col);
        }
        rx = dx - 12;
    }
    if (!rightTag.empty()) {
        int rw = fSmall_->Width(rightTag.c_str());
        pm_->DrawText(cPoint(rx - rw, (kHeaderH - fSmall_->Height()) / 2),
                      rightTag.c_str(), kTextSoft, kSurface, fSmall_);
    }
}

void cAvgSetupOsd::DrawFooter(const char *red, const char *green, const char *yellow, const char *blue)
{
    int fy = kH - kFooterH;
    pm_->DrawRectangle(cRect(0, fy, kW, kFooterH), kSurface);
    pm_->DrawRectangle(cRect(0, fy, kW, 1), kBorder);

    const char *labels[4] = {red, green, yellow, blue};
    const tColor cols[4] = {clrRed, clrGreen, clrYellow, clrBlue};
    int slotW = (kW - 2 * kMarginX) / 4;
    for (int i = 0; i < 4; i++) {
        if (!labels[i] || !*labels[i]) continue;
        int sx = kMarginX + i * slotW;
        pm_->DrawRectangle(cRect(sx, fy + 10, 12, 16), cols[i]);
        std::string txt = FitText(labels[i], slotW - 20, fSmall_);
        pm_->DrawText(cPoint(sx + 18, fy + (kFooterH - fSmall_->Height()) / 2),
                      txt.c_str(), kText, kSurface, fSmall_);
    }
}

void cAvgSetupOsd::DrawStepLanguage()
{
    DrawHeader(std::string(PRODUKT_NAME_VERSION) + " · Sprache", "Schritt 1 von 6", 1, 6);

    int y = kHeaderH + 22;
    pm_->DrawText(cPoint(kMarginX, y), std::string("Willkommen bei " PRODUKT_NAME_VERSION " (" PRODUKT_SUBTITLE ")").c_str(), kHighlight, kBgOsd, fSub_);
    y += 28;
    pm_->DrawText(cPoint(kMarginX, y), "Bitte wählen Sie die gewünschte Menü- und Tonsprache:", kTextMuted, kBgOsd, fBody_);
    y += 38;

    for (size_t i = 0; i < langs_.size(); i++) {
        bool sel = (static_cast<int>(i) == cursor_);
        tColor bg = sel ? kHighlight : kSurface;
        tColor fg = sel ? kTextActive : kText;
        tColor br = sel ? kHighlight : kBorder;
        DrawCard(kMarginX, y, kW - 2 * kMarginX, 52, bg, br);
        pm_->DrawText(cPoint(kMarginX + 18, y + (52 - fSub_->Height()) / 2),
                      langs_[i].label.c_str(), fg, bg, fSub_);
        if (sel) {
            const char *tag = "Ausgewählt · OK für Weiter";
            int tw = fSmall_->Width(tag);
            pm_->DrawText(cPoint(kW - kMarginX - tw - 16, y + (52 - fSmall_->Height()) / 2),
                          tag, kTextActive, bg, fSmall_);
        }
        y += 64;
    }

    DrawCard(kMarginX, 340, kW - 2 * kMarginX, 92, kSurface, kBorder);
    pm_->DrawText(cPoint(kMarginX + 16, 356), "Bedienung mit der Fernbedienung:", kHighlight, kSurface, fSmall_);
    pm_->DrawText(cPoint(kMarginX + 16, 380), "Pfeiltasten ↑ ↓ wählen einen Punkt, ← → ändern Werte.", kTextMuted, kSurface, fSmall_);
    pm_->DrawText(cPoint(kMarginX + 16, 402), "Mit OK oder der grünen Taste gelangen Sie zum nächsten Schritt.", kTextMuted, kSurface, fSmall_);

    DrawFooter("Beenden", "Weiter", nullptr, nullptr);
}

void cAvgSetupOsd::DrawStepVideoAudio(bool standalone)
{
    if (standalone) {
        DrawHeader("Einstellungen · Bildformat & Ton", "HDMI", 0, 0);
    } else {
        DrawHeader("Ersteinrichtung · Bildformat & Ton", "Schritt 2 von 6", 2, 6);
    }

    int y = kHeaderH + 22;
    pm_->DrawText(cPoint(kMarginX, y), "Stellen Sie Fernseher-Format, Auflösung und HDMI-Ton ein (← / →):",
                  kTextMuted, kBgOsd, fBody_);
    y += 36;

    static const char *kAspectOpts[2] = {"16:9 (Breitbild)", "4:3 (Standard)"};
    static const char *kScaleOpts[3]  = {"Seitenverhältnis erhalten", "Bildschirm füllen", "Zuschneiden"};
    static const char *kAudioOpts[3]  = {"HDMI Stereo (PCM)", "HDMI Dolby Digital (Bitstream)", "Analog / Klinke"};

    if (resOptions_.empty()) LoadEdidAndResOptions();
    int ridx = std::clamp(resIdx_, 0, static_cast<int>(resOptions_.size()) - 1);

    struct Row { const char *label; std::string val; };
    Row rows[4] = {
        {"Bildformat",     kAspectOpts[std::clamp(aspectIdx_, 0, 1)]},
        {"Bildanpassung",  kScaleOpts[std::clamp(scaleIdx_, 0, 2)]},
        {"HDMI-Auflösung", resOptions_[static_cast<size_t>(ridx)].label},
        {"Tonausgabe",     kAudioOpts[std::clamp(audioIdx_, 0, 2)]},
    };

    for (int i = 0; i < 4; i++) {
        bool sel = (i == cursor_);
        tColor bg = sel ? kHighlight : kSurface;
        tColor fg = sel ? kTextActive : kText;
        tColor sub = sel ? kTextActive : kHighlight;
        DrawCard(kMarginX, y, kW - 2 * kMarginX, 56, bg, sel ? kHighlight : kBorder);
        pm_->DrawText(cPoint(kMarginX + 16, y + (56 - fSub_->Height()) / 2), rows[i].label, fg, bg, fSub_);
        std::string vtxt = sel ? ("←  " + rows[i].val + "  →") : rows[i].val;
        vtxt = FitText(vtxt, 460, fBody_);
        int vw = fBody_->Width(vtxt.c_str());
        pm_->DrawText(cPoint(kW - kMarginX - vw - 16, y + (56 - fBody_->Height()) / 2), vtxt.c_str(), sub, bg, fBody_);
        y += 68;
    }

    // Compact, neutral status line below the cards (no green recommendation box)
    y += 10;
    std::string edidLine;
    if (edidOk_) {
        std::string shownModes;
        for (size_t i = 1; i < resOptions_.size(); i++) {
            if (!shownModes.empty()) shownModes += ", ";
            shownModes += resOptions_[i].shortLabel;
        }
        edidLine = "Fernseher (EDID): " + (edidMonitor_.empty() ? "erkannt" : edidMonitor_)
                 + " · Unterstützte Modi: " + shownModes;
    } else {
        edidLine = "Fernseher ohne EDID-Rückmeldung · Moduswechsel mit 15-Sekunden-Bestätigung.";
    }
    pm_->DrawText(cPoint(kMarginX + 4, y), FitText(edidLine, kW - 2 * kMarginX - 8, fSmall_).c_str(),
                  kTextSoft, kBgOsd, fSmall_);
    pm_->DrawText(cPoint(kMarginX + 4, y + 24),
                  "Automatisch gibt 720p50-Sender in 720p50 und 1080i-Sender in 1080i50 aus.",
                  kTextMuted, kBgOsd, fSmall_);

    DrawFooter(standalone ? "Abbrechen" : "Zurück", standalone ? "Übernehmen" : "Weiter", "Standard", nullptr);
}

void cAvgSetupOsd::DrawModeConfirm()
{
    DrawHeader("HDMI-Auflösung bestätigen", "15-Sek.-Rückfall", 0, 0);
    int64_t remMs = std::max<int64_t>(0, confirmDeadlineMs_ - NowMs());
    int remSec = static_cast<int>((remMs + 999) / 1000);

    int ridx = std::clamp(resIdx_, 0, std::max(0, static_cast<int>(resOptions_.size()) - 1));
    std::string newLabel = resOptions_.empty() ? "Automatisch" : resOptions_[static_cast<size_t>(ridx)].label;

    int y = kHeaderH + 56;
    DrawCard(kMarginX, y, kW - 2 * kMarginX, 180, kSurface, kHighlight);
    pm_->DrawText(cPoint(kMarginX + 20, y + 20), "Ist das Fernsehbild klar sichtbar?", kHighlight, kSurface, fHead_);
    pm_->DrawText(cPoint(kMarginX + 20, y + 60),
                  FitText("Neuer Modus: " + newLabel, kW - 2 * kMarginX - 40, fSub_).c_str(),
                  kText, kSurface, fSub_);
    char cdBuf[128];
    snprintf(cdBuf, sizeof(cdBuf), "Ohne Bestätigung folgt in %d Sekunden der Rückfall auf %s.",
             remSec, confirmPrevResId_.empty() ? "720p50" : confirmPrevResId_.c_str());
    pm_->DrawText(cPoint(kMarginX + 20, y + 102), FitText(cdBuf, kW - 2 * kMarginX - 40, fBody_).c_str(),
                  kTextMuted, kSurface, fBody_);
    DrawProgressBar(kMarginX + 20, y + 142, kW - 2 * kMarginX - 40, 14, remSec * 100 / 15, kHighlight);

    DrawFooter("Zurücksetzen", "OK: Behalten", nullptr, nullptr);
}

void cAvgSetupOsd::DrawAutoResOffer()
{
    DrawHeader(std::string(PRODUKT_NAME_VERSION) + " · HDMI-Auflösung", "Neu", 0, 0);
    int y = kHeaderH + 22;

    DrawCard(kMarginX, y, kW - 2 * kMarginX, 152, kSurface, kBorder);
    pm_->DrawText(cPoint(kMarginX + 18, y + 16), "Automatische HDMI-Auflösung verfügbar", kHighlight, kSurface, fHead_);
    pm_->DrawText(cPoint(kMarginX + 18, y + 54),
                  "„Automatisch (wie gesendet)“ gibt 720p50-Sender (z. B. Das Erste HD, ZDF HD)",
                  kText, kSurface, fBody_);
    pm_->DrawText(cPoint(kMarginX + 18, y + 78),
                  "in 720p50 und 1080i-Sender in 1080i50 aus – ohne feste Vorgabe.",
                  kText, kSurface, fBody_);
    std::string curLine = "Ihre bisherige Einstellung bleibt unverändert: " + offerCurrentLabel_;
    pm_->DrawText(cPoint(kMarginX + 18, y + 114), FitText(curLine, kW - 2 * kMarginX - 36, fSmall_).c_str(),
                  kTextSoft, kSurface, fSmall_);
    y += 174;

    std::string opts[2] = {
        "Bisherige Einstellung behalten (" + offerCurrentLabel_ + ")",
        "Auf „Automatisch (wie gesendet)“ umstellen"
    };
    for (int i = 0; i < 2; i++) {
        bool sel = (offerChoice_ == i);
        tColor bg = sel ? kHighlight : kSurface;
        tColor fg = sel ? kTextActive : kText;
        DrawCard(kMarginX, y, kW - 2 * kMarginX, 58, bg, sel ? kHighlight : kBorder);
        pm_->DrawText(cPoint(kMarginX + 18, y + (58 - fSub_->Height()) / 2),
                      FitText(opts[i], kW - 2 * kMarginX - 36, fSub_).c_str(), fg, bg, fSub_);
        y += 72;
    }

    pm_->DrawText(cPoint(kMarginX + 4, y + 8),
                  "Jederzeit änderbar unter Menü → Einstellungen → Plugins → avgsetup → Bildformat & HDMI-Auflösung.",
                  kTextSoft, kBgOsd, fSmall_);

    DrawFooter("Behalten", "OK: Auswählen", nullptr, nullptr);
}

void cAvgSetupOsd::DrawStepTunerProbe()
{
    DrawHeader("Ersteinrichtung · Empfang prüfen", "Schritt 3 von 6", 3, 6);
    TunerProbeSnapshot ps = prober_.Snapshot();

    int y = kHeaderH + 18;
    tColor sumBg = ps.running ? kSurfaceAlt : (ps.lockedTuners > 0 ? kInfoBg : kWarnBg);
    tColor sumBr = ps.running ? clrBlue : (ps.lockedTuners > 0 ? clrGreen : clrYellow);
    DrawCard(kMarginX, y, kW - 2 * kMarginX, 46, sumBg, sumBr);
    pm_->DrawText(cPoint(kMarginX + 16, y + (46 - fSub_->Height()) / 2),
                  FitText(ps.summary, kW - 2 * kMarginX - 32, fSub_).c_str(),
                  ps.running ? kText : (ps.lockedTuners > 0 ? kText : kWarnFg), sumBg, fSub_);
    y += 62;

    if (ps.tuners.empty()) {
        DrawCard(kMarginX, y, kW - 2 * kMarginX, 110, kSurface, kBorder);
        pm_->DrawText(cPoint(kMarginX + 16, y + 20), "Es wurden noch keine Kabel-Tuner gemeldet.", kText, kSurface, fBody_);
        pm_->DrawText(cPoint(kMarginX + 16, y + 52), "Prüfen Sie das Antennenkabel am Kabeleingang und drücken Sie", kTextSoft, kSurface, fSmall_);
        pm_->DrawText(cPoint(kMarginX + 16, y + 74), "Gelb (Erneut prüfen), sobald der Empfang bereit ist.", kTextSoft, kSurface, fSmall_);
    } else {
        int maxRows = std::min(static_cast<int>(ps.tuners.size()), 4);
        for (int i = 0; i < maxRows; i++) {
            const auto &t = ps.tuners[static_cast<size_t>(i)];
            DrawCard(kMarginX, y, kW - 2 * kMarginX, 74, kSurface, t.locked ? clrGreen : kBorder);
            char head[128];
            snprintf(head, sizeof(head), "Tuner %d (%s · %s)", t.index, t.type.c_str(), t.name.c_str());
            pm_->DrawText(cPoint(kMarginX + 14, y + 10),
                          FitText(head, kW - 2 * kMarginX - 140, fSub_).c_str(), kText, kSurface, fSub_);

            const char *badgeTxt = t.locked ? "Empfang OK" : (ps.running ? "Prüfe..." : "Kein Signal");
            tColor badgeFg = t.locked ? kTextActive : (ps.running ? kText : kWarnFg);
            tColor badgeBg = t.locked ? clrGreen : (ps.running ? clrBlue : kWarnBg);
            int badgeW = fSmall_->Width(badgeTxt) + 12;
            DrawBadge(kW - kMarginX - 16 - badgeW, y + 10, badgeTxt, badgeFg, badgeBg);

            pm_->DrawText(cPoint(kMarginX + 14, y + 36),
                          FitText(t.statusText, 410, fSmall_).c_str(), kTextSoft, kSurface, fSmall_);

            int barX = kW - kMarginX - 220;
            int barW = 204;
            int pct = t.locked ? std::max(0, t.quality >= 0 ? t.quality : t.strength) : 0;
            DrawProgressBar(barX, y + 40, barW, 14, pct, t.locked ? kHighlight : kBorder);
            y += 84;
        }
    }

    DrawFooter("Zurück", "Weiter", "Erneut prüfen", nullptr);
}

void cAvgSetupOsd::DrawStepScan(bool standalone)
{
    ScanSnapshot sc = scanner_.Snapshot();
    lastDrawnScanPhase_ = sc.phase;
    if (standalone) {
        const char *tag = sc.usedNit ? "Netzsuche (NIT)"
                                     : (sc.phase == ScanPhase::Idle && providerIdx_ > 0 ? "Anbieterwahl" : "Automatische Suche");
        DrawHeader("Sendersuche (DVB-C)", tag, 0, 0);
    } else {
        DrawHeader("Ersteinrichtung · Sendersuche", "Schritt 4 von 6", 4, 6);
    }

    int y = kHeaderH + 16;

    if (sc.phase == ScanPhase::Idle) {
        auto provs = CurrentCountryProviders();
        std::string countryLabel = "Deutschland (DE)";
        if (!catalog_.countries.empty() && countryIdx_ >= 0 &&
            countryIdx_ < static_cast<int>(catalog_.countries.size())) {
            const auto &ce = catalog_.countries[static_cast<size_t>(countryIdx_)];
            countryLabel = ce.name + " (" + ce.code + ")";
        }

        const ProviderEntry *selProv = nullptr;
        std::string provLabel = "Automatisch suchen";
        if (providerIdx_ > 0 && providerIdx_ <= static_cast<int>(provs.size())) {
            selProv = provs[static_cast<size_t>(providerIdx_ - 1)];
            provLabel = selProv->name;
        }

        pm_->DrawText(cPoint(kMarginX, y), "Wählen Sie Land und Kabelanbieter (← / →) oder „Automatisch suchen“:",
                      kTextMuted, kBgOsd, fBody_);
        y += 30;

        // Row 0: Land
        {
            bool sel = (scanCursor_ == 0);
            tColor bg = sel ? kHighlight : kSurface;
            tColor fg = sel ? kTextActive : kText;
            tColor sub = sel ? kTextActive : kHighlight;
            DrawCard(kMarginX, y, kW - 2 * kMarginX, 48, bg, sel ? kHighlight : kBorder);
            pm_->DrawText(cPoint(kMarginX + 16, y + (48 - fSub_->Height()) / 2), "Land", fg, bg, fSub_);
            std::string vtxt = sel ? ("←  " + countryLabel + "  →") : countryLabel;
            vtxt = FitText(vtxt, 460, fBody_);
            int vw = fBody_->Width(vtxt.c_str());
            pm_->DrawText(cPoint(kW - kMarginX - vw - 16, y + (48 - fBody_->Height()) / 2), vtxt.c_str(), sub, bg, fBody_);
            y += 58;
        }

        // Row 1: Kabelanbieter
        {
            bool sel = (scanCursor_ == 1);
            tColor bg = sel ? kHighlight : kSurface;
            tColor fg = sel ? kTextActive : kText;
            tColor sub = sel ? kTextActive : kHighlight;
            DrawCard(kMarginX, y, kW - 2 * kMarginX, 48, bg, sel ? kHighlight : kBorder);
            pm_->DrawText(cPoint(kMarginX + 16, y + (48 - fSub_->Height()) / 2), "Kabelanbieter", fg, bg, fSub_);
            std::string vtxt = sel ? ("←  " + provLabel + "  →") : provLabel;
            vtxt = FitText(vtxt, 480, fBody_);
            int vw = fBody_->Width(vtxt.c_str());
            pm_->DrawText(cPoint(kW - kMarginX - vw - 16, y + (48 - fBody_->Height()) / 2), vtxt.c_str(), sub, bg, fBody_);
            y += 60;
        }

        // Provider detail box
        DrawCard(kMarginX, y, kW - 2 * kMarginX, 178, kSurface, kBorder);
        if (selProv) {
            std::string freqs;
            for (size_t i = 0; i < selProv->startFrequencies.size() && i < 5; i++) {
                if (i > 0) freqs += ", ";
                const auto &sf = selProv->startFrequencies[i];
                char fb[40];
                if (sf.freqKhz % 1000 == 0)
                    snprintf(fb, sizeof(fb), "%d MHz (%s)", sf.freqKhz / 1000, sf.modulation.c_str());
                else
                    snprintf(fb, sizeof(fb), "%.2f MHz (%s)", sf.freqKhz / 1000.0, sf.modulation.c_str());
                freqs += fb;
            }
            if (selProv->startFrequencies.size() > 5) freqs += ", ...";

            char nidBuf[64];
            if (selProv->networkId > 0)
                snprintf(nidBuf, sizeof(nidBuf), "Netzkennung (ONID/NID): %d · Symbolrate: %d kSym/s",
                         selProv->networkId, selProv->symbolRate);
            else
                snprintf(nidBuf, sizeof(nidBuf), "Netzkennung: automatisch per NIT · Symbolrate: %d kSym/s",
                         selProv->symbolRate);

            const ChannelOrderProfile *ord = catalog_.FindOrder(selProv->orderId);
            std::string ordLine = std::string("Senderreihenfolge: ") + (ord ? ord->name : selProv->orderId);
            std::string srcLine = std::string("Quelle: ") +
                (selProv->sources.empty() ? "-" : selProv->sources[0].label);

            pm_->DrawText(cPoint(kMarginX + 16, y + 12), FitText(selProv->name, kW - 2 * kMarginX - 32, fSub_).c_str(),
                          kHighlight, kSurface, fSub_);
            pm_->DrawText(cPoint(kMarginX + 16, y + 42),
                          FitText("Startfrequenzen: " + freqs, kW - 2 * kMarginX - 32, fSmall_).c_str(),
                          kText, kSurface, fSmall_);
            pm_->DrawText(cPoint(kMarginX + 16, y + 66),
                          FitText(nidBuf, kW - 2 * kMarginX - 32, fSmall_).c_str(),
                          kText, kSurface, fSmall_);
            pm_->DrawText(cPoint(kMarginX + 16, y + 90),
                          FitText(ordLine, kW - 2 * kMarginX - 32, fSmall_).c_str(),
                          kTextMuted, kSurface, fSmall_);
            pm_->DrawText(cPoint(kMarginX + 16, y + 114),
                          FitText(srcLine, kW - 2 * kMarginX - 32, fSmall_).c_str(),
                          kTextSoft, kSurface, fSmall_);
            pm_->DrawText(cPoint(kMarginX + 16, y + 144),
                          "Die Suche bestätigt alle Angaben direkt am eigenen Anschluss (inkl. NIT-Rückfall).",
                          clrGreen, kSurface, fSmall_);
        } else {
            pm_->DrawText(cPoint(kMarginX + 16, y + 14), "Automatische Kabel-Sendersuche (DVB-C)", kHighlight, kSurface, fSub_);
            pm_->DrawText(cPoint(kMarginX + 16, y + 46), "• Durchsucht alle üblichen Kabelfrequenzen mit automatischer Netzsuche (NIT).", kText, kSurface, fSmall_);
            pm_->DrawText(cPoint(kMarginX + 16, y + 72), "• Trennt Fernsehen und Radio, kennzeichnet verschlüsselte Sender.", kText, kSurface, fSmall_);
            pm_->DrawText(cPoint(kMarginX + 16, y + 98), "• Sortiert Sender passend zum gewählten Land nach vorn.", kText, kSurface, fSmall_);
            pm_->DrawText(cPoint(kMarginX + 16, y + 124), "• Bestehende Favoriten und Timer bleiben bei erneuter Suche erhalten.", kTextSoft, kSurface, fSmall_);
        }

        y += 192;
        DrawCard(kMarginX, y, kW - 2 * kMarginX, 50, kHighlight, kHighlight);
        const char *btn = "OK drücken: Sendersuche jetzt starten";
        int bw = fSub_->Width(btn);
        pm_->DrawText(cPoint((kW - bw) / 2, y + (50 - fSub_->Height()) / 2), btn, kTextActive, kHighlight, fSub_);

        DrawFooter(standalone ? "Schließen" : "Zurück", standalone ? nullptr : "Überspringen", "Suche starten", nullptr);
        return;
    }

    if (sc.phase == ScanPhase::Running) {
        int pct = (sc.tpTotal > 0) ? (sc.tpDone * 100 / sc.tpTotal) : 0;
        DrawCard(kMarginX, y, kW - 2 * kMarginX, 118, kSurface, kBorder);

        char freqLine[128];
        snprintf(freqLine, sizeof(freqLine), "Frequenz: %d MHz · QAM%d · %d kSym/s",
                 sc.currentTp.freqKhz / 1000, sc.currentTp.qam, sc.currentTp.srate);
        pm_->DrawText(cPoint(kMarginX + 16, y + 12), freqLine, kText, kSurface, fSub_);

        std::string modeTag = sc.usedNit
            ? (std::string("Netzsuche (NIT)") + (sc.networkName.empty() ? "" : ": " + sc.networkName))
            : "Automatische Frequenzsuche";
        DrawBadge(kW - kMarginX - fSmall_->Width(modeTag.c_str()) - 28, y + 12,
                  modeTag.c_str(), kTextActive, sc.usedNit ? clrGreen : kHighlight);

        DrawProgressBar(kMarginX + 16, y + 48, kW - 2 * kMarginX - 32, 18, pct, kHighlight);

        char statLine[160];
        snprintf(statLine, sizeof(statLine), "Frequenz %d / %d (%d %%)   ·   TV frei: %d   ·   TV verschl.: %d   ·   Radio: %d",
                 sc.tpDone, std::max(1, sc.tpTotal), pct,
                 sc.tvFta, sc.tvEncrypted, sc.radioFta + sc.radioEncrypted);
        pm_->DrawText(cPoint(kMarginX + 16, y + 78),
                      FitText(statLine, kW - 2 * kMarginX - 32, fSmall_).c_str(), kTextMuted, kSurface, fSmall_);

        y += 132;
        DrawCard(kMarginX, y, kW - 2 * kMarginX, 290, kSurface, kBorder);
        pm_->DrawText(cPoint(kMarginX + 16, y + 10), "Gefundene Sender (Auszug):", kHighlight, kSurface, fSmall_);
        int ly = y + 36;
        int shown = 0;
        for (const auto &it : sc.recent) {
            if (shown >= 8) break;
            pm_->DrawText(cPoint(kMarginX + 16, ly),
                          FitText(it.name, 420, fBody_).c_str(), kText, kSurface, fBody_);
            int bx = kW - kMarginX - 240;
            if (it.radio) {
                DrawBadge(bx, ly + 1, "Radio", kText, clrBlue);
                bx += 64;
            } else if (it.hevc) {
                DrawBadge(bx, ly + 1, "HEVC", kWarnFg, kWarnBg);
                bx += 60;
            } else if (it.hd) {
                DrawBadge(bx, ly + 1, "HD", kTextActive, kHighlight);
                bx += 42;
            }
            if (it.encrypted) {
                DrawBadge(bx, ly + 1, "Verschl.", kWarnFg, kWarnBg);
            }
            ly += 30;
            shown++;
        }
        if (shown == 0) {
            pm_->DrawText(cPoint(kMarginX + 16, ly + 12), "Suche nach Kabelsignal und Sendertabellen...", kTextSoft, kSurface, fBody_);
        }

        DrawFooter("Abbrechen", nullptr, nullptr, nullptr);
        return;
    }

    // Done / Cancelled / Error
    bool isErr = (sc.phase == ScanPhase::Error);
    bool isCancel = (sc.phase == ScanPhase::Cancelled);
    int totalFound = sc.tvFta + sc.tvEncrypted + sc.radioFta + sc.radioEncrypted;

    tColor boxBg = isErr ? kErrBg : (isCancel || totalFound == 0 ? kWarnBg : kInfoBg);
    tColor boxBr = isErr ? clrRed : (isCancel || totalFound == 0 ? clrYellow : clrGreen);
    DrawCard(kMarginX, y, kW - 2 * kMarginX, 74, boxBg, boxBr);

    if (isErr) {
        pm_->DrawText(cPoint(kMarginX + 16, y + 12), "Sendersuche nicht möglich", kText, boxBg, fSub_);
        pm_->DrawText(cPoint(kMarginX + 16, y + 40),
                      FitText(sc.errorMessage, kW - 2 * kMarginX - 32, fSmall_).c_str(), kTextMuted, boxBg, fSmall_);
    } else if (isCancel) {
        pm_->DrawText(cPoint(kMarginX + 16, y + 12), "Sendersuche abgebrochen", kWarnFg, boxBg, fSub_);
        pm_->DrawText(cPoint(kMarginX + 16, y + 40), "Die bisherige Senderliste blieb unverändert.", kWarnFg, boxBg, fSmall_);
    } else {
        char head[192];
        std::string netInfo;
        if (!sc.networkName.empty()) {
            netInfo = " · " + sc.networkName;
            if (sc.detectedNetworkId > 0) {
                char nb[32];
                snprintf(nb, sizeof(nb), " (NID %d)", sc.detectedNetworkId);
                netInfo += nb;
            }
        }
        snprintf(head, sizeof(head), "Sendersuche fertig%s", netInfo.c_str());
        pm_->DrawText(cPoint(kMarginX + 16, y + 10), FitText(head, kW - 2 * kMarginX - 32, fSub_).c_str(),
                      kText, boxBg, fSub_);
        char sum[192];
        if (sc.hevcCount > 0) {
            snprintf(sum, sizeof(sum), "TV: %d frei, %d verschl. (%d HEVC nur Stream)   ·   Radio: %d frei, %d verschl.",
                     sc.tvFta, sc.tvEncrypted, sc.hevcCount, sc.radioFta, sc.radioEncrypted);
        } else {
            snprintf(sum, sizeof(sum), "TV: %d frei, %d verschlüsselt   ·   Radio: %d frei, %d verschlüsselt",
                     sc.tvFta, sc.tvEncrypted, sc.radioFta, sc.radioEncrypted);
        }
        pm_->DrawText(cPoint(kMarginX + 16, y + 40), FitText(sum, kW - 2 * kMarginX - 32, fSmall_).c_str(),
                      kTextMuted, boxBg, fSmall_);
    }

    y += 88;
    // Separated TV / Radio list preview
    DrawCard(kMarginX, y, kW - 2 * kMarginX, 344, kSurface, kBorder);

    // Tab pills: Fernsehen vs Radio
    int tabY = y + 10;
    tColor tvBg = !previewRadio_ ? kHighlight : kSurfaceAlt;
    tColor tvFg = !previewRadio_ ? kTextActive : kText;
    tColor radBg = previewRadio_ ? kHighlight : kSurfaceAlt;
    tColor radFg = previewRadio_ ? kTextActive : kText;
    char tvTab[48], radTab[48];
    snprintf(tvTab, sizeof(tvTab), "Fernsehen (%d)", sc.tvFta + sc.tvEncrypted);
    snprintf(radTab, sizeof(radTab), "Radio (%d)", sc.radioFta + sc.radioEncrypted);
    pm_->DrawRectangle(cRect(kMarginX + 14, tabY, 170, 28), tvBg);
    pm_->DrawText(cPoint(kMarginX + 24, tabY + 5), tvTab, tvFg, tvBg, fSmall_);
    pm_->DrawRectangle(cRect(kMarginX + 194, tabY, 150, 28), radBg);
    pm_->DrawText(cPoint(kMarginX + 204, tabY + 5), radTab, radFg, radBg, fSmall_);
    pm_->DrawText(cPoint(kMarginX + 360, tabY + 6), "← / → wechseln · ↑ / ↓ blättern", kTextSoft, kSurface, fSmall_);

    std::vector<ScanPreviewItem> filtered;
    for (const auto &it : sc.allFound) {
        if (it.radio == previewRadio_) filtered.push_back(it);
    }

    int maxVisible = 9;
    if (previewScroll_ > std::max(0, static_cast<int>(filtered.size()) - maxVisible)) {
        previewScroll_ = std::max(0, static_cast<int>(filtered.size()) - maxVisible);
    }
    int ly = y + 48;
    if (filtered.empty()) {
        pm_->DrawText(cPoint(kMarginX + 16, ly + 16),
                      previewRadio_ ? "Keine Radiosender in diesem Suchlauf." : "Keine Fernsehsender in diesem Suchlauf.",
                      kTextSoft, kSurface, fBody_);
    } else {
        for (int i = 0; i < maxVisible && (previewScroll_ + i) < static_cast<int>(filtered.size()); i++) {
            const auto &it = filtered[static_cast<size_t>(previewScroll_ + i)];
            char rowTxt[128];
            snprintf(rowTxt, sizeof(rowTxt), "%3d.  %s", previewScroll_ + i + 1, it.name.c_str());
            pm_->DrawText(cPoint(kMarginX + 16, ly), FitText(rowTxt, 430, fBody_).c_str(),
                          it.encrypted ? kTextSoft : kText, kSurface, fBody_);
            int bx = kW - kMarginX - 240;
            if (!it.radio && it.hevc) {
                DrawBadge(bx, ly + 1, "HEVC", kWarnFg, kWarnBg);
                bx += 60;
            } else if (!it.radio && it.hd) {
                DrawBadge(bx, ly + 1, "HD", kTextActive, kHighlight);
                bx += 42;
            }
            if (it.encrypted) {
                DrawBadge(bx, ly + 1, "Verschl.", kWarnFg, kWarnBg);
            } else {
                DrawBadge(bx, ly + 1, "Frei", kText, kInfoBg);
            }
            ly += 31;
        }
    }

    DrawFooter(standalone ? "Schließen" : "Zurück",
               standalone ? "Fertig" : "Weiter",
               "Neu suchen",
               previewRadio_ ? "Zeige TV" : "Zeige Radio");
}

void cAvgSetupOsd::DrawStepNetworkQr()
{
    RefreshNetworkInfo(false);
    DrawHeader("Ersteinrichtung · Netzwerk & Handy", "Schritt 5 von 6", 5, 6);

    int y = kHeaderH + 18;
    bool hasIp = !lanIp_.empty();

    // Left column: network & web app info
    int leftW = 398;
    DrawCard(kMarginX, y, leftW, 134, hasIp ? kInfoBg : kWarnBg, hasIp ? clrGreen : clrYellow);
    pm_->DrawText(cPoint(kMarginX + 14, y + 12),
                  hasIp ? "Heimnetz verbunden (DHCP)" : "Kein Heimnetz erkannt",
                  hasIp ? kText : kWarnFg, hasIp ? kInfoBg : kWarnBg, fSub_);
    if (hasIp) {
        std::string urlTv = "http://" + lanIp_ + ":8089/tv";
        std::string urlRem = "http://" + lanIp_ + ":8089/";
        pm_->DrawText(cPoint(kMarginX + 14, y + 44), "Adresse für Handy & Browser:", kTextMuted, kInfoBg, fSmall_);
        pm_->DrawText(cPoint(kMarginX + 14, y + 66), urlTv.c_str(), kHighlight, kInfoBg, fMono_);
        pm_->DrawText(cPoint(kMarginX + 14, y + 96), ("Fernbedienung: " + urlRem).c_str(), kTextSoft, kInfoBg, fSmall_);
    } else {
        pm_->DrawText(cPoint(kMarginX + 14, y + 46), "Schließen Sie ein Netzwerkkabel an Ihren Router an.", kWarnFg, kWarnBg, fSmall_);
        pm_->DrawText(cPoint(kMarginX + 14, y + 70), "Die Adresse (DHCP) erscheint danach automatisch.", kWarnFg, kWarnBg, fSmall_);
        pm_->DrawText(cPoint(kMarginX + 14, y + 96), "Fernsehen funktioniert auch ohne Netzwerk.", kWarnFg, kWarnBg, fSmall_);
    }

    DrawCard(kMarginX, y + 150, leftW, 152, kSurface, kBorder);
    pm_->DrawText(cPoint(kMarginX + 14, y + 162), "Handy koppeln (optional)", kHighlight, kSurface, fSub_);
    pm_->DrawText(cPoint(kMarginX + 14, y + 194), "1. QR-Code rechts mit der Handy-Kamera scannen", kText, kSurface, fSmall_);
    pm_->DrawText(cPoint(kMarginX + 14, y + 218), "2. Oder im Browser öffnen und Zahlencode eingeben:", kText, kSurface, fSmall_);
    std::string pinDisp = pairPin_.empty() ? "wird erzeugt..." : pairPin_;
    pm_->DrawText(cPoint(kMarginX + 14, y + 248), ("Kopplungscode:  " + pinDisp).c_str(), kHighlight, kSurface, fMono_);
    pm_->DrawText(cPoint(kMarginX + 14, y + 276), "Live-TV im Browser funktioniert auch ohne Kopplung.", kTextSoft, kSurface, fSmall_);

    // Right column: crisp scannable QR code card
    int qrX = kMarginX + leftW + 16;
    int qrW = kW - kMarginX - qrX;
    DrawCard(qrX, y, qrW, 302, kSurface, kBorder);
    pm_->DrawText(cPoint(qrX + 14, y + 12), "QR-Code fürs Handy", kHighlight, kSurface, fSub_);

    if (hasIp) {
        std::string payload = pairQrToken_.empty()
            ? ("http://" + lanIp_ + ":8089/")
            : ("http://" + lanIp_ + ":8089/#q=" + pairQrToken_);
        QrMatrix qr = EncodeQrCode(payload);
        if (qr.size > 0) {
            int quiet = 3;
            int totalMod = qr.size + 2 * quiet;
            int maxBox = std::min(qrW - 28, 224);
            int cell = std::max(3, maxBox / totalMod);
            int boxPx = totalMod * cell;
            int bx = qrX + (qrW - boxPx) / 2;
            int by = y + 46 + (224 - boxPx) / 2;
            pm_->DrawRectangle(cRect(bx, by, boxPx, boxPx), kWhite);
            for (int my = 0; my < qr.size; my++) {
                for (int mx = 0; mx < qr.size; mx++) {
                    if (qr.Get(mx, my)) {
                        pm_->DrawRectangle(cRect(bx + (mx + quiet) * cell,
                                                 by + (my + quiet) * cell,
                                                 cell, cell), kBlack);
                    }
                }
            }
            const char *cap = "Mit Kamera scannen";
            int cw = fSmall_->Width(cap);
            pm_->DrawText(cPoint(qrX + (qrW - cw) / 2, y + 274), cap, kTextSoft, kSurface, fSmall_);
        }
    } else {
        int bx = qrX + 24;
        int by = y + 66;
        pm_->DrawRectangle(cRect(bx, by, qrW - 48, 176), kBgSolid);
        pm_->DrawText(cPoint(bx + 18, by + 66), "QR-Code erscheint,", kTextSoft, kBgSolid, fSmall_);
        pm_->DrawText(cPoint(bx + 18, by + 90), "sobald DHCP aktiv ist.", kTextSoft, kBgSolid, fSmall_);
    }

    DrawCard(kMarginX, y + 318, kW - 2 * kMarginX, 114, kSurfaceAlt, kBorder);
    pm_->DrawText(cPoint(kMarginX + 14, y + 332), "Hinweis: Kopplungscode und Adresse können jederzeit auch über", kTextMuted, kSurfaceAlt, fSmall_);
    pm_->DrawText(cPoint(kMarginX + 14, y + 356), "Menü → Befehle → „Web-App Adresse anzeigen“ / „Handy-Kopplungscode“", kHighlight, kSurfaceAlt, fSmall_);
    pm_->DrawText(cPoint(kMarginX + 14, y + 380), "abgerufen werden.", kTextMuted, kSurfaceAlt, fSmall_);

    DrawFooter("Zurück", "Weiter", "Aktualisieren", nullptr);
}

void cAvgSetupOsd::DrawStepDone()
{
    DrawHeader("Ersteinrichtung · Fertig", "Schritt 6 von 6", 6, 6);
    RefreshNetworkInfo(false);

    int tvCount = 0, radioCount = 0, encCount = 0;
    {
        LOCK_CHANNELS_READ;
        for (const cChannel *ch = Channels->First(); ch; ch = Channels->Next(ch)) {
            if (ch->GroupSep()) continue;
            if (ch->Vpid() == 0) radioCount++;
            else tvCount++;
            if (ch->Ca(0) != 0) encCount++;
        }
    }

    int y = kHeaderH + 20;
    DrawCard(kMarginX, y, kW - 2 * kMarginX, 66, kInfoBg, clrGreen);
    pm_->DrawText(cPoint(kMarginX + 18, y + 10), std::string(PRODUKT_NAME_VERSION " auf Ihrer ReelBox Avantgarde II ist startklar!").c_str(), kText, kInfoBg, fHead_);
    pm_->DrawText(cPoint(kMarginX + 18, y + 38), "Alle Einstellungen wurden gespeichert. Mit OK startet das Fernsehbild.",
                  kTextMuted, kInfoBg, fSmall_);
    y += 84;

    static const char *kAspectOpts[2] = {"16:9", "4:3"};
    static const char *kAudioOpts[3]  = {"HDMI Stereo (PCM)", "HDMI Dolby Digital", "Analog/Klinke"};
    std::string resDisp = resOptions_.empty()
        ? "Automatisch"
        : resOptions_[static_cast<size_t>(std::clamp(resIdx_, 0, static_cast<int>(resOptions_.size()) - 1))].shortLabel;

    TunerProbeSnapshot ps = prober_.Snapshot();
    char bufVideo[128], bufTuner[96], bufChan[128], bufNet[96];
    snprintf(bufVideo, sizeof(bufVideo), "%s · %s · %s",
             kAspectOpts[std::clamp(aspectIdx_, 0, 1)],
             resDisp.c_str(),
             kAudioOpts[std::clamp(audioIdx_, 0, 2)]);
    snprintf(bufTuner, sizeof(bufTuner), "%d von %d Kabel-Tunern bestätigt",
             ps.lockedTuners, ps.totalCableTuners);
    snprintf(bufChan, sizeof(bufChan), "%d Fernsehsender, %d Radiosender (%d verschlüsselt)",
             tvCount, radioCount, encCount);
    if (!lanIp_.empty()) {
        snprintf(bufNet, sizeof(bufNet), "http://%s:8089/tv", lanIp_.c_str());
    } else {
        snprintf(bufNet, sizeof(bufNet), "Nicht verbunden (Fernsehen läuft auch ohne Netz)");
    }

    DrawCard(kMarginX, y, kW - 2 * kMarginX, 232, kSurface, kBorder);
    struct SumRow { const char *k; const char *v; };
    SumRow rows[5] = {
        {"Sprache:",        langs_[static_cast<size_t>(std::clamp(langIdx_, 0, static_cast<int>(langs_.size()) - 1))].label.c_str()},
        {"Bild & Ton:",     bufVideo},
        {"Empfang:",        bufTuner},
        {"Senderliste:",    bufChan},
        {"Handy / Netz:",   bufNet},
    };
    int ry = y + 18;
    for (int i = 0; i < 5; i++) {
        pm_->DrawText(cPoint(kMarginX + 18, ry), rows[i].k, kTextSoft, kSurface, fBody_);
        pm_->DrawText(cPoint(kMarginX + 165, ry), FitText(rows[i].v, kW - 2 * kMarginX - 185, fBody_).c_str(),
                      kText, kSurface, fBody_);
        ry += 40;
    }

    DrawCard(kMarginX, y + 248, kW - 2 * kMarginX, 66, kSurfaceAlt, kBorder);
    pm_->DrawText(cPoint(kMarginX + 18, y + 260), "Tipp: Sie können diese Ersteinrichtung jederzeit erneut öffnen unter:",
                  kTextMuted, kSurfaceAlt, fSmall_);
    pm_->DrawText(cPoint(kMarginX + 18, y + 284), "Menü  →  Einstellungen  →  Ersteinrichtung",
                  kHighlight, kSurfaceAlt, fBody_);

    DrawFooter("Zurück", "Fernsehen starten", nullptr, nullptr);
}

void cAvgSetupOsd::DrawFactoryReset()
{
    int y = kHeaderH + 18;

    if (resetStage_ == 1) {
        DrawHeader("Für Weitergabe zurücksetzen", "Bestätigung 1 von 2", 0, 0);
        DrawCard(kMarginX, y, kW - 2 * kMarginX, 54, kWarnBg, clrYellow);
        pm_->DrawText(cPoint(kMarginX + 16, y + 16), "Folgende persönliche Daten werden vollständig gelöscht:",
                      kWarnFg, kWarnBg, fSub_);
        y += 68;

        DrawCard(kMarginX, y, kW - 2 * kMarginX, 286, kSurface, kBorder);
        static const char *kItems[] = {
            "• Alle Aufnahmen (VDR-Archiv und alte 378-Aufnahmen)",
            "• Alle geplanten Timer, Suchtimer und EPG-Programmdaten",
            "• Senderliste, Favoriten und eigene Sendergruppen",
            "• Alle Handy-Kopplungen (gespeicherte Sitzungen)",
            "• Gespeicherter NAS-Zugang und Zugangsdaten",
            "• Alle Protokolle, Diagnosen und Startberichte",
            "• Alte Daten von Version 378 (Verzeichnisse plan und video)",
            "• Alle Einstellungen auf Werk -> danach startet die Ersteinrichtung",
        };
        int iy = y + 16;
        for (const char *line : kItems) {
            pm_->DrawText(cPoint(kMarginX + 18, iy), line, kText, kSurface, fBody_);
            iy += 32;
        }

        DrawCard(kMarginX, y + 302, kW - 2 * kMarginX, 54, kSurfaceAlt, kHighlight);
        pm_->DrawText(cPoint(kMarginX + 18, y + 318), "Mit OK oder Grün zur zweiten, endgültigen Bestätigung · Exit bricht ab.",
                      kHighlight, kSurfaceAlt, fSmall_);

        DrawFooter("Abbrechen", "Weiter (1/2)", nullptr, nullptr);
        return;
    }

    if (resetStage_ == 2) {
        DrawHeader("Für Weitergabe zurücksetzen", "Letzte Bestätigung 2 von 2", 0, 0);
        DrawCard(kMarginX, y, kW - 2 * kMarginX, 118, kErrBg, clrRed);
        pm_->DrawText(cPoint(kMarginX + 18, y + 16), "ACHTUNG: Endgültige Bestätigung (2 von 2)", kText, kErrBg, fHead_);
        pm_->DrawText(cPoint(kMarginX + 18, y + 52), "Alle Aufnahmen, Timer, Favoriten, Kopplungen, NAS-Zugangsdaten,",
                      kTextMuted, kErrBg, fBody_);
        pm_->DrawText(cPoint(kMarginX + 18, y + 78), "Protokolle und 378-Altdaten werden unwiderruflich gelöscht!",
                      kTextMuted, kErrBg, fBody_);
        y += 144;

        const char *opts[2] = {
            "Nein – Abbrechen (nichts löschen)",
            "Ja – Alle persönlichen Daten endgültig löschen"
        };
        for (int i = 0; i < 2; i++) {
            bool sel = (resetChoice_ == i);
            tColor bg = sel ? (i == 1 ? clrRed : kHighlight) : kSurface;
            tColor fg = sel ? (i == 1 ? kText : kTextActive) : kText;
            DrawCard(kMarginX, y, kW - 2 * kMarginX, 60, bg, sel ? bg : kBorder);
            pm_->DrawText(cPoint(kMarginX + 20, y + (60 - fSub_->Height()) / 2), opts[i], fg, bg, fSub_);
            y += 76;
        }

        DrawFooter("Abbrechen", resetChoice_ == 1 ? "Endgültig löschen" : "Auswahl bestätigen", nullptr, nullptr);
        return;
    }

    if (resetStage_ == 3) {
        DrawHeader("Für Weitergabe zurücksetzen", "Löschung läuft...", 0, 0);
        DrawCard(kMarginX, y + 60, kW - 2 * kMarginX, 140, kSurface, kHighlight);
        pm_->DrawText(cPoint(kMarginX + 24, y + 92), "Persönliche Daten werden gelöscht und geprüft...", kHighlight, kSurface, fHead_);
        pm_->DrawText(cPoint(kMarginX + 24, y + 132), "Bitte die ReelBox nicht ausschalten. Danach startet die Ersteinrichtung.",
                      kTextMuted, kSurface, fBody_);
        DrawFooter(nullptr, nullptr, nullptr, nullptr);
        return;
    }

    // Error
    DrawHeader("Für Weitergabe zurücksetzen", "Abgebrochen", 0, 0);
    DrawCard(kMarginX, y + 40, kW - 2 * kMarginX, 140, kErrBg, clrRed);
    pm_->DrawText(cPoint(kMarginX + 20, y + 62), "Zurücksetzen nicht durchgeführt:", kText, kErrBg, fSub_);
    pm_->DrawText(cPoint(kMarginX + 20, y + 102),
                  FitText(resetError_, kW - 2 * kMarginX - 40, fBody_).c_str(), kTextMuted, kErrBg, fBody_);
    DrawFooter("Schließen", nullptr, nullptr, nullptr);
}

void cAvgSetupOsd::Draw()
{
    if (!osd_ || !pm_) return;
    pm_->Fill(kBgOsd);

    if (confirmActive_) {
        DrawModeConfirm();
    } else if (mode_ == OsdMode::FactoryReset) {
        DrawFactoryReset();
    } else if (mode_ == OsdMode::SoftwareUpdate) {
        DrawSoftwareUpdate();
    } else if (mode_ == OsdMode::VideoSettings) {
        DrawStepVideoAudio(true);
    } else if (mode_ == OsdMode::AutoResOffer) {
        DrawAutoResOffer();
    } else if (mode_ == OsdMode::StandaloneScan) {
        DrawStepScan(true);
    } else {
        switch (step_) {
            case 1: DrawStepLanguage(); break;
            case 2: DrawStepVideoAudio(false); break;
            case 3: DrawStepTunerProbe(); break;
            case 4: DrawStepScan(false); break;
            case 5: DrawStepNetworkQr(); break;
            default: DrawStepDone(); break;
        }
    }

    osd_->Flush();
    dirty_ = false;
    lastRedrawMs_ = NowMs();
}

static std::string FormatIsoLocalShort(const std::string &iso)
{
    if (iso.size() < 19) return iso;
    struct tm tmv{};
    if (sscanf(iso.c_str(), "%4d-%2d-%2dT%2d:%2d:%2d",
               &tmv.tm_year, &tmv.tm_mon, &tmv.tm_mday,
               &tmv.tm_hour, &tmv.tm_min, &tmv.tm_sec) != 6) {
        return iso;
    }
    tmv.tm_year -= 1900;
    tmv.tm_mon -= 1;
    time_t utc = timegm(&tmv);
    if (utc <= 0) return iso;
    struct tm loc{};
    localtime_r(&utc, &loc);
    char out[64];
    snprintf(out, sizeof(out), "%02d.%02d.%04d %02d:%02d",
             loc.tm_mday, loc.tm_mon + 1, loc.tm_year + 1900, loc.tm_hour, loc.tm_min);
    return std::string(out);
}

void cAvgSetupOsd::RefreshSoftwareUpdateInfo(bool forceRefresh)
{
    if (forceRefresh && osd_ && pm_) {
        upd_.checking = true;
        dirty_ = true;
        Draw();
    }

    upd_ = UpdateUiState{};
    upd_.currentVersion = ReadFirstLine("/etc/vdr-version");
    if (upd_.currentVersion.empty()) upd_.currentVersion = PRODUKT_VERSION;
    upd_.activeSlot = ReadFirstLine("/run/boot.slot");
    if (upd_.activeSlot == "vdr_a") upd_.freeSlot = "vdr_b";
    else if (upd_.activeSlot == "vdr_b") upd_.freeSlot = "vdr_a";

    const char *cmd = forceRefresh
        ? "/usr/bin/avgphone --update-check --refresh 2>/dev/null"
        : "/usr/bin/avgphone --update-check 2>/dev/null";
    FILE *fp = popen(cmd, "r");
    if (!fp) {
        upd_.loaded = true;
        upd_.checkState = "error";
        upd_.checkError = "Prüfprogramm /usr/bin/avgphone nicht verfügbar.";
        upd_.checkHint = "Systemzustand prüfen und später erneut versuchen.";
        return;
    }
    std::string raw;
    char buf[512];
    while (size_t n = fread(buf, 1, sizeof(buf), fp)) {
        raw.append(buf, n);
        if (raw.size() > 65536) break;
    }
    int prc = pclose(fp);

    auto extractStr = [&](const char *key) -> std::string {
        std::string needle = std::string("\"") + key + "\":";
        auto p = raw.find(needle);
        if (p == std::string::npos) return "";
        p += needle.size();
        while (p < raw.size() && (raw[p] == ' ' || raw[p] == '\t')) p++;
        if (p >= raw.size() || raw[p] != '"') return "";
        p++;
        std::string out;
        while (p < raw.size() && raw[p] != '"') {
            if (raw[p] == '\\' && p + 1 < raw.size()) {
                p++;
                if (raw[p] == 'n') { out.push_back(' '); p++; continue; }
            }
            out.push_back(raw[p++]);
        }
        return out;
    };
    auto extractBool = [&](const char *key) -> bool {
        std::string needle = std::string("\"") + key + "\":";
        auto p = raw.find(needle);
        if (p == std::string::npos) return false;
        p += needle.size();
        while (p < raw.size() && (raw[p] == ' ' || raw[p] == '\t')) p++;
        return raw.compare(p, 4, "true") == 0;
    };

    upd_.loaded = true;
    if (prc != 0 || raw.find('{') == std::string::npos) {
        upd_.checkState = "error";
        upd_.checkError = "Prüfergebnis konnte nicht abgerufen werden.";
        upd_.checkHint = "Netzwerk, Router/DNS prüfen und Gelb (Erneut prüfen) drücken.";
        return;
    }
    std::string cv = extractStr("currentVersion");
    if (!cv.empty()) upd_.currentVersion = cv;
    upd_.available = extractBool("available");
    upd_.canInstall = extractBool("canInstall");
    upd_.latestVersion = extractStr("latestVersion");
    upd_.releaseDate = extractStr("releaseDate");
    std::string as = extractStr("activeSlot");
    if (!as.empty()) upd_.activeSlot = as;
    std::string fs = extractStr("freeSlot");
    if (!fs.empty()) upd_.freeSlot = fs;
    upd_.blockedReason = extractStr("blockedReason");
    upd_.checkState = extractStr("checkState");
    if (upd_.checkState.empty()) upd_.checkState = "unverified";
    upd_.checkError = extractStr("checkError");
    upd_.lastCheck = extractStr("lastCheck");
    upd_.lastSuccess = extractStr("lastSuccess");
    upd_.failedSince = extractStr("failedSince");
    upd_.checkHint = extractStr("checkHint");

    // Extract "changes": [ "...", "..." ]
    auto cp = raw.find("\"changes\":");
    if (cp != std::string::npos) {
        auto lb = raw.find('[', cp);
        auto rb = (lb != std::string::npos) ? raw.find(']', lb) : std::string::npos;
        if (lb != std::string::npos && rb != std::string::npos) {
            size_t i = lb + 1;
            while (i < rb) {
                while (i < rb && raw[i] != '"') i++;
                if (i >= rb) break;
                i++;
                std::string item;
                while (i < rb && raw[i] != '"') {
                    if (raw[i] == '\\' && i + 1 < rb) i++;
                    item.push_back(raw[i++]);
                }
                if (!item.empty()) upd_.changes.push_back(item);
                i++;
            }
        }
    }
    upd_.choice = 0; // Always default to "Nein - Spaeter"
}

void cAvgSetupOsd::StartConfirmedSoftwareUpdate()
{
    if (HasActiveRecordings()) {
        upd_.canInstall = false;
        upd_.blockedReason = "Es läuft gerade eine Aufnahme – Aktualisierung gesperrt.";
        dirty_ = true;
        return;
    }
    upd_.running = true;
    upd_.statusMsg = "Lade signiertes Abbild, prüfe Ed25519-Signatur und installiere in " + upd_.freeSlot + "...";
    dirty_ = true;
    Draw();

    std::string cmd = "setsid /usr/bin/avgphone --update-apply --confirmed-at-tv";
    if (!upd_.latestVersion.empty()) {
        cmd += " --target-version " + upd_.latestVersion;
    }
    cmd += " </dev/null >/run/log/ota-update.log 2>&1 &";
    isyslog("avgsetup: Software-Aktualisierung am Fernseher bestaetigt -> %s", cmd.c_str());
    int rc = SystemExec(cmd.c_str(), true);
    if (rc != 0) {
        upd_.running = false;
        upd_.blockedReason = "Start der Aktualisierung fehlgeschlagen.";
        dirty_ = true;
    }
}

void cAvgSetupOsd::DrawSoftwareUpdate()
{
    DrawHeader(std::string(PRODUKT_NAME) + " · Aktualisierung", "Version " + upd_.currentVersion, 0, 0);
    int y = kHeaderH + 18;

    if (upd_.checking) {
        DrawCard(kMarginX, y + 40, kW - 2 * kMarginX, 130, kSurface, kHighlight);
        pm_->DrawText(cPoint(kMarginX + 20, y + 66), "Prüfe auf Aktualisierungen...", kHighlight, kSurface, fHead_);
        pm_->DrawText(cPoint(kMarginX + 20, y + 106),
                      "Verbinde über HTTPS und prüfe Ed25519-Signatur...", kText, kSurface, fBody_);
        DrawFooter(nullptr, nullptr, nullptr, nullptr);
        return;
    }

    if (upd_.running) {
        DrawCard(kMarginX, y + 40, kW - 2 * kMarginX, 150, kSurface, kHighlight);
        pm_->DrawText(cPoint(kMarginX + 20, y + 66), "Aktualisierung läuft...", kHighlight, kSurface, fHead_);
        pm_->DrawText(cPoint(kMarginX + 20, y + 106),
                      FitText(upd_.statusMsg, kW - 2 * kMarginX - 40, fBody_).c_str(), kText, kSurface, fBody_);
        pm_->DrawText(cPoint(kMarginX + 20, y + 140),
                      "Bitte die ReelBox nicht ausschalten. Nach dem Neustart gilt der 15-Min-Probebetrieb.",
                      kTextSoft, kSurface, fSmall_);
        DrawFooter(nullptr, nullptr, nullptr, nullptr);
        return;
    }

    if (!upd_.available) {
        char verLine[128];
        snprintf(verLine, sizeof(verLine), "Installierte Version: %s · Aktiver Platz: %s",
                 upd_.currentVersion.c_str(), upd_.activeSlot.empty() ? "ram" : upd_.activeSlot.c_str());

        if (upd_.checkState == "ok") {
            DrawCard(kMarginX, y, kW - 2 * kMarginX, 140, kInfoBg, clrGreen);
            pm_->DrawText(cPoint(kMarginX + 18, y + 18), "Ihre Software ist auf dem aktuellen Stand.", kText, kInfoBg, fSub_);
            pm_->DrawText(cPoint(kMarginX + 18, y + 54), verLine, kTextMuted, kInfoBg, fBody_);
            std::string okTs = upd_.lastSuccess.empty()
                ? "Signierte Online-Prüfung bestätigt."
                : ("Zuletzt signiert geprüft: " + FormatIsoLocalShort(upd_.lastSuccess));
            pm_->DrawText(cPoint(kMarginX + 18, y + 90),
                          FitText(okTs, kW - 2 * kMarginX - 36, fSmall_).c_str(), kTextSoft, kInfoBg, fSmall_);
        } else if (upd_.checkState == "pending") {
            DrawCard(kMarginX, y, kW - 2 * kMarginX, 168, kSurface, kHighlight);
            pm_->DrawText(cPoint(kMarginX + 18, y + 18), "Online-Daten werden gerade aktualisiert.", kHighlight, kSurface, fSub_);
            pm_->DrawText(cPoint(kMarginX + 18, y + 54), verLine, kText, kSurface, fBody_);
            std::string hint = !upd_.checkHint.empty()
                ? upd_.checkHint
                : "Die Prüfung wird in wenigen Minuten automatisch wiederholt.";
            pm_->DrawText(cPoint(kMarginX + 18, y + 88),
                          FitText(hint, kW - 2 * kMarginX - 36, fSmall_).c_str(), kTextMuted, kSurface, fSmall_);
            if (!upd_.lastSuccess.empty()) {
                std::string okTs = "Bisheriger Stand bleibt aktiv (zuletzt bestätigt: " + FormatIsoLocalShort(upd_.lastSuccess) + ")";
                pm_->DrawText(cPoint(kMarginX + 18, y + 122),
                              FitText(okTs, kW - 2 * kMarginX - 36, fSmall_).c_str(), kTextSoft, kSurface, fSmall_);
            }
        } else if (upd_.checkState == "error") {
            DrawCard(kMarginX, y, kW - 2 * kMarginX, 236, kErrBg, clrRed);
            pm_->DrawText(cPoint(kMarginX + 18, y + 16), "Prüfung auf Aktualisierungen nicht möglich.", kText, kErrBg, fSub_);
            std::string sinceLine;
            if (!upd_.failedSince.empty() && !upd_.lastSuccess.empty()) {
                sinceLine = "Fehlgeschlagen seit " + FormatIsoLocalShort(upd_.failedSince)
                          + " · Zuletzt erfolgreich: " + FormatIsoLocalShort(upd_.lastSuccess);
            } else if (!upd_.failedSince.empty()) {
                sinceLine = "Fehlgeschlagen seit " + FormatIsoLocalShort(upd_.failedSince)
                          + " (bisher keine erfolgreiche Prüfung)";
            } else if (!upd_.lastCheck.empty()) {
                sinceLine = "Letzter Versuch: " + FormatIsoLocalShort(upd_.lastCheck)
                          + " (bisher keine erfolgreiche Prüfung)";
            } else {
                sinceLine = "Noch keine erfolgreiche Online-Prüfung.";
            }
            pm_->DrawText(cPoint(kMarginX + 18, y + 52),
                          FitText(sinceLine, kW - 2 * kMarginX - 36, fBody_).c_str(), kText, kErrBg, fBody_);
            pm_->DrawText(cPoint(kMarginX + 18, y + 86), verLine, kTextMuted, kErrBg, fSmall_);
            if (!upd_.checkError.empty()) {
                pm_->DrawText(cPoint(kMarginX + 18, y + 116),
                              FitText("Ursache: " + upd_.checkError, kW - 2 * kMarginX - 36, fSmall_).c_str(),
                              kTextMuted, kErrBg, fSmall_);
            }
            std::string hint = !upd_.checkHint.empty()
                ? upd_.checkHint
                : "Netzwerk, Router/DNS und Internetverbindung prüfen, danach Gelb (Erneut prüfen) drücken.";
            pm_->DrawText(cPoint(kMarginX + 18, y + 154),
                          FitText("Was tun: " + hint, kW - 2 * kMarginX - 36, fBody_).c_str(),
                          kHighlight, kErrBg, fBody_);
            pm_->DrawText(cPoint(kMarginX + 18, y + 190),
                          "Gelb (Erneut prüfen) startet eine neue Online-Abfrage.",
                          kTextSoft, kErrBg, fSmall_);
        } else {
            DrawCard(kMarginX, y, kW - 2 * kMarginX, 196, kWarnBg, clrYellow);
            pm_->DrawText(cPoint(kMarginX + 18, y + 16), "Aktueller Stand nicht online bestätigt.", kWarnFg, kWarnBg, fSub_);
            std::string tsLine = upd_.lastCheck.empty()
                ? "Bisher wurde noch keine signierte Online-Prüfung durchgeführt."
                : ("Letzter Versuch: " + FormatIsoLocalShort(upd_.lastCheck) + " (ohne signierte Bestätigung).");
            pm_->DrawText(cPoint(kMarginX + 18, y + 52),
                          FitText(tsLine, kW - 2 * kMarginX - 36, fBody_).c_str(), kWarnFg, kWarnBg, fBody_);
            pm_->DrawText(cPoint(kMarginX + 18, y + 86), verLine, kWarnFg, kWarnBg, fSmall_);
            std::string hint = !upd_.checkHint.empty()
                ? upd_.checkHint
                : "Internetverbindung prüfen und Gelb (Erneut prüfen) drücken.";
            pm_->DrawText(cPoint(kMarginX + 18, y + 124),
                          FitText("Was tun: " + hint, kW - 2 * kMarginX - 36, fBody_).c_str(), kText, kWarnBg, fBody_);
        }
        DrawFooter("Schließen", nullptr, "Erneut prüfen", nullptr);
        return;
    }

    // New version available -> show changes & slot info
    DrawCard(kMarginX, y, kW - 2 * kMarginX, 74, kInfoBg, kHighlight);
    char head[160];
    snprintf(head, sizeof(head), "Neue Version %s verfügbar (%s)",
             upd_.latestVersion.c_str(), upd_.releaseDate.c_str());
    pm_->DrawText(cPoint(kMarginX + 16, y + 12), FitText(head, kW - 2 * kMarginX - 32, fSub_).c_str(), kHighlight, kInfoBg, fSub_);
    char sub[160];
    snprintf(sub, sizeof(sub), "Aktuell: %s · Zielplatz: %s (bisheriger Platz %s bleibt als Rückfall)",
             upd_.currentVersion.c_str(),
             upd_.freeSlot.empty() ? "–" : upd_.freeSlot.c_str(),
             upd_.activeSlot.empty() ? "–" : upd_.activeSlot.c_str());
    pm_->DrawText(cPoint(kMarginX + 16, y + 42), FitText(sub, kW - 2 * kMarginX - 32, fSmall_).c_str(), kTextMuted, kInfoBg, fSmall_);
    y += 86;

    // Changelog box
    DrawCard(kMarginX, y, kW - 2 * kMarginX, 166, kSurface, kBorder);
    std::string chgHead = "Änderungen in Version " + upd_.latestVersion + ":";
    pm_->DrawText(cPoint(kMarginX + 16, y + 10), chgHead.c_str(), kHighlight, kSurface, fSmall_);
    int cy = y + 36;
    for (size_t i = 0; i < upd_.changes.size() && i < 4; i++) {
        pm_->DrawText(cPoint(kMarginX + 16, cy),
                      FitText("• " + upd_.changes[i], kW - 2 * kMarginX - 32, fBody_).c_str(), kText, kSurface, fBody_);
        cy += 30;
    }
    if (upd_.changes.empty()) {
        pm_->DrawText(cPoint(kMarginX + 16, cy), "• Sicherheits- und Stabilitätsverbesserungen", kTextSoft, kSurface, fBody_);
    }
    y += 178;

    if (!upd_.canInstall) {
        DrawCard(kMarginX, y, kW - 2 * kMarginX, 96, kWarnBg, clrYellow);
        pm_->DrawText(cPoint(kMarginX + 16, y + 14), "Installation derzeit gesperrt:", kWarnFg, kWarnBg, fSub_);
        pm_->DrawText(cPoint(kMarginX + 16, y + 48),
                      FitText(upd_.blockedReason, kW - 2 * kMarginX - 32, fBody_).c_str(), kWarnFg, kWarnBg, fBody_);
        DrawFooter("Schließen", nullptr, "Erneut prüfen", nullptr);
        return;
    }

    const char *opts[2] = {
        "Nein – Später installieren",
        "Ja – Jetzt in freien Platz installieren & neu starten"
    };
    for (int i = 0; i < 2; i++) {
        bool sel = (upd_.choice == i);
        tColor bg = sel ? kHighlight : kSurface;
        tColor fg = sel ? kTextActive : kText;
        DrawCard(kMarginX, y, kW - 2 * kMarginX, 48, bg, sel ? kHighlight : kBorder);
        pm_->DrawText(cPoint(kMarginX + 18, y + (48 - fSub_->Height()) / 2), opts[i], fg, bg, fSub_);
        y += 58;
    }
    DrawFooter("Abbrechen", upd_.choice == 1 ? "Installieren" : "Auswahl bestätigen", "Erneut prüfen", nullptr);
}

eOSState cAvgSetupOsd::ProcessSoftwareUpdateKey(eKeys Key)
{
    if (upd_.running || upd_.checking) return osContinue;
    if (Key == kYellow) {
        RefreshSoftwareUpdateInfo(true);
        dirty_ = true;
        return osContinue;
    }
    if (!upd_.available || !upd_.canInstall) {
        if (Key == kOk || Key == kRed || Key == kBack) return osEnd;
        return osContinue;
    }
    switch (Key) {
        case kUp:
        case kLeft:
            upd_.choice = 0;
            dirty_ = true;
            return osContinue;
        case kDown:
        case kRight:
            upd_.choice = 1;
            dirty_ = true;
            return osContinue;
        case kOk:
        case kGreen:
            if (upd_.choice == 1) {
                StartConfirmedSoftwareUpdate();
                return osContinue;
            }
            return osEnd;
        case kRed:
        case kBack:
            return osEnd;
        default:
            return osContinue;
    }
}

void cAvgSetupOsd::StartFactoryReset()
{
    if (HasActiveRecordings()) {
        resetStage_ = 4;
        resetError_ = "Es läuft gerade eine Aufnahme. Bitte Aufnahme zuerst beenden.";
        dirty_ = true;
        return;
    }
    if (access("/usr/bin/avg-factory-reset", X_OK) != 0) {
        resetStage_ = 4;
        resetError_ = "Werkzeug /usr/bin/avg-factory-reset nicht vorhanden.";
        dirty_ = true;
        return;
    }
    resetStage_ = 3;
    dirty_ = true;
    Draw();

    isyslog("avgsetup: Zweifach bestaetigt - starte /usr/bin/avg-factory-reset --confirmed-twice");
    int rc = SystemExec("setsid /usr/bin/avg-factory-reset --confirmed-twice </dev/null >/run/log/factory-reset.log 2>&1 &", true);
    if (rc != 0) {
        resetStage_ = 4;
        resetError_ = "Start von avg-factory-reset fehlgeschlagen.";
        dirty_ = true;
    }
}

eOSState cAvgSetupOsd::ProcessScanKey(eKeys Key, bool standalone)
{
    ScanSnapshot sc = scanner_.Snapshot();
    if (sc.phase != lastDrawnScanPhase_) {
        dirty_ = true;
    }

    if (sc.phase == ScanPhase::Running) {
        switch (Key) {
            case kRed:
            case kBack:
                scanner_.CancelScan();
                dirty_ = true;
                return osContinue;
            case kNone:
                if (NowMs() - lastRedrawMs_ >= 350) dirty_ = true;
                return osContinue;
            default:
                return osContinue;
        }
    }

    if (sc.phase == ScanPhase::Idle) {
        auto provs = CurrentCountryProviders();
        int nCountries = std::max(1, static_cast<int>(catalog_.countries.size()));
        int nProvs = static_cast<int>(provs.size()) + 1; // index 0 = "Automatisch suchen"

        switch (Key) {
            case kUp:
            case kDown:
                scanCursor_ = (scanCursor_ == 0) ? 1 : 0;
                dirty_ = true;
                return osContinue;
            case kLeft:
                if (scanCursor_ == 0) {
                    countryIdx_ = (countryIdx_ + nCountries - 1) % nCountries;
                    providerIdx_ = 0;
                } else {
                    providerIdx_ = (providerIdx_ + nProvs - 1) % nProvs;
                }
                dirty_ = true;
                return osContinue;
            case kRight:
                if (scanCursor_ == 0) {
                    countryIdx_ = (countryIdx_ + 1) % nCountries;
                    providerIdx_ = 0;
                } else {
                    providerIdx_ = (providerIdx_ + 1) % nProvs;
                }
                dirty_ = true;
                return osContinue;
            case kOk:
            case kYellow:
                StartSelectedScan();
                return osContinue;
            case kGreen:
                if (!standalone) {
                    EnterStep(5);
                    return osContinue;
                }
                return osEnd;
            case kRed:
            case kBack:
                if (!standalone) {
                    EnterStep(3);
                    return osContinue;
                }
                return osEnd;
            default:
                return osContinue;
        }
    }

    // Done / Cancelled / Error
    switch (static_cast<int>(Key)) {
        case kLeft:
        case kRight:
        case kBlue:
            previewRadio_ = !previewRadio_;
            previewScroll_ = 0;
            dirty_ = true;
            return osContinue;
        case kUp:
        case kUp | k_Repeat:
            if (previewScroll_ > 0) { previewScroll_--; dirty_ = true; }
            return osContinue;
        case kDown:
        case kDown | k_Repeat:
            previewScroll_++;
            dirty_ = true;
            return osContinue;
        case kYellow:
            previewScroll_ = 0;
            StartSelectedScan();
            return osContinue;
        case kOk:
        case kGreen:
            if (standalone) {
                LOCK_CHANNELS_READ;
                if (const cChannel *ch = Channels->GetByNumber(1)) {
                    cDevice::PrimaryDevice()->SwitchChannel(ch, true);
                }
                return osEnd;
            }
            EnterStep(5);
            return osContinue;
        case kRed:
        case kBack:
            if (standalone) return osEnd;
            EnterStep(3);
            return osContinue;
        default:
            return osContinue;
    }
}

eOSState cAvgSetupOsd::ProcessWizardKey(eKeys Key)
{
    if (step_ == 4) {
        return ProcessScanKey(Key, false);
    }

    if (Key == kNone) {
        int64_t now = NowMs();
        if (step_ == 3 && prober_.Snapshot().running && (now - lastRedrawMs_) >= 350) {
            dirty_ = true;
        } else if (step_ == 3 && probeStarted_ && !prober_.Snapshot().running && (now - lastRedrawMs_) >= 500) {
            probeStarted_ = false;
            dirty_ = true;
        } else if (step_ == 5 && (now - lastRedrawMs_) >= 1000) {
            RefreshNetworkInfo(true);
            dirty_ = true;
        }
        return osContinue;
    }

    if (step_ == 1) {
        switch (Key) {
            case kUp:
            case kLeft:
                if (cursor_ > 0) { cursor_--; langIdx_ = cursor_; dirty_ = true; }
                return osContinue;
            case kDown:
            case kRight:
                if (cursor_ + 1 < static_cast<int>(langs_.size())) { cursor_++; langIdx_ = cursor_; dirty_ = true; }
                return osContinue;
            case kOk:
            case kGreen:
                langIdx_ = cursor_;
                ApplyLanguage();
                EnterStep(2);
                return osContinue;
            case kRed:
            case kBack:
                return osEnd;
            default:
                return osContinue;
        }
    }

    if (step_ == 2) {
        int nRes = std::max(1, static_cast<int>(resOptions_.size()));
        switch (Key) {
            case kUp:
                cursor_ = (cursor_ + 3) % 4;
                dirty_ = true;
                return osContinue;
            case kDown:
                cursor_ = (cursor_ + 1) % 4;
                dirty_ = true;
                return osContinue;
            case kLeft:
                if (cursor_ == 0) aspectIdx_ = (aspectIdx_ + 1) % 2;
                else if (cursor_ == 1) scaleIdx_ = (scaleIdx_ + 2) % 3;
                else if (cursor_ == 2) resIdx_ = (resIdx_ + nRes - 1) % nRes;
                else if (cursor_ == 3) audioIdx_ = (audioIdx_ + 2) % 3;
                dirty_ = true;
                return osContinue;
            case kRight:
                if (cursor_ == 0) aspectIdx_ = (aspectIdx_ + 1) % 2;
                else if (cursor_ == 1) scaleIdx_ = (scaleIdx_ + 1) % 3;
                else if (cursor_ == 2) resIdx_ = (resIdx_ + 1) % nRes;
                else if (cursor_ == 3) audioIdx_ = (audioIdx_ + 1) % 3;
                dirty_ = true;
                return osContinue;
            case kYellow:
                aspectIdx_ = 0; scaleIdx_ = 0; resIdx_ = 0; audioIdx_ = 0;
                dirty_ = true;
                return osContinue;
            case kOk:
            case kGreen:
                if (!BeginVideoApplyWithConfirm(true)) {
                    EnterStep(3);
                }
                return osContinue;
            case kRed:
            case kBack:
                EnterStep(1);
                return osContinue;
            default:
                return osContinue;
        }
    }

    if (step_ == 3) {
        switch (Key) {
            case kYellow:
                probeStarted_ = true;
                prober_.StartProbe();
                dirty_ = true;
                return osContinue;
            case kOk:
            case kGreen:
                EnterStep(4);
                return osContinue;
            case kRed:
            case kBack:
                EnterStep(2);
                return osContinue;
            default:
                return osContinue;
        }
    }

    if (step_ == 5) {
        switch (Key) {
            case kYellow:
                RefreshNetworkInfo(true);
                dirty_ = true;
                return osContinue;
            case kOk:
            case kGreen:
                EnterStep(6);
                return osContinue;
            case kRed:
            case kBack:
                EnterStep(4);
                return osContinue;
            default:
                return osContinue;
        }
    }

    // Step 6: Done
    switch (Key) {
        case kOk:
        case kGreen: {
            if (cb_.onWizardFinished) cb_.onWizardFinished();
            LOCK_CHANNELS_READ;
            if (const cChannel *ch = Channels->GetByNumber(1)) {
                cDevice::PrimaryDevice()->SwitchChannel(ch, true);
            }
            return osEnd;
        }
        case kRed:
        case kBack:
            EnterStep(5);
            return osContinue;
        default:
            return osContinue;
    }
}

eOSState cAvgSetupOsd::ProcessFactoryResetKey(eKeys Key)
{
    if (resetStage_ == 3) {
        return osContinue;
    }
    if (resetStage_ == 4) {
        if (Key == kOk || Key == kBack || Key == kRed) return osEnd;
        return osContinue;
    }
    if (resetStage_ == 1) {
        switch (Key) {
            case kOk:
            case kGreen:
                resetStage_ = 2;
                resetChoice_ = 0; // Always default to "Nein - Abbrechen"
                dirty_ = true;
                return osContinue;
            case kRed:
            case kBack:
                return osEnd;
            default:
                return osContinue;
        }
    }
    // Stage 2
    switch (Key) {
        case kUp:
        case kLeft:
            resetChoice_ = 0;
            dirty_ = true;
            return osContinue;
        case kDown:
        case kRight:
            resetChoice_ = 1;
            dirty_ = true;
            return osContinue;
        case kOk:
        case kGreen:
            if (resetChoice_ == 1) {
                StartFactoryReset();
                return osContinue;
            }
            return osEnd;
        case kRed:
        case kBack:
            return osEnd;
        default:
            return osContinue;
    }
}

eOSState cAvgSetupOsd::ProcessVideoSettingsKey(eKeys Key)
{
    int nRes = std::max(1, static_cast<int>(resOptions_.size()));
    switch (Key) {
        case kUp:
            cursor_ = (cursor_ + 3) % 4;
            dirty_ = true;
            return osContinue;
        case kDown:
            cursor_ = (cursor_ + 1) % 4;
            dirty_ = true;
            return osContinue;
        case kLeft:
            if (cursor_ == 0) aspectIdx_ = (aspectIdx_ + 1) % 2;
            else if (cursor_ == 1) scaleIdx_ = (scaleIdx_ + 2) % 3;
            else if (cursor_ == 2) resIdx_ = (resIdx_ + nRes - 1) % nRes;
            else if (cursor_ == 3) audioIdx_ = (audioIdx_ + 2) % 3;
            dirty_ = true;
            return osContinue;
        case kRight:
            if (cursor_ == 0) aspectIdx_ = (aspectIdx_ + 1) % 2;
            else if (cursor_ == 1) scaleIdx_ = (scaleIdx_ + 1) % 3;
            else if (cursor_ == 2) resIdx_ = (resIdx_ + 1) % nRes;
            else if (cursor_ == 3) audioIdx_ = (audioIdx_ + 1) % 3;
            dirty_ = true;
            return osContinue;
        case kYellow:
            aspectIdx_ = 0; scaleIdx_ = 0; resIdx_ = 0; audioIdx_ = 0;
            dirty_ = true;
            return osContinue;
        case kOk:
        case kGreen:
            if (BeginVideoApplyWithConfirm(false)) {
                return osContinue;
            }
            return osEnd;
        case kRed:
        case kBack:
            return osEnd;
        default:
            return osContinue;
    }
}

eOSState cAvgSetupOsd::ProcessAutoResOfferKey(eKeys Key)
{
    switch (Key) {
        case kUp:
        case kLeft:
            offerChoice_ = 0;
            dirty_ = true;
            return osContinue;
        case kDown:
        case kRight:
            offerChoice_ = 1;
            dirty_ = true;
            return osContinue;
        case kOk:
        case kGreen:
            if (offerChoice_ == 1) {
                resIdx_ = 0;
                if (BeginVideoApplyWithConfirm(false)) {
                    return osContinue;
                }
            }
            if (cb_.onAutoResOfferDone) cb_.onAutoResOfferDone();
            return osEnd;
        case kRed:
        case kBack:
            if (cb_.onAutoResOfferDone) cb_.onAutoResOfferDone();
            return osEnd;
        default:
            return osContinue;
    }
}

eOSState cAvgSetupOsd::ProcessModeConfirmKey(eKeys Key)
{
    if (Key == kNone) {
        int64_t now = NowMs();
        if (now >= confirmDeadlineMs_) {
            RevertPendingVideoMode();
            return osContinue;
        }
        if (now - lastRedrawMs_ >= 400) dirty_ = true;
        return osContinue;
    }
    if (Key == kOk || Key == kGreen) {
        confirmActive_ = false;
        const ResOption &opt = resOptions_[static_cast<size_t>(std::clamp(resIdx_, 0, std::max(0, static_cast<int>(resOptions_.size()) - 1)))];
        confirmPrevResId_ = opt.id;
        confirmPrevAutoFmt_ = opt.autoFmt;
        confirmPrevHdRes_ = opt.hdRes;
        confirmPrevHdInt_ = opt.hdInt;
        confirmPrevHdNorm_ = opt.hdNorm;
        Setup.Save();
        if (mode_ == OsdMode::AutoResOffer) {
            if (cb_.onAutoResOfferDone) cb_.onAutoResOfferDone();
            return osEnd;
        }
        if (confirmFinishAfter_) {
            EnterStep(3);
            return osContinue;
        }
        return osEnd;
    }
    if (Key == kRed || Key == kBack) {
        RevertPendingVideoMode();
        return osContinue;
    }
    return osContinue;
}

eOSState cAvgSetupOsd::ProcessKey(eKeys Key)
{
    eOSState st = osContinue;
    if (confirmActive_) {
        st = ProcessModeConfirmKey(Key);
    } else if (mode_ == OsdMode::FactoryReset) {
        st = ProcessFactoryResetKey(Key);
    } else if (mode_ == OsdMode::SoftwareUpdate) {
        st = ProcessSoftwareUpdateKey(Key);
    } else if (mode_ == OsdMode::VideoSettings) {
        st = ProcessVideoSettingsKey(Key);
    } else if (mode_ == OsdMode::AutoResOffer) {
        st = ProcessAutoResOfferKey(Key);
    } else if (mode_ == OsdMode::StandaloneScan) {
        st = ProcessScanKey(Key, true);
    } else {
        st = ProcessWizardKey(Key);
    }

    if (st == osContinue && dirty_) {
        Draw();
    }
    return st;
}

} // namespace avgsetup
