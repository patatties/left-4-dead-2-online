// Virtual filesystem reading vanilla Left 4 Dead 2 files straight from the repack .exe/.bins.
// Format (repack\build-repack.ps1, mod\launcher\launcher.cpp):
//   <name>.dat = <mod part zip><vanilla reference JSON><L4D2ModContainerFooter2 (128 B)> (up to v0.2.0 behind the starter in the exe)
//   <name>.bin, .bin.001, ... = L4D2RepackBinHeader (64 B) + raw bytes of one stream slice.
// The stream holds every vanilla file back to back (each file wholly inside one part), then the
// text index "<sha256> <size> <offset> <mtime> <path>". The reference JSON has the container id,
// part sizes (and SHA-256), index offset/size/hash.
#include "vfs.h"
#include "l4d2mod_shared.h"
#include <cstdarg>
#include <cctype>
#include <algorithm>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <bcrypt.h>

namespace l4d2vfs {

namespace {

struct Entry {
    std::wstring path;   // true case, backslashes, relative to the game root
    std::wstring lower;
    uint64_t size = 0, off = 0;
};

struct Bin {
    HANDLE h = INVALID_HANDLE_VALUE;
    uint64_t start = 0, dataSize = 0;
};

struct VFile { const Entry* e = nullptr; uint64_t pos = 0; };
struct VMap { const Entry* e = nullptr; uint64_t size = 0; };
struct VView {
    bool direct = false;
    void* base = nullptr;   // mapped base returned by MapViewOfFile (direct) or the alloc (copy)
    HANDLE map = nullptr;   // real mapping handle (direct)
    void* ptr = nullptr;    // pointer returned to the caller
};
struct VFind { std::vector<WIN32_FIND_DATAW> items; size_t idx = 0; };

// Real kernel32 entry points (resolved once, before the hooks are active).
HANDLE(WINAPI* pCreateFileW)(LPCWSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE) = nullptr;
BOOL(WINAPI* pReadFile)(HANDLE, LPVOID, DWORD, LPDWORD, LPOVERLAPPED) = nullptr;
BOOL(WINAPI* pWriteFile)(HANDLE, LPCVOID, DWORD, LPDWORD, LPOVERLAPPED) = nullptr;
BOOL(WINAPI* pSetFilePointerEx)(HANDLE, LARGE_INTEGER, PLARGE_INTEGER, DWORD) = nullptr;
BOOL(WINAPI* pCloseHandle)(HANDLE) = nullptr;
DWORD(WINAPI* pGetFileAttributesW)(LPCWSTR) = nullptr;
BOOL(WINAPI* pCreateDirectoryW)(LPCWSTR, LPSECURITY_ATTRIBUTES) = nullptr;
HANDLE(WINAPI* pCreateEventW)(LPSECURITY_ATTRIBUTES, BOOL, BOOL, LPCWSTR) = nullptr;
HANDLE(WINAPI* pFindFirstFileW)(LPCWSTR, LPWIN32_FIND_DATAW) = nullptr;
BOOL(WINAPI* pFindNextFileW)(HANDLE, LPWIN32_FIND_DATAW) = nullptr;
BOOL(WINAPI* pFindClose)(HANDLE) = nullptr;
HANDLE(WINAPI* pCreateFileMappingW)(HANDLE, LPSECURITY_ATTRIBUTES, DWORD, DWORD, DWORD, LPCWSTR) = nullptr;
LPVOID(WINAPI* pMapViewOfFile)(HANDLE, DWORD, DWORD, DWORD, SIZE_T) = nullptr;
BOOL(WINAPI* pUnmapViewOfFile)(LPCVOID) = nullptr;

bool g_active = false;
std::wstring g_selfPath;  // repack exe: opened to get a genuine disk handle for virtual files
std::wstring g_root;      // game root (temp loader dir), full path, lowercase, no trailing slash
std::wstring g_overlay;   // overlay root (cache\steam-overlay), full path, lowercase, no trailing slash
size_t g_rootLen = 0, g_overlayLen = 0;
std::vector<Entry> g_entries;
std::unordered_map<std::wstring, size_t> g_fileMap;
std::unordered_set<std::wstring> g_dirs;
std::vector<Bin> g_bins;
std::recursive_mutex g_mx;
std::unordered_map<HANDLE, VFile> g_files;
std::unordered_map<HANDLE, VMap> g_maps;
std::unordered_map<void*, VView> g_views;
std::unordered_map<HANDLE, VFind> g_finds;
std::unordered_set<std::wstring> g_logged;
long g_opens = 0;

std::wstring Lower(std::wstring s) {
    for (auto& c : s) c = towlower(c);
    return s;
}
bool StartsWithI(const std::wstring& s, const std::wstring& p) {
    return s.size() >= p.size() && _wcsnicmp(s.c_str(), p.c_str(), p.size()) == 0;
}
std::wstring FullPath(const wchar_t* p) {
    if (!p || !*p) return L"";
    wchar_t buf[MAX_PATH * 4];
    DWORD n = GetFullPathNameW(p, MAX_PATH * 4, buf, nullptr);
    if (!n || n >= MAX_PATH * 4) return p;
    std::wstring s(buf, n);
    if (s.rfind(L"\\\\?\\", 0) == 0) s = s.substr(4);
    for (auto& c : s) if (c == L'/') c = L'\\';
    return s;
}
std::wstring StripTrail(std::wstring s) {
    while (!s.empty() && (s.back() == L'\\' || s.back() == L'/')) s.pop_back();
    return s;
}
std::wstring ParentOf(const std::wstring& p) {
    size_t i = p.find_last_of(L'\\');
    return i == std::wstring::npos ? L"" : p.substr(0, i);
}
void LogW(const wchar_t* fmt, ...) {
    // Picked up by redirect.cpp's logging through the same file; kept simple here.
    wchar_t buf[1024];
    va_list ap; va_start(ap, fmt);
    _vsnwprintf_s(buf, _TRUNCATE, fmt, ap);
    va_end(ap);
    wchar_t line[1200];
    _snwprintf_s(line, _TRUNCATE, L"vfs: %s\r\n", buf);
    int n = WideCharToMultiByte(CP_UTF8, 0, line, -1, nullptr, 0, nullptr, nullptr);
    if (n <= 0) return;
    std::string u(n - 1, '\0');
    WideCharToMultiByte(CP_UTF8, 0, line, -1, &u[0], n - 1, nullptr, nullptr);
    // Log target is set by redirect.cpp (same file as redirect.log).
    HANDLE h = VfsLogHandle();
    if (h != INVALID_HANDLE_VALUE) { DWORD w; pWriteFile(h, u.data(), (DWORD)u.size(), &w, nullptr); }
}

void LoadRealFns() {
    if (pCreateFileW) return;
    HMODULE k = GetModuleHandleW(L"kernel32.dll");
    pCreateFileW = reinterpret_cast<decltype(pCreateFileW)>(GetProcAddress(k, "CreateFileW"));
    pReadFile = reinterpret_cast<decltype(pReadFile)>(GetProcAddress(k, "ReadFile"));
    pWriteFile = reinterpret_cast<decltype(pWriteFile)>(GetProcAddress(k, "WriteFile"));
    pSetFilePointerEx = reinterpret_cast<decltype(pSetFilePointerEx)>(GetProcAddress(k, "SetFilePointerEx"));
    pCloseHandle = reinterpret_cast<decltype(pCloseHandle)>(GetProcAddress(k, "CloseHandle"));
    pGetFileAttributesW = reinterpret_cast<decltype(pGetFileAttributesW)>(GetProcAddress(k, "GetFileAttributesW"));
    pCreateDirectoryW = reinterpret_cast<decltype(pCreateDirectoryW)>(GetProcAddress(k, "CreateDirectoryW"));
    pCreateEventW = reinterpret_cast<decltype(pCreateEventW)>(GetProcAddress(k, "CreateEventW"));
    pFindFirstFileW = reinterpret_cast<decltype(pFindFirstFileW)>(GetProcAddress(k, "FindFirstFileW"));
    pFindNextFileW = reinterpret_cast<decltype(pFindNextFileW)>(GetProcAddress(k, "FindNextFileW"));
    pFindClose = reinterpret_cast<decltype(pFindClose)>(GetProcAddress(k, "FindClose"));
    pCreateFileMappingW = reinterpret_cast<decltype(pCreateFileMappingW)>(GetProcAddress(k, "CreateFileMappingW"));
    pMapViewOfFile = reinterpret_cast<decltype(pMapViewOfFile)>(GetProcAddress(k, "MapViewOfFile"));
    pUnmapViewOfFile = reinterpret_cast<decltype(pUnmapViewOfFile)>(GetProcAddress(k, "UnmapViewOfFile"));
}

std::string Sha256Hex(const void* data, size_t len) {
    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_HASH_HANDLE h = nullptr;
    std::string hex;
    static const char* d = "0123456789abcdef";
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) != 0) return hex;
    if (BCryptCreateHash(alg, &h, nullptr, 0, nullptr, 0, 0) == 0) {
        unsigned char out[32];
        if (BCryptHashData(h, (PUCHAR)data, (ULONG)len, 0) == 0 && BCryptFinishHash(h, out, 32, 0) == 0) {
            hex.resize(64);
            for (int i = 0; i < 32; ++i) { hex[i * 2] = d[out[i] >> 4]; hex[i * 2 + 1] = d[out[i] & 15]; }
        }
        BCryptDestroyHash(h);
    }
    BCryptCloseAlgorithmProvider(alg, 0);
    return hex;
}

// ---- minimal JSON field extraction (the vanilla reference is written by our own build script) ----
bool JsonToken(const std::string& j, const char* key, std::string& out, bool* isString) {
    std::string k = std::string("\"") + key + "\"";
    size_t p = j.find(k);
    if (p == std::string::npos) return false;
    p = j.find(':', p + k.size());
    if (p == std::string::npos) return false;
    ++p;
    while (p < j.size() && (j[p] == ' ' || j[p] == '\t' || j[p] == '\r' || j[p] == '\n')) ++p;
    if (p >= j.size()) return false;
    if (j[p] == '"') {
        out.clear();
        for (++p; p < j.size(); ++p) {
            if (j[p] == '\\' && p + 1 < j.size()) { out += j[++p]; continue; }
            if (j[p] == '"') break;
            out += j[p];
        }
        if (isString) *isString = true;
        return true;
    }
    size_t e = p;
    while (e < j.size() && (isalnum((unsigned char)j[e]) || j[e] == '-' || j[e] == '.' || j[e] == '+')) ++e;
    out = j.substr(p, e - p);
    if (isString) *isString = false;
    return !out.empty();
}
bool JsonStr(const std::string& j, const char* key, std::string& out) {
    bool s = false;
    if (!JsonToken(j, key, out, &s) || !s) return false;
    return true;
}
bool JsonNum(const std::string& j, const char* key, uint64_t& out) {
    std::string t; bool s = false;
    if (!JsonToken(j, key, t, &s) || s) return false;
    out = _strtoui64(t.c_str(), nullptr, 10);
    return true;
}

bool ReadAt(HANDLE h, uint64_t off, void* buf, size_t n) {
    LARGE_INTEGER li{}; li.QuadPart = (LONGLONG)off;
    if (!pSetFilePointerEx(h, li, nullptr, FILE_BEGIN)) return false;
    auto* p = static_cast<uint8_t*>(buf);
    size_t done = 0;
    while (done < n) {
        DWORD got = 0;
        if (!pReadFile(h, p + done, (DWORD)(n - done), &got, nullptr) || !got) return false;
        done += got;
    }
    return true;
}
bool WriteAll(HANDLE h, const void* buf, size_t n) {
    auto* p = static_cast<const uint8_t*>(buf);
    size_t done = 0;
    while (done < n) {
        DWORD w = 0;
        if (!pWriteFile(h, p + done, (DWORD)(n - done), &w, nullptr) || !w) return false;
        done += w;
    }
    return true;
}

HANDLE MakeFakeHandle() {
    HANDLE h = pCreateFileW(g_selfPath.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                            nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) h = pCreateEventW(nullptr, FALSE, FALSE, nullptr);
    return h;
}

bool ReadAtBin(int bi, uint64_t off, void* buf, size_t n) {
    if (bi < 0 || (size_t)bi >= g_bins.size()) return false;
    Bin& b = g_bins[bi];
    if (off + n > b.dataSize) return false;
    std::lock_guard<std::recursive_mutex> lk(g_mx);
    return ReadAt(b.h, sizeof(L4D2RepackBinHeader) + off, buf, n);
}
// Stream read that may span .bin parts (used only for the index; entries never straddle).
bool ReadStream(uint64_t off, void* buf, size_t n) {
    auto* p = static_cast<uint8_t*>(buf);
    size_t done = 0;
    while (done < n) {
        int bi = -1;
        for (size_t i = 0; i < g_bins.size(); ++i) {
            if (off >= g_bins[i].start && off < g_bins[i].start + g_bins[i].dataSize) { bi = (int)i; break; }
        }
        if (bi < 0) return false;
        uint64_t inBin = off - g_bins[bi].start;
        size_t k = (size_t)std::min<uint64_t>(n - done, g_bins[bi].dataSize - inBin);
        std::lock_guard<std::recursive_mutex> lk(g_mx);
        if (!ReadAt(g_bins[bi].h, sizeof(L4D2RepackBinHeader) + inBin, p + done, k)) return false;
        done += k; off += k;
    }
    return true;
}
int FindBin(const Entry* e) {
    for (size_t i = 0; i < g_bins.size(); ++i)
        if (e->off >= g_bins[i].start && e->off + e->size <= g_bins[i].start + g_bins[i].dataSize) return (int)i;
    return -1;
}
bool ReadEntryAt(const Entry* e, uint64_t off, void* buf, size_t n) {
    if (off + n > e->size) return false;
    int bi = FindBin(e);
    if (bi < 0) return false;
    return ReadAtBin(bi, e->off - g_bins[bi].start + off, buf, n);
}
const Entry* FindEntry(const std::wstring& lowerRel) {
    auto it = g_fileMap.find(lowerRel);
    return it == g_fileMap.end() ? nullptr : &g_entries[it->second];
}
bool PhysExists(const std::wstring& full) {
    DWORD a = pGetFileAttributesW(full.c_str());
    return a != INVALID_FILE_ATTRIBUTES;
}
bool PhysFileExists(const std::wstring& full) {
    DWORD a = pGetFileAttributesW(full.c_str());
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}
bool EnsureDirChain(const std::wstring& dir) {
    if (dir.empty()) return true;
    DWORD a = pGetFileAttributesW(dir.c_str());
    if (a != INVALID_FILE_ATTRIBUTES) return (a & FILE_ATTRIBUTE_DIRECTORY) != 0;
    std::wstring parent = ParentOf(dir);
    if (!parent.empty()) EnsureDirChain(parent);
    pCreateDirectoryW(dir.c_str(), nullptr);
    return true;
}
void NoteOpen(const std::wstring& rel, uint64_t size) {
    if (g_logged.size() < 400 && g_logged.insert(rel).second) LogW(L"open %s (%llu bytes)", rel.c_str(), size);
}
bool WildMatch(const wchar_t* pat, const wchar_t* name, bool* matched) {
    if (!*pat) { *matched = (*name == 0); return true; }
    if (*pat == L'*') {
        for (const wchar_t* n = name;; ++n) {
            bool sub = false;
            WildMatch(pat + 1, n, &sub);
            if (sub) { *matched = true; return true; }
            if (!*n) break;
        }
        *matched = false;
        return true;
    }
    if (!*name) { *matched = false; return true; }
    if (*pat == L'?' || towlower(*pat) == towlower(*name)) return WildMatch(pat + 1, name + 1, matched);
    *matched = false;
    return true;
}

// Path under the game root? Sets relLower (lowercase, no leading slash). Root itself -> relLower empty.
bool UnderRoot(const wchar_t* path, std::wstring& relLower) {
    std::wstring full = Lower(FullPath(path));
    while (full.size() > 1 && full.back() == L'\\') full.pop_back();
    if (full.size() < g_rootLen) return false;
    if (full.size() == g_rootLen) {
        if (_wcsnicmp(full.c_str(), g_root.c_str(), g_rootLen) != 0) return false;
        relLower.clear();
        return true;
    }
    if (!StartsWithI(full, g_root) || full[g_rootLen] != L'\\') return false;
    relLower = full.substr(g_rootLen + 1);
    return true;
}
bool IsDirVirtual(const std::wstring& relLower) { return relLower.empty() || g_dirs.count(relLower) != 0; }

} // namespace

bool VfsActive() { return g_active; }
void VfsShutdown() { g_active = false; }

bool VfsInit(const std::wstring& gameRoot, const std::wstring& repackExe, const std::wstring& overlayRoot) {
    if (repackExe.empty() || gameRoot.empty()) return false;
    LoadRealFns();
    if (!pCreateFileW) return false;
    std::lock_guard<std::recursive_mutex> lk(g_mx);
    g_selfPath = FullPath(repackExe.c_str());
    g_root = Lower(StripTrail(FullPath(gameRoot.c_str())));
    g_rootLen = g_root.size();
    g_overlay = Lower(StripTrail(FullPath(overlayRoot.c_str())));
    g_overlayLen = g_overlay.size();

    // Footer -> vanilla reference JSON.
    HANDLE f = pCreateFileW(repackExe.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                            nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) { LogW(L"cannot open repack exe"); return false; }
    LARGE_INTEGER sz{};
    GetFileSizeEx(f, &sz);
    L4D2ModContainerFooter2 ft{};
    bool ok = sz.QuadPart >= (LONGLONG)sizeof(ft) &&
              ReadAt(f, (uint64_t)sz.QuadPart - sizeof(ft), &ft, sizeof ft) &&
              memcmp(ft.magic, L4D2MOD_CONTAINER2_MAGIC, 16) == 0 && ft.vrefSize > 2 && ft.vrefSize < (1u << 20);
    std::string vref;
    if (ok) { vref.resize((size_t)ft.vrefSize); ok = ReadAt(f, ft.vrefOffset, &vref[0], vref.size()); }
    pCloseHandle(f);
    if (!ok) { LogW(L"no container v2 footer / vanilla reference in exe"); return false; }

    uint64_t fmt = 0, partSize = 0, idxOff = 0, idxSize = 0, files = 0, bytes = 0;
    std::string container, idxSha, buildid;
    if (!JsonNum(vref, "format", fmt) || fmt != 2 || !JsonStr(vref, "container", container) ||
        !JsonStr(vref, "index_sha256", idxSha) || !JsonStr(vref, "buildid", buildid) || !JsonNum(vref, "part_size", partSize) ||
        !JsonNum(vref, "index_offset", idxOff) || !JsonNum(vref, "index_size", idxSize) ||
        !JsonNum(vref, "files", files) || !JsonNum(vref, "bytes", bytes) || container.size() != 32 || partSize == 0) {
        LogW(L"unsupported or incomplete vanilla reference (format needs 2: raw, VFS compatible)");
        return false;
    }
    for (char& c : idxSha) c = (char)tolower((unsigned char)c);
    // parts: [{ "size": N, ... }, ...]
    std::vector<uint64_t> partSizes;
    {
        size_t p = vref.find("\"parts\"");
        if (p == std::string::npos) { LogW(L"vanilla reference has no parts"); return false; }
        p = vref.find('[', p);
        if (p == std::string::npos) return false;
        size_t e = vref.find(']', p);
        if (e == std::string::npos) return false;
        size_t q = p;
        while ((q = vref.find('{', q)) != std::string::npos && q < e) {
            size_t ce = vref.find('}', q);
            if (ce == std::string::npos || ce > e) break;
            std::string obj = vref.substr(q, ce - q + 1);
            uint64_t s = 0;
            if (!JsonNum(obj, "size", s) || !s) { LogW(L"bad part size"); return false; }
            partSizes.push_back(s);
            q = ce + 1;
        }
    }
    if (partSizes.empty() || partSizes.size() > 32) { LogW(L"bad part list"); return false; }
    uint64_t total = 0;
    for (uint64_t s : partSizes) { if (s > partSize) return false; total += s; }
    if (idxOff + idxSize != total) { LogW(L"reference does not match its parts"); return false; }

    // Bin base name from the name of the .dat or exe (Left 4 Dead 2.dat -> Left 4 Dead 2).
    std::wstring base = g_selfPath;
    if (base.size() > 4 && base[base.size() - 4] == L'.') base.resize(base.size() - 4);
    std::wstring exeDir = ParentOf(g_selfPath);
    (void)exeDir;
    // The container in the JSON is 32 hex chars; the bin header stores the 16 raw bytes.
    unsigned char containerBytes[16] = {};
    for (int i = 0; i < 16; ++i) {
        auto hv = [](char c) -> int { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1; };
        int a = hv(container[i * 2]), b = hv(container[i * 2 + 1]);
        if (a < 0 || b < 0) { LogW(L"bad container id"); return false; }
        containerBytes[i] = (unsigned char)((a << 4) | b);
    }
    // Open the .bin parts and check headers.
    g_bins.clear();
    uint64_t cum = 0;
    for (size_t i = 0; i < partSizes.size(); ++i) {
        wchar_t suf[16] = L"";
        if (i) swprintf_s(suf, L".%03u", (unsigned)i);
        std::wstring p = base + L".bin" + suf;
        HANDLE h = pCreateFileW(p.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                                FILE_FLAG_RANDOM_ACCESS, nullptr);
        if (h == INVALID_HANDLE_VALUE) { LogW(L"missing %s", p.c_str()); return false; }
        LARGE_INTEGER fsz{};
        GetFileSizeEx(h, &fsz);
        L4D2RepackBinHeader bh{};
        bool bok = ReadAt(h, 0, &bh, sizeof bh) && memcmp(bh.magic, L4D2MOD_BIN_MAGIC, 16) == 0 &&
                   memcmp(bh.container, containerBytes, 16) == 0 && bh.partIndex == i && bh.partCount == partSizes.size() &&
                   bh.dataSize == partSizes[i] && bh.streamOffset == cum &&
                   (uint64_t)fsz.QuadPart == sizeof(bh) + partSizes[i];
        if (!bok) { pCloseHandle(h); LogW(L"%s does not match the exe", p.c_str()); return false; }
        g_bins.push_back({h, bh.streamOffset, bh.dataSize});
        cum += bh.dataSize;
    }
    // Index (may span parts) + SHA-256.
    std::string idx((size_t)idxSize, '\0');
    if (!ReadStream(idxOff, &idx[0], idx.size())) { LogW(L"cannot read index"); return false; }
    if (Sha256Hex(idx.data(), idx.size()) != idxSha) { LogW(L"index checksum differs"); return false; }
    size_t pos = 0;
    auto line = [&](std::string& out) { size_t e = idx.find('\n', pos); if (e == std::string::npos) return false; out = idx.substr(pos, e - pos); pos = e + 1; return true; };
    std::string l;
    if (!line(l) || l != "L4D2REPACK-INDEX 1") { LogW(L"unknown index format"); return false; }
    g_entries.clear();
    g_entries.reserve((size_t)files);
    g_fileMap.clear();
    g_dirs.clear();
    g_dirs.insert(L"");
    while (line(l)) {
        if (l.size() < 66 || l[64] != ' ') continue;
        if (l.empty()) continue;
        size_t nl = l.size();
        while (nl > 0 && (l[nl - 1] == '\r' || l[nl - 1] == ' ')) --nl;
        l.resize(nl);
        char* p = &l[0];
        p += 65;
        Entry e;
        e.size = _strtoui64(p, &p, 10);
        e.off = _strtoui64(p, &p, 10);
        char* endNum = p;
        (void)_strtoui64(endNum, &endNum, 10);   // mtime
        if (*endNum != ' ' || endNum + 1 >= l.c_str() + l.size()) continue;
        std::string relUtf8 = endNum + 1;
        int n = MultiByteToWideChar(CP_UTF8, 0, relUtf8.data(), (int)relUtf8.size(), nullptr, 0);
        if (n <= 0) continue;
        e.path.assign((size_t)n, L'\0');
        MultiByteToWideChar(CP_UTF8, 0, relUtf8.data(), (int)relUtf8.size(), &e.path[0], n);
        for (auto& c : e.path) if (c == L'/') c = L'\\';
        e.lower = Lower(e.path);
        if (e.off + e.size > idxOff) continue;
        // VFS needs every file wholly inside one .bin part (direct mapping / single read).
        if (!g_bins.empty()) {
            bool fits = false;
            for (auto& b : g_bins)
                if (e.off >= b.start && e.off + e.size <= b.start + b.dataSize) { fits = true; break; }
            if (!fits) { LogW(L"entry spans .bin parts: %s", e.path.c_str()); return false; }
        }
        g_fileMap[e.lower] = g_entries.size();
        // directory chain
        std::wstring cur;
        size_t p2 = 0;
        while (true) {
            size_t bs = e.path.find(L'\\', p2);
            if (bs == std::wstring::npos) break;
            std::wstring comp = e.path.substr(p2, bs - p2);
            if (!cur.empty()) cur += L'\\';
            cur += comp;
            g_dirs.insert(Lower(cur));
            p2 = bs + 1;
        }
        g_entries.push_back(std::move(e));
    }
    if (g_entries.empty() || g_entries.size() != files) { LogW(L"index has %zu entries, reference says %llu", g_entries.size(), files); return false; }
    g_active = true;
    LogW(L"active: root %s, %zu files, %zu bins, build %S, overlay %s", g_root.c_str(), g_entries.size(), g_bins.size(),
         buildid.c_str(), g_overlay.c_str());
    return true;
}

bool VfsTryOpen(const wchar_t* path, DWORD access, DWORD disposition, DWORD flags, HANDLE* out) {
    if (!g_active) return false;
    std::wstring rel;
    if (!UnderRoot(path, rel) || rel.empty()) return false;
    std::wstring full = FullPath(path);
    if (PhysFileExists(full)) return false;   // extracted loader file: real disk wins
    const Entry* e = FindEntry(rel);
    if (!e) {
        bool write = (access & (GENERIC_WRITE | FILE_WRITE_DATA | GENERIC_ALL));
        if (!write && g_logged.size() < 400 && g_logged.insert(L"M:" + rel).second) LogW(L"MISS %s", rel.c_str());
        return false;
    }
    bool write = (access & (GENERIC_WRITE | FILE_WRITE_DATA | GENERIC_ALL)) || disposition == CREATE_ALWAYS ||
                 disposition == CREATE_NEW || disposition == TRUNCATE_EXISTING || disposition == OPEN_ALWAYS;
    if (write) return false;
    if (disposition != OPEN_EXISTING && disposition != OPEN_ALWAYS) return false;
    std::lock_guard<std::recursive_mutex> lk(g_mx);
    HANDLE h = MakeFakeHandle();
    if (h == INVALID_HANDLE_VALUE) return false;
    g_files[h] = VFile{e, 0};
    NoteOpen(rel, e->size);
    if (++g_opens % 500 == 0) LogW(L"%ld virtual opens", g_opens);
    *out = h;
    return true;
}

bool VfsPrepareWrite(const wchar_t* path) {
    if (!g_active) return false;
    std::wstring rel;
    if (!UnderRoot(path, rel)) return false;
    return true;   // writes in the game root are mapped to the overlay by the redirect layer
}

bool VfsExists(const wchar_t* path) {
    if (!g_active) return false;
    std::wstring rel;
    if (!UnderRoot(path, rel)) return false;
    return !rel.empty() && (g_fileMap.count(rel) != 0 || g_dirs.count(rel) != 0);
}

bool VfsMaterialize(const wchar_t* path, const std::wstring& dst) {
    if (!g_active) return false;
    std::wstring rel;
    if (!UnderRoot(path, rel)) return false;
    const Entry* e = FindEntry(rel);
    if (!e) return false;
    EnsureDirChain(ParentOf(dst));
    HANDLE o = pCreateFileW(dst.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (o == INVALID_HANDLE_VALUE) return false;
    std::vector<uint8_t> buf(4u << 20);
    uint64_t off = 0;
    bool ok = true;
    while (off < e->size) {
        DWORD k = (DWORD)std::min<uint64_t>(e->size - off, buf.size());
        if (!ReadEntryAt(e, off, buf.data(), k) || !WriteAll(o, buf.data(), k)) { ok = false; break; }
        off += k;
    }
    pCloseHandle(o);
    if (!ok) { /* leave partial? delete */ }
    LogW(L"materialized %s for write (%llu bytes)", rel.c_str(), e->size);
    return ok;
}

bool VfsGetAttributes(const wchar_t* path, DWORD* attrs, uint64_t* size) {
    if (!g_active) return false;
    std::wstring rel;
    if (!UnderRoot(path, rel)) return false;
    if (rel.empty() || g_dirs.count(rel) != 0) {
        if (attrs) *attrs = FILE_ATTRIBUTE_DIRECTORY;
        if (size) *size = 0;
        return true;
    }
    const Entry* e = FindEntry(rel);
    if (!e) return false;
    if (attrs) *attrs = FILE_ATTRIBUTE_NORMAL | FILE_ATTRIBUTE_ARCHIVE;
    if (size) *size = e->size;
    return true;
}

bool VfsIsHandle(HANDLE h) {
    if (!g_active) return false;
    std::lock_guard<std::recursive_mutex> lk(g_mx);
    return g_files.count(h) != 0;
}
bool VfsRead(HANDLE h, void* buf, DWORD n, DWORD* got) {
    std::lock_guard<std::recursive_mutex> lk(g_mx);
    auto it = g_files.find(h);
    if (it == g_files.end()) return false;
    VFile& f = it->second;
    uint64_t avail = f.pos < f.e->size ? f.e->size - f.pos : 0;
    DWORD k = (DWORD)std::min<uint64_t>(n, avail);
    bool ok = k == 0 || ReadEntryAt(f.e, f.pos, buf, k);
    if (ok) f.pos += k;
    if (got) *got = ok ? k : 0;
    if (!ok) SetLastError(ERROR_READ_FAULT);
    return ok;
}
bool VfsReadAt(HANDLE h, uint64_t off, void* buf, DWORD n, DWORD* got) {
    std::lock_guard<std::recursive_mutex> lk(g_mx);
    auto it = g_files.find(h);
    if (it == g_files.end()) return false;
    VFile& f = it->second;
    const Entry* e = f.e;
    uint64_t avail = off < e->size ? e->size - off : 0;
    DWORD k = (DWORD)std::min<uint64_t>(n, avail);
    bool ok = k == 0 || ReadEntryAt(e, off, buf, k);
    // A real handle opened without FILE_FLAG_OVERLAPPED updates its file pointer on an overlapped-style
    // read to offset+bytes (tested on Windows). The engine mixes positional reads with sequential ones.
    if (ok) f.pos = off + k;
    if (got) *got = ok ? k : 0;
    if (!ok) SetLastError(ERROR_READ_FAULT);
    return ok;
}
bool VfsSeek(HANDLE h, int64_t dist, DWORD method, int64_t* newPos) {
    std::lock_guard<std::recursive_mutex> lk(g_mx);
    auto it = g_files.find(h);
    if (it == g_files.end()) return false;
    VFile& f = it->second;
    int64_t base = method == FILE_BEGIN ? 0 : method == FILE_CURRENT ? (int64_t)f.pos : (int64_t)f.e->size;
    int64_t np = base + dist;
    if (np < 0) { SetLastError(ERROR_NEGATIVE_SEEK); return false; }
    f.pos = (uint64_t)np;
    if (newPos) *newPos = np;
    return true;
}
bool VfsSize(HANDLE h, uint64_t* size) {
    std::lock_guard<std::recursive_mutex> lk(g_mx);
    auto it = g_files.find(h);
    if (it == g_files.end()) return false;
    *size = it->second.e->size;
    return true;
}
bool VfsInfo(HANDLE h, BY_HANDLE_FILE_INFORMATION* info) {
    std::lock_guard<std::recursive_mutex> lk(g_mx);
    auto it = g_files.find(h);
    if (it == g_files.end()) return false;
    memset(info, 0, sizeof *info);
    info->dwFileAttributes = FILE_ATTRIBUTE_NORMAL | FILE_ATTRIBUTE_ARCHIVE;
    info->nFileSizeHigh = (DWORD)(it->second.e->size >> 32);
    info->nFileSizeLow = (DWORD)it->second.e->size;
    info->nNumberOfLinks = 1;
    info->nFileIndexHigh = 0x4C34;
    info->nFileIndexLow = (DWORD)(uintptr_t)it->second.e;
    return true;
}
bool VfsClose(HANDLE h) {
    if (!g_active) return false;
    std::lock_guard<std::recursive_mutex> lk(g_mx);
    if (g_files.erase(h)) { pCloseHandle(h); return true; }
    if (g_finds.erase(h)) { pCloseHandle(h); return true; }
    if (g_maps.erase(h)) { pCloseHandle(h); return true; }
    return false;
}
bool VfsCreateMapping(HANDLE hFile, HANDLE* outMap) {
    std::lock_guard<std::recursive_mutex> lk(g_mx);
    auto it = g_files.find(hFile);
    if (it == g_files.end()) return false;
    HANDLE m = MakeFakeHandle();
    if (m == INVALID_HANDLE_VALUE) return false;
    g_maps[m] = VMap{it->second.e, it->second.e->size};
    *outMap = m;
    return true;
}
bool VfsMapView(HANDLE hMap, uint64_t off, uint64_t bytes, void** outPtr) {
    std::lock_guard<std::recursive_mutex> lk(g_mx);
    auto it = g_maps.find(hMap);
    if (it == g_maps.end()) return false;
    VMap& m = it->second;
    if (off > m.size) { SetLastError(ERROR_INVALID_PARAMETER); return false; }
    uint64_t avail = m.size - off;
    uint64_t n = (bytes == 0 || bytes > avail) ? avail : bytes;
    // Direct zero-copy view when the requested range lies inside one .bin part (every vanilla file does).
    int bi = FindBin(m.e);
    if (bi >= 0 && n > 0) {
        Bin& b = g_bins[bi];
        uint64_t binOff = sizeof(L4D2RepackBinHeader) + (m.e->off - b.start + off);
        uint64_t aligned = binOff & ~(uint64_t)(64 * 1024 - 1);
        uint64_t delta = binOff - aligned;
        SIZE_T viewLen = (SIZE_T)(delta + n);
        // CreateFileMapping's last two size arguments are the maximum size (0 = whole file); the offset
        // goes to MapViewOfFile (must be 64 KiB aligned).
        HANDLE rm = pCreateFileMappingW(b.h, nullptr, PAGE_READONLY, 0, 0, nullptr);
        if (rm) {
            void* base = pMapViewOfFile(rm, FILE_MAP_READ, (DWORD)(aligned >> 32), (DWORD)(aligned & 0xFFFFFFFF), viewLen);
            if (base) {
                void* ptr = (uint8_t*)base + delta;
                g_views[ptr] = VView{true, base, rm, ptr};
                *outPtr = ptr;
                return true;
            }
            pCloseHandle(rm);
        }
    }
    // Fallback: copy the requested range once into our own memory.
    size_t alloc = (size_t)(n ? n : 1);
    void* p = VirtualAlloc(nullptr, alloc, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!p) { LogW(L"VirtualAlloc %llu failed", n); return false; }
    if (n && !ReadEntryAt(m.e, off, p, (size_t)n)) { VirtualFree(p, 0, MEM_RELEASE); return false; }
    g_views[p] = VView{false, p, nullptr, p};
    *outPtr = p;
    return true;
}
bool VfsUnmapView(void* ptr) {
    if (!g_active) return false;
    std::lock_guard<std::recursive_mutex> lk(g_mx);
    auto it = g_views.find(ptr);
    if (it == g_views.end()) return false;
    VView& v = it->second;
    if (v.direct) {
        pUnmapViewOfFile(v.base);
        if (v.map) pCloseHandle(v.map);
    } else {
        VirtualFree(v.base, 0, MEM_RELEASE);
    }
    g_views.erase(it);
    return true;
}

bool VfsFindFirst(const wchar_t* pattern, WIN32_FIND_DATAW* out, HANDLE* outHandle) {
    if (!g_active) return false;
    std::wstring full = FullPath(pattern);
    std::wstring low = Lower(full);
    if (low.size() <= g_rootLen || low[g_rootLen] != L'\\' || !StartsWithI(low, g_root)) {
        // A pattern on the root itself (e.g. "<root>\*") is handled as dir = root, pat = "*".
        if (!(low.size() == g_rootLen + 2 && StartsWithI(low, g_root) && low[g_rootLen] == L'\\' && low.back() == L'*')) return false;
    }
    size_t sl = full.find_last_of(L'\\');
    if (sl == std::wstring::npos) return false;
    std::wstring dirFull = full.substr(0, sl);
    std::wstring pat = full.substr(sl + 1);
    std::wstring relDir;
    if (!UnderRoot(dirFull.c_str(), relDir)) return false;
    bool dirOk = relDir.empty() || g_dirs.count(relDir) != 0;
    std::wstring overlayDir = g_overlay.empty() ? L"" : g_overlay + L"\\" + relDir;
    if (!dirOk && !PhysExists(dirFull) && (overlayDir.empty() || !PhysExists(overlayDir))) return false;

    std::lock_guard<std::recursive_mutex> lk(g_mx);
    std::vector<WIN32_FIND_DATAW> items;
    std::unordered_map<std::wstring, size_t> idx;
    auto addItem = [&](const WIN32_FIND_DATAW& f2, bool overwrite) {
        std::wstring key = Lower(f2.cFileName);
        auto it = idx.find(key);
        if (it != idx.end()) {
            if (overwrite) items[it->second] = f2;
            return;
        }
        bool matched = false;
        WildMatch(pat.c_str(), f2.cFileName, &matched);
        if (!matched) return;
        idx[key] = items.size();
        items.push_back(f2);
    };
    // 1. virtual entries and directories
    {
        std::wstring prefix = relDir.empty() ? L"" : relDir + L"\\";
        for (const auto& d2 : g_dirs) {
            if (d2.size() <= prefix.size() || !StartsWithI(d2, prefix)) continue;
            std::wstring rest = d2.substr(prefix.size());
            if (rest.find(L'\\') != std::wstring::npos) continue;
            WIN32_FIND_DATAW f2{};
            f2.dwFileAttributes = FILE_ATTRIBUTE_DIRECTORY;
            wcsncpy_s(f2.cFileName, rest.c_str(), _TRUNCATE);
            addItem(f2, false);
        }
        for (const auto& kv : g_fileMap) {
            const Entry& e = g_entries[kv.second];
            if (e.lower.size() <= prefix.size() || !StartsWithI(e.lower, prefix)) continue;
            std::wstring restLow = e.lower.substr(prefix.size());
            if (restLow.find(L'\\') != std::wstring::npos) continue;
            size_t last = e.path.find_last_of(L'\\');
            std::wstring name = last == std::wstring::npos ? e.path : e.path.substr(last + 1);
            WIN32_FIND_DATAW f2{};
            f2.dwFileAttributes = FILE_ATTRIBUTE_NORMAL | FILE_ATTRIBUTE_ARCHIVE;
            f2.nFileSizeHigh = (DWORD)(e.size >> 32);
            f2.nFileSizeLow = (DWORD)e.size;
            wcsncpy_s(f2.cFileName, name.c_str(), _TRUNCATE);
            addItem(f2, false);
        }
    }
    // 2. physical loader directory (real files win over virtual entries of the same name)
    auto scanDir = [&](const std::wstring& dir, bool overwrite) {
        if (dir.empty()) return;
        WIN32_FIND_DATAW fd{};
        HANDLE h = pFindFirstFileW((dir + L"\\*").c_str(), &fd);
        if (h == INVALID_HANDLE_VALUE) return;
        do {
            if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
            addItem(fd, overwrite);
        } while (pFindNextFileW(h, &fd));
        pFindClose(h);
    };
    scanDir(dirFull, true);
    // 3. overlay directory (state copies win over both)
    if (!g_overlay.empty() && _wcsnicmp(dirFull.c_str(), g_overlay.c_str(), g_overlayLen) != 0) scanDir(overlayDir, true);

    if (items.empty()) { SetLastError(ERROR_FILE_NOT_FOUND); return false; }
    HANDLE h = MakeFakeHandle();
    if (h == INVALID_HANDLE_VALUE) return false;
    VFind vf;
    vf.items = std::move(items);
    vf.idx = 0;
    *out = vf.items[0];
    g_finds[h] = std::move(vf);
    *outHandle = h;
    return true;
}
bool VfsFindNext(HANDLE h, WIN32_FIND_DATAW* out) {
    std::lock_guard<std::recursive_mutex> lk(g_mx);
    auto it = g_finds.find(h);
    if (it == g_finds.end()) return false;
    if (++it->second.idx >= it->second.items.size()) { SetLastError(ERROR_NO_MORE_FILES); return false; }
    *out = it->second.items[it->second.idx];
    return true;
}
bool VfsIsMapHandle(HANDLE h) {
    if (!g_active) return false;
    std::lock_guard<std::recursive_mutex> lk(g_mx);
    return g_maps.count(h) != 0;
}
bool VfsIsFindHandle(HANDLE h) {
    if (!g_active) return false;
    std::lock_guard<std::recursive_mutex> lk(g_mx);
    return g_finds.count(h) != 0;
}
bool VfsFindClose(HANDLE h) {
    if (!g_active) return false;
    std::lock_guard<std::recursive_mutex> lk(g_mx);
    auto it = g_finds.find(h);
    if (it == g_finds.end()) return false;
    pCloseHandle(h);
    g_finds.erase(it);
    return true;
}

} // namespace l4d2vfs
