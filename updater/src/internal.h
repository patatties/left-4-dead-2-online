#pragma once
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <vector>
#include <utility>

namespace upd {

// ---- strings ----
std::wstring widen(const std::string &s);
std::string narrow(const std::wstring &s);
std::string lower(std::string s);
std::wstring lowerw(std::wstring s);

// ---- semver ----
struct SemVer {
    bool valid = false;
    long long major = 0, minor = 0, patch = 0;
    std::vector<std::string> pre; // prerelease identifiers
};
SemVer parse_semver(const std::string &s); // accepts leading 'v'; ignores +build
int compare_semver(const SemVer &a, const SemVer &b); // -1,0,1
std::string semver_string(const SemVer &v);

// ---- sha256 / crc32 ----
bool sha256_buf(const void *data, size_t n, std::string &hex);
bool sha256_file(const std::wstring &path, std::string &hex);
uint32_t crc32_buf(const uint8_t *p, size_t n, uint32_t crc = 0);
// sha256sum format: "<64 hex>  name" or "<hex> *name". Names are matched case-sensitively.
std::map<std::string, std::string> parse_checksums(const std::string &text);

// ---- json ----
struct Json {
    enum Type { Null, Bool, Num, Str, Arr, Obj } type = Null;
    bool b = false;
    double num = 0;
    std::string str;
    std::vector<Json> arr;
    std::vector<std::pair<std::string, Json>> obj;
    const Json *get(const char *key) const;
    std::string as_string() const { return type == Str ? str : std::string(); }
};
bool json_parse(const std::string &text, Json &out);

// ---- zip ----
struct ZipEntry {
    std::string name; // normalized, forward slashes
    bool is_dir = false;
    uint32_t crc = 0;
    uint64_t csize = 0, usize = 0;
    uint16_t method = 0;
    uint64_t local_offset = 0;
};
bool inflate_raw(const uint8_t *src, size_t srcn, std::vector<uint8_t> &out, size_t expected);
// Extracts everything to destDir. Rejects absolute paths, "..", drive letters, ADS, reserved names.
bool zip_extract(const std::wstring &zipPath, const std::wstring &destDir, std::vector<std::string> &files,
                 std::string &err);
// Safe relative path check used for zip entries (and tests). Returns normalized path or "".
std::string safe_rel_path(const std::string &name);

// ---- http ----
struct HttpResult {
    bool transport_ok = false; // got an HTTP response
    int status = 0;
    unsigned long werr = 0;
    bool timed_out = false;
    std::string error;
    std::string body; // for get_string
    std::string location;            // Location header of a redirect that was not followed (absolute url)
    int ratelimit_remaining = -1;    // X-RateLimit-Remaining, -1 = header absent
    long long ratelimit_reset = 0;   // X-RateLimit-Reset (unix time), 0 = header absent
};
// https to github.com / *.github.com / *.githubusercontent.com only (allow_http: any http(s) url, tests only).
// Checked for every hop of a redirect as well.
bool url_allowed(const std::string &url, bool allow_http);
// hard_deadline_ms > 0: the whole request is abandoned after that (worker thread), even if DNS hangs.
HttpResult http_get_string(const std::wstring &url, int timeout_ms, size_t max_bytes, int hard_deadline_ms,
                           bool allow_http, bool follow_redirects = true);
HttpResult http_get_file(const std::wstring &url, const std::wstring &destFile, int timeout_ms,
                         uint64_t max_bytes, bool allow_http);

// ---- fs / log / config ----
bool file_exists(const std::wstring &p);
bool dir_exists(const std::wstring &p);
bool read_file(const std::wstring &p, std::string &out, size_t max = 64u << 20);
bool write_file(const std::wstring &p, const void *data, size_t n);
bool mkdirs(const std::wstring &p);
void remove_tree(const std::wstring &p);
std::wstring join(const std::wstring &a, const std::wstring &b);
std::wstring parent_dir(const std::wstring &p);
std::wstring documents_dir(); // SHGetKnownFolderPath(FOLDERID_Documents)
// MoveFileExW that tries again for at most max_ms while the source or target is briefly held open by another
// program (virus scanner, folder sync, search index): those show up as access denied / sharing violation.
bool move_retry(const std::wstring &from, const std::wstring &to, DWORD flags, int max_ms = 1500);
// Renames a freshly unpacked folder to its final name, at most max_ms. If dst already exists it is kept when
// usable(dst) says so (another process was first) and replaced otherwise (left half-finished earlier).
// True: dst is usable now (err tells when it had to wait). False: from is still in place, err says why.
bool commit_dir(const std::wstring &from, const std::wstring &dst, const std::function<bool(const std::wstring &)> &usable,
                int max_ms, std::string &err);

void log_open(const std::wstring &logDir);
void log_close();
void log_line(const std::string &msg);
void log_linef(const char *fmt, ...);

} // namespace upd
