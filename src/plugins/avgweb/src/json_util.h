/* SPDX-License-Identifier: GPL-2.0-only
 * Minimal, dependency-free, RAII JSON serializer and strict parser for avgweb.
 */
#ifndef AVGWEB_JSON_UTIL_H
#define AVGWEB_JSON_UTIL_H

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <vector>

namespace avgweb {

inline void AppendJsonEscaped(std::string &out, const char *s)
{
    out.push_back('"');
    if (s) {
        for (const unsigned char *p = reinterpret_cast<const unsigned char *>(s); *p; ++p) {
            unsigned char c = *p;
            switch (c) {
                case '"':  out.append("\\\""); break;
                case '\\': out.append("\\\\"); break;
                case '\b': out.append("\\b"); break;
                case '\f': out.append("\\f"); break;
                case '\n': out.append("\\n"); break;
                case '\r': out.append("\\r"); break;
                case '\t': out.append("\\t"); break;
                default:
                    if (c < 0x20) {
                        char buf[8];
                        std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                        out.append(buf);
                    } else {
                        out.push_back(static_cast<char>(c));
                    }
                    break;
            }
        }
    }
    out.push_back('"');
}

class JsonObjWriter {
public:
    explicit JsonObjWriter(std::string &buf) : buf_(buf), first_(true) { buf_.push_back('{'); }
    ~JsonObjWriter() { Close(); }

    void Close()
    {
        if (!closed_) {
            buf_.push_back('}');
            closed_ = true;
        }
    }

    void Key(const char *k)
    {
        if (!first_)
            buf_.push_back(',');
        first_ = false;
        AppendJsonEscaped(buf_, k);
        buf_.push_back(':');
    }

    void Str(const char *k, const char *v)
    {
        Key(k);
        AppendJsonEscaped(buf_, v ? v : "");
    }

    void Str(const char *k, const std::string &v)
    {
        Str(k, v.c_str());
    }

    void Int(const char *k, int64_t v)
    {
        Key(k);
        char tmp[32];
        std::snprintf(tmp, sizeof(tmp), "%lld", static_cast<long long>(v));
        buf_.append(tmp);
    }

    void UInt(const char *k, uint64_t v)
    {
        Key(k);
        char tmp[32];
        std::snprintf(tmp, sizeof(tmp), "%llu", static_cast<unsigned long long>(v));
        buf_.append(tmp);
    }

    void Double(const char *k, double v)
    {
        Key(k);
        if (!std::isfinite(v))
            v = 0.0;
        char tmp[48];
        std::snprintf(tmp, sizeof(tmp), "%.3f", v);
        // Ensure JSON always uses '.' even under non-C locales (e.g. de_DE.UTF-8).
        for (char *p = tmp; *p; ++p) {
            if (*p == ',')
                *p = '.';
        }
        // Trim trailing zeros after decimal point for compact JSON.
        char *dot = std::strchr(tmp, '.');
        if (dot) {
            char *end = tmp + std::strlen(tmp) - 1;
            while (end > dot && *end == '0')
                *end-- = '\0';
            if (end == dot)
                *end = '\0';
        }
        buf_.append(tmp);
    }

    void Bool(const char *k, bool v)
    {
        Key(k);
        buf_.append(v ? "true" : "false");
    }

    void Raw(const char *k, const std::string &rawJson)
    {
        Key(k);
        buf_.append(rawJson);
    }

private:
    std::string &buf_;
    bool first_;
    bool closed_ = false;
};

struct JsonVal {
    enum Type { kNull, kBool, kNum, kStr, kArr, kObj };
    Type type = kNull;
    bool bval = false;
    double nval = 0.0;
    int64_t ival = 0;
    bool isInt = false;
    std::string sval;
    std::vector<JsonVal> arr;
    std::map<std::string, JsonVal> obj;

    const JsonVal *Get(const char *key) const
    {
        if (type != kObj)
            return nullptr;
        auto it = obj.find(key);
        return it == obj.end() ? nullptr : &it->second;
    }

    std::string Str(const char *key, const std::string &def = "") const
    {
        const JsonVal *v = Get(key);
        return (v && v->type == kStr) ? v->sval : def;
    }

    bool HasStr(const char *key) const
    {
        const JsonVal *v = Get(key);
        return v && v->type == kStr;
    }

    int64_t Int(const char *key, int64_t def = 0) const
    {
        const JsonVal *v = Get(key);
        if (!v || v->type != kNum)
            return def;
        return v->isInt ? v->ival : static_cast<int64_t>(v->nval);
    }

    double Num(const char *key, double def = 0.0) const
    {
        const JsonVal *v = Get(key);
        if (!v || v->type != kNum)
            return def;
        return v->nval;
    }

    bool Bool(const char *key, bool def = false) const
    {
        const JsonVal *v = Get(key);
        return (v && v->type == kBool) ? v->bval : def;
    }
};

class JsonParser {
public:
    static bool Parse(const char *src, JsonVal &out)
    {
        if (!src)
            return false;
        JsonParser p(src);
        p.SkipWs();
        if (!p.ParseValue(out, 0))
            return false;
        p.SkipWs();
        return *p.cur_ == '\0';
    }

private:
    explicit JsonParser(const char *s) : cur_(s) {}

    void SkipWs()
    {
        while (*cur_ == ' ' || *cur_ == '\t' || *cur_ == '\r' || *cur_ == '\n')
            ++cur_;
    }

    static bool HexVal(char c, unsigned &v)
    {
        if (c >= '0' && c <= '9') { v = static_cast<unsigned>(c - '0'); return true; }
        if (c >= 'a' && c <= 'f') { v = static_cast<unsigned>(c - 'a' + 10); return true; }
        if (c >= 'A' && c <= 'F') { v = static_cast<unsigned>(c - 'A' + 10); return true; }
        return false;
    }

    static void AppendUtf8(std::string &out, uint32_t cp)
    {
        if (cp <= 0x7F) {
            out.push_back(static_cast<char>(cp));
        } else if (cp <= 0x7FF) {
            out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else if (cp <= 0xFFFF) {
            out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else if (cp <= 0x10FFFF) {
            out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        }
    }

    bool ParseHex4(uint32_t &cp)
    {
        cp = 0;
        for (int i = 0; i < 4; ++i) {
            unsigned v = 0;
            if (!cur_[i] || !HexVal(cur_[i], v))
                return false;
            cp = (cp << 4) | v;
        }
        cur_ += 4;
        return true;
    }

    bool ParseString(std::string &out)
    {
        if (*cur_ != '"')
            return false;
        ++cur_;
        out.clear();
        while (*cur_) {
            unsigned char c = static_cast<unsigned char>(*cur_++);
            if (c == '"')
                return true;
            if (c < 0x20)
                return false;
            if (c == '\\') {
                char e = *cur_++;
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
                        if (!ParseHex4(cp))
                            return false;
                        if (cp >= 0xD800 && cp <= 0xDBFF) {
                            if (cur_[0] == '\\' && cur_[1] == 'u') {
                                cur_ += 2;
                                uint32_t lo = 0;
                                if (!ParseHex4(lo) || lo < 0xDC00 || lo > 0xDFFF)
                                    return false;
                                cp = 0x10000 + (((cp - 0xD800) << 10) | (lo - 0xDC00));
                            } else {
                                return false;
                            }
                        }
                        AppendUtf8(out, cp);
                        break;
                    }
                    default:
                        return false;
                }
            } else {
                out.push_back(static_cast<char>(c));
            }
        }
        return false;
    }

    bool ParseNumber(JsonVal &out)
    {
        const char *start = cur_;
        if (*cur_ == '-')
            ++cur_;
        if (*cur_ == '0') {
            ++cur_;
        } else if (*cur_ >= '1' && *cur_ <= '9') {
            while (*cur_ >= '0' && *cur_ <= '9')
                ++cur_;
        } else {
            return false;
        }
        bool isFloat = false;
        if (*cur_ == '.') {
            isFloat = true;
            ++cur_;
            if (!(*cur_ >= '0' && *cur_ <= '9'))
                return false;
            while (*cur_ >= '0' && *cur_ <= '9')
                ++cur_;
        }
        if (*cur_ == 'e' || *cur_ == 'E') {
            isFloat = true;
            ++cur_;
            if (*cur_ == '+' || *cur_ == '-')
                ++cur_;
            if (!(*cur_ >= '0' && *cur_ <= '9'))
                return false;
            while (*cur_ >= '0' && *cur_ <= '9')
                ++cur_;
        }
        std::string numStr(start, static_cast<size_t>(cur_ - start));
        out.type = JsonVal::kNum;
        if (!isFloat) {
            char *endp = nullptr;
            long long iv = std::strtoll(numStr.c_str(), &endp, 10);
            if (endp && *endp == '\0') {
                out.ival = static_cast<int64_t>(iv);
                out.nval = static_cast<double>(iv);
                out.isInt = true;
                return true;
            }
        }
        char *endp = nullptr;
        out.nval = std::strtod(numStr.c_str(), &endp);
        out.ival = static_cast<int64_t>(out.nval);
        out.isInt = false;
        return endp && *endp == '\0' && std::isfinite(out.nval);
    }

    bool ParseValue(JsonVal &out, int depth)
    {
        if (depth > 16)
            return false;
        SkipWs();
        if (*cur_ == '{') {
            ++cur_;
            out.type = JsonVal::kObj;
            out.obj.clear();
            SkipWs();
            if (*cur_ == '}') {
                ++cur_;
                return true;
            }
            for (;;) {
                SkipWs();
                std::string k;
                if (!ParseString(k))
                    return false;
                SkipWs();
                if (*cur_ != ':')
                    return false;
                ++cur_;
                JsonVal v;
                if (!ParseValue(v, depth + 1))
                    return false;
                out.obj[std::move(k)] = std::move(v);
                SkipWs();
                if (*cur_ == '}') {
                    ++cur_;
                    return true;
                }
                if (*cur_ != ',')
                    return false;
                ++cur_;
            }
        }
        if (*cur_ == '[') {
            ++cur_;
            out.type = JsonVal::kArr;
            out.arr.clear();
            SkipWs();
            if (*cur_ == ']') {
                ++cur_;
                return true;
            }
            for (;;) {
                JsonVal v;
                if (!ParseValue(v, depth + 1))
                    return false;
                out.arr.push_back(std::move(v));
                SkipWs();
                if (*cur_ == ']') {
                    ++cur_;
                    return true;
                }
                if (*cur_ != ',')
                    return false;
                ++cur_;
            }
        }
        if (*cur_ == '"') {
            out.type = JsonVal::kStr;
            return ParseString(out.sval);
        }
        if (*cur_ == '-' || (*cur_ >= '0' && *cur_ <= '9'))
            return ParseNumber(out);
        if (std::strncmp(cur_, "true", 4) == 0) {
            cur_ += 4;
            out.type = JsonVal::kBool;
            out.bval = true;
            return true;
        }
        if (std::strncmp(cur_, "false", 5) == 0) {
            cur_ += 5;
            out.type = JsonVal::kBool;
            out.bval = false;
            return true;
        }
        if (std::strncmp(cur_, "null", 4) == 0) {
            cur_ += 4;
            out.type = JsonVal::kNull;
            return true;
        }
        return false;
    }

    const char *cur_;
};

} // namespace avgweb

#endif // AVGWEB_JSON_UTIL_H
