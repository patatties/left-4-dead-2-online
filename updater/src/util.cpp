#include "internal.h"
#include <bcrypt.h>
#include <shlobj.h>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <algorithm>
#include <mutex>

#pragma comment(lib, "bcrypt.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "ole32.lib")

namespace upd {

std::wstring widen(const std::string &s) {
    if (s.empty()) return L"";
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    std::wstring w(n, 0);
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), &w[0], n);
    return w;
}
std::string narrow(const std::wstring &s) {
    if (s.empty()) return "";
    int n = WideCharToMultiByte(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0, nullptr, nullptr);
    std::string o(n, 0);
    WideCharToMultiByte(CP_UTF8, 0, s.data(), (int)s.size(), &o[0], n, nullptr, nullptr);
    return o;
}
std::string lower(std::string s) {
    for (auto &c : s) if (c >= 'A' && c <= 'Z') c = (char)(c + 32);
    return s;
}
std::wstring lowerw(std::wstring s) {
    for (auto &c : s) if (c >= L'A' && c <= L'Z') c = (wchar_t)(c + 32);
    return s;
}

// ---------------- semver ----------------
static bool all_digits(const std::string &s) {
    if (s.empty()) return false;
    for (char c : s) if (c < '0' || c > '9') return false;
    return true;
}
SemVer parse_semver(const std::string &in) {
    SemVer v;
    std::string s = in;
    while (!s.empty() && (s.back() == ' ' || s.back() == '\r' || s.back() == '\n')) s.pop_back();
    size_t st = 0;
    while (st < s.size() && s[st] == ' ') st++;
    s = s.substr(st);
    if (!s.empty() && (s[0] == 'v' || s[0] == 'V')) s = s.substr(1);
    size_t plus = s.find('+');
    if (plus != std::string::npos) s = s.substr(0, plus);
    std::string pre;
    size_t dash = s.find('-');
    if (dash != std::string::npos) { pre = s.substr(dash + 1); s = s.substr(0, dash); if (pre.empty()) return v; }
    long long nums[3];
    size_t pos = 0;
    for (int i = 0; i < 3; i++) {
        size_t dot = s.find('.', pos);
        std::string part = s.substr(pos, dot == std::string::npos ? std::string::npos : dot - pos);
        if (!all_digits(part) || part.size() > 9) return v;
        nums[i] = std::stoll(part);
        if (i < 2) { if (dot == std::string::npos) return v; pos = dot + 1; }
        else if (dot != std::string::npos) return v;
    }
    v.major = nums[0]; v.minor = nums[1]; v.patch = nums[2];
    if (!pre.empty()) {
        size_t p = 0;
        while (true) {
            size_t d = pre.find('.', p);
            std::string id = pre.substr(p, d == std::string::npos ? std::string::npos : d - p);
            if (id.empty()) return SemVer();
            v.pre.push_back(id);
            if (d == std::string::npos) break;
            p = d + 1;
        }
    }
    v.valid = true;
    return v;
}
int compare_semver(const SemVer &a, const SemVer &b) {
    if (a.major != b.major) return a.major < b.major ? -1 : 1;
    if (a.minor != b.minor) return a.minor < b.minor ? -1 : 1;
    if (a.patch != b.patch) return a.patch < b.patch ? -1 : 1;
    if (a.pre.empty() && b.pre.empty()) return 0;
    if (a.pre.empty()) return 1;  // release > prerelease
    if (b.pre.empty()) return -1;
    size_t n = std::min(a.pre.size(), b.pre.size());
    for (size_t i = 0; i < n; i++) {
        bool an = all_digits(a.pre[i]), bn = all_digits(b.pre[i]);
        if (an && bn) {
            long long x = std::stoll(a.pre[i]), y = std::stoll(b.pre[i]);
            if (x != y) return x < y ? -1 : 1;
        } else if (an != bn) {
            return an ? -1 : 1;
        } else if (a.pre[i] != b.pre[i]) {
            return a.pre[i] < b.pre[i] ? -1 : 1;
        }
    }
    if (a.pre.size() != b.pre.size()) return a.pre.size() < b.pre.size() ? -1 : 1;
    return 0;
}
std::string semver_string(const SemVer &v) {
    std::string s = std::to_string(v.major) + "." + std::to_string(v.minor) + "." + std::to_string(v.patch);
    for (size_t i = 0; i < v.pre.size(); i++) s += (i ? "." : "-") + v.pre[i];
    return s;
}

// ---------------- hashes ----------------
static std::string hexof(const uint8_t *d, size_t n) {
    static const char *h = "0123456789abcdef";
    std::string s;
    for (size_t i = 0; i < n; i++) { s += h[d[i] >> 4]; s += h[d[i] & 15]; }
    return s;
}
bool sha256_buf(const void *data, size_t n, std::string &hex) {
    BCRYPT_ALG_HANDLE alg = nullptr;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) < 0) return false;
    uint8_t out[32];
    NTSTATUS st = BCryptHash(alg, nullptr, 0, (PUCHAR)data, (ULONG)n, out, 32);
    BCryptCloseAlgorithmProvider(alg, 0);
    if (st < 0) return false;
    hex = hexof(out, 32);
    return true;
}
bool sha256_file(const std::wstring &path, std::string &hex) {
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                           FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_HASH_HANDLE h = nullptr;
    bool ok = false;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) >= 0 &&
        BCryptCreateHash(alg, &h, nullptr, 0, nullptr, 0, 0) >= 0) {
        std::vector<uint8_t> buf(1 << 20);
        ok = true;
        for (;;) {
            DWORD got = 0;
            if (!ReadFile(f, buf.data(), (DWORD)buf.size(), &got, nullptr)) { ok = false; break; }
            if (got == 0) break;
            if (BCryptHashData(h, buf.data(), got, 0) < 0) { ok = false; break; }
        }
        uint8_t out[32];
        if (ok && BCryptFinishHash(h, out, 32, 0) >= 0) hex = hexof(out, 32); else ok = false;
    }
    if (h) BCryptDestroyHash(h);
    if (alg) BCryptCloseAlgorithmProvider(alg, 0);
    CloseHandle(f);
    return ok;
}
uint32_t crc32_buf(const uint8_t *p, size_t n, uint32_t crc) {
    static uint32_t table[256];
    static bool init = false;
    if (!init) {
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t c = i;
            for (int k = 0; k < 8; k++) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            table[i] = c;
        }
        init = true; // benign race: identical values
    }
    crc = ~crc;
    for (size_t i = 0; i < n; i++) crc = table[(crc ^ p[i]) & 0xFF] ^ (crc >> 8);
    return ~crc;
}
std::map<std::string, std::string> parse_checksums(const std::string &text) {
    std::map<std::string, std::string> m;
    size_t pos = 0;
    while (pos < text.size()) {
        size_t e = text.find('\n', pos);
        std::string line = text.substr(pos, e == std::string::npos ? std::string::npos : e - pos);
        pos = e == std::string::npos ? text.size() : e + 1;
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
        if (line.size() < 66) continue;
        std::string hex = line.substr(0, 64);
        bool ok = true;
        for (char c : hex) if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'))) ok = false;
        if (!ok || (line[64] != ' ' && line[64] != '\t')) continue;
        size_t i = 64;
        while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) i++;
        if (i < line.size() && line[i] == '*') i++;
        std::string name = line.substr(i);
        if (name.empty()) continue;
        m[name] = lower(hex);
    }
    return m;
}

// ---------------- fs ----------------
bool file_exists(const std::wstring &p) {
    DWORD a = GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}
bool dir_exists(const std::wstring &p) {
    DWORD a = GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
}
bool read_file(const std::wstring &p, std::string &out, size_t max) {
    HANDLE f = CreateFileW(p.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER sz;
    if (!GetFileSizeEx(f, &sz) || (uint64_t)sz.QuadPart > max) { CloseHandle(f); return false; }
    out.resize((size_t)sz.QuadPart);
    size_t done = 0;
    while (done < out.size()) {
        DWORD got = 0;
        if (!ReadFile(f, &out[done], (DWORD)std::min<size_t>(out.size() - done, 1u << 24), &got, nullptr) || !got) break;
        done += got;
    }
    CloseHandle(f);
    out.resize(done);
    return true;
}
bool write_file(const std::wstring &p, const void *data, size_t n) {
    HANDLE f = CreateFileW(p.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    const char *c = (const char *)data;
    size_t done = 0;
    bool ok = true;
    while (done < n) {
        DWORD w = 0;
        if (!WriteFile(f, c + done, (DWORD)std::min<size_t>(n - done, 1u << 24), &w, nullptr) || !w) { ok = false; break; }
        done += w;
    }
    CloseHandle(f);
    return ok;
}
std::wstring join(const std::wstring &a, const std::wstring &b) {
    if (a.empty()) return b;
    wchar_t c = a.back();
    return (c == L'\\' || c == L'/') ? a + b : a + L"\\" + b;
}
std::wstring parent_dir(const std::wstring &p) {
    std::wstring s = p;
    while (s.size() > 3 && (s.back() == L'\\' || s.back() == L'/')) s.pop_back();
    size_t i = s.find_last_of(L"\\/");
    if (i == std::wstring::npos) return L"";
    if (i == 2 && s[1] == L':') return s.substr(0, 3);
    return s.substr(0, i);
}
bool mkdirs(const std::wstring &p) {
    if (p.empty() || dir_exists(p)) return true;
    std::wstring par = parent_dir(p);
    if (!par.empty() && par != p && !dir_exists(par)) if (!mkdirs(par)) return false;
    if (CreateDirectoryW(p.c_str(), nullptr)) return true;
    return GetLastError() == ERROR_ALREADY_EXISTS;
}
void remove_tree(const std::wstring &p) {
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(join(p, L"*").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            std::wstring n = fd.cFileName;
            if (n == L"." || n == L"..") continue;
            std::wstring full = join(p, n);
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                if (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) RemoveDirectoryW(full.c_str());
                else remove_tree(full);
            } else {
                SetFileAttributesW(full.c_str(), FILE_ATTRIBUTE_NORMAL);
                DeleteFileW(full.c_str());
            }
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    RemoveDirectoryW(p.c_str());
}
static bool transient(DWORD e) {
    return e == ERROR_ACCESS_DENIED || e == ERROR_SHARING_VIOLATION || e == ERROR_LOCK_VIOLATION || e == ERROR_USER_MAPPED_FILE;
}
bool move_retry(const std::wstring &from, const std::wstring &to, DWORD flags, int max_ms) {
    ULONGLONG end = GetTickCount64() + (max_ms > 0 ? max_ms : 0);
    for (DWORD wait = 25;; wait = std::min<DWORD>(wait * 2, 200)) {
        if (MoveFileExW(from.c_str(), to.c_str(), flags)) return true;
        DWORD e = GetLastError();
        if (!transient(e) || GetTickCount64() >= end) { SetLastError(e); return false; }
        Sleep(wait);
    }
}
bool commit_dir(const std::wstring &from, const std::wstring &dst, const std::function<bool(const std::wstring &)> &usable,
                int max_ms, std::string &err) {
    const ULONGLONG t0 = GetTickCount64(), end = t0 + (max_ms > 0 ? max_ms : 0);
    DWORD e = 0;
    err.clear();
    for (DWORD wait = 25;; wait = std::min<DWORD>(wait * 2, 200)) {
        if (dir_exists(dst)) {
            if (usable(dst)) { remove_tree(from); return true; }
            remove_tree(dst);
        } else if (file_exists(dst)) {
            SetFileAttributesW(dst.c_str(), FILE_ATTRIBUTE_NORMAL);
            DeleteFileW(dst.c_str());
        }
        if (MoveFileExW(from.c_str(), dst.c_str(), 0)) {
            if (e) err = "moved after " + std::to_string(GetTickCount64() - t0) + " ms, held at first: error " + std::to_string(e);
            return true;
        }
        e = GetLastError();
        bool again = transient(e) || e == ERROR_ALREADY_EXISTS || e == ERROR_FILE_EXISTS || e == ERROR_DIR_NOT_EMPTY;
        if (!again || GetTickCount64() >= end) break;
        Sleep(wait);
    }
    err = "error " + std::to_string(e) + (dir_exists(dst) ? ", the target folder exists and cannot be removed" : "");
    return false;
}
std::wstring documents_dir() {
    PWSTR path = nullptr;
    std::wstring r;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Documents, KF_FLAG_DEFAULT, nullptr, &path)) && path) r = path;
    if (path) CoTaskMemFree(path);
    return r;
}

// ---------------- log ----------------
static std::mutex g_logMutex;
static HANDLE g_log = INVALID_HANDLE_VALUE;
void log_open(const std::wstring &dir) {
    std::lock_guard<std::mutex> lk(g_logMutex);
    if (g_log != INVALID_HANDLE_VALUE) return;
    if (!mkdirs(dir)) return;
    std::wstring p = join(dir, L"updater.log");
    WIN32_FILE_ATTRIBUTE_DATA fa;
    if (GetFileAttributesExW(p.c_str(), GetFileExInfoStandard, &fa) && fa.nFileSizeLow > (512u << 10) && !fa.nFileSizeHigh) {
        std::wstring old = p + L".1";
        MoveFileExW(p.c_str(), old.c_str(), MOVEFILE_REPLACE_EXISTING);
    }
    g_log = CreateFileW(p.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                        OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
}
void log_close() {
    std::lock_guard<std::mutex> lk(g_logMutex);
    if (g_log != INVALID_HANDLE_VALUE) CloseHandle(g_log);
    g_log = INVALID_HANDLE_VALUE;
}
void log_line(const std::string &msg) {
    std::lock_guard<std::mutex> lk(g_logMutex);
    if (g_log == INVALID_HANDLE_VALUE) return;
    SYSTEMTIME t;
    GetLocalTime(&t);
    char head[64];
    snprintf(head, sizeof head, "%04d-%02d-%02d %02d:%02d:%02d [updater] ", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
    std::string l = std::string(head) + msg + "\r\n";
    DWORD w;
    WriteFile(g_log, l.data(), (DWORD)l.size(), &w, nullptr);
}
void log_linef(const char *fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    log_line(buf);
}

} // namespace upd
