/* SPDX-License-Identifier: GPL-2.0-only
 * Machine-readable DVB-C and DVB-S/S2 provider catalog & channel order loader.
 * Reads JSON from runtime-synced (/run/vdr-daten, /aufnahme/vdr/daten) or
 * built-in (/etc/vdr-daten) data paths with strict validation and fallback.
 */
#pragma once

#include <string>
#include <vector>

namespace avgsetup {

struct TransponderSeed {
    std::string system = "DVB-C"; // "DVB-C", "DVB-S", "DVB-S2"
    int freqKhz = 0;              // kHz (e.g. 346000 for 346 MHz cable, 11494000 for 11494 MHz sat)
    int qam = 256;                // DVB-C QAM (16/32/64/128/256)
    int srate = 6900;             // kSym/s (6900 cable, 22000/27500 sat)
    char polarisation = 0;        // 'H' or 'V' for DVB-S/S2
    std::string modulation;       // "QAM256", "QAM64", "QPSK", "8PSK"
    std::string fec;              // "2/3", "3/4", "5/6", "AUTO"
};

struct SourceRef {
    std::string label;
    std::string url;
    std::string checkedDate;
};

struct ProviderEntry {
    std::string id;
    std::string country;          // ISO-3166-1 alpha-2 ("DE", "AT", "CH")
    std::string name;
    std::string delivery;         // "dvb-c" or "dvb-s"
    std::string orbitalPosition;  // e.g. "S19.2E" for dvb-s
    int networkId = 0;            // 0 = auto-confirm via NIT
    int symbolRate = 6900;
    std::string orderId;          // references ChannelOrderProfile::id
    std::vector<TransponderSeed> startFrequencies;
    std::vector<SourceRef> sources;
};

struct CountryEntry {
    std::string code;
    std::string name;
};

struct ChannelOrderProfile {
    std::string id;
    std::string name;
    std::vector<std::string> tvPatterns;    // trailing '*' = prefix match
    std::vector<std::string> radioPatterns; // trailing '*' = prefix match
};

struct ProviderCatalog {
    int schema = 0;
    std::string stand;
    std::string sourcePath;
    std::vector<CountryEntry> countries;
    std::vector<ProviderEntry> providers;
    std::vector<ChannelOrderProfile> orders;

    const ProviderEntry *FindProvider(const std::string &id) const;
    const ChannelOrderProfile *FindOrder(const std::string &id) const;
    std::vector<const ProviderEntry *> ProvidersFor(const std::string &countryCode,
                                                    const std::string &delivery) const;
};

// Loads provider + channel-order catalog from a specific directory (containing
// anbieter.json and optionally reihenfolgen.json). Returns false on parse/schema error.
bool LoadProviderCatalogFromDir(const std::string &dirPath, ProviderCatalog &out, std::string *errOut = nullptr);

// Loads from standard search order:
//   1. $VDR_DATEN_DIR (if set)
//   2. /run/vdr-daten
//   3. /aufnahme/vdr/daten
//   4. /etc/vdr-daten
// Always succeeds by falling back to built-in minimal DE/AT/CH defaults if all files fail.
ProviderCatalog LoadActiveProviderCatalog();

} // namespace avgsetup
