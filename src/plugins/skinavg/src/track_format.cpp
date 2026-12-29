/* SPDX-License-Identifier: GPL-2.0-only */
#include "track_format.h"

#include <algorithm>
#include <cctype>
#include <cstring>

namespace skinavg {

namespace {

static std::string Trim(const std::string &s)
{
    size_t a = 0;
    while (a < s.size() && std::isspace(static_cast<unsigned char>(s[a])))
        a++;
    size_t b = s.size();
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1])))
        b--;
    return s.substr(a, b - a);
}

static std::string ToLowerAscii(const std::string &s)
{
    std::string out = s;
    for (char &c : out) {
        if (c >= 'A' && c <= 'Z')
            c = static_cast<char>(c - 'A' + 'a');
    }
    return out;
}

static std::string MapSingleCode(const std::string &code)
{
    static const struct {
        const char *code;
        const char *name;
    } kLangs[] = {
        {"deu", "Deutsch"},       {"ger", "Deutsch"},
        {"eng", "Englisch"},      {"dos", "Englisch"},
        {"mis", "Originalton"},   {"qaa", "Originalton"},
        {"mul", "Mehrsprachig"},
        {"fra", "Französisch"},   {"fre", "Französisch"},
        {"ita", "Italienisch"},
        {"spa", "Spanisch"},      {"esl", "Spanisch"},
        {"nld", "Niederländisch"},{"dut", "Niederländisch"}, {"nla", "Niederländisch"},
        {"pol", "Polnisch"},
        {"tur", "Türkisch"},
        {"rus", "Russisch"},
        {"por", "Portugiesisch"},
        {"dan", "Dänisch"},
        {"swe", "Schwedisch"},    {"sve", "Schwedisch"},
        {"nor", "Norwegisch"},
        {"fin", "Finnisch"},      {"suo", "Finnisch"},
        {"ces", "Tschechisch"},   {"cze", "Tschechisch"},
        {"hun", "Ungarisch"},
        {"ell", "Griechisch"},    {"gre", "Griechisch"},
        {"ara", "Arabisch"},
        {"hrv", "Kroatisch"},
        {"srp", "Serbisch"},      {"srb", "Serbisch"}, {"scc", "Serbisch"}, {"scr", "Serbisch"},
        {"slv", "Slowenisch"},
        {"slk", "Slowakisch"},    {"slo", "Slowakisch"},
        {"ron", "Rumänisch"},     {"rum", "Rumänisch"},
        {"bul", "Bulgarisch"},
        {"ukr", "Ukrainisch"},
        {"jpn", "Japanisch"},
        {"zho", "Chinesisch"},    {"chi", "Chinesisch"},
        {"cat", "Katalanisch"},   {"cln", "Katalanisch"},
        {"eus", "Baskisch"},      {"baq", "Baskisch"},
        {"est", "Estnisch"},
        {"lav", "Lettisch"},
        {"lit", "Litauisch"},
        {"ltz", "Luxemburgisch"},
        {"bos", "Bosnisch"},
        {"sqi", "Albanisch"},     {"alb", "Albanisch"},
        {"mkd", "Mazedonisch"},   {"mac", "Mazedonisch"},
        {"isl", "Isländisch"},    {"ice", "Isländisch"},
        {"fas", "Persisch"},      {"per", "Persisch"},
        {"qad", "Audiodeskription"},
        {"nar", "Audiodeskription"},
        {"qks", "Klare Sprache"},
        {"und", "Unbestimmt"},
        {"zxx", "Ohne Sprache"},
    };
    std::string lo = ToLowerAscii(Trim(code));
    for (const auto &entry : kLangs) {
        if (lo == entry.code)
            return entry.name;
    }
    return "";
}

static bool IsKnownGermanLanguageLabel(const std::string &s)
{
    static const char *kNames[] = {
        "deutsch", "englisch", "originalton", "mehrsprachig", "französisch",
        "italienisch", "spanisch", "niederländisch", "polnisch", "türkisch",
        "russisch", "portugiesisch", "dänisch", "schwedisch", "norwegisch",
        "finnisch", "tschechisch", "ungarisch", "griechisch", "arabisch",
        "kroatisch", "serbisch", "slowenisch", "slowakisch", "rumänisch",
        "bulgarisch", "ukrainisch", "japanisch", "chinesisch",
    };
    std::string lo = ToLowerAscii(Trim(s));
    for (const char *nm : kNames) {
        if (lo == nm)
            return true;
    }
    return false;
}

static bool IsDigitsOnly(const std::string &s)
{
    if (s.empty())
        return false;
    for (char c : s) {
        if (!std::isdigit(static_cast<unsigned char>(c)))
            return false;
    }
    return true;
}

static bool IsSpecialGenericLangCode(const std::string &code)
{
    std::string lo = ToLowerAscii(Trim(code));
    return lo == "mis" || lo == "qaa" || lo == "qad" || lo == "qks" || lo == "nar" || lo == "und" || lo == "zxx";
}

static std::string NormalizeDetailText(const std::string &s)
{
    std::string t = Trim(s);
    if (t.empty())
        return "";
    std::string lo = ToLowerAscii(t);

    if (lo.find("dolby") != std::string::npos || lo.find("ac3") != std::string::npos ||
        lo.find("ac-3") != std::string::npos || lo.find("eac3") != std::string::npos ||
        lo.find("e-ac-3") != std::string::npos) {
        if (lo.find("7.1") != std::string::npos) return "Dolby 7.1";
        if (lo.find("5.1") != std::string::npos) return "Dolby 5.1";
        if (lo.find("2.0") != std::string::npos) return "Dolby 2.0";
        if (lo.find("mono") != std::string::npos) return "Dolby Mono";
        return "Dolby Digital";
    }
    if (lo == "5.1") return "Dolby 5.1";
    if (lo == "2.0") return "Dolby 2.0";
    if (lo == "stereo" || lo == "audio, stereo" || lo == "2ch" || lo == "2-ch")
        return "Stereo";
    if (lo == "mono" || lo == "audio, mono")
        return "Mono";
    if (lo == "2-kanal" || lo == "zweikanal" || lo == "zweikanalton" || lo == "dual mono")
        return "2-Kanal";
    if (lo.find("audiodeskription") != std::string::npos || lo.find("audio description") != std::string::npos ||
        lo.find("bildbeschreibung") != std::string::npos)
        return "Audiodeskription";
    if (lo.find("klare sprache") != std::string::npos || lo.find("clear speech") != std::string::npos)
        return "Klare Sprache";
    if (lo.find("hörgeschädigt") != std::string::npos || lo.find("hoergeschaedigt") != std::string::npos ||
        lo.find("hard of hearing") != std::string::npos)
        return "Hörgeschädigte";
    if (lo == "dvb-untertitel" || lo == "dvb untertitel")
        return "DVB-Untertitel";
    return "";
}

static std::string DetailFromComponent(unsigned char stream, unsigned char type)
{
    if (stream == 2) {
        switch (type) {
            case 0x01: return "Mono";
            case 0x02: return "2-Kanal";
            case 0x03: return "Stereo";
            case 0x04: return "Mehrkanal";
            case 0x05: return "Dolby Digital";
            case 0x40: return "Audiodeskription";
            case 0x48: return "Klare Sprache";
            default:   return "";
        }
    }
    if (stream == 4) {
        switch (type & 0x07) {
            case 0x00: return "Dolby Mono";
            case 0x01: return "Dolby 1+1";
            case 0x02:
            case 0x03: return "Dolby 2.0";
            case 0x04:
            case 0x05: return "Dolby 5.1";
            default:   return "Dolby Digital";
        }
    }
    if (stream == 3) {
        if (type >= 0x20 && type <= 0x24)
            return "Hörgeschädigte";
    }
    return "";
}

} // namespace

std::string GermanLanguageName(const std::string &code)
{
    std::string t = Trim(code);
    if (t.empty())
        return "";
    std::string single = MapSingleCode(t);
    if (!single.empty())
        return single;

    /* Compound language codes such as "deu+eng" or "deu/eng" */
    size_t sep = t.find_first_of("+/");
    if (sep != std::string::npos) {
        std::string a = MapSingleCode(t.substr(0, sep));
        std::string b = MapSingleCode(t.substr(sep + 1));
        if (!a.empty() && !b.empty())
            return (a == b) ? a : (a + " / " + b);
    }
    return "";
}

FormattedTrack FormatTrackEntry(const std::string &rawText,
                                eTrackType trackType,
                                const std::string &trackLang,
                                unsigned char compStream,
                                unsigned char compType)
{
    FormattedTrack out;
    std::string raw = Trim(rawText);
    if (trackType == ttNone) {
        out.label = raw;
        return out;
    }

    std::string langFromId = GermanLanguageName(trackLang);

    if (raw.empty() || IsDigitsOnly(raw)) {
        out.label = !langFromId.empty() ? langFromId : raw;
    } else if (std::string rawLang = GermanLanguageName(raw); !rawLang.empty()) {
        out.label = rawLang;
    } else {
        /* Pattern 1: "Prefix (Suffix)", e.g. "Deutsch (Dolby Digital 5.1)" or "deu (Stereo)" */
        size_t lp = raw.find('(');
        size_t rp = (lp != std::string::npos) ? raw.rfind(')') : std::string::npos;
        if (lp != std::string::npos && rp != std::string::npos && rp > lp + 1) {
            std::string pre = Trim(raw.substr(0, lp));
            std::string in = Trim(raw.substr(lp + 1, rp - lp - 1));
            std::string preLang = GermanLanguageName(pre);
            std::string normIn = NormalizeDetailText(in);
            out.label = !preLang.empty() ? preLang : pre;
            out.detail = !normIn.empty() ? normIn : in;
        } else {
            /* Pattern 2: rawText is purely an audio/subtitle type (e.g. "Stereo", "Dolby Digital 5.1", "Hörgeschädigte") */
            std::string normRaw = NormalizeDetailText(raw);
            if (!normRaw.empty()) {
                bool isSpecialAudio = (normRaw == "Audiodeskription" || normRaw == "Klare Sprache");
                if (isSpecialAudio && (langFromId.empty() || IsSpecialGenericLangCode(trackLang))) {
                    out.label = normRaw;
                } else if (!langFromId.empty() && langFromId != normRaw) {
                    out.label = langFromId;
                    out.detail = normRaw;
                } else {
                    out.label = normRaw;
                }
            } else {
                /* Pattern 3: leading language code + detail, e.g. "deu Stereo" or "eng - Dolby 5.1" */
                size_t sp = raw.find_first_of(" -:,/");
                std::string head = (sp != std::string::npos) ? raw.substr(0, sp) : "";
                std::string headLang = GermanLanguageName(head);
                if (!headLang.empty() && sp != std::string::npos) {
                    size_t restPos = raw.find_first_not_of(" -:,/", sp);
                    std::string rest = (restPos != std::string::npos) ? Trim(raw.substr(restPos)) : "";
                    std::string normRest = NormalizeDetailText(rest);
                    out.label = headLang;
                    out.detail = !normRest.empty() ? normRest : rest;
                } else if (IsKnownGermanLanguageLabel(raw)) {
                    out.label = raw;
                } else if (!langFromId.empty() && !IsSpecialGenericLangCode(trackLang) &&
                           ToLowerAscii(raw).find(ToLowerAscii(langFromId)) == std::string::npos) {
                    out.label = langFromId;
                    out.detail = raw;
                } else {
                    out.label = raw;
                }
            }
        }
    }

    /* Fill audio/subtitle type from VDR component descriptor or ttDolby if not yet set */
    if (out.detail.empty()) {
        std::string compDetail = DetailFromComponent(compStream, compType);
        if (!compDetail.empty() && ToLowerAscii(compDetail) != ToLowerAscii(out.label))
            out.detail = compDetail;
    }
    if (out.detail.empty() && IS_DOLBY_TRACK(trackType)) {
        out.detail = "Dolby Digital";
    }
    return out;
}

} // namespace skinavg
