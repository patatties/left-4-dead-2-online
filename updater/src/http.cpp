#include "internal.h"
#include <winhttp.h>
#include <memory>
#include <thread>
#include <mutex>
#include <condition_variable>
#include <chrono>

#pragma comment(lib, "winhttp.lib")

namespace upd {
namespace {

struct Handle {
    HINTERNET h = nullptr;
    ~Handle() { if (h) WinHttpCloseHandle(h); }
};

std::wstring header(HINTERNET req, DWORD id, const wchar_t *name = WINHTTP_HEADER_NAME_BY_INDEX) {
    DWORD bytes = 0;
    WinHttpQueryHeaders(req, id, name, nullptr, &bytes, nullptr);
    if (GetLastError() != ERROR_INSUFFICIENT_BUFFER || !bytes) return L"";
    std::wstring v(bytes / sizeof(wchar_t) + 1, 0);
    if (!WinHttpQueryHeaders(req, id, name, &v[0], &bytes, nullptr)) return L"";
    v.resize(wcslen(v.c_str()));
    return v;
}

// One request, no redirects followed.
HttpResult do_one(const std::wstring &url, int timeout_ms, size_t max_bytes, const std::wstring *file, bool allow_http) {
    HttpResult r;
    URL_COMPONENTS uc = {};
    uc.dwStructSize = sizeof uc;
    wchar_t host[256] = {}, path[8192] = {};
    uc.lpszHostName = host; uc.dwHostNameLength = 255;
    uc.lpszUrlPath = path; uc.dwUrlPathLength = 8191;
    uc.dwSchemeLength = (DWORD)-1;
    if (!WinHttpCrackUrl(url.c_str(), 0, 0, &uc)) { r.error = "bad url"; r.werr = GetLastError(); return r; }
    bool https = uc.nScheme == INTERNET_SCHEME_HTTPS;
    if (!https && !(allow_http && uc.nScheme == INTERNET_SCHEME_HTTP)) { r.error = "refusing non-https url"; return r; }
    std::wstring pathAndExtra = path;
    if (uc.dwExtraInfoLength) pathAndExtra += std::wstring(uc.lpszExtraInfo, uc.dwExtraInfoLength);

    Handle ses, con, req;
    ses.h = WinHttpOpen(L"left-4-dead-2-online-updater/1", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, nullptr, nullptr, 0);
    if (!ses.h) { r.werr = GetLastError(); r.error = "WinHttpOpen"; return r; }
    WinHttpSetTimeouts(ses.h, timeout_ms, timeout_ms, timeout_ms, timeout_ms);
    DWORD protocols = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2 | 0x2000 /* TLS1.3 */;
    WinHttpSetOption(ses.h, WINHTTP_OPTION_SECURE_PROTOCOLS, &protocols, sizeof protocols);
    con.h = WinHttpConnect(ses.h, host, uc.nPort, 0);
    if (!con.h) { r.werr = GetLastError(); r.error = "connect"; return r; }
    req.h = WinHttpOpenRequest(con.h, L"GET", pathAndExtra.c_str(), nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                               https ? WINHTTP_FLAG_SECURE : 0);
    if (!req.h) { r.werr = GetLastError(); r.error = "open request"; return r; }
    // redirects are followed in do_get, so that every hop is checked
    DWORD policy = WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
    WinHttpSetOption(req.h, WINHTTP_OPTION_REDIRECT_POLICY, &policy, sizeof policy);
    bool api = url.find(L"/repos/") != std::wstring::npos;
    const wchar_t *hdr = api ? L"Accept: application/vnd.github+json\r\nX-GitHub-Api-Version: 2022-11-28\r\n" : L"Accept: */*\r\n";
    if (!WinHttpSendRequest(req.h, hdr, (DWORD)-1L, nullptr, 0, 0, 0) || !WinHttpReceiveResponse(req.h, nullptr)) {
        r.werr = GetLastError();
        r.timed_out = r.werr == ERROR_WINHTTP_TIMEOUT;
        r.error = "request failed";
        return r;
    }
    DWORD status = 0, sz = sizeof status;
    WinHttpQueryHeaders(req.h, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, nullptr, &status, &sz, nullptr);
    r.status = (int)status;
    r.transport_ok = true;
    if (status >= 300 && status < 400) {
        std::wstring loc = header(req.h, WINHTTP_QUERY_LOCATION);
        if (!loc.empty() && loc[0] == L'/' && loc.compare(0, 2, L"//") != 0)   // relative to this host
            loc = (https ? L"https://" : L"http://") + std::wstring(host) + L":" + std::to_wstring(uc.nPort) + loc;
        r.location = narrow(loc);
    }
    if (status == 403 || status == 429) {
        std::wstring left = header(req.h, WINHTTP_QUERY_CUSTOM, L"X-RateLimit-Remaining"), reset = header(req.h, WINHTTP_QUERY_CUSTOM, L"X-RateLimit-Reset");
        if (!left.empty()) r.ratelimit_remaining = _wtoi(left.c_str());
        if (!reset.empty()) r.ratelimit_reset = _wtoi64(reset.c_str());
    }
    if (status != 200) return r;

    HANDLE f = INVALID_HANDLE_VALUE;
    if (file) {
        f = CreateFileW(file->c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (f == INVALID_HANDLE_VALUE) { r.transport_ok = false; r.werr = GetLastError(); r.error = "cannot create file"; return r; }
    }
    std::vector<char> buf(1 << 16);
    size_t total = 0;
    for (;;) {
        DWORD got = 0;
        if (!WinHttpReadData(req.h, buf.data(), (DWORD)buf.size(), &got)) {
            r.transport_ok = false; r.werr = GetLastError(); r.timed_out = r.werr == ERROR_WINHTTP_TIMEOUT; r.error = "read failed";
            break;
        }
        if (!got) break;
        total += got;
        if (total > max_bytes) { r.transport_ok = false; r.error = "response too large"; break; }
        if (file) { DWORD w; if (!WriteFile(f, buf.data(), got, &w, nullptr) || w != got) { r.transport_ok = false; r.error = "write failed"; break; } }
        else r.body.append(buf.data(), got);
    }
    if (f != INVALID_HANDLE_VALUE) CloseHandle(f);
    if (file && !r.transport_ok) DeleteFileW(file->c_str());
    return r;
}

// GitHub asset downloads redirect to a CDN. Every hop must pass url_allowed (https, GitHub hosts).
HttpResult do_get(std::wstring url, int timeout_ms, size_t max_bytes, const std::wstring *file, bool allow_http, bool follow) {
    for (int hop = 0;; hop++) {
        HttpResult r;
        if (!url_allowed(narrow(url), allow_http)) { r.error = "refusing url (not https on a GitHub host): " + narrow(url).substr(0, 200); return r; }
        r = do_one(url, timeout_ms, max_bytes, file, allow_http);
        if (!follow || !r.transport_ok || r.location.empty() || r.status == 304) return r;
        if (hop == 5) { r.transport_ok = false; r.error = "too many redirects"; return r; }
        url = widen(r.location);
    }
}

std::string host_of(const std::string &url) {
    size_t s = url.find("://");
    if (s == std::string::npos) return "";
    s += 3;
    size_t e = url.find_first_of("/:?#", s);
    return lower(url.substr(s, e == std::string::npos ? std::string::npos : e - s));
}
bool ends_with(const std::string &s, const std::string &x) { return s.size() >= x.size() && s.compare(s.size() - x.size(), x.size(), x) == 0; }

struct Shared {
    std::mutex m; std::condition_variable cv; bool done = false; HttpResult res;
};
} // namespace

bool url_allowed(const std::string &url, bool allow_http) {
    size_t a = url.find("://");
    if (a == std::string::npos) return false;
    std::string authority = url.substr(a + 3, url.find_first_of("/?#", a + 3) - (a + 3));
    if (authority.find_first_of("@\\") != std::string::npos) return false;   // user info could hide the real host
    if (allow_http) return url.compare(0, 7, "http://") == 0 || url.compare(0, 8, "https://") == 0;
    if (url.compare(0, 8, "https://") != 0) return false;
    std::string h = host_of(url);
    return h == "github.com" || ends_with(h, ".github.com") || ends_with(h, ".githubusercontent.com");
}

HttpResult http_get_string(const std::wstring &url, int timeout_ms, size_t max_bytes, int hard_deadline_ms, bool allow_http, bool follow) {
    if (hard_deadline_ms <= 0) return do_get(url, timeout_ms, max_bytes, nullptr, allow_http, follow);
    auto sh = std::make_shared<Shared>();
    std::thread([=] {
        HttpResult r = do_get(url, timeout_ms, max_bytes, nullptr, allow_http, follow);
        std::lock_guard<std::mutex> lk(sh->m);
        sh->res = std::move(r); sh->done = true; sh->cv.notify_all();
    }).detach();
    std::unique_lock<std::mutex> lk(sh->m);
    if (!sh->cv.wait_for(lk, std::chrono::milliseconds(hard_deadline_ms), [&] { return sh->done; })) {
        HttpResult r; r.timed_out = true; r.error = "hard deadline exceeded";
        return r;
    }
    return sh->res;
}

HttpResult http_get_file(const std::wstring &url, const std::wstring &destFile, int timeout_ms, uint64_t max_bytes, bool allow_http) {
    return do_get(url, timeout_ms, (size_t)max_bytes, &destFile, allow_http, true);
}

} // namespace upd
