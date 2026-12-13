// Minimal zip reader + inflate (RFC 1951), in the style of zlib's puff. No zip64, no encryption.
#include "internal.h"
#include <cstring>
#include <algorithm>

namespace upd {
namespace {

struct Bits {
    const uint8_t *p; size_t n, pos = 0; uint32_t buf = 0; int cnt = 0; bool err = false;
    int get(int need) {
        long val = buf;
        while (cnt < need) {
            if (pos >= n) { err = true; return 0; }
            val |= (long)p[pos++] << cnt;
            cnt += 8;
        }
        buf = (uint32_t)(val >> need);
        cnt -= need;
        return (int)(val & ((1L << need) - 1));
    }
};
struct Huff { short count[16]; short symbol[288]; };

int decode(Bits &b, const Huff &h) {
    int code = 0, first = 0, index = 0;
    for (int len = 1; len <= 15; len++) {
        code |= b.get(1);
        if (b.err) return -1;
        int count = h.count[len];
        if (code - count < first) return h.symbol[index + (code - first)];
        index += count; first += count; first <<= 1; code <<= 1;
    }
    return -1;
}
int construct(Huff &h, const short *length, int n) {
    for (int l = 0; l <= 15; l++) h.count[l] = 0;
    for (int s = 0; s < n; s++) h.count[length[s]]++;
    if (h.count[0] == n) return 0;
    int left = 1;
    for (int l = 1; l <= 15; l++) { left <<= 1; left -= h.count[l]; if (left < 0) return left; }
    short offs[16];
    offs[1] = 0;
    for (int l = 1; l < 15; l++) offs[l + 1] = offs[l] + h.count[l];
    for (int s = 0; s < n; s++) if (length[s]) h.symbol[offs[length[s]]++] = (short)s;
    return left;
}
const short LB[29] = {3,4,5,6,7,8,9,10,11,13,15,17,19,23,27,31,35,43,51,59,67,83,99,115,131,163,195,227,258};
const short LE[29] = {0,0,0,0,0,0,0,0,1,1,1,1,2,2,2,2,3,3,3,3,4,4,4,4,5,5,5,5,0};
const short DB[30] = {1,2,3,4,5,7,9,13,17,25,33,49,65,97,129,193,257,385,513,769,1025,1537,2049,3073,4097,6145,8193,12289,16385,24577};
const short DE[30] = {0,0,0,0,1,1,2,2,3,3,4,4,5,5,6,6,7,7,8,8,9,9,10,10,11,11,12,12,13,13};

bool codes(Bits &b, std::vector<uint8_t> &out, size_t limit, const Huff &lc, const Huff &dc) {
    for (;;) {
        int sym = decode(b, lc);
        if (sym < 0) return false;
        if (sym < 256) {
            if (out.size() >= limit) return false;
            out.push_back((uint8_t)sym);
        } else if (sym == 256) return true;
        else {
            sym -= 257;
            if (sym >= 29) return false;
            int len = LB[sym] + b.get(LE[sym]);
            int ds = decode(b, dc);
            if (ds < 0 || ds >= 30) return false;
            size_t dist = DB[ds] + b.get(DE[ds]);
            if (b.err || dist > out.size() || out.size() + len > limit) return false;
            size_t from = out.size() - dist;
            for (int k = 0; k < len; k++) out.push_back(out[from + k]);
        }
    }
}
} // namespace

bool inflate_raw(const uint8_t *src, size_t srcn, std::vector<uint8_t> &out, size_t expected) {
    Bits b{src, srcn};
    out.clear();
    out.reserve(expected);
    size_t limit = expected;
    int last;
    do {
        last = b.get(1);
        int type = b.get(2);
        if (b.err) return false;
        if (type == 0) {
            b.buf = 0; b.cnt = 0;
            if (b.pos + 4 > b.n) return false;
            unsigned len = src[b.pos] | (src[b.pos + 1] << 8), nlen = src[b.pos + 2] | (src[b.pos + 3] << 8);
            b.pos += 4;
            if (len != (~nlen & 0xFFFF) || b.pos + len > b.n || out.size() + len > limit) return false;
            out.insert(out.end(), src + b.pos, src + b.pos + len);
            b.pos += len;
        } else if (type == 1) {
            Huff l, d;
            short lens[288];
            int s = 0;
            for (; s < 144; s++) lens[s] = 8;
            for (; s < 256; s++) lens[s] = 9;
            for (; s < 280; s++) lens[s] = 7;
            for (; s < 288; s++) lens[s] = 8;
            construct(l, lens, 288);
            for (s = 0; s < 30; s++) lens[s] = 5;
            construct(d, lens, 30);
            if (!codes(b, out, limit, l, d)) return false;
        } else if (type == 2) {
            int nlen = b.get(5) + 257, ndist = b.get(5) + 1, ncode = b.get(4) + 4;
            if (b.err || nlen > 286 || ndist > 30) return false;
            static const short order[19] = {16,17,18,0,8,7,9,6,10,5,11,4,12,3,13,2,14,1,15};
            short lengths[320];
            int idx;
            for (idx = 0; idx < ncode; idx++) lengths[order[idx]] = (short)b.get(3);
            for (; idx < 19; idx++) lengths[order[idx]] = 0;
            Huff lc, dc;
            if (construct(lc, lengths, 19) != 0) return false;
            idx = 0;
            while (idx < nlen + ndist) {
                int sym = decode(b, lc);
                if (sym < 0) return false;
                if (sym < 16) lengths[idx++] = (short)sym;
                else {
                    int len = 0, rep;
                    if (sym == 16) { if (idx == 0) return false; len = lengths[idx - 1]; rep = 3 + b.get(2); }
                    else if (sym == 17) rep = 3 + b.get(3);
                    else rep = 11 + b.get(7);
                    if (idx + rep > nlen + ndist) return false;
                    while (rep--) lengths[idx++] = (short)len;
                }
                if (b.err) return false;
            }
            if (lengths[256] == 0) return false;
            int e = construct(lc, lengths, nlen);
            if (e < 0 || (e > 0 && nlen - lc.count[0] != 1)) return false;
            e = construct(dc, lengths + nlen, ndist);
            if (e < 0 || (e > 0 && ndist - dc.count[0] != 1)) return false;
            if (!codes(b, out, limit, lc, dc)) return false;
        } else return false;
    } while (!last);
    return out.size() == expected;
}

// ---- zip ----
static uint16_t r16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static uint32_t r32(const uint8_t *p) { return p[0] | (p[1] << 8) | (p[2] << 16) | ((uint32_t)p[3] << 24); }

std::string safe_rel_path(const std::string &name) {
    if (name.empty() || name.size() > 240) return "";
    std::string n = name;
    for (auto &c : n) if (c == '\\') c = '/';
    if (n[0] == '/' || (n.size() > 1 && n[1] == ':')) return "";
    std::string out;
    size_t p = 0;
    while (p <= n.size()) {
        size_t e = n.find('/', p);
        std::string seg = n.substr(p, e == std::string::npos ? std::string::npos : e - p);
        if (e == std::string::npos && seg.empty() && !out.empty()) break; // trailing slash = dir
        if (seg.empty() || seg == "." || seg == "..") return "";
        for (char c : seg) if ((unsigned char)c < 0x20 || c == ':' || c == '*' || c == '?' || c == '"' || c == '<' || c == '>' || c == '|') return "";
        if (seg.back() == '.' || seg.back() == ' ') return "";
        std::string base = lower(seg.substr(0, seg.find('.')));
        static const char *res[] = {"con","prn","aux","nul","com1","com2","com3","com4","com5","com6","com7","com8","com9","lpt1","lpt2","lpt3","lpt4","lpt5","lpt6","lpt7","lpt8","lpt9"};
        for (auto r : res) if (base == r) return "";
        out += (out.empty() ? "" : "/") + seg;
        if (e == std::string::npos) break;
        p = e + 1;
    }
    return out;
}

bool zip_extract(const std::wstring &zipPath, const std::wstring &destDir, std::vector<std::string> &files, std::string &err) {
    std::string z;
    if (!read_file(zipPath, z, (size_t)1 << 31)) { err = "cannot read zip"; return false; }
    const uint8_t *d = (const uint8_t *)z.data();
    size_t n = z.size();
    if (n < 22) { err = "zip too small"; return false; }
    size_t eocd = std::string::npos;
    for (size_t i = n - 22; ; i--) {
        if (r32(d + i) == 0x06054b50) { eocd = i; break; }
        if (i == 0 || n - i > 22 + 65535) break;
    }
    if (eocd == std::string::npos) { err = "no end-of-central-directory"; return false; }
    unsigned total = r16(d + eocd + 10);
    uint32_t cdSize = r32(d + eocd + 12), cdOff = r32(d + eocd + 16);
    if (total == 0xFFFF || cdSize == 0xFFFFFFFFu || cdOff == 0xFFFFFFFFu) { err = "zip64 not supported"; return false; }
    if ((uint64_t)cdOff + cdSize > n) { err = "bad central directory"; return false; }
    std::vector<ZipEntry> ents;
    size_t p = cdOff;
    for (unsigned k = 0; k < total; k++) {
        if (p + 46 > n || r32(d + p) != 0x02014b50) { err = "bad central entry"; return false; }
        uint16_t flags = r16(d + p + 8), method = r16(d + p + 10);
        ZipEntry e;
        e.crc = r32(d + p + 16); e.csize = r32(d + p + 20); e.usize = r32(d + p + 24);
        uint16_t nl = r16(d + p + 28), xl = r16(d + p + 30), cl = r16(d + p + 32);
        e.local_offset = r32(d + p + 42);
        if (p + 46 + nl + xl + cl > n) { err = "bad central entry"; return false; }
        std::string raw((const char *)d + p + 46, nl);
        p += 46 + nl + xl + cl;
        if (flags & 1) { err = "encrypted entry"; return false; }
        e.method = method;
        e.is_dir = !raw.empty() && (raw.back() == '/' || raw.back() == '\\');
        e.name = safe_rel_path(raw);
        if (e.name.empty()) { err = "unsafe path in zip: " + raw; return false; }
        if (e.csize == 0xFFFFFFFFu || e.usize == 0xFFFFFFFFu) { err = "zip64 not supported"; return false; }
        ents.push_back(e);
    }
    uint64_t sumTotal = 0;
    for (auto &e : ents) {
        std::wstring target = join(destDir, widen(e.name));
        for (auto &c : target) if (c == L'/') c = L'\\';
        if (e.is_dir) { if (!mkdirs(target)) { err = "mkdir failed"; return false; } continue; }
        if (e.method != 0 && e.method != 8) { err = "unsupported compression method"; return false; }
        if (e.usize > (256u << 20)) { err = "entry too large: " + e.name; return false; }
        sumTotal += e.usize;
        if (sumTotal > (1ull << 31)) { err = "archive too large"; return false; }
        size_t lo = (size_t)e.local_offset;
        if (lo + 30 > n || r32(d + lo) != 0x04034b50) { err = "bad local header"; return false; }
        size_t dataOff = lo + 30 + r16(d + lo + 26) + r16(d + lo + 28);
        if (dataOff + e.csize > n) { err = "entry out of range"; return false; }
        std::vector<uint8_t> data;
        if (e.method == 0) {
            if (e.csize != e.usize) { err = "stored size mismatch"; return false; }
            data.assign(d + dataOff, d + dataOff + e.csize);
        } else if (!inflate_raw(d + dataOff, (size_t)e.csize, data, (size_t)e.usize)) { err = "inflate failed: " + e.name; return false; }
        if (crc32_buf(data.data(), data.size()) != e.crc) { err = "crc mismatch: " + e.name; return false; }
        if (!mkdirs(parent_dir(target)) || !write_file(target, data.data(), data.size())) { err = "write failed: " + e.name; return false; }
        files.push_back(e.name);
    }
    return true;
}

} // namespace upd
