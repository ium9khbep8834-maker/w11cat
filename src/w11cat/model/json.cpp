#include "model/json.h"
#include <cstdio>
#include <cstdlib>

namespace {
constexpr size_t kJsonMaxStringBytes = 4096;
constexpr size_t kJsonMaxKeyBytes = 512;
constexpr size_t kJsonMaxContainerItems = 2048;
constexpr size_t kJsonMaxNodes = 32768;
constexpr int kJsonMaxDepth = 32;

void JSkipWs(std::string const& s, size_t& i) {
    while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == '\n' || s[i] == '\r')) i++;
}

bool JParseString(std::string const& s, size_t& i, std::string& out) {
    if (i >= s.size() || s[i] != '"') return false;
    i++;
    out.clear();
    while (i < s.size()) {
        char c = s[i++];
        if (c == '"') return true;
        if ((unsigned char)c < 0x20) return false;
        if (c == '\\') {
            if (i >= s.size()) return false;
            char e = s[i++];
            switch (e) {
                case '"': out.push_back('"'); break;
                case '\\': out.push_back('\\'); break;
                case '/': out.push_back('/'); break;
                case 'b': out.push_back('\b'); break;
                case 'f': out.push_back('\f'); break;
                case 'n': out.push_back('\n'); break;
                case 'r': out.push_back('\r'); break;
                case 't': out.push_back('\t'); break;
                case 'u': {
                    if (i + 4 > s.size()) return false;
                    unsigned cp = 0;
                    for (int k = 0; k < 4; k++) {
                        char h = s[i++];
                        cp <<= 4;
                        if (h >= '0' && h <= '9') cp |= (unsigned)(h - '0');
                        else if (h >= 'a' && h <= 'f') cp |= (unsigned)(h - 'a' + 10);
                        else if (h >= 'A' && h <= 'F') cp |= (unsigned)(h - 'A' + 10);
                        else return false;
                    }
                    if (cp >= 0xD800 && cp <= 0xDBFF && i + 6 <= s.size() && s[i] == '\\' && s[i + 1] == 'u') {
                        unsigned lo = 0;
                        size_t j = i + 2;
                        bool ok = true;
                        for (int k = 0; k < 4; k++) {
                            char h = s[j++];
                            lo <<= 4;
                            if (h >= '0' && h <= '9') lo |= (unsigned)(h - '0');
                            else if (h >= 'a' && h <= 'f') lo |= (unsigned)(h - 'a' + 10);
                            else if (h >= 'A' && h <= 'F') lo |= (unsigned)(h - 'A' + 10);
                            else { ok = false; break; }
                        }
                        if (ok && lo >= 0xDC00 && lo <= 0xDFFF) {
                            cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                            i = j;
                        }
                    }
                    if (cp < 0x80) out.push_back((char)cp);
                    else if (cp < 0x800) {
                        out.push_back((char)(0xC0 | (cp >> 6)));
                        out.push_back((char)(0x80 | (cp & 0x3F)));
                    } else if (cp < 0x10000) {
                        out.push_back((char)(0xE0 | (cp >> 12)));
                        out.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
                        out.push_back((char)(0x80 | (cp & 0x3F)));
                    } else {
                        out.push_back((char)(0xF0 | (cp >> 18)));
                        out.push_back((char)(0x80 | ((cp >> 12) & 0x3F)));
                        out.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
                        out.push_back((char)(0x80 | (cp & 0x3F)));
                    }
                    break;
                }
                default: return false;
            }
        } else {
            out.push_back(c);
        }
        if (out.size() > kJsonMaxStringBytes) return false;
    }
    return false;
}

bool JParseValue(std::string const& s, size_t& i, JVal& out, int depth, size_t& nodes) {
    if (depth > kJsonMaxDepth) return false;
    if (++nodes > kJsonMaxNodes) return false;
    JSkipWs(s, i);
    if (i >= s.size()) return false;
    char c = s[i];
    if (c == '{') {
        out.t = JVal::T::Obj;
        i++;
        JSkipWs(s, i);
        if (i < s.size() && s[i] == '}') { i++; return true; }
        while (i < s.size()) {
            JSkipWs(s, i);
            std::string k;
            if (!JParseString(s, i, k)) return false;
            if (k.size() > kJsonMaxKeyBytes) return false;
            JSkipWs(s, i);
            if (i >= s.size() || s[i] != ':') return false;
            i++;
            JVal v;
            if (!JParseValue(s, i, v, depth + 1, nodes)) return false;
            if (out.o.size() >= kJsonMaxContainerItems) return false;
            out.o.emplace_back(std::move(k), std::move(v));
            JSkipWs(s, i);
            if (i < s.size() && s[i] == ',') { i++; continue; }
            if (i < s.size() && s[i] == '}') { i++; return true; }
            return false;
        }
        return false;
    }
    if (c == '[') {
        out.t = JVal::T::Arr;
        i++;
        JSkipWs(s, i);
        if (i < s.size() && s[i] == ']') { i++; return true; }
        while (i < s.size()) {
            JVal v;
            if (!JParseValue(s, i, v, depth + 1, nodes)) return false;
            if (out.a.size() >= kJsonMaxContainerItems) return false;
            out.a.push_back(std::move(v));
            JSkipWs(s, i);
            if (i < s.size() && s[i] == ',') { i++; continue; }
            if (i < s.size() && s[i] == ']') { i++; return true; }
            return false;
        }
        return false;
    }
    if (c == '"') { out.t = JVal::T::Str; return JParseString(s, i, out.s); }
    if (s.compare(i, 4, "true") == 0) { out.t = JVal::T::Bool; out.b = true; i += 4; return true; }
    if (s.compare(i, 5, "false") == 0) { out.t = JVal::T::Bool; out.b = false; i += 5; return true; }
    if (s.compare(i, 4, "null") == 0) { out.t = JVal::T::Null; i += 4; return true; }
    {
        std::string num = s.substr(i, 64);
        char* end = nullptr;
        double d = strtod(num.c_str(), &end);
        if (end == num.c_str()) return false;
        out.t = JVal::T::Num;
        out.n = d;
        i += (size_t)(end - num.c_str());
        return true;
    }
}
} // namespace

bool JParseDocument(std::string const& text, JVal& out) {
    size_t i = 0;
    size_t nodes = 0;
    if (!JParseValue(text, i, out, 0, nodes)) return false;
    JSkipWs(text, i);
    return i == text.size();
}

std::string JEsc(std::string const& in) {
    std::string out;
    out.reserve(in.size() + 8);
    for (unsigned char c : in) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) { char buf[8]; snprintf(buf, sizeof(buf), "\\u%04x", (unsigned)c); out += buf; }
                else out.push_back((char)c);
        }
    }
    return out;
}
