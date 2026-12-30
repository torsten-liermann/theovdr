/* SPDX-License-Identifier: GPL-2.0-only
 * ReelBox Avantgarde II VDR 2.8.4 Plugin: avgsetup
 * Provides:
 *   1. Live DVB-C channel scanner (mcli-compatible without /dev/dvb, no restart)
 *   2. 6-step First-Time Setup Wizard (Ersteinrichtung) in ReelBox Signal style
 *   3. Two-step confirmed Factory Reset dialog for buyer handover
 */
#include "produkt_gen.h"
#include "wizard_osd.h"

#include <vdr/channels.h>
#include <vdr/config.h>
#include <vdr/menu.h>
#include <vdr/osdbase.h>
#include <vdr/plugin.h>
#include <vdr/remote.h>
#include <vdr/skins.h>
#include <vdr/tools.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <string>
#include <unistd.h>

namespace {

static const char *VERSION = PRODUKT_VERSION;
static const char *DESCRIPTION = PRODUKT_NAME " Ersteinrichtung & Sendersuche";
static const char *MAINMENUENTRY = "Sendersuche";

static bool FileExists(const std::string &p)
{
    return access(p.c_str(), F_OK) == 0;
}

static std::string ConfigDirPath()
{
    const char *cfgDir = cPlugin::ConfigDirectory(nullptr);
    if (cfgDir && *cfgDir) {
        // ConfigDirectory(nullptr) is <cfg>/plugins; parent is <cfg>
        std::string s(cfgDir);
        auto pos = s.rfind('/');
        if (pos != std::string::npos) return s.substr(0, pos);
    }
    return "/run/vdr/cfg";
}

static std::string FirstSetupMarkerPath()
{
    return ConfigDirPath() + "/.first-setup-pending";
}

class cAvgSetupMenu : public cMenuSetupPage {
public:
    explicit cAvgSetupMenu(cPlugin *plug) : plug_(plug)
    {
        SetTitle("Ersteinrichtung & Sendersuche");
        Add(new cOsdItem("Bildformat & HDMI-Auflösung...", osUser4));
        Add(new cOsdItem("Ersteinrichtung starten (6 Schritte)", osUser1));
        Add(new cOsdItem("Sendersuche starten (DVB-C)", osUser2));
        Add(new cOsdItem("Für Weitergabe zurücksetzen...", osUser3));
    }

protected:
    void Store() override {}

    eOSState ProcessKey(eKeys Key) override
    {
        eOSState state = cMenuSetupPage::ProcessKey(Key);
        if (state == osUser4) {
            plug_->Service("OpenVideoSettings", nullptr);
            cRemote::CallPlugin("avgsetup");
            return osEnd;
        }
        if (state == osUser1) {
            plug_->Service("OpenWizard", nullptr);
            cRemote::CallPlugin("avgsetup");
            return osEnd;
        }
        if (state == osUser2) {
            plug_->Service("OpenScan", nullptr);
            cRemote::CallPlugin("avgsetup");
            return osEnd;
        }
        if (state == osUser3) {
            plug_->Service("OpenFactoryReset", nullptr);
            cRemote::CallPlugin("avgsetup");
            return osEnd;
        }
        return state;
    }

private:
    cPlugin *plug_;
};

} // namespace

class cPluginAvgSetup : public cPlugin {
private:
    int setupCompleted_ = 0;
    bool hasSetupCompletedKey_ = false;
    int autoResOffered_ = 0;
    bool autoLaunchChecked_ = false;
    time_t startTime_ = 0;
    std::string savedCountry_ = "DE";
    std::string savedProvider_ = "auto";

    avgsetup::OsdMode pendingMode_ = avgsetup::OsdMode::StandaloneScan;
    std::string pendingProviderId_;
    bool pendingAutoStartScan_ = false;
    bool pendingExplicit_ = false;

    std::atomic<bool> osdOpen_{false};
    std::atomic<int> activeStep_{0};
    std::atomic<int> activeMode_{-1};

    void MarkSetupCompleted()
    {
        setupCompleted_ = 1;
        hasSetupCompletedKey_ = true;
        autoResOffered_ = 1;
        SetupStore("SetupCompleted", 1);
        SetupStore("AutoResOffered", 1);
        Setup.Save();
        std::string m = FirstSetupMarkerPath();
        unlink(m.c_str());
        isyslog("avgsetup: Ersteinrichtung abgeschlossen (SetupCompleted=1)");
    }

    void MarkAutoResOffered()
    {
        autoResOffered_ = 1;
        SetupStore("AutoResOffered", 1);
        Setup.Save();
        isyslog("avgsetup: Hinweis auf automatische HDMI-Aufloesung abgeschlossen (AutoResOffered=1)");
    }

    bool ShouldOfferAutoRes() const
    {
        if (autoResOffered_ != 0) return false;
        if (ShouldAutoLaunchWizard()) return false;
        bool hasAutoKey = false;
        int autoVal = 0;
        bool hasResKey = false;
        for (cSetupLine *line = Setup.First(); line; line = Setup.Next(line)) {
            if (!line->Plugin() || strcasecmp(line->Plugin(), "reelbox") != 0 || !line->Name() || !line->Value())
                continue;
            if (strcasecmp(line->Name(), "HDauto_format") == 0) {
                hasAutoKey = true;
                autoVal = atoi(line->Value());
            } else if (strcasecmp(line->Name(), "HDResolution") == 0) {
                hasResKey = true;
            }
        }
        if (hasAutoKey && autoVal != 0) return false;
        return hasResKey || hasAutoKey;
    }

    bool ShouldAutoLaunchWizard() const
    {
        if (FileExists(FirstSetupMarkerPath())) return true;
        if (hasSetupCompletedKey_) return setupCompleted_ == 0;
        // Vorhandenes, bereits eingerichtetes System (z. B. Upgrade von Abbild ohne avgsetup):
        // migration-378.state.json oder vorhandene Senderliste -> keine Ersteinrichtung!
        if (FileExists(ConfigDirPath() + "/migration-378.state.json")) return false;
        LOCK_CHANNELS_READ;
        int n = 0;
        for (const cChannel *ch = Channels->First(); ch; ch = Channels->Next(ch)) {
            if (!ch->GroupSep()) { n++; break; }
        }
        return n == 0;
    }

public:
    const char *Version() override { return VERSION; }
    const char *Description() override { return DESCRIPTION; }
    const char *MainMenuEntry() override { return MAINMENUENTRY; }

    bool Start() override
    {
        startTime_ = time(nullptr);
        isyslog("avgsetup: gestartet (SetupCompleted=%d hasKey=%d marker=%d)",
                setupCompleted_, hasSetupCompletedKey_ ? 1 : 0,
                FileExists(FirstSetupMarkerPath()) ? 1 : 0);
        return true;
    }

    bool SetupParse(const char *Name, const char *Value) override
    {
        if (strcasecmp(Name, "SetupCompleted") == 0) {
            setupCompleted_ = atoi(Value) ? 1 : 0;
            hasSetupCompletedKey_ = true;
            return true;
        }
        if (strcasecmp(Name, "AutoResOffered") == 0) {
            autoResOffered_ = atoi(Value) ? 1 : 0;
            return true;
        }
        if (strcasecmp(Name, "Country") == 0 && Value) {
            savedCountry_ = Value;
            return true;
        }
        if (strcasecmp(Name, "Provider") == 0 && Value) {
            savedProvider_ = Value;
            return true;
        }
        return false;
    }

    cMenuSetupPage *SetupMenu() override
    {
        return new cAvgSetupMenu(this);
    }

    bool Service(const char *Id, void *Data) override
    {
        (void)Data;
        if (!Id) return false;
        if (strcmp(Id, "OpenWizard") == 0) {
            pendingMode_ = avgsetup::OsdMode::Wizard;
            pendingExplicit_ = true;
            return true;
        }
        if (strcmp(Id, "OpenScan") == 0) {
            pendingMode_ = avgsetup::OsdMode::StandaloneScan;
            pendingExplicit_ = true;
            return true;
        }
        if (strcmp(Id, "OpenFactoryReset") == 0) {
            pendingMode_ = avgsetup::OsdMode::FactoryReset;
            pendingExplicit_ = true;
            return true;
        }
        if (strcmp(Id, "OpenUpdate") == 0) {
            pendingMode_ = avgsetup::OsdMode::SoftwareUpdate;
            pendingExplicit_ = true;
            return true;
        }
        if (strcmp(Id, "OpenVideoSettings") == 0) {
            pendingMode_ = avgsetup::OsdMode::VideoSettings;
            pendingExplicit_ = true;
            return true;
        }
        if (strcmp(Id, "OpenAutoResOffer") == 0) {
            pendingMode_ = avgsetup::OsdMode::AutoResOffer;
            pendingExplicit_ = true;
            return true;
        }
        return false;
    }

    cOsdObject *MainMenuAction() override
    {
        avgsetup::OsdMode mode = pendingExplicit_ ? pendingMode_ : avgsetup::OsdMode::StandaloneScan;
        std::string provId = pendingExplicit_ ? pendingProviderId_ : "";
        bool autoStart = pendingExplicit_ ? pendingAutoStartScan_ : false;
        pendingExplicit_ = false;
        pendingProviderId_.clear();
        pendingAutoStartScan_ = false;
        osdOpen_.store(true);
        activeMode_.store(static_cast<int>(mode));
        activeStep_.store(mode == avgsetup::OsdMode::Wizard ? 1 : 0);

        avgsetup::WizardCallbacks cb;
        cb.onWizardFinished = [this]() { MarkSetupCompleted(); };
        cb.onAutoResOfferDone = [this]() { MarkAutoResOffered(); };
        cb.onStepChanged = [this](int s) { activeStep_.store(s); };
        cb.onClosed = [this]() {
            osdOpen_.store(false);
            activeMode_.store(-1);
            activeStep_.store(0);
        };
        return new avgsetup::cAvgSetupOsd(mode, std::move(cb), std::move(provId), autoStart);
    }

    void MainThreadHook() override
    {
        // Triggered from commands.conf ("Fuer Weitergabe zuruecksetzen") after Commands menu closes
        if (access("/run/avgsetup.open_reset", F_OK) == 0 && !Skins.IsOpen() && !osdOpen_.load()) {
            unlink("/run/avgsetup.open_reset");
            pendingMode_ = avgsetup::OsdMode::FactoryReset;
            pendingExplicit_ = true;
            cRemote::CallPlugin("avgsetup");
            return;
        }
        if (access("/run/avgsetup.open_update", F_OK) == 0 && !Skins.IsOpen() && !osdOpen_.load()) {
            unlink("/run/avgsetup.open_update");
            pendingMode_ = avgsetup::OsdMode::SoftwareUpdate;
            pendingExplicit_ = true;
            cRemote::CallPlugin("avgsetup");
            return;
        }

        // First-start auto-launch when no settings exist (or right after factory reset)
        if (!autoLaunchChecked_ && !osdOpen_.load() && !Skins.IsOpen()) {
            if (time(nullptr) - startTime_ >= 2) {
                autoLaunchChecked_ = true;
                if (ShouldAutoLaunchWizard()) {
                    isyslog("avgsetup: Erster Start ohne Einstellungen – oeffne Ersteinrichtung automatisch");
                    pendingMode_ = avgsetup::OsdMode::Wizard;
                    pendingExplicit_ = true;
                    cRemote::CallPlugin("avgsetup");
                } else {
                    if (!hasSetupCompletedKey_) {
                        setupCompleted_ = 1;
                        hasSetupCompletedKey_ = true;
                        SetupStore("SetupCompleted", 1);
                        isyslog("avgsetup: Vorhandenes eingerichtetes System erkannt – keine Ersteinrichtung");
                    }
                    if (ShouldOfferAutoRes()) {
                        isyslog("avgsetup: Bestehende Box mit fester Aufloesung – biete 'Automatisch' einmal an");
                        pendingMode_ = avgsetup::OsdMode::AutoResOffer;
                        pendingExplicit_ = true;
                        cRemote::CallPlugin("avgsetup");
                    }
                }
            }
        }
    }

    const char **SVDRPHelpPages() override
    {
        static const char *help[] = {
            "WIZARD\n    Ersteinrichtung am Fernseher oeffnen.",
            "SCAN [anbieter-id]\n    DVB-C Sendersuche am Fernseher oeffnen (mit Anbieterwahl; mit ID direkter Start).",
            "PROVIDERS\n    Geladene Laender, Kabel- und Satellitenanbieter auflisten.",
            "UPDATE\n    Software-Aktualisierung mit Aenderungen und TV-Bestaetigung oeffnen.",
            "VIDEO\n    Bildformat & HDMI-Aufloesung am Fernseher oeffnen.",
            "OFFER\n    Einmaliges Angebot fuer automatische HDMI-Aufloesung oeffnen.",
            "RESET\n    Dialog 'Fuer Weitergabe zuruecksetzen' oeffnen.",
            "STATUS\n    Zustand von Ersteinrichtung und Sendersuche anzeigen.",
            nullptr
        };
        return help;
    }

    cString SVDRPCommand(const char *Command, const char *Option, int &ReplyCode) override
    {
        if (strcasecmp(Command, "WIZARD") == 0) {
            pendingMode_ = avgsetup::OsdMode::Wizard;
            pendingExplicit_ = true;
            cRemote::CallPlugin("avgsetup");
            return "Ersteinrichtung angefordert";
        }
        if (strcasecmp(Command, "SCAN") == 0) {
            pendingMode_ = avgsetup::OsdMode::StandaloneScan;
            pendingProviderId_ = (Option && *Option) ? Option : "";
            pendingAutoStartScan_ = (Option && *Option);
            pendingExplicit_ = true;
            cRemote::CallPlugin("avgsetup");
            return "Sendersuche angefordert";
        }
        if (strcasecmp(Command, "PROVIDERS") == 0) {
            avgsetup::ProviderCatalog cat = avgsetup::LoadActiveProviderCatalog();
            std::string out = "source=" + cat.sourcePath + " stand=" + cat.stand + "\n";
            for (const auto &p : cat.providers) {
                char buf[256];
                snprintf(buf, sizeof(buf), "%s|%s|%s|nid=%d|sr=%d|seeds=%zu|order=%s|%s\n",
                         p.id.c_str(), p.country.c_str(), p.delivery.c_str(),
                         p.networkId, p.symbolRate, p.startFrequencies.size(),
                         p.orderId.c_str(), p.name.c_str());
                out += buf;
            }
            return cString(out.c_str());
        }
        if (strcasecmp(Command, "UPDATE") == 0) {
            pendingMode_ = avgsetup::OsdMode::SoftwareUpdate;
            pendingExplicit_ = true;
            cRemote::CallPlugin("avgsetup");
            return "Software-Aktualisierung angefordert";
        }
        if (strcasecmp(Command, "VIDEO") == 0) {
            pendingMode_ = avgsetup::OsdMode::VideoSettings;
            pendingExplicit_ = true;
            cRemote::CallPlugin("avgsetup");
            return "Bildformat-Einstellungen angefordert";
        }
        if (strcasecmp(Command, "OFFER") == 0) {
            pendingMode_ = avgsetup::OsdMode::AutoResOffer;
            pendingExplicit_ = true;
            cRemote::CallPlugin("avgsetup");
            return "Automatik-Angebot angefordert";
        }
        if (strcasecmp(Command, "RESET") == 0) {
            pendingMode_ = avgsetup::OsdMode::FactoryReset;
            pendingExplicit_ = true;
            cRemote::CallPlugin("avgsetup");
            return "Zuruecksetzen-Dialog angefordert";
        }
        if (strcasecmp(Command, "STATUS") == 0) {
            const char *mname = "closed";
            int am = activeMode_.load();
            if (am == 0) mname = "wizard";
            else if (am == 1) mname = "scan";
            else if (am == 2) mname = "reset";
            else if (am == 3) mname = "update";
            else if (am == 4) mname = "video";
            else if (am == 5) mname = "offer";
            return cString::sprintf("setup_completed=%d auto_res_offered=%d marker=%d osd_open=%d mode=%s step=%d country=%s provider=%s",
                                    setupCompleted_,
                                    autoResOffered_,
                                    FileExists(FirstSetupMarkerPath()) ? 1 : 0,
                                    osdOpen_.load() ? 1 : 0,
                                    mname,
                                    activeStep_.load(),
                                    savedCountry_.c_str(),
                                    savedProvider_.c_str());
        }
        ReplyCode = 500;
        return nullptr;
    }
};

VDRPLUGINCREATOR(cPluginAvgSetup);
