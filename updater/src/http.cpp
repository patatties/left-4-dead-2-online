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

HttpResult do_get(const std::wstring &url, int timeout_ms, size_t max_bytes, const std::wstring *file, bool allow_http) {
    HttpResult r;
    URL_COMPONENTS uc = {};
    uc.dwStructSize = sizeof uc;
    wchar_t host[256] = {}, path[2048] = {};
    uc.lpszHostName = host; uc.dwHostNameLength = 255;
    uc.lpszUrlPath = path; uc.dwUrlPathLength = 2047;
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
    // follow redirects (GitHub asset downloads redirect to a CDN), but never https -> http
    DWORD policy = WINHTTP_OPTION_REDIRECT_POLICY_DISALLOW_HTTPS_TO_HTTP;
    WinHttpSetOption(req.h, WINHTTP_OPTION_REDIRECT_POLICY, &policy, sizeof policy);
    const wchar_t *hdr = L"Accept: application/vnd.github+json, application/octet-stream\r\nX-GitHub-Api-Version: 2022-11-28\r\n";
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

struct Shared {
    std::mutex m; std::condition_variable cv; bool done = false; HttpResult res;
};
} // namespace

HttpResult http_get_string(const std::wstring &url, int timeout_ms, size_t max_bytes, int hard_deadline_ms, bool allow_http) {
    if (hard_deadline_ms <= 0) return do_get(url, timeout_ms, max_bytes, nullptr, allow_http);
    auto sh = std::make_shared<Shared>();
    std::thread([=] {
        HttpResult r = do_get(url, timeout_ms, max_bytes, nullptr, allow_http);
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
    return do_get(url, timeout_ms, (size_t)max_bytes, &destFile, allow_http);
}

} // namespace upd
