/* SPDX-License-Identifier: GPL-2.0-only
 * ReelBox Avantgarde II VDR 2.8.4 Skin Plugin ("skinavg" / ReelBox Signal)
 * Modular true-color cPixmap skin matching work/entwurf-skin/ (A Signal)
 * and work/netboot/tvguide/ without any external image library.
 */
#include "display_channel.h"
#include "display_menu.h"
#include "display_misc.h"
#include "display_replay.h"
#include "draw.h"
#include "produkt_gen.h"
#include "theme.h"

#include <vdr/config.h>
#include <vdr/plugin.h>
#include <vdr/skins.h>

#include <strings.h>

namespace {

class cSkinAvg : public cSkin {
public:
    cSkinAvg() : cSkin("avg", &skinavg::Theme) {}

    const char *Description(void) override
    {
        return PRODUKT_THEME_TITLE;
    }

    cSkinDisplayChannel *DisplayChannel(bool WithInfo) override
    {
        return new skinavg::cSkinAvgDisplayChannel(WithInfo);
    }

    cSkinDisplayMenu *DisplayMenu(void) override
    {
        return new skinavg::cSkinAvgDisplayMenu();
    }

    cSkinDisplayReplay *DisplayReplay(bool ModeOnly) override
    {
        return new skinavg::cSkinAvgDisplayReplay(ModeOnly);
    }

    cSkinDisplayVolume *DisplayVolume(void) override
    {
        return new skinavg::cSkinAvgDisplayVolume();
    }

    cSkinDisplayTracks *DisplayTracks(const char *Title, int NumTracks, const char * const *Tracks) override
    {
        return new skinavg::cSkinAvgDisplayTracks(Title, NumTracks, Tracks);
    }

    cSkinDisplayMessage *DisplayMessage(void) override
    {
        return new skinavg::cSkinAvgDisplayMessage();
    }
};

} // namespace

class cPluginSkinAvg : public cPlugin {
public:
    const char *Version(void) override { return PRODUKT_VERSION; }
    const char *Description(void) override { return PRODUKT_NAME " Skin (Signal, Lato, cPixmap)"; }

    bool Start(void) override
    {
        new cSkinAvg();
        return true;
    }

    void Stop(void) override
    {
        skinavg::Shapes().Clear();
        skinavg::Fonts().Clear();
    }

    const char **SVDRPHelpPages(void) override
    {
        static const char *help[] = {
            "SKIN [name]\n    Aktiven VDR-Skin anzeigen oder umschalten (avg, lcars, sttng, classic).",
            "MSG <status|info|warning|error> <text>\n    Meldung in einer der vier VDR-Stufen anzeigen.",
            nullptr
        };
        return help;
    }

    cString SVDRPCommand(const char *Command, const char *Option, int &ReplyCode) override
    {
        if (strcasecmp(Command, "SKIN") == 0) {
            if (!Option || !*Option) {
                cSkin *cur = Skins.Current();
                return cString::sprintf("Skin: %s (%s)", cur ? cur->Name() : "(keiner)",
                                        cur && cur->Theme() ? cur->Theme()->Name() : "-");
            }
            if (Skins.IsOpen()) {
                ReplyCode = 550;
                return "OSD ist noch offen; bitte zuerst schliessen";
            }
            if (Skins.SetCurrent(Option)) {
                strn0cpy(Setup.OSDSkin, Option, sizeof(Setup.OSDSkin));
                Setup.Save();
                return cString::sprintf("Skin umgeschaltet auf: %s", Option);
            }
            ReplyCode = 501;
            return cString::sprintf("Unbekannter Skin: %s", Option);
        }
        if (strcasecmp(Command, "MSG") == 0 && Option && *Option) {
            eMessageType mt = mtInfo;
            const char *txt = Option;
            if (strncasecmp(Option, "status ", 7) == 0) { mt = mtStatus; txt = Option + 7; }
            else if (strncasecmp(Option, "info ", 5) == 0) { mt = mtInfo; txt = Option + 5; }
            else if (strncasecmp(Option, "warning ", 8) == 0) { mt = mtWarning; txt = Option + 8; }
            else if (strncasecmp(Option, "error ", 6) == 0) { mt = mtError; txt = Option + 6; }
            Skins.QueueMessage(mt == mtStatus ? mtInfo : mt, txt, 2, 0);
            return cString::sprintf("Queued message: %s", txt);
        }
        return nullptr;
    }
};

VDRPLUGINCREATOR(cPluginSkinAvg);
