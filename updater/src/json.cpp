#include "internal.h"
#include <cstdlib>

namespace upd {

const Json *Json::get(const char *key) const {
    if (type != Obj) return nullptr;
    for (auto &kv : obj) if (kv.first == key) return &kv.second;
    return nullptr;
}

namespace {
struct P {
    const std::string &s;
    size_t i = 0;
    int depth = 0;
    explicit P(const std::string &t) : s(t) {}
    void ws() { while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == '\r' || s[i] == '\n')) i++; }
    static void utf8(std::string &o, unsigned cp) {
        if (cp < 0x80) o += (char)cp;
        else if (cp < 0x800) { o += (char)(0xC0 | (cp >> 6)); o += (char)(0x80 | (cp & 63)); }
        else if (cp < 0x10000) { o += (char)(0xE0 | (cp >> 12)); o += (char)(0x80 | ((cp >> 6) & 63)); o += (char)(0x80 | (cp & 63)); }
        else { o += (char)(0xF0 | (cp >> 18)); o += (char)(0x80 | ((cp >> 12) & 63)); o += (char)(0x80 | ((cp >> 6) & 63)); o += (char)(0x80 | (cp & 63)); }
    }
    bool hex4(unsigned &v) {
        if (i + 4 > s.size()) return false;
        v = 0;
        for (int k = 0; k < 4; k++) {
            char c = s[i++];
            v <<= 4;
            if (c >= '0' && c <= '9') v |= c - '0';
            else if (c >= 'a' && c <= 'f') v |= c - 'a' + 10;
            else if (c >= 'A' && c <= 'F') v |= c - 'A' + 10;
            else return false;
        }
        return true;
    }
    bool str(std::string &o) {
        if (i >= s.size() || s[i] != '"') return false;
        i++;
        while (i < s.size()) {
            char c = s[i++];
            if (c == '"') return true;
            if ((unsigned char)c < 0x20) return false;
            if (c != '\\') { o += c; continue; }
            if (i >= s.size()) return false;
            char e = s[i++];
            switch (e) {
            case '"': o += '"'; break;
            case '\\': o += '\\'; break;
            case '/': o += '/'; break;
            case 'b': o += '\b'; break;
            case 'f': o += '\f'; break;
            case 'n': o += '\n'; break;
            case 'r': o += '\r'; break;
            case 't': o += '\t'; break;
            case 'u': {
                unsigned cp;
                if (!hex4(cp)) return false;
                if (cp >= 0xD800 && cp < 0xDC00) {
                    unsigned lo;
                    if (i + 1 < s.size() && s[i] == '\\' && s[i + 1] == 'u') {
                        i += 2;
                        if (!hex4(lo) || lo < 0xDC00 || lo > 0xDFFF) return false;
                        cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                    } else return false;
                }
                utf8(o, cp);
                break;
            }
            default: return false;
            }
        }
        return false;
    }
    bool lit(const char *w) {
        size_t n = 0;
        while (w[n]) n++;
        if (s.compare(i, n, w) != 0) return false;
        i += n;
        return true;
    }
    bool val(Json &j) {
        if (++depth > 64) return false;
        ws();
        if (i >= s.size()) return false;
        bool ok = false;
        char c = s[i];
        if (c == '{') {
            i++; j.type = Json::Obj; ws();
            if (i < s.size() && s[i] == '}') { i++; ok = true; }
            else for (;;) {
                ws();
                std::string k;
                if (!str(k)) break;
                ws();
                if (i >= s.size() || s[i++] != ':') break;
                Json v;
                if (!val(v)) break;
                j.obj.emplace_back(std::move(k), std::move(v));
                ws();
                if (i < s.size() && s[i] == ',') { i++; continue; }
                if (i < s.size() && s[i] == '}') { i++; ok = true; }
                break;
            }
        } else if (c == '[') {
            i++; j.type = Json::Arr; ws();
            if (i < s.size() && s[i] == ']') { i++; ok = true; }
            else for (;;) {
                Json v;
                if (!val(v)) break;
                j.arr.push_back(std::move(v));
                ws();
                if (i < s.size() && s[i] == ',') { i++; continue; }
                if (i < s.size() && s[i] == ']') { i++; ok = true; }
                break;
            }
        } else if (c == '"') { j.type = Json::Str; ok = str(j.str); }
        else if (c == 't') { j.type = Json::Bool; j.b = true; ok = lit("true"); }
        else if (c == 'f') { j.type = Json::Bool; j.b = false; ok = lit("false"); }
        else if (c == 'n') { j.type = Json::Null; ok = lit("null"); }
        else if (c == '-' || (c >= '0' && c <= '9')) {
            size_t st = i;
            if (s[i] == '-') i++;
            while (i < s.size() && ((s[i] >= '0' && s[i] <= '9') || s[i] == '.' || s[i] == 'e' || s[i] == 'E' || s[i] == '+' || s[i] == '-')) i++;
            j.type = Json::Num;
            j.num = atof(s.substr(st, i - st).c_str());
            ok = i > st;
        }
        depth--;
        return ok;
    }
};
} // namespace

bool json_parse(const std::string &text, Json &out) {
    P p(text);
    if (!p.val(out)) return false;
    p.ws();
    return p.i == text.size();
}

} // namespace upd
