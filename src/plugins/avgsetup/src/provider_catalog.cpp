/* SPDX-License-Identifier: GPL-2.0-only
 * Strict, self-contained JSON parser and validator for daten/
 * anbieter.json and reihenfolgen.json (DVB-C and DVB-S/S2).
 */
#include "provider_catalog.h"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <map>
#include <sstream>
#include <sys/stat.h>

namespace avgsetup {

namespace {

constexpr size_t kMaxJsonBytes = 512 * 1024;
constexpr int kMaxJsonDepth = 16;

struct JsonValue {
    enum Type { Null, Bool, Int, String, Array, Object } type = Null;
    bool b = false;
    int64_t i = 0;
    std::string s;
    std::vector<JsonValue> arr;
    std::map<std::string, JsonValue> obj;

    const JsonValue *Get(const std::string &k) const
    {
        if (type != Object) return nullptr;
        auto it = obj.find(k);
        return (it == obj.end()) ? nullptr : &it->second;
    }

    std::string GetString(const std::string &k, const std::string &def = "") const
    {
        const JsonValue *v = Get(k);
        return (v && v->type == String) ? v->s : def;
    }

    int64_t GetInt(const std::string &k, int64_t def = 0) const
    {
        const JsonValue *v = Get(k);
        return (v && v->type == Int) ? v->i : def;
    }
};

class JsonParser {
public:
    explicit JsonParser(const std::string &in) : in_(in) {}

    bool Parse(JsonValue &out, std::string &err)
    {
        SkipWs();
        if (!ParseValue(out, 0, err)) return false;
        SkipWs();
        if (pos_ != in_.size()) {
            err = "Nachlaufende Zeichen nach JSON-Ende";
            return false;
        }
        return true;
    }

private:
    const std::string &in_;
    size_t pos_ = 0;

    void SkipWs()
    {
        while (pos_ < in_.size() &&
               (in_[pos_] == ' ' || in_[pos_] == '\t' || in_[pos_] == '\r' || in_[pos_] == '\n')) {
            pos_++;
        }
    }

    bool ParseValue(JsonValue &out, int depth, std::string &err)
    {
        if (depth > kMaxJsonDepth) {
            err = "JSON-Verschachtelung zu tief";
            return false;
        }
        SkipWs();
        if (pos_ >= in_.size()) {
            err = "Unerwartetes Dateiende";
            return false;
        }
        char c = in_[pos_];
        if (c == '{') return ParseObject(out, depth + 1, err);
        if (c == '[') return ParseArray(out, depth + 1, err);
        if (c == '"') {
            out = JsonValue{};
            out.type = JsonValue::String;
            return ParseString(out.s, err);
        }
        if (c == '-' || (c >= '0' && c <= '9')) return ParseNumber(out, err);
        if (in_.compare(pos_, 4, "true") == 0) {
            pos_ += 4;
            out = JsonValue{};
            out.type = JsonValue::Bool;
            out.b = true;
            return true;
        }
        if (in_.compare(pos_, 5, "false") == 0) {
            pos_ += 5;
            out = JsonValue{};
            out.type = JsonValue::Bool;
            out.b = false;
            return true;
        }
        if (in_.compare(pos_, 4, "null") == 0) {
            pos_ += 4;
            out = JsonValue{};
            out.type = JsonValue::Null;
            return true;
        }
        err = "Ungueltiges JSON-Zeichen";
        return false;
    }

    static void AppendUtf8(std::string &out, uint32_t cp)
    {
        if (cp <= 0x7F) {
            out.push_back(static_cast<char>(cp));
        } else if (cp <= 0x7FF) {
            out.push_back(static_cast<char>(0xC0 | ((cp >> 6) & 0x1F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else if (cp <= 0xFFFF) {
            out.push_back(static_cast<char>(0xE0 | ((cp >> 12) & 0x0F)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else {
            out.push_back(static_cast<char>(0xF0 | ((cp >> 18) & 0x07)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        }
    }

    bool ParseHex4(uint32_t &v)
    {
        if (pos_ + 4 > in_.size()) return false;
        v = 0;
        for (int i = 0; i < 4; i++) {
            char c = in_[pos_++];
            v <<= 4;
            if (c >= '0' && c <= '9') v |= static_cast<uint32_t>(c - '0');
            else if (c >= 'a' && c <= 'f') v |= static_cast<uint32_t>(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') v |= static_cast<uint32_t>(c - 'A' + 10);
            else return false;
        }
        return true;
    }

    bool ParseString(std::string &out, std::string &err)
    {
        if (pos_ >= in_.size() || in_[pos_] != '"') {
            err = "Erwartet '\"'";
            return false;
        }
        pos_++;
        out.clear();
        while (pos_ < in_.size()) {
            unsigned char c = static_cast<unsigned char>(in_[pos_++]);
            if (c == '"') return true;
            if (c < 0x20) {
                err = "Unescaped Steuerzeichen in JSON-String";
                return false;
            }
            if (c == '\\') {
                if (pos_ >= in_.size()) {
                    err = "Abgeschnittene Escape-Sequenz";
                    return false;
                }
                char e = in_[pos_++];
                switch (e) {
                    case '"':  out.push_back('"'); break;
                    case '\\': out.push_back('\\'); break;
                    case '/':  out.push_back('/'); break;
                    case 'b':  out.push_back('\b'); break;
                    case 'f':  out.push_back('\f'); break;
                    case 'n':  out.push_back('\n'); break;
                    case 'r':  out.push_back('\r'); break;
                    case 't':  out.push_back('\t'); break;
                    case 'u': {
                        uint32_t cp = 0;
                        if (!ParseHex4(cp)) {
                            err = "Ungueltige \\u-Escape-Sequenz";
                            return false;
                        }
                        AppendUtf8(out, cp);
                        break;
                    }
                    default:
                        err = "Unbekannte Escape-Sequenz";
                        return false;
                }
            } else {
                out.push_back(static_cast<char>(c));
            }
        }
        err = "Nicht geschlossener JSON-String";
        return false;
    }

    bool ParseNumber(JsonValue &out, std::string &err)
    {
        size_t start = pos_;
        if (in_[pos_] == '-') pos_++;
        if (pos_ >= in_.size() || !std::isdigit(static_cast<unsigned char>(in_[pos_]))) {
            err = "Ungueltige Zahl";
            return false;
        }
        while (pos_ < in_.size() && std::isdigit(static_cast<unsigned char>(in_[pos_]))) pos_++;
        // Accept fractional/exponent syntax by truncating to integer if present (not expected in schema)
        if (pos_ < in_.size() && (in_[pos_] == '.' || in_[pos_] == 'e' || in_[pos_] == 'E')) {
            err = "Gleitkommazahlen im Schema nicht zulaessig";
            return false;
        }
        std::string numStr = in_.substr(start, pos_ - start);
        char *endp = nullptr;
        long long val = std::strtoll(numStr.c_str(), &endp, 10);
        if (!endp || *endp != '\0') {
            err = "Zahlenbereich ueberschritten";
            return false;
        }
        out = JsonValue{};
        out.type = JsonValue::Int;
        out.i = static_cast<int64_t>(val);
        return true;
    }

    bool ParseArray(JsonValue &out, int depth, std::string &err)
    {
        pos_++; // '['
        out = JsonValue{};
        out.type = JsonValue::Array;
        SkipWs();
        if (pos_ < in_.size() && in_[pos_] == ']') {
            pos_++;
            return true;
        }
        while (pos_ < in_.size()) {
            JsonValue elem;
            if (!ParseValue(elem, depth, err)) return false;
            out.arr.push_back(std::move(elem));
            SkipWs();
            if (pos_ < in_.size() && in_[pos_] == ',') {
                pos_++;
                continue;
            }
            if (pos_ < in_.size() && in_[pos_] == ']') {
                pos_++;
                return true;
            }
            err = "Erwartet ',' oder ']' im Array";
            return false;
        }
        err = "Nicht geschlossenes JSON-Array";
        return false;
    }

    bool ParseObject(JsonValue &out, int depth, std::string &err)
    {
        pos_++; // '{'
        out = JsonValue{};
        out.type = JsonValue::Object;
        SkipWs();
        if (pos_ < in_.size() && in_[pos_] == '}') {
            pos_++;
            return true;
        }
        while (pos_ < in_.size()) {
            SkipWs();
            std::string key;
            if (!ParseString(key, err)) return false;
            SkipWs();
            if (pos_ >= in_.size() || in_[pos_] != ':') {
                err = "Erwartet ':' nach Objektschluessel";
                return false;
            }
            pos_++;
            JsonValue val;
            if (!ParseValue(val, depth, err)) return false;
            out.obj[std::move(key)] = std::move(val);
            SkipWs();
            if (pos_ < in_.size() && in_[pos_] == ',') {
                pos_++;
                continue;
            }
            if (pos_ < in_.size() && in_[pos_] == '}') {
                pos_++;
                return true;
            }
            err = "Erwartet ',' oder '}' im Objekt";
            return false;
        }
        err = "Nicht geschlossenes JSON-Objekt";
        return false;
    }
};

static bool ReadSmallFile(const std::string &path, std::string &out, std::string &err)
{
    struct stat st{};
    if (stat(path.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) {
        err = "Datei nicht vorhanden: " + path;
        return false;
    }
    if (st.st_size <= 0 || static_cast<size_t>(st.st_size) > kMaxJsonBytes) {
        err = "Dateigroesse ungueltig: " + path;
        return false;
    }
    std::ifstream f(path, std::ios::binary);
    if (!f) {
        err = "Konnte Datei nicht oeffnen: " + path;
        return false;
    }
    std::ostringstream ss;
    ss << f.rdbuf();
    out = ss.str();
    return true;
}

static int ParseQamString(const std::string &mod)
{
    if (mod == "QAM16") return 16;
    if (mod == "QAM32") return 32;
    if (mod == "QAM64") return 64;
    if (mod == "QAM128") return 128;
    if (mod == "QAM256") return 256;
    return 0;
}

static bool ParseOrdersFile(const std::string &path, std::vector<ChannelOrderProfile> &orders, std::string &err)
{
    std::string raw;
    if (!ReadSmallFile(path, raw, err)) return false;
    JsonValue root;
    JsonParser p(raw);
    if (!p.Parse(root, err)) return false;
    if (root.type != JsonValue::Object || root.GetInt("schema", 0) != 1) {
        err = "reihenfolgen.json: Schema != 1";
        return false;
    }
    const JsonValue *arr = root.Get("reihenfolgen");
    if (!arr || arr->type != JsonValue::Array) {
        err = "reihenfolgen.json: 'reihenfolgen'-Array fehlt";
        return false;
    }
    orders.clear();
    for (const auto &item : arr->arr) {
        if (item.type != JsonValue::Object) continue;
        ChannelOrderProfile prof;
        prof.id = item.GetString("id");
        prof.name = item.GetString("name");
        if (prof.id.empty()) continue;
        if (const JsonValue *tv = item.Get("tv"); tv && tv->type == JsonValue::Array) {
            for (const auto &e : tv->arr) {
                if (e.type == JsonValue::String && !e.s.empty()) prof.tvPatterns.push_back(e.s);
            }
        }
        if (const JsonValue *rad = item.Get("radio"); rad && rad->type == JsonValue::Array) {
            for (const auto &e : rad->arr) {
                if (e.type == JsonValue::String && !e.s.empty()) prof.radioPatterns.push_back(e.s);
            }
        }
        orders.push_back(std::move(prof));
    }
    return !orders.empty();
}

static ProviderCatalog BuiltinFallbackCatalog()
{
    ProviderCatalog cat;
    cat.schema = 1;
    cat.stand = "builtin";
    cat.sourcePath = "builtin";
    cat.countries = {
        {"DE", "Deutschland"},
        {"AT", "Österreich"},
        {"CH", "Schweiz"},
    };
    return cat;
}

} // namespace

const ProviderEntry *ProviderCatalog::FindProvider(const std::string &id) const
{
    for (const auto &p : providers) {
        if (p.id == id) return &p;
    }
    return nullptr;
}

const ChannelOrderProfile *ProviderCatalog::FindOrder(const std::string &id) const
{
    for (const auto &o : orders) {
        if (o.id == id) return &o;
    }
    return nullptr;
}

std::vector<const ProviderEntry *> ProviderCatalog::ProvidersFor(const std::string &countryCode,
                                                                 const std::string &delivery) const
{
    std::vector<const ProviderEntry *> out;
    for (const auto &p : providers) {
        if (!countryCode.empty() && p.country != countryCode) continue;
        if (!delivery.empty() && p.delivery != delivery) continue;
        out.push_back(&p);
    }
    return out;
}

bool LoadProviderCatalogFromDir(const std::string &dirPath, ProviderCatalog &out, std::string *errOut)
{
    std::string err;
    std::string raw;
    std::string apath = dirPath + "/anbieter.json";
    if (!ReadSmallFile(apath, raw, err)) {
        if (errOut) *errOut = err;
        return false;
    }
    JsonValue root;
    JsonParser parser(raw);
    if (!parser.Parse(root, err)) {
        if (errOut) *errOut = apath + ": " + err;
        return false;
    }
    if (root.type != JsonValue::Object || root.GetInt("schema", 0) != 1) {
        if (errOut) *errOut = apath + ": ungueltiges Schema";
        return false;
    }

    ProviderCatalog cat;
    cat.schema = static_cast<int>(root.GetInt("schema", 0));
    cat.stand = root.GetString("stand");
    cat.sourcePath = dirPath;

    const JsonValue *laender = root.Get("laender");
    if (!laender || laender->type != JsonValue::Array || laender->arr.empty()) {
        if (errOut) *errOut = apath + ": 'laender' fehlt oder leer";
        return false;
    }
    for (const auto &l : laender->arr) {
        if (l.type != JsonValue::Object) continue;
        CountryEntry ce{l.GetString("code"), l.GetString("name")};
        if (ce.code.size() == 2 && !ce.name.empty()) {
            cat.countries.push_back(std::move(ce));
        }
    }

    const JsonValue *anb = root.Get("anbieter");
    if (!anb || anb->type != JsonValue::Array || anb->arr.empty()) {
        if (errOut) *errOut = apath + ": 'anbieter' fehlt oder leer";
        return false;
    }

    for (const auto &a : anb->arr) {
        if (a.type != JsonValue::Object) continue;
        ProviderEntry pe;
        pe.id = a.GetString("id");
        pe.country = a.GetString("land");
        pe.name = a.GetString("name");
        pe.delivery = a.GetString("empfangsart");
        pe.orbitalPosition = a.GetString("orbital_position");
        pe.networkId = static_cast<int>(a.GetInt("netzkennung", 0));
        pe.symbolRate = static_cast<int>(a.GetInt("symbolrate", 6900));
        pe.orderId = a.GetString("reihenfolge_id", "de-standard");

        if (pe.id.empty() || pe.country.size() != 2 || pe.name.empty()) continue;
        if (pe.delivery != "dvb-c" && pe.delivery != "dvb-s") continue;

        // Require at least one cited source for every provider entry!
        const JsonValue *qs = a.Get("quellen");
        if (!qs || qs->type != JsonValue::Array || qs->arr.empty()) continue;
        for (const auto &q : qs->arr) {
            if (q.type != JsonValue::Object) continue;
            SourceRef sr{q.GetString("bezeichnung"), q.GetString("url"), q.GetString("geprueft")};
            if (!sr.label.empty() && !sr.url.empty()) {
                pe.sources.push_back(std::move(sr));
            }
        }
        if (pe.sources.empty()) continue;

        const JsonValue *sfs = a.Get("startfrequenzen");
        if (!sfs || sfs->type != JsonValue::Array || sfs->arr.empty()) continue;
        for (const auto &sf : sfs->arr) {
            if (sf.type != JsonValue::Object) continue;
            TransponderSeed ts;
            ts.system = sf.GetString("system", pe.delivery == "dvb-s" ? "DVB-S2" : "DVB-C");
            ts.freqKhz = static_cast<int>(sf.GetInt("frequenz_khz", 0));
            ts.srate = static_cast<int>(sf.GetInt("symbolrate", pe.symbolRate));
            ts.modulation = sf.GetString("modulation", pe.delivery == "dvb-s" ? "8PSK" : "QAM256");
            ts.fec = sf.GetString("fec", "AUTO");
            std::string pol = sf.GetString("polarisation");
            if (!pol.empty()) ts.polarisation = static_cast<char>(std::toupper(static_cast<unsigned char>(pol[0])));

            if (pe.delivery == "dvb-c") {
                ts.qam = ParseQamString(ts.modulation);
                if (ts.qam == 0) continue;
                if (ts.freqKhz < 47000 || ts.freqKhz > 1002000) continue;
                if (ts.srate < 1000 || ts.srate > 7200) continue;
            } else {
                if (ts.polarisation != 'H' && ts.polarisation != 'V') continue;
                if (ts.freqKhz < 10700000 || ts.freqKhz > 12750000) continue;
                if (ts.srate < 1000 || ts.srate > 45000) continue;
            }
            pe.startFrequencies.push_back(std::move(ts));
        }
        if (pe.startFrequencies.empty()) continue;
        cat.providers.push_back(std::move(pe));
    }

    if (cat.countries.empty() || cat.providers.empty()) {
        if (errOut) *errOut = apath + ": keine gueltigen Anbieter geladen";
        return false;
    }

    // Load matching reihenfolgen.json if present (optional; built-in German rank remains fallback)
    std::string orderErr;
    ParseOrdersFile(dirPath + "/reihenfolgen.json", cat.orders, orderErr);

    out = std::move(cat);
    return true;
}

ProviderCatalog LoadActiveProviderCatalog()
{
    std::vector<std::string> dirs;
    if (const char *envDir = getenv("VDR_DATEN_DIR"); envDir && *envDir) {
        dirs.emplace_back(envDir);
    }
    dirs.emplace_back("/run/vdr-daten");
    dirs.emplace_back("/aufnahme/vdr/daten");
    dirs.emplace_back("/etc/vdr-daten");

    for (const auto &d : dirs) {
        ProviderCatalog cat;
        if (LoadProviderCatalogFromDir(d, cat, nullptr)) {
            return cat;
        }
    }
    return BuiltinFallbackCatalog();
}

} // namespace avgsetup
