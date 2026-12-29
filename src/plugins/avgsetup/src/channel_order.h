/* SPDX-License-Identifier: GPL-2.0-only
 * German DVB-C channel classification, standard German ordering, and
 * timer-/favorite-preserving merge into VDR 2.8.4 cChannels.
 */
#pragma once

#include "provider_catalog.h"

#include <vdr/channels.h>

#include <cstdint>
#include <string>
#include <vector>

namespace avgsetup {

struct ScannedChannel {
    int source = 0;
    int frequencyKhz = 0; // kHz for DVB-C, MHz for DVB-S/S2 (VDR cChannel::Frequency() convention)
    int srate = 6900;
    int qam = 256;
    std::string paramsOverride; // non-empty for DVB-S/S2 (e.g. "HC23M5O35S1")
    int nid = 0;
    int tid = 0;
    int sid = 0;
    int serviceType = 1;
    bool freeCaMode = false;
    std::string name;
    std::string provider;

    int vpid = 0;
    int ppid = 0;
    int vtype = 0;
    int tpid = 0;
    int apids[MAXAPIDS + 1] = {0};
    int atypes[MAXAPIDS + 1] = {0};
    char alangs[MAXAPIDS][MAXLANGCODE2] = {{0}};
    int dpids[MAXDPIDS + 1] = {0};
    int dtypes[MAXDPIDS + 1] = {0};
    char dlangs[MAXDPIDS][MAXLANGCODE2] = {{0}};
    int spids[MAXSPIDS + 1] = {0};
    char slangs[MAXSPIDS][MAXLANGCODE2] = {{0}};
    uchar subtitlingTypes[MAXSPIDS] = {0};
    uint16_t compositionPageIds[MAXSPIDS] = {0};
    uint16_t ancillaryPageIds[MAXSPIDS] = {0};
    int caids[MAXCAIDS + 1] = {0};

    bool IsRadio() const;
    bool IsEncrypted() const;
    bool IsHd() const;
    std::string TransponderParams() const;
    tChannelID ChannelID() const;
};

struct MergeStats {
    int tvFta = 0;
    int tvEncrypted = 0;
    int radioFta = 0;
    int radioEncrypted = 0;
    int favoritesPreserved = 0;
    int timerChannelsPreserved = 0;
    int totalWritten = 0;
};

// Pure helper: returns rank using optional provider ChannelOrderProfile (or German default).
int ChannelRankForOrder(const std::string &name, bool isRadio, bool isHd,
                        const ChannelOrderProfile *order);

// Pure helper: returns German standard rank (lower = earlier in list; >= 10000 = alphabetical tail).
int GermanChannelRank(const std::string &name, bool isRadio, bool isHd);

// Normalizes a channel name for comparison / ranking (lowercase, trimmed, HD/SD/UHD stripped).
std::string NormalizeChannelKey(const std::string &name);

// Sorts scanned channels: TV FTA -> TV Encrypted -> Radio FTA -> Radio Encrypted,
// with provider/country channel order (or standard German major stations) first in TV FTA.
void SortScannedChannels(std::vector<ScannedChannel> &channels,
                         const ChannelOrderProfile *order = nullptr);

// Merges scanned channels into VDR's live cChannels without restarting VDR.
// Preserves existing :Favoriten entries and NEVER deletes any cChannel* referenced by a cTimer.
// Saves channels.conf and returns merge statistics.
MergeStats MergeScannedChannelsIntoVdr(const std::vector<ScannedChannel> &scanned,
                                       const ChannelOrderProfile *order = nullptr);

} // namespace avgsetup
