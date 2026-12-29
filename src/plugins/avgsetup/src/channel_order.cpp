/* SPDX-License-Identifier: GPL-2.0-only
 * German DVB-C channel classification, standard German ordering, and
 * timer-/favorite-preserving merge into VDR 2.8.4 cChannels.
 */
#include "channel_order.h"

#include <vdr/timers.h>
#include <vdr/tools.h>

#include <algorithm>
#include <cctype>
#include <cstring>
#include <map>
#include <set>
#include <unordered_map>
#include <unordered_set>

namespace avgsetup {

bool ScannedChannel::IsRadio() const
{
    if (vpid > 0) return false;
    if (serviceType == 0x02 || serviceType == 0x0A) return true;
    return (apids[0] > 0 || dpids[0] > 0);
}

bool ScannedChannel::IsEncrypted() const
{
    return freeCaMode || caids[0] != 0;
}

bool ScannedChannel::IsHd() const
{
    if (serviceType == 0x19 || serviceType == 0x1F || serviceType == 0x20) return true;
    std::string up;
    up.reserve(name.size());
    for (unsigned char c : name) up.push_back(static_cast<char>(std::toupper(c)));
    if (up.size() >= 3 && up.compare(up.size() - 3, 3, " HD") == 0) return true;
    if (up.find(" HD ") != std::string::npos) return true;
    if (up.size() >= 4 && up.compare(up.size() - 4, 4, " UHD") == 0) return true;
    return false;
}

std::string ScannedChannel::TransponderParams() const
{
    if (!paramsOverride.empty()) return paramsOverride;
    int m = qam;
    if (m != 16 && m != 32 && m != 64 && m != 128 && m != 256) m = 256;
    char buf[32];
    snprintf(buf, sizeof(buf), "C0M%d", m);
    return buf;
}

tChannelID ScannedChannel::ChannelID() const
{
    return tChannelID(source, nid, tid, sid, 0);
}

std::string NormalizeChannelKey(const std::string &name)
{
    std::string s;
    s.reserve(name.size());
    for (size_t i = 0; i < name.size(); i++) {
        unsigned char c = static_cast<unsigned char>(name[i]);
        // UTF-8 umlauts (0xC3 xx)
        if (c == 0xC3 && i + 1 < name.size()) {
            unsigned char n = static_cast<unsigned char>(name[i + 1]);
            switch (n) {
                case 0x84: case 0xA4: s += "ae"; i++; continue; // Ä/ä
                case 0x96: case 0xB6: s += "oe"; i++; continue; // Ö/ö
                case 0x9C: case 0xBC: s += "ue"; i++; continue; // Ü/ü
                case 0x9F:            s += "ss"; i++; continue; // ß
                default: break;
            }
        }
        if (std::isalnum(c)) {
            s.push_back(static_cast<char>(std::tolower(c)));
        } else if (c == ' ' || c == '-' || c == '_' || c == '.' || c == '/') {
            if (!s.empty() && s.back() != ' ') s.push_back(' ');
        }
    }
    while (!s.empty() && s.back() == ' ') s.pop_back();
    // Strip trailing " hd", " sd", " uhd"
    auto stripSuffix = [&](const char *suf) {
        size_t sl = std::strlen(suf);
        if (s.size() > sl && s.compare(s.size() - sl, sl, suf) == 0) {
            s.resize(s.size() - sl);
            while (!s.empty() && s.back() == ' ') s.pop_back();
        }
    };
    stripSuffix(" uhd");
    stripSuffix(" hd");
    stripSuffix(" sd");
    return s;
}

namespace {

struct RankRule {
    int rank;
    const char *pattern;
    bool prefix;
};

// Standard German cable channel order (major public broadcasters, regional Dritte,
// public theme channels, major private channels, news/doc/sport/kids).
static constexpr RankRule kGermanTvRules[] = {
    {  10, "das erste",      false},
    {  20, "zdf",            false},
    {  30, "br fernsehen",   true },
    {  31, "br sued",        true },
    {  32, "br nord",        true },
    {  33, "wdr",            true },
    {  34, "ndr",            true },
    {  35, "swr",            true },
    {  36, "mdr",            true },
    {  37, "hr fernsehen",   true },
    {  38, "rbb",            true },
    {  39, "sr fernsehen",   true },
    {  50, "3sat",           false},
    {  55, "arte",           false},
    {  60, "zdfneo",         false},
    {  61, "zdf neo",        false},
    {  65, "one",            false},
    {  70, "phoenix",        false},
    {  75, "tagesschau24",   false},
    {  80, "zdfinfo",        false},
    {  81, "zdf info",       false},
    {  85, "kika",           false},
    {  90, "ard alpha",      false},
    {  91, "ardalpha",       false},
    { 100, "rtl",            false},
    { 101, "rtl television", false},
    { 110, "sat 1",          false},
    { 111, "sat1",           false},
    { 120, "prosieben",      false},
    { 121, "pro7",           false},
    { 130, "vox",            false},
    { 140, "kabel eins",     false},
    { 141, "kabeleins",      false},
    { 142, "kabel 1",        false},
    { 150, "rtlzwei",        false},
    { 151, "rtl zwei",       false},
    { 152, "rtl2",           false},
    { 153, "rtl 2",          false},
    { 160, "super rtl",      false},
    { 165, "nitro",          false},
    { 166, "rtl nitro",      false},
    { 170, "prosieben maxx", false},
    { 175, "sat 1 gold",     false},
    { 180, "sixx",           false},
    { 185, "tele 5",         false},
    { 190, "dmax",           false},
    { 195, "ntv",            false},
    { 196, "n tv",           false},
    { 200, "welt",           false},
    { 205, "eurosport 1",    true },
    { 210, "sport1",         false},
    { 215, "servustv",       true },
    { 216, "servus tv",      true },
    { 220, "comedy central", false},
    { 225, "disney channel", true },
    { 230, "nickelodeon",    true },
    { 235, "kabel eins doku",false},
    { 240, "n24 doku",       false},
    { 245, "rtlup",          false},
    { 246, "rtl plus",       false},
    { 250, "voxup",          false},
    { 255, "tlc",            false},
    { 260, "deluxe music",   false},
    { 265, "bibel tv",       false},
    { 270, "df1",            false},
};

static constexpr RankRule kGermanRadioRules[] = {
    {  10, "deutschlandfunk",       false},
    {  12, "dlf",                   false},
    {  15, "deutschlandfunk kultur",false},
    {  16, "dlf kultur",            false},
    {  20, "deutschlandfunk nova",  false},
    {  21, "dlf nova",              false},
    {  30, "bayern 1",              true },
    {  31, "bayern 2",              true },
    {  32, "bayern 3",              true },
    {  33, "br klassik",            true },
    {  34, "br24",                  true },
    {  40, "wdr 2",                 true },
    {  41, "wdr 3",                 true },
    {  42, "wdr 4",                 true },
    {  43, "wdr 5",                 true },
    {  44, "1live",                 true },
    {  50, "ndr 1",                 true },
    {  51, "ndr 2",                 true },
    {  52, "ndr kultur",            true },
    {  53, "ndr info",              true },
    {  60, "swr1",                  true },
    {  61, "swr2",                  true },
    {  62, "swr3",                  true },
    {  63, "swr4",                  true },
    {  64, "swr kultur",            true },
    {  70, "hr1",                   true },
    {  71, "hr2",                   true },
    {  72, "hr3",                   true },
    {  73, "hr4",                   true },
    {  74, "hr info",               true },
    {  80, "mdr",                   true },
    {  90, "rbb",                   true },
};

int BucketOf(const ScannedChannel &ch)
{
    bool radio = ch.IsRadio();
    bool enc = ch.IsEncrypted();
    if (!radio && !enc) return 0; // TV FTA
    if (!radio && enc)  return 1; // TV Encrypted
    if (radio && !enc)  return 2; // Radio FTA
    return 3;                     // Radio Encrypted
}

std::string LowerAscii(const std::string &s)
{
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) out.push_back(static_cast<char>(std::tolower(c)));
    return out;
}

void ApplyScannedToVdrChannel(cChannel *dst, const ScannedChannel &src)
{
    std::string cleanName = src.name;
    for (char &c : cleanName) {
        if (c == ':' || c == ';' || c == '\n' || c == '\r') c = ' ';
    }
    if (cleanName.empty()) {
        char buf[32];
        snprintf(buf, sizeof(buf), "Kanal %d", src.sid);
        cleanName = buf;
    }
    std::string cleanProv = src.provider;
    for (char &c : cleanProv) {
        if (c == ':' || c == ';' || c == '\n' || c == '\r') c = ' ';
    }

    dst->SetTransponderData(src.source, src.frequencyKhz, src.srate, src.TransponderParams().c_str(), true);
    dst->SetId(nullptr, src.nid, src.tid, src.sid, 0);
    dst->SetName(cleanName.c_str(), "", cleanProv.c_str());

    int apids[MAXAPIDS + 1];
    int atypes[MAXAPIDS + 1];
    char alangs[MAXAPIDS][MAXLANGCODE2];
    int dpids[MAXDPIDS + 1];
    int dtypes[MAXDPIDS + 1];
    char dlangs[MAXDPIDS][MAXLANGCODE2];
    int spids[MAXSPIDS + 1];
    char slangs[MAXSPIDS][MAXLANGCODE2];
    uchar stypes[MAXSPIDS];
    uint16_t compIds[MAXSPIDS];
    uint16_t ancIds[MAXSPIDS];

    memcpy(apids, src.apids, sizeof(apids));
    memcpy(atypes, src.atypes, sizeof(atypes));
    memcpy(alangs, src.alangs, sizeof(alangs));
    memcpy(dpids, src.dpids, sizeof(dpids));
    memcpy(dtypes, src.dtypes, sizeof(dtypes));
    memcpy(dlangs, src.dlangs, sizeof(dlangs));
    memcpy(spids, src.spids, sizeof(spids));
    memcpy(slangs, src.slangs, sizeof(slangs));
    memcpy(stypes, src.subtitlingTypes, sizeof(stypes));
    memcpy(compIds, src.compositionPageIds, sizeof(compIds));
    memcpy(ancIds, src.ancillaryPageIds, sizeof(ancIds));

    dst->SetPids(src.vpid, src.ppid, src.vtype,
                 apids, atypes, alangs,
                 dpids, dtypes, dlangs,
                 spids, slangs, src.tpid);
    dst->SetSubtitlingDescriptors(stypes, compIds, ancIds);

    int caids[MAXCAIDS + 1];
    memcpy(caids, src.caids, sizeof(caids));
    if (src.freeCaMode && caids[0] == 0) {
        // Ensure VDR and skinavg always mark SDT-encrypted channels with a padlock icon
        caids[0] = 0x0900;
        caids[1] = 0;
    }
    dst->SetCaIds(caids);
}

cChannel *MakeGroupSeparator(const char *title)
{
    cChannel *sep = new cChannel();
    std::string line = std::string(":") + title;
    sep->Parse(line.c_str());
    return sep;
}

} // namespace

int ChannelRankForOrder(const std::string &name, bool isRadio, bool isHd,
                        const ChannelOrderProfile *order)
{
    if (!order) return GermanChannelRank(name, isRadio, isHd);
    const auto &pats = isRadio ? order->radioPatterns : order->tvPatterns;
    if (pats.empty()) return GermanChannelRank(name, isRadio, isHd);

    std::string key = NormalizeChannelKey(name);
    for (size_t i = 0; i < pats.size(); i++) {
        const std::string &raw = pats[i];
        bool prefix = (!raw.empty() && raw.back() == '*');
        std::string pat = prefix ? raw.substr(0, raw.size() - 1) : raw;
        bool match = false;
        if (!prefix) {
            match = (key == pat);
        } else {
            match = (key == pat) ||
                    (key.size() > pat.size() && key.compare(0, pat.size(), pat) == 0 && key[pat.size()] == ' ');
        }
        if (match) {
            return static_cast<int>((i + 1) * 10) + (isHd ? 0 : 1);
        }
    }
    return 10000 + (isHd ? 0 : 1);
}

int GermanChannelRank(const std::string &name, bool isRadio, bool isHd)
{
    std::string key = NormalizeChannelKey(name);
    const RankRule *rules = isRadio ? kGermanRadioRules : kGermanTvRules;
    size_t count = isRadio ? (sizeof(kGermanRadioRules) / sizeof(kGermanRadioRules[0]))
                           : (sizeof(kGermanTvRules) / sizeof(kGermanTvRules[0]));
    for (size_t i = 0; i < count; i++) {
        const char *pat = rules[i].pattern;
        size_t pl = std::strlen(pat);
        bool match = false;
        if (!rules[i].prefix) {
            match = (key == pat);
        } else {
            match = (key == pat) || (key.size() > pl && key.compare(0, pl, pat) == 0 && key[pl] == ' ');
        }
        if (match) {
            // HD ranked right ahead of SD for the same station
            return rules[i].rank * 10 + (isHd ? 0 : 1);
        }
    }
    return 10000 + (isHd ? 0 : 1);
}

void SortScannedChannels(std::vector<ScannedChannel> &channels,
                         const ChannelOrderProfile *order)
{
    std::stable_sort(channels.begin(), channels.end(), [order](const ScannedChannel &a, const ScannedChannel &b) {
        int ba = BucketOf(a);
        int bb = BucketOf(b);
        if (ba != bb) return ba < bb;
        int ra = ChannelRankForOrder(a.name, a.IsRadio(), a.IsHd(), order);
        int rb = ChannelRankForOrder(b.name, b.IsRadio(), b.IsHd(), order);
        if (ra != rb) return ra < rb;
        std::string na = LowerAscii(a.name);
        std::string nb = LowerAscii(b.name);
        if (na != nb) return na < nb;
        if (a.IsHd() != b.IsHd()) return a.IsHd();
        return a.sid < b.sid;
    });
}

MergeStats MergeScannedChannelsIntoVdr(const std::vector<ScannedChannel> &scannedIn,
                                       const ChannelOrderProfile *order)
{
    MergeStats stats;
    if (scannedIn.empty()) return stats;

    std::vector<ScannedChannel> scanned = scannedIn;
    SortScannedChannels(scanned, order);

    // Strictly follow VDR 2.8.4 lock order: Timers BEFORE Channels!
    LOCK_TIMERS_READ;
    LOCK_CHANNELS_WRITE;

    // 1. Collect channels currently referenced by any timer (MUST NEVER be deleted!)
    std::unordered_set<cChannel *> timerChannels;
    for (cChannel *ch = Channels->First(); ch; ch = Channels->Next(ch)) {
        if (!ch->GroupSep() && Timers->UsesChannel(ch)) {
            timerChannels.insert(ch);
        }
    }

    // 2. Collect existing :Favoriten members (in order) and index all existing channels by tChannelID
    std::vector<cChannel *> existingFavorites;
    std::unordered_set<cChannel *> favSet;
    std::map<std::string, cChannel *> existingById;
    std::unordered_map<std::string, cChannel *> existingByNormName;

    bool inFavorites = false;
    for (cChannel *ch = Channels->First(); ch; ch = Channels->Next(ch)) {
        if (ch->GroupSep()) {
            const char *gn = ch->Name() ? ch->Name() : "";
            inFavorites = (strcasecmp(gn, "Favoriten") == 0);
            continue;
        }
        std::string idStr = *ch->GetChannelID().ToString();
        if (existingById.find(idStr) == existingById.end()) {
            existingById[idStr] = ch;
        }
        std::string nkey = NormalizeChannelKey(ch->Name() ? ch->Name() : "");
        if (!nkey.empty() && existingByNormName.find(nkey) == existingByNormName.end()) {
            existingByNormName[nkey] = ch;
        }
        if (inFavorites && favSet.insert(ch).second) {
            existingFavorites.push_back(ch);
        }
    }

    // 3. Match every scanned channel to an existing cChannel* (updating in place so timers stay valid!),
    //    or allocate a new cChannel*.
    std::unordered_set<cChannel *> keptChannels;
    std::vector<cChannel *> tvFtaList, tvEncList, radioFtaList, radioEncList;
    std::unordered_set<std::string> usedIds;

    for (const auto &sc : scanned) {
        std::string idStr = *sc.ChannelID().ToString();
        if (!usedIds.insert(idStr).second) continue;

        cChannel *target = nullptr;
        auto itId = existingById.find(idStr);
        if (itId != existingById.end() && keptChannels.find(itId->second) == keptChannels.end()) {
            target = itId->second;
        } else {
            // If a favorite or timer channel changed TID/frequency, match by normalized name + TV/Radio
            std::string nkey = NormalizeChannelKey(sc.name);
            auto itN = existingByNormName.find(nkey);
            if (itN != existingByNormName.end() &&
                keptChannels.find(itN->second) == keptChannels.end() &&
                (favSet.count(itN->second) || timerChannels.count(itN->second))) {
                bool oldRadio = (itN->second->Vpid() == 0);
                if (oldRadio == sc.IsRadio()) {
                    target = itN->second;
                }
            }
        }

        if (target) {
            Channels->UnhashChannel(target);
            ApplyScannedToVdrChannel(target, sc);
            Channels->HashChannel(target);
        } else {
            target = new cChannel();
            ApplyScannedToVdrChannel(target, sc);
            Channels->Add(target);
        }
        keptChannels.insert(target);

        if (favSet.count(target)) {
            // Will be placed in :Favoriten
        } else {
            int b = BucketOf(sc);
            if (b == 0) tvFtaList.push_back(target);
            else if (b == 1) tvEncList.push_back(target);
            else if (b == 2) radioFtaList.push_back(target);
            else radioEncList.push_back(target);
        }

        int b = BucketOf(sc);
        if (b == 0) stats.tvFta++;
        else if (b == 1) stats.tvEncrypted++;
        else if (b == 2) stats.radioFta++;
        else stats.radioEncrypted++;
    }

    // 4. Preserve ALL existing favorites (even if not in the new scan, e.g. temporary outage)
    //    and ALL timer-referenced channels!
    std::vector<cChannel *> preservedFavs;
    for (cChannel *fav : existingFavorites) {
        preservedFavs.push_back(fav);
        keptChannels.insert(fav);
        stats.favoritesPreserved++;
    }

    std::vector<cChannel *> extraTimerChannels;
    for (cChannel *tc : timerChannels) {
        if (keptChannels.insert(tc).second) {
            extraTimerChannels.push_back(tc);
        }
        stats.timerChannelsPreserved++;
    }

    // 5. Remove all old group separators and unreferenced non-kept channels
    for (cChannel *ch = Channels->First(); ch; ) {
        cChannel *next = Channels->Next(ch);
        if (ch->GroupSep() || keptChannels.find(ch) == keptChannels.end()) {
            Channels->Del(ch);
        }
        ch = next;
    }

    // 6. Build desired clean order by moving/inserting into Channels list
    std::vector<cChannel *> ordered;
    auto appendSection = [&](const char *title, const std::vector<cChannel *> &items) {
        if (items.empty()) return;
        cChannel *sep = MakeGroupSeparator(title);
        Channels->Add(sep);
        ordered.push_back(sep);
        for (cChannel *c : items) ordered.push_back(c);
    };

    appendSection("Favoriten", preservedFavs);
    appendSection("Fernsehen", tvFtaList);
    appendSection("Fernsehen (verschlüsselt)", tvEncList);
    appendSection("Radio", radioFtaList);
    appendSection("Radio (verschlüsselt)", radioEncList);
    appendSection("Timer-Kanäle (Bestand)", extraTimerChannels);

    // Move each item in `ordered` to its exact position in Channels
    for (size_t i = 0; i < ordered.size(); i++) {
        cChannel *want = ordered[i];
        cChannel *atPos = Channels->Get(static_cast<int>(i));
        if (atPos && atPos != want) {
            Channels->Move(want, atPos);
        }
    }

    Channels->ReNumber();
    Channels->SetModifiedByUser();
    Channels->Save();
    stats.totalWritten = static_cast<int>(keptChannels.size());
    return stats;
}

} // namespace avgsetup
