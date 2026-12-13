// Unit + integration tests for the updater. The GitHub API and the asset CDN are mocked by a local
// HTTP server on 127.0.0.1 (random port). Nothing touches the real network, the Steam folder or
// the user's real "My Games" folder: every test uses its own temp dir through options.data_dir.
#include "../include/l4d2_updater.h"
#include "../src/internal.h"
#include <winsock2.h>
#include <ws2tcpip.h>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <functional>
#include <mutex>
#include <thread>

using namespace upd;

static int g_fail = 0, g_checks = 0;
#define CHECK(c) do { g_checks++; if (!(c)) { g_fail++; printf("    FAIL %s:%d  %s\n", __FILE__, __LINE__, #c); } } while (0)

// ---------------------------------------------------------------- mock HTTP server
struct Route { int status = 200; std::string body; int delay_ms = 0; bool drop = false; };
struct Mock {
    SOCKET ls = INVALID_SOCKET;
    int port = 0;
    std::thread th;
    std::mutex m;
    std::map<std::string, Route> routes;
    std::map<std::string, int> hits;
    std::atomic<bool> stop{false};
    std::vector<std::thread> conns;

    bool start() {
        WSADATA w; WSAStartup(MAKEWORD(2, 2), &w);
        ls = socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in a = {}; a.sin_family = AF_INET; a.sin_addr.s_addr = htonl(INADDR_LOOPBACK); a.sin_port = 0;
        if (bind(ls, (sockaddr *)&a, sizeof a) != 0 || listen(ls, 16) != 0) return false;
        int l = sizeof a; getsockname(ls, (sockaddr *)&a, &l); port = ntohs(a.sin_port);
        th = std::thread([this] {
            while (!stop) {
                fd_set fs; FD_ZERO(&fs); FD_SET(ls, &fs);
                timeval tv = {0, 100000};
                if (select(0, &fs, nullptr, nullptr, &tv) <= 0) continue;
                SOCKET c = accept(ls, nullptr, nullptr);
                if (c == INVALID_SOCKET) continue;
                conns.emplace_back([this, c] { serve(c); });
            }
        });
        return true;
    }
    void serve(SOCKET c) {
        std::string req; char b[2048];
        while (req.find("\r\n\r\n") == std::string::npos) { int n = recv(c, b, sizeof b, 0); if (n <= 0) { closesocket(c); return; } req.append(b, n); }
        size_t s = req.find(' '), e = req.find(' ', s + 1);
        std::string path = req.substr(s + 1, e - s - 1);
        Route r; bool found = false;
        { std::lock_guard<std::mutex> lk(m); hits[path]++; auto it = routes.find(path); if (it != routes.end()) { r = it->second; found = true; } }
        if (!found) r.status = 404;
        for (int t = 0; t < r.delay_ms && !stop; t += 50) Sleep(50);
        if (r.drop) { closesocket(c); return; }
        std::string resp = "HTTP/1.1 " + std::to_string(r.status) + " X\r\nContent-Length: " + std::to_string(r.body.size()) + "\r\nConnection: close\r\n\r\n" + r.body;
        size_t off = 0;
        while (off < resp.size()) { int n = send(c, resp.data() + off, (int)(resp.size() - off), 0); if (n <= 0) break; off += n; }
        shutdown(c, SD_SEND);
        closesocket(c);
    }
    ~Mock() {
        stop = true;
        if (th.joinable()) th.join();
        for (auto &t : conns) t.join();
        if (ls != INVALID_SOCKET) closesocket(ls);
    }
    void set(const std::string &path, const std::string &body, int status = 200, int delay = 0, bool drop = false) {
        std::lock_guard<std::mutex> lk(m);
        Route r; r.status = status; r.body = body; r.delay_ms = delay; r.drop = drop; routes[path] = r;
    }
    int hit(const std::string &p) { std::lock_guard<std::mutex> lk(m); return hits.count(p) ? hits[p] : 0; }
    int total_hits() { std::lock_guard<std::mutex> lk(m); int n = 0; for (auto &h : hits) n += h.second; return n; }
    std::string base() { return "http://127.0.0.1:" + std::to_string(port); }
};

// ---------------------------------------------------------------- stored-zip writer
static std::string make_zip(const std::vector<std::pair<std::string, std::string>> &files) {
    std::string out, cd;
    auto w16 = [](std::string &s, unsigned v) { s += (char)(v & 255); s += (char)(v >> 8); };
    auto w32 = [](std::string &s, uint32_t v) { for (int i = 0; i < 4; i++) s += (char)((v >> (8 * i)) & 255); };
    for (auto &f : files) {
        uint32_t crc = crc32_buf((const uint8_t *)f.second.data(), f.second.size());
        uint32_t off = (uint32_t)out.size();
        w32(out, 0x04034b50); w16(out, 20); w16(out, 0); w16(out, 0); w16(out, 0); w16(out, 0x21);
        w32(out, crc); w32(out, (uint32_t)f.second.size()); w32(out, (uint32_t)f.second.size());
        w16(out, (unsigned)f.first.size()); w16(out, 0); out += f.first; out += f.second;
        w32(cd, 0x02014b50); w16(cd, 20); w16(cd, 20); w16(cd, 0); w16(cd, 0); w16(cd, 0); w16(cd, 0x21);
        w32(cd, crc); w32(cd, (uint32_t)f.second.size()); w32(cd, (uint32_t)f.second.size());
        w16(cd, (unsigned)f.first.size()); w16(cd, 0); w16(cd, 0); w16(cd, 0); w16(cd, 0); w32(cd, 0); w32(cd, off); cd += f.first;
    }
    uint32_t cdoff = (uint32_t)out.size();
    out += cd;
    w32(out, 0x06054b50); w16(out, 0); w16(out, 0); w16(out, (unsigned)files.size()); w16(out, (unsigned)files.size());
    w32(out, (uint32_t)cd.size()); w32(out, cdoff); w16(out, 0);
    return out;
}

// ---------------------------------------------------------------- scenario
static int g_sc = 0;
static std::wstring tmp_base() {
    wchar_t t[MAX_PATH]; GetTempPathW(MAX_PATH, t);
    return join(t, L"l4d2upd-test-" + std::to_wstring(GetCurrentProcessId()));
}
struct Scenario {
    Mock mock;
    std::wstring dir, root, exe, data;
    std::wstring cmd = L"left-4-dead-2.exe";
    std::string exeOld = "OLDEXE";
    Scenario() {
        dir = join(tmp_base(), L"s" + std::to_wstring(++g_sc));
        remove_tree(dir);
        root = join(dir, L"mod"); data = join(dir, L"data");
        exe = join(join(root, L"launcher"), L"left-4-dead-2.exe");
        mkdirs(parent_dir(exe));
        write_file(exe, exeOld.data(), exeOld.size());
        write_file(join(root, L"keep.txt"), "keep", 4);
        mock.start();
    }
    ~Scenario() { mock.stop = true; }
    L4d2UpdOptions opts(const wchar_t *cur = L"0.1.0") {
        L4d2UpdOptions o = {};
        o.size = sizeof o; o.current_version = cur; o.exe_path = exe.c_str(); o.install_root = root.c_str();
        o.command_line = cmd.c_str(); o.data_dir = data.c_str(); o.allow_http = 1; o.timeout_ms = 3000;
        apibase = widen(mock.base()); o.api_base = apibase.c_str();
        return o;
    }
    std::wstring apibase;
    // publish a release "tag" with a zip and (optionally corrupted/absent) checksums
    std::string zipbytes;
    void publish(const std::string &tag, std::vector<std::pair<std::string, std::string>> files = {}, bool good_sums = true,
                 bool with_sums = true, bool prerelease = false, bool extra_stub = false) {
        if (files.empty()) files = {{"display/new.txt", "NEW-" + tag}, {"launcher/left-4-dead-2.exe", "NEWEXE-" + tag}};
        zipbytes = make_zip(files);
        std::string ver = semver_string(parse_semver(tag));
        std::string zname = "left-4-dead-2-mod-" + ver + ".zip";
        std::string hex; sha256_buf(zipbytes.data(), zipbytes.size(), hex);
        if (!good_sums) hex[0] = hex[0] == '0' ? '1' : '0';
        std::string sums = hex + "  " + zname + "\n";
        std::string base = mock.base();
        std::string assets = "{\"name\":\"" + zname + "\",\"size\":" + std::to_string(zipbytes.size()) + ",\"browser_download_url\":\"" + base + "/dl/" + zname + "\"}";
        if (with_sums) assets += ",{\"name\":\"checksums.txt\",\"size\":10,\"browser_download_url\":\"" + base + "/dl/checksums.txt\"}";
        if (extra_stub) {
            std::string stub = "STUB-" + tag, sh; sha256_buf(stub.data(), stub.size(), sh);
            sums += sh + "  left-4-dead-2-stub.exe\n";
            assets += ",{\"name\":\"left-4-dead-2-stub.exe\",\"size\":10,\"browser_download_url\":\"" + base + "/dl/left-4-dead-2-stub.exe\"}";
            mock.set("/dl/left-4-dead-2-stub.exe", stub);
        }
        std::string rel = "{\"tag_name\":\"" + tag + "\",\"draft\":false,\"prerelease\":" + (prerelease ? "true" : "false") + ",\"assets\":[" + assets + "]}";
        mock.set("/repos/patatties/left-4-dead-2-online/releases/latest", rel);
        mock.set("/dl/" + zname, zipbytes);
        mock.set("/dl/checksums.txt", sums);
    }
    std::string slurp(const std::wstring &rel) { std::string s; read_file(join(root, rel), s); return s; }
};

static int run(const L4d2UpdOptions &o, L4d2UpdReport &r) { r = {}; r.size = sizeof r; return l4d2upd_run(&o, &r); }
static std::string readlog(Scenario &s) { std::string t; read_file(join(join(s.data, L"logs"), L"updater.log"), t); return t; }

// ---------------------------------------------------------------- tests
static void t_semver() {
    auto cmp = [](const char *a, const char *b) { return compare_semver(parse_semver(a), parse_semver(b)); };
    CHECK(parse_semver("v1.4.2").valid && parse_semver("v1.4.2").minor == 4);
    CHECK(!parse_semver("1.4").valid && !parse_semver("abc").valid && !parse_semver("1.2.3.4").valid && !parse_semver("1.2.x").valid);
    CHECK(cmp("0.1.0", "0.2.0") < 0 && cmp("1.0.0", "0.9.9") > 0 && cmp("1.2.3", "v1.2.3") == 0);
    CHECK(cmp("0.10.0", "0.9.0") > 0);                 // numeric, not lexical
    CHECK(cmp("1.0.0-dev+abc", "1.0.0") < 0);           // prerelease < release
    CHECK(cmp("1.0.0-alpha", "1.0.0-alpha.1") < 0 && cmp("1.0.0-alpha.2", "1.0.0-alpha.10") < 0 && cmp("1.0.0-1", "1.0.0-a") < 0);
    CHECK(cmp("1.0.0+build1", "1.0.0+build2") == 0);
    CHECK(semver_string(parse_semver("v2.0.1-rc.1+x")) == "2.0.1-rc.1");
}
static void t_hash_json_checksums() {
    std::string h; CHECK(sha256_buf("abc", 3, h)); CHECK(h == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    auto m = parse_checksums("ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad  a.zip\r\nDF7DAB79A07111331D192B29AD3AD2500826EE1F03FA6832151CA59B36C08334 *b.zip\nnot a line\n123  short\n");
    CHECK(m.size() == 2 && m["a.zip"].size() == 64 && m["b.zip"] == "df7dab79a07111331d192b29ad3ad2500826ee1f03fa6832151ca59b36c08334");
    Json j; CHECK(json_parse("{\"a\":[1,2,{\"b\":\"x\\u00e9\\n\\ud83d\\ude00\"}],\"t\":true,\"n\":null}", j));
    CHECK(j.get("a") && j.get("a")->arr.size() == 3 && j.get("a")->arr[2].get("b")->str == "x\xC3\xA9\n\xF0\x9F\x98\x80");
    CHECK(!json_parse("{\"a\":", j) && !json_parse("{} x", j) && !json_parse("[1,]", j));
    CHECK(json_parse(std::string(40, '[') + std::string(40, ']'), j) && !json_parse(std::string(100, '['), j));
}
static void t_safe_paths() {
    CHECK(safe_rel_path("display/a.txt") == "display/a.txt" && safe_rel_path("a\\b.txt") == "a/b.txt" && safe_rel_path("d/") == "d");
    CHECK(safe_rel_path("../x").empty() && safe_rel_path("a/../../x").empty() && safe_rel_path("/abs").empty() && safe_rel_path("C:/x").empty());
    CHECK(safe_rel_path("a/b:stream").empty() && safe_rel_path("con.txt").empty() && safe_rel_path("a//b").empty() && safe_rel_path("x.").empty());
}
static void t_inflate_fixture() {
    std::wstring d = join(tmp_base(), L"fx"); remove_tree(d);
    std::vector<std::string> files; std::string err;
    wchar_t self[MAX_PATH]; GetModuleFileNameW(nullptr, self, MAX_PATH);
    std::wstring fx = join(join(parent_dir(parent_dir(self)), L"tests"), L"fixtures\\deflate.zip");
    CHECK(zip_extract(fx, d, files, err));
    std::string h;
    CHECK(sha256_file(join(d, L"display\\big.txt"), h) && h == "df7dab79a07111331d192b29ad3ad2500826ee1f03fa6832151ca59b36c08334");
    CHECK(sha256_file(join(d, L"hello.txt"), h) && h == "5891b5b522d5df086d0ff0b110fbd9d21bb4fc7163af34d08286a2e846f6be03");
    // corrupt a byte in the compressed stream: must be rejected (crc or inflate error)
    std::string z; read_file(fx, z); z[z.size() / 2] ^= 0x55;
    std::wstring bad = join(tmp_base(), L"bad.zip"); write_file(bad, z.data(), z.size());
    std::vector<std::string> f2; CHECK(!zip_extract(bad, join(tmp_base(), L"fx2"), f2, err));
}
static void t_zip_slip() {
    std::string z = make_zip({{"ok.txt", "x"}, {"../evil.txt", "x"}});
    std::wstring p = join(tmp_base(), L"slip.zip"); mkdirs(tmp_base()); write_file(p, z.data(), z.size());
    std::vector<std::string> f; std::string err;
    CHECK(!zip_extract(p, join(tmp_base(), L"slipdest"), f, err));
    CHECK(!file_exists(join(tmp_base(), L"evil.txt")));
}

static void t_up_to_date() {
    Scenario s; s.publish("v0.1.0");
    auto o = s.opts(); L4d2UpdReport r;
    CHECK(run(o, r) == L4D2UPD_UP_TO_DATE);
    CHECK(s.mock.hit("/dl/checksums.txt") == 0);
    CHECK(s.slurp(L"launcher\\left-4-dead-2.exe") == "OLDEXE");
    CHECK(readlog(s).find("up to date") != std::string::npos);
    s.publish("v0.0.9"); CHECK(run(o, r) == L4D2UPD_UP_TO_DATE); // older never installs
}
static void t_update_in_place() {
    Scenario s; s.publish("v0.2.0");
    auto o = s.opts(); L4d2UpdReport r;
    CHECK(run(o, r) == L4D2UPD_UPDATED);
    CHECK(r.restart_required == 1 && !r.used_cache_fallback);
    CHECK(std::wstring(r.installed_version) == L"0.2.0" && std::wstring(r.latest_version) == L"0.2.0");
    CHECK(s.slurp(L"display\\new.txt") == "NEW-v0.2.0");
    CHECK(s.slurp(L"launcher\\left-4-dead-2.exe") == "NEWEXE-v0.2.0");
    CHECK(s.slurp(L"launcher\\left-4-dead-2.exe.old") == "OLDEXE");   // running exe renamed, not deleted
    CHECK(s.slurp(L"keep.txt") == "keep");                            // files not in the package untouched
    CHECK(!dir_exists(join(join(s.data, L"cache"), L"update\\0.2.0")));
    CHECK(readlog(s).find("checksum OK") != std::string::npos);
    // next start: the same (old) compiled version, but state says 0.2.0 -> up to date; .old is cleaned
    CHECK(run(o, r) == L4D2UPD_UP_TO_DATE);
    CHECK(!file_exists(s.exe + L".old"));
    // new stub exe says 0.2.0 -> up to date too
    auto o2 = s.opts(L"0.2.0"); CHECK(run(o2, r) == L4D2UPD_UP_TO_DATE);
    // then 0.3.0 appears
    s.publish("v0.3.0"); CHECK(run(o2, r) == L4D2UPD_UPDATED && s.slurp(L"display\\new.txt") == "NEW-v0.3.0");
}
static void t_unchanged_files_skipped() {
    Scenario s; mkdirs(join(s.root, L"display")); write_file(join(s.root, L"display\\new.txt"), "NEW-v0.2.0", 10);
    s.publish("v0.2.0", {{"display/new.txt", "NEW-v0.2.0"}});
    auto o = s.opts(); L4d2UpdReport r;
    CHECK(run(o, r) == L4D2UPD_UPDATED && r.restart_required == 0);
    CHECK(!file_exists(join(s.root, L"display\\new.txt.old")));
}
static void t_checksum_mismatch() {
    Scenario s; s.publish("v0.2.0", {}, /*good_sums*/ false);
    auto o = s.opts(); L4d2UpdReport r;
    CHECK(run(o, r) == L4D2UPD_CHECKSUM_FAILED);
    CHECK(s.slurp(L"launcher\\left-4-dead-2.exe") == "OLDEXE" && !file_exists(join(s.root, L"display\\new.txt")));
    CHECK(!file_exists(join(s.root, L"launcher\\left-4-dead-2.exe.old")));
    CHECK(readlog(s).find("mismatch") != std::string::npos);
    CHECK(!dir_exists(join(join(s.data, L"cache"), L"update\\0.2.0")));
    // a tampered zip served with the original (valid) checksums
    s.publish("v0.2.0"); std::string t = s.zipbytes; t[40] ^= 1; s.mock.set("/dl/left-4-dead-2-mod-0.2.0.zip", t);
    CHECK(run(o, r) == L4D2UPD_CHECKSUM_FAILED && s.slurp(L"launcher\\left-4-dead-2.exe") == "OLDEXE");
}
static void t_missing_checksums() {
    Scenario s; s.publish("v0.2.0", {}, true, /*with_sums*/ false);
    auto o = s.opts(); L4d2UpdReport r;
    CHECK(run(o, r) == L4D2UPD_CHECKSUM_FAILED && s.mock.hit("/dl/left-4-dead-2-mod-0.2.0.zip") == 0);
    s.publish("v0.2.0"); s.mock.set("/dl/checksums.txt", "deadbeef  other.zip\n");  // no entry for our zip
    CHECK(run(o, r) == L4D2UPD_CHECKSUM_FAILED && s.slurp(L"launcher\\left-4-dead-2.exe") == "OLDEXE");
}
static void t_offline_cases() {
    {   // nothing listening (connection refused)
        Scenario s; s.mock.stop = true; s.mock.th.join();
        closesocket(s.mock.ls); s.mock.ls = INVALID_SOCKET;
        auto o = s.opts(); L4d2UpdReport r;
        auto t0 = std::chrono::steady_clock::now();
        CHECK(run(o, r) == L4D2UPD_OFFLINE);
        CHECK(std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - t0).count() < 5);
        CHECK(s.slurp(L"launcher\\left-4-dead-2.exe") == "OLDEXE");
        CHECK(readlog(s).find("update check skipped") != std::string::npos);
    }
    {   // server never answers within the timeout
        Scenario s; s.publish("v0.2.0");
        s.mock.set("/repos/patatties/left-4-dead-2-online/releases/latest", "{}", 200, 8000);
        auto o = s.opts(); L4d2UpdReport r;
        auto t0 = std::chrono::steady_clock::now();
        CHECK(run(o, r) == L4D2UPD_OFFLINE);
        auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
        CHECK(ms < 4600); CHECK(ms > 2000);
        printf("    (timeout case returned after %lld ms)\n", (long long)ms);
    }
    {   // connection dropped, 500, 403 rate limit, 404 no release, garbage JSON
        Scenario s; const std::string P = "/repos/patatties/left-4-dead-2-online/releases/latest";
        auto o = s.opts(); L4d2UpdReport r;
        s.mock.set(P, "", 200, 0, true); CHECK(run(o, r) == L4D2UPD_OFFLINE);
        s.mock.set(P, "oops", 500); CHECK(run(o, r) == L4D2UPD_OFFLINE);
        s.mock.set(P, "{\"message\":\"rate limit\"}", 403); CHECK(run(o, r) == L4D2UPD_OFFLINE);
        s.mock.set(P, "{}", 404); CHECK(run(o, r) == L4D2UPD_UP_TO_DATE);
        s.mock.set(P, "<html>captive portal</html>"); CHECK(run(o, r) == L4D2UPD_ERROR);
        s.mock.set(P, "{\"tag_name\":\"nightly\"}"); CHECK(run(o, r) == L4D2UPD_ERROR);
        CHECK(s.slurp(L"launcher\\left-4-dead-2.exe") == "OLDEXE");
    }
    {   // download fails halfway (CDN dropping): nothing installed, no partial files
        Scenario s; s.publish("v0.2.0"); s.mock.set("/dl/left-4-dead-2-mod-0.2.0.zip", "", 200, 0, true);
        auto o = s.opts(); L4d2UpdReport r;
        CHECK(run(o, r) == L4D2UPD_ERROR && s.slurp(L"launcher\\left-4-dead-2.exe") == "OLDEXE");
    }
}
static void t_prerelease_and_urls() {
    Scenario s; s.publish("v0.2.0", {}, true, true, /*prerelease*/ true);
    auto o = s.opts(); L4d2UpdReport r;
    CHECK(run(o, r) == L4D2UPD_UP_TO_DATE && s.mock.hit("/dl/checksums.txt") == 0);
    // without allow_http a non-github / http url must be refused
    s.publish("v0.2.0"); o.allow_http = 0;
    CHECK(run(o, r) == L4D2UPD_OFFLINE);                 // api over http is refused -> treated as unreachable
    CHECK(s.slurp(L"launcher\\left-4-dead-2.exe") == "OLDEXE");
}
static void t_deferred() {
    Scenario s; s.publish("v0.2.0");
    L4d2UpdReport r;
    { s.cmd = L"left-4-dead-2.exe -novid --no-update"; auto o = s.opts(); CHECK(run(o, r) == L4D2UPD_DEFERRED); CHECK(l4d2upd_updates_deferred(&o)); }
    { s.cmd = L"left-4-dead-2.exe -NoUpdate"; auto o = s.opts(); CHECK(run(o, r) == L4D2UPD_DEFERRED); }
    { s.cmd = L"left-4-dead-2.exe --defer-updates"; auto o = s.opts(); CHECK(run(o, r) == L4D2UPD_DEFERRED); }
    s.cmd = L"left-4-dead-2.exe -novid";
    { auto o = s.opts(); CHECK(!l4d2upd_updates_deferred(&o)); }
    { // config
        mkdirs(join(s.data, L"config")); const char *c = "# updater\ndefer_updates = 1\n";
        write_file(join(s.data, L"config\\updater.cfg"), c, strlen(c));
        auto o = s.opts(); CHECK(run(o, r) == L4D2UPD_DEFERRED);
        const char *c2 = "defer_updates=0\n"; write_file(join(s.data, L"config\\updater.cfg"), c2, strlen(c2));
        CHECK(!l4d2upd_updates_deferred(&o));
        DeleteFileW(join(s.data, L"config\\updater.cfg").c_str());
    }
    { // env
        SetEnvironmentVariableW(L"L4D2_NO_UPDATE", L"1"); auto o = s.opts(); CHECK(run(o, r) == L4D2UPD_DEFERRED); SetEnvironmentVariableW(L"L4D2_NO_UPDATE", nullptr);
    }
    CHECK(s.mock.total_hits() == 0);                       // deferred = no network traffic at all
    CHECK(s.slurp(L"launcher\\left-4-dead-2.exe") == "OLDEXE");
    { // right after an update (--updated) there is no check either
        s.cmd = L"left-4-dead-2.exe --updated"; auto o = s.opts(); CHECK(run(o, r) == L4D2UPD_SKIPPED && s.mock.total_hits() == 0); }
}
static void t_readonly_fallback() {
    Scenario s; s.publish("v0.2.0");
    // install root cannot be created/written: it lies "inside" a regular file
    std::wstring blocker = join(s.dir, L"blocker.txt"); write_file(blocker, "x", 1);
    std::wstring badroot = join(blocker, L"mod");
    auto o = s.opts(); o.install_root = badroot.c_str();
    L4d2UpdReport r;
    CHECK(run(o, r) == L4D2UPD_UPDATED);
    CHECK(r.used_cache_fallback == 1 && r.restart_required == 0);
    std::wstring ov = r.active_mod_dir;
    CHECK(ov == join(join(s.data, L"cache"), L"mod-overlay"));
    std::string c; CHECK(read_file(join(ov, L"display\\new.txt"), c) && c == "NEW-v0.2.0");
    CHECK(s.slurp(L"launcher\\left-4-dead-2.exe") == "OLDEXE");           // running exe untouched
    wchar_t buf[520]; CHECK(l4d2upd_active_overlay(&o, buf, 520) && std::wstring(buf) == ov);
    auto o2 = s.opts(L"0.2.0"); CHECK(!l4d2upd_active_overlay(&o2, buf, 520));
    CHECK(run(o, r) == L4D2UPD_UP_TO_DATE);                               // state remembers: no re-download
    CHECK(s.mock.hit("/dl/left-4-dead-2-mod-0.2.0.zip") == 1);
    CHECK(readlog(s).find("not writable") != std::string::npos);
}
static void t_rollback() {
    Scenario s;
    write_file(join(s.root, L"locked.dll"), "OLDDLL", 6);
    s.publish("v0.2.0", {{"a_new.txt", "A"}, {"locked.dll", "NEWDLL"}, {"z_new.txt", "Z"}});
    // hold locked.dll open without delete/rename sharing -> the rename to .old fails mid-install
    HANDLE h = CreateFileW(join(s.root, L"locked.dll").c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    auto o = s.opts(); L4d2UpdReport r;
    CHECK(run(o, r) == L4D2UPD_ERROR);
    CloseHandle(h);
    CHECK(!file_exists(join(s.root, L"a_new.txt")) && !file_exists(join(s.root, L"z_new.txt")));   // fully rolled back
    CHECK(s.slurp(L"locked.dll") == "OLDDLL");
    CHECK(readlog(s).find("rolled back") != std::string::npos);
    CHECK(run(o, r) == L4D2UPD_UPDATED && s.slurp(L"a_new.txt") == "A" && s.slurp(L"locked.dll") == "NEWDLL");   // retry works
}
static void t_malicious_zip() {
    Scenario s; s.publish("v0.2.0", {{"ok.txt", "x"}, {"../evil.txt", "x"}});
    auto o = s.opts(); L4d2UpdReport r;
    CHECK(run(o, r) == L4D2UPD_ERROR);
    CHECK(!file_exists(join(s.root, L"ok.txt")) && !file_exists(join(s.dir, L"evil.txt")) && !file_exists(join(join(s.data, L"cache"), L"evil.txt")));
}

struct FakeRepack {
    std::string version = "0.1.0";
    int replace_rc = L4D2UPD_OPS_OK;
    int calls = 0, stub_calls = 0;
    std::wstring last_zip, last_ver, last_stub;
    std::string zip_seen_hash, stub_sha = "0000";
    bool zip_existed = false;
};
static void t_repack() {
    FakeRepack fr;
    L4d2UpdRepackOps ops = {};
    ops.size = sizeof ops; ops.user = &fr;
    ops.get_mod_version = [](void *u, wchar_t *b, size_t cap) { auto f = (FakeRepack *)u; wcsncpy_s(b, cap, widen(f->version).c_str(), _TRUNCATE); return L4D2UPD_OPS_OK; };
    ops.replace_mod_part = [](void *u, const wchar_t *zip, const wchar_t *ver) {
        auto f = (FakeRepack *)u; f->calls++; f->last_zip = zip; f->last_ver = ver;
        f->zip_existed = file_exists(zip); sha256_file(zip, f->zip_seen_hash);
        return f->replace_rc;
    };
    ops.get_stub_sha256 = [](void *u, char *hex) { strcpy_s(hex, 65, ((FakeRepack *)u)->stub_sha.c_str()); return L4D2UPD_OPS_OK; };
    ops.replace_stub = [](void *u, const wchar_t *p, const wchar_t *v) { auto f = (FakeRepack *)u; f->stub_calls++; f->last_stub = p; (void)v; std::string c; read_file(p, c); f->stub_sha = c; return L4D2UPD_OPS_OK; };
    L4d2UpdReport r;
    {   // verified mod zip is handed over; exe/bin of the "repack" are the repack's business
        Scenario s; s.publish("v0.2.0", {}, true, true, false, /*stub*/ true);
        auto o = s.opts(); o.mode = L4D2UPD_MODE_REPACK; o.repack = &ops; o.current_version = nullptr;
        CHECK(run(o, r) == L4D2UPD_UPDATED);
        CHECK(fr.calls == 1 && fr.zip_existed && fr.last_ver == L"0.2.0");
        std::string want; sha256_buf(s.zipbytes.data(), s.zipbytes.size(), want); CHECK(fr.zip_seen_hash == want);
        CHECK(r.restart_required == 1);
        CHECK(fr.stub_calls == 1 && fr.stub_sha == "STUB-v0.2.0");                 // stub is a separate, verified asset
        CHECK(s.slurp(L"launcher\\left-4-dead-2.exe") == "OLDEXE");                // updater itself did not touch the install dir
        fr.version = "0.2.0"; fr.calls = 0; CHECK(run(o, r) == L4D2UPD_UP_TO_DATE && fr.calls == 0);
    }
    {   // checksum failure: replace_mod_part is never called
        fr = FakeRepack(); Scenario s; s.publish("v0.2.0", {}, false);
        auto o = s.opts(); o.mode = L4D2UPD_MODE_REPACK; o.repack = &ops;
        CHECK(run(o, r) == L4D2UPD_CHECKSUM_FAILED && fr.calls == 0);
    }
    {   // read-only repack location: mod goes to the cache
        fr = FakeRepack(); fr.replace_rc = L4D2UPD_OPS_READONLY; Scenario s; s.publish("v0.2.0");
        auto o = s.opts(); o.mode = L4D2UPD_MODE_REPACK; o.repack = &ops;
        CHECK(run(o, r) == L4D2UPD_UPDATED && r.used_cache_fallback == 1);
        std::string c; CHECK(read_file(join(std::wstring(r.active_mod_dir), L"display\\new.txt"), c) && c == "NEW-v0.2.0");
    }
    {   // failure inside the repack: reported, nothing recorded, next start retries
        fr = FakeRepack(); fr.replace_rc = L4D2UPD_OPS_FAIL; Scenario s; s.publish("v0.2.0");
        auto o = s.opts(); o.mode = L4D2UPD_MODE_REPACK; o.repack = &ops;
        CHECK(run(o, r) == L4D2UPD_ERROR);
        fr.replace_rc = L4D2UPD_OPS_OK; CHECK(run(o, r) == L4D2UPD_UPDATED);
    }
    {   // repack mode without ops is an error, not a crash
        Scenario s; auto o = s.opts(); o.mode = L4D2UPD_MODE_REPACK; CHECK(run(o, r) == L4D2UPD_ERROR);
    }
}
static void t_replace_inplace() {
    Scenario s; std::wstring t = join(s.dir, L"r.exe"), n = join(s.dir, L"new.bin");
    write_file(t, "OLD", 3); write_file(n, "NEW", 3);
    CHECK(l4d2upd_replace_file_inplace(t.c_str(), n.c_str()));
    std::string c; read_file(t, c); CHECK(c == "NEW"); read_file(t + L".old", c); CHECK(c == "OLD"); CHECK(!file_exists(n));
    // a running process can be renamed: use this test exe copy? (rename of a locked-for-delete file) -> emulate with open handle sharing read
    write_file(n, "NEWER", 5);
    HANDLE h = CreateFileW(t.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
    CHECK(l4d2upd_replace_file_inplace(t.c_str(), n.c_str())); CloseHandle(h);
    read_file(t, c); CHECK(c == "NEWER");
    write_file(join(s.dir, L"missing-src"), "", 0); DeleteFileW(join(s.dir, L"missing-src").c_str());
    CHECK(!l4d2upd_replace_file_inplace(t.c_str(), join(s.dir, L"missing-src").c_str()));
    read_file(t, c); CHECK(c == "NEWER");                          // restored after a failed replace
}
static void t_log_and_cleanup() {
    Scenario s; s.publish("v0.2.0");
    auto o = s.opts(); L4d2UpdReport r; run(o, r);
    std::string log = readlog(s);
    CHECK(log.find("[updater] start") != std::string::npos && log.find("installed 0.2.0 in place") != std::string::npos);
    // stale .old of the running exe is removed at the next start, even when updates are deferred
    write_file(s.exe + L".old", "x", 1);
    s.cmd = L"x.exe --no-update"; o = s.opts(); run(o, r);
    CHECK(!file_exists(s.exe + L".old"));
}

int main() {
    struct T { const char *n; void (*f)(); } tests[] = {
        {"semver", t_semver}, {"hash/json/checksums", t_hash_json_checksums}, {"safe paths", t_safe_paths},
        {"inflate fixture", t_inflate_fixture}, {"zip slip", t_zip_slip}, {"up to date", t_up_to_date},
        {"update in place", t_update_in_place}, {"unchanged files skipped", t_unchanged_files_skipped},
        {"checksum mismatch", t_checksum_mismatch}, {"missing checksums", t_missing_checksums},
        {"offline cases", t_offline_cases}, {"prerelease/url policy", t_prerelease_and_urls}, {"deferred", t_deferred},
        {"read-only fallback", t_readonly_fallback}, {"rollback", t_rollback}, {"malicious zip", t_malicious_zip},
        {"repack mode", t_repack}, {"replace in place", t_replace_inplace}, {"log + cleanup", t_log_and_cleanup},
    };
    int failedTests = 0;
    for (auto &t : tests) {
        int before = g_fail;
        printf("[ RUN  ] %s\n", t.n); fflush(stdout);
        t.f();
        printf("[ %s ] %s\n", g_fail == before ? " OK " : "FAIL", t.n);
        if (g_fail != before) failedTests++;
    }
    remove_tree(tmp_base());
    printf("\n%d checks, %d failed, %d of %d tests failed\n", g_checks, g_fail, failedTests, (int)(sizeof tests / sizeof tests[0]));
    return g_fail ? 1 : 0;
}
