/* SPDX-License-Identifier: GPL-2.0-only
 * German language name and audio/subtitle track type formatter for VDR 2.8.4.
 */
#pragma once

#include <vdr/device.h>

#include <string>

namespace skinavg {

struct FormattedTrack {
    std::string label;
    std::string detail;
};

/* Translates ISO-639-2 language codes (e.g. "deu", "eng", "mis", "qaa", "mul", "deu+eng")
 * into German display names. Returns empty string if code is unrecognized. */
std::string GermanLanguageName(const std::string &code);

/* Formats a VDR audio or subtitle track into a primary German language/label
 * and an optional audio/subtitle type detail (e.g. "Dolby 5.1", "Stereo", "Hörgeschädigte")
 * only when provided by VDR (description, component descriptor, or ttDolby type). */
FormattedTrack FormatTrackEntry(const std::string &rawText,
                                eTrackType trackType,
                                const std::string &trackLang = "",
                                unsigned char compStream = 0,
                                unsigned char compType = 0);

} // namespace skinavg
