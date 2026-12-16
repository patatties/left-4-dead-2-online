#include "../include/l4d2_updater.h"
#include "internal.h"
#include <shellapi.h>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <algorithm>

using namespace upd;

namespace {

const wchar_t *kDefaultRepo = L"patatties/left-4-dead-2-online";
const wchar_t *kDefaultApi = L"https://api.github.com";
const wchar_t *kDefaultWeb = L"https://github.com";
const char *kChecksumsName = "checksums.txt";
const std::string kModZipPrefix = "left-4-dead-2-mod-";
const std::string kStubName = "left-4-dead-2-stub.exe";

struct Paths {
    std::wstring data, cache, logs, config, exe, root, cmd;
};

struct Asset { std::string name, url; uint64_t size = 0; };

void copy_w(wchar_t *dst, size_t cap, const std::wstring &s) {
    if (!cap) return;
    size_t n = std::min(cap - 1, s.size());
    wmemcpy(dst, s.data(), n);
    dst[n] = 0;
}

std::wstring data_dir_of(const L4d2UpdOptions *o) {
    if (o->data_dir && *o->data_dir) return o->data_dir;
    std::wstring d = documents_dir();
    if (d.empty()) return L"";
    return join(join(d, L"My Games"), L"Left 4 Dead 2");
}

std::wstring exe_of(const L4d2UpdOptions *o) {
    if (o->exe_path && *o->exe_path) return o->exe_path;
    wchar_t b[MAX_PATH * 2];
    DWORD n = GetModuleFileNameW(nullptr, b, MAX_PATH * 2);
    return std::wstring(b, n);
}

bool init_paths(const L4d2UpdOptions *o, Paths &p) {
    p.data = data_dir_of(o);
    if (p.data.empty()) return false;
    p.cache = join(p.data, L"cache");
    p.logs = join(p.data, L"logs");
    p.config = join(p.data, L"config");
    p.exe = exe_of(o);
    if (o->install_root && *o->install_root) p.root = o->install_root;
    else p.root = parent_dir(parent_dir(p.exe));
    p.cmd = (o->command_line && *o->command_line) ? o->command_line : GetCommandLineW();
    return true;
}

// ---- simple key=value files ----
std::map<std::string, std::string> read_kv(const std::wstring &path) {
    std::map<std::string, std::string> m;
    std::string t;
    if (!read_file(path, t, 1 << 20)) return m;
    size_t pos = 0;
    while (pos < t.size()) {
        size_t e = t.find('\n', pos);
        std::string line = t.substr(pos, e == std::string::npos ? std::string::npos : e - pos);
        pos = e == std::string::npos ? t.size() : e + 1;
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
        size_t st = line.find_first_not_of(" \t");
        if (st == std::string::npos || line[st] == '#' || line[st] == ';') continue;
        size_t eq = line.find('=', st);
        if (eq == std::string::npos) continue;
        std::string k = line.substr(st, eq - st), v = line.substr(eq + 1);
        while (!k.empty() && k.back() == ' ') k.pop_back();
        size_t vs = v.find_first_not_of(" \t");
        v = vs == std::string::npos ? "" : v.substr(vs);
        m[lower(k)] = v;
    }
    return m;
}
bool truthy(const std::string &v) {
    std::string l = lower(v);
    return l == "1" || l == "true" || l == "yes" || l == "on";
}

// ---- per-install record ----
// The version of an install is what its own exe says (mod mode: compiled in; repack: its mod part). A record in
// cache\installs\<key>.state only adds what the exe cannot say: "this exact exe already got release X", with the
// new mod in cache\overlays\<key>\<X>\ when the install folder is read-only. <key> is made from the full path of
// the exe, and the record also holds the hash of the exe: after a move, a copy or a replaced exe it simply does not
// apply, and installs that share My Games never see each other's record.
struct Install {
    std::wstring key, exe, record, overlays;   // identity and paths
    bool valid = false;                        // a record for exactly this exe
    std::string version;                       // release it got
    bool overlay = false;                      // the mod files of that release live in overlay_dir()
    std::wstring overlay_dir(const std::string &v) const { return join(overlays, widen(v)); }
};
std::wstring final_path(const std::wstring &path) {   // one spelling per file (case, 8.3 names, links)
    std::wstring r;
    HANDLE h = CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h != INVALID_HANDLE_VALUE) {
        wchar_t b[2048];
        DWORD n = GetFinalPathNameByHandleW(h, b, 2048, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
        if (n && n < 2048) r.assign(b, n);
        CloseHandle(h);
    }
    if (r.compare(0, 8, L"\\\\?\\UNC\\") == 0) r = L"\\\\" + r.substr(8);
    else if (r.compare(0, 4, L"\\\\?\\") == 0) r = r.substr(4);
    return r.empty() ? path : r;
}
std::wstring installs_dir(const Paths &p) { return join(p.cache, L"installs"); }
std::wstring overlays_dir(const Paths &p) { return join(p.cache, L"overlays"); }
Install read_install(const Paths &p) {
    Install in;
    in.exe = final_path(p.exe);
    std::wstring low(in.exe.size() + 1, 0);
    int n = LCMapStringEx(LOCALE_NAME_INVARIANT, LCMAP_LOWERCASE, in.exe.c_str(), (int)in.exe.size(), &low[0], (int)low.size(), nullptr, nullptr, 0);
    low.resize(n > 0 ? n : 0);
    std::string id = narrow(low), hex;
    if (!sha256_buf(id.data(), id.size(), hex)) return in;
    in.key = widen(hex.substr(0, 16));
    in.record = join(installs_dir(p), in.key + L".state");
    in.overlays = join(overlays_dir(p), in.key);
    auto m = read_kv(in.record);
    std::string sha;
    if (!parse_semver(m["mod_version"]).valid || !sha256_file(p.exe, sha) || sha != m["exe_sha256"]) return in;
    in.version = semver_string(parse_semver(m["mod_version"]));
    in.overlay = truthy(m["overlay"]);
    in.valid = !in.overlay || dir_exists(in.overlay_dir(in.version));
    return in;
}
void remove_other_overlays(const Install &in, const std::wstring &keep) {
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(join(in.overlays, L"*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        std::wstring n = fd.cFileName;
        if (n != L"." && n != L".." && _wcsicmp(n.c_str(), keep.c_str()) != 0) remove_tree(join(in.overlays, n));
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    if (keep.empty()) RemoveDirectoryW(in.overlays.c_str());
}
// Call after the exe has its final content.
void write_install(const Paths &p, const Install &in, const std::string &version, bool overlay) {
    std::string sha;
    if (in.key.empty() || !sha256_file(p.exe, sha)) { log_line("cannot write the install record"); return; }
    mkdirs(installs_dir(p));
    std::string t = "exe=" + narrow(in.exe) + "\r\nexe_sha256=" + sha + "\r\nmod_version=" + version + "\r\noverlay=" + (overlay ? "1" : "0") + "\r\n";
    write_file(in.record, t.data(), t.size());
    remove_other_overlays(in, overlay ? widen(version) : L"");
}
// Records of installs that are gone. Only local disks: a missing network or USB drive says nothing.
void prune_installs(const Paths &p, const Install &me) {
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(join(installs_dir(p), L"*.state").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    std::vector<std::wstring> names;
    do names.push_back(fd.cFileName); while (FindNextFileW(h, &fd));
    FindClose(h);
    for (auto &n : names) {
        std::wstring key = n.substr(0, n.size() - 6), rec = join(installs_dir(p), n);
        if (key == me.key || key.size() != 16) continue;
        std::wstring exe = widen(read_kv(rec)["exe"]);
        if (exe.size() < 4 || exe[1] != L':' || GetDriveTypeW(exe.substr(0, 3).c_str()) != DRIVE_FIXED || file_exists(exe)) continue;
        DeleteFileW(rec.c_str());
        remove_tree(join(overlays_dir(p), key));
        log_linef("dropped the record of a removed install: %s", narrow(exe).c_str());
    }
}
// v0.1.0 and v0.1.1 kept ONE version for all installs in cache\updater.state and took the highest of that and their
// own version. Removing the file gives every install that still runs the old updater its own version back, so it
// updates at its next start. (Such an old install in a read-only folder downloads its overlay again.)
void drop_legacy_state(const Paths &p) {
    std::wstring f = join(p.cache, L"updater.state");
    if (!file_exists(f)) return;
    std::string v = read_kv(f)["mod_version"];
    bool ok = DeleteFileW(f.c_str()) != 0;
    log_linef("shared updater.state of an older updater (mod_version %s): %s", v.c_str(), ok ? "removed" : "cannot be removed");
}

// ---- .old cleanup ----
std::wstring cleanup_path(const Paths &p) { return join(p.cache, L"pending-cleanup.txt"); }
void add_cleanup(const Paths &p, const std::vector<std::wstring> &olds) {
    if (olds.empty()) return;
    std::string t;
    read_file(cleanup_path(p), t, 1 << 20);
    for (auto &o : olds) t += narrow(o) + "\r\n";
    mkdirs(p.cache);
    write_file(cleanup_path(p), t.data(), t.size());
}
void cleanup_old(const Paths &p) {
    std::vector<std::wstring> todo;
    todo.push_back(p.exe + L".old");
    size_t dot = p.exe.find_last_of(L'.');
    if (dot != std::wstring::npos) todo.push_back(p.exe.substr(0, dot) + L".bin.old");
    std::string t;
    if (read_file(cleanup_path(p), t, 1 << 20)) {
        size_t pos = 0;
        while (pos < t.size()) {
            size_t e = t.find('\n', pos);
            std::string line = t.substr(pos, e == std::string::npos ? std::string::npos : e - pos);
            pos = e == std::string::npos ? t.size() : e + 1;
            while (!line.empty() && line.back() == '\r') line.pop_back();
            if (line.size() > 4 && line.compare(line.size() - 4, 4, ".old") == 0) todo.push_back(widen(line));
        }
    }
    std::string keep;
    int removed = 0;
    for (auto &f : todo) {
        if (!file_exists(f)) continue;
        SetFileAttributesW(f.c_str(), FILE_ATTRIBUTE_NORMAL);
        if (DeleteFileW(f.c_str())) removed++;
        else keep += narrow(f) + "\r\n"; // still locked (e.g. old exe still exiting): try next start
    }
    if (file_exists(cleanup_path(p)) || !keep.empty()) {
        if (keep.empty()) DeleteFileW(cleanup_path(p).c_str());
        else write_file(cleanup_path(p), keep.data(), keep.size());
    }
    if (removed) log_linef("cleaned up %d .old file(s)", removed);
}

// ---- flags ----
bool cmd_has_flag(const std::wstring &cmd, std::initializer_list<const wchar_t *> flags) {
    int argc = 0;
    LPWSTR *argv = CommandLineToArgvW(cmd.c_str(), &argc);
    bool found = false;
    if (argv) {
        for (int i = 1; i < argc && !found; i++)
            for (auto f : flags) if (_wcsicmp(argv[i], f) == 0) found = true;
        LocalFree(argv);
    }
    return found;
}

bool deferred_by(const L4d2UpdOptions *o, const Paths &p, std::string &why) {
    if (cmd_has_flag(p.cmd, {L"--no-update", L"-noupdate", L"--defer-updates", L"-defer-updates"})) { why = "command line flag"; return true; }
    wchar_t env[8] = {};
    if (GetEnvironmentVariableW(L"L4D2_NO_UPDATE", env, 8) && truthy(narrow(env))) { why = "env L4D2_NO_UPDATE"; return true; }
    auto cfg = read_kv(join(p.config, L"updater.cfg"));
    if (cfg.count("defer_updates") && truthy(cfg["defer_updates"])) { why = "config defer_updates=1"; return true; }
    (void)o;
    return false;
}

// ---- finishing ----
int finish(L4d2UpdReport *r, L4d2UpdStatus st, const std::string &msg) {
    r->status = st;
    copy_w(r->message, 512, widen(msg));
    log_line(msg);
    return st;
}

bool ends_with(const std::string &s, const std::string &x) { return s.size() >= x.size() && s.compare(s.size() - x.size(), x.size(), x) == 0; }
bool safe_asset_name(const std::string &n) {
    if (n.empty() || n.size() > 128) return false;
    for (char c : n) if (c == '/' || c == '\\' || c == ':' || (unsigned char)c < 0x20) return false;
    return n != "." && n != "..";
}

// ---- in-place apply (transactional) ----
struct Applied { std::wstring target, old; bool had_old; };

void rollback(std::vector<Applied> &done) {
    for (auto it = done.rbegin(); it != done.rend(); ++it) {
        SetFileAttributesW(it->target.c_str(), FILE_ATTRIBUTE_NORMAL);
        DeleteFileW(it->target.c_str());
        if (it->had_old) move_retry(it->old, it->target, MOVEFILE_REPLACE_EXISTING);
    }
    done.clear();
}

bool dir_writable(const std::wstring &dir) {
    if (!mkdirs(dir)) return false;
    std::wstring probe = join(dir, L".l4d2upd-probe.tmp");
    HANDLE h = CreateFileW(probe.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    CloseHandle(h);
    return true;
}

bool is_code_file(const std::string &n) {
    std::string l = lower(n);
    return ends_with(l, ".exe") || ends_with(l, ".dll");
}

std::wstring winpath(const std::string &rel) {
    std::wstring w = widen(rel);
    for (auto &c : w) if (c == L'/') c = L'\\';
    return w;
}

// Returns 0 ok, 1 failed (rolled back).
int apply_in_place(const std::wstring &stage, const std::vector<std::string> &files, const std::wstring &root,
                   const std::wstring &exe, std::vector<std::wstring> &olds, bool &code_changed, int &changed, std::string &err) {
    std::vector<Applied> done;
    code_changed = false;
    changed = 0;
    for (auto &rel : files) {
        std::wstring src = join(stage, winpath(rel)), dst = join(root, winpath(rel));
        if (!mkdirs(parent_dir(dst))) { err = "cannot create folder for " + rel; rollback(done); return 1; }
        bool existed = file_exists(dst);
        if (existed) {
            std::string a, b;
            if (sha256_file(src, a) && sha256_file(dst, b) && a == b) continue; // unchanged
        }
        Applied ap{dst, dst + L".old", false};
        if (existed) {
            SetFileAttributesW(ap.old.c_str(), FILE_ATTRIBUTE_NORMAL);
            DeleteFileW(ap.old.c_str());
            if (file_exists(ap.old)) { err = "cannot clear " + narrow(ap.old); rollback(done); return 1; }
            SetFileAttributesW(dst.c_str(), FILE_ATTRIBUTE_NORMAL);
            if (!move_retry(dst, ap.old, 0)) { err = "cannot rename " + rel + " to .old (err " + std::to_string(GetLastError()) + ")"; rollback(done); return 1; }
            ap.had_old = true;
        }
        done.push_back(ap);
        if (!move_retry(src, dst, MOVEFILE_REPLACE_EXISTING | MOVEFILE_COPY_ALLOWED)) {
            err = "cannot place " + rel + " (err " + std::to_string(GetLastError()) + ")";
            rollback(done);
            return 1;
        }
        changed++;
        if (is_code_file(rel) || _wcsicmp(dst.c_str(), exe.c_str()) == 0) code_changed = true;
        if (ap.had_old) olds.push_back(ap.old);
    }
    return 0;
}

bool relaunch(const Paths &p) {
    std::wstring cl = p.cmd + L" --updated";
    std::vector<wchar_t> buf(cl.begin(), cl.end());
    buf.push_back(0);
    STARTUPINFOW si = {};
    si.cb = sizeof si;
    PROCESS_INFORMATION pi = {};
    if (!CreateProcessW(p.exe.c_str(), buf.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) {
        log_linef("relaunch failed (err %lu)", GetLastError());
        return false;
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return true;
}

// The version this install itself carries: its mod part (repack) or the running launcher (mod).
bool own_version(const L4d2UpdOptions *o, std::string &v) {
    if (o->mode != L4D2UPD_MODE_REPACK) { v = o->current_version ? narrow(o->current_version) : ""; return true; }
    wchar_t vb[64] = {};
    if (!o->repack || !o->repack->get_mod_version || o->repack->get_mod_version(o->repack->user, vb, 64) != L4D2UPD_OPS_OK) return false;
    v = narrow(vb);
    return true;
}
// Own version, or the release this exact install already got (overlay) when that is newer.
SemVer effective_current(const std::string &own, const Install &in) {
    SemVer c = parse_semver(own), s = parse_semver(in.version);
    if (in.valid && (!c.valid || compare_semver(s, c) > 0)) return s;
    return c;
}

// ---- latest release ----
struct Release {
    enum Kind { Found, None, Failed, Invalid } kind = Failed;   // None: nothing to install; Invalid: answered, but unusable
    std::string why;        // None/Failed/Invalid: for the log
    bool no_answer = false; // Failed: no HTTP response at all
    SemVer version;
    std::map<std::string, Asset> assets;
    std::string download_base;   // web route: assets are <download_base><name>, no list available
};
std::string http_problem(const HttpResult &h) {
    if (!h.transport_ok) return (h.timed_out ? std::string("timeout") : h.error) + " (win32 " + std::to_string(h.werr) + ")";
    std::string s = "HTTP " + std::to_string(h.status);
    if (h.status != 403 && h.status != 429) return s;
    if (h.ratelimit_remaining != 0) return s + " (GitHub refused the request, probably too many from this IP address)";
    s += " (GitHub rate limit reached for this IP address";
    long long left = h.ratelimit_reset - (long long)time(nullptr);
    if (left > 0) s += ", resets in " + std::to_string(left / 60 + 1) + " min";
    return s + ")";
}

// Route 1: https://github.com/<repo>/releases/latest redirects to .../releases/tag/<tag>. Not part of the API, so no
// limit of 60 requests per hour. GitHub already leaves out drafts and prereleases here.
Release latest_from_web(const std::wstring &web, const std::wstring &repo, int tmo, int deadline, bool http_ok) {
    Release r;
    ULONGLONG end = GetTickCount64() + deadline;
    std::string url = narrow(web + L"/" + repo + L"/releases/latest");
    for (int hop = 0; hop < 4; hop++) {
        int left = (int)(end - std::min<ULONGLONG>(end, GetTickCount64()));
        if (left <= 0) { r.why = "timeout"; return r; }
        log_linef("GET %s (timeout %d ms)", url.c_str(), std::min(tmo, left));
        HttpResult h = http_get_string(widen(url), std::min(tmo, left), 4u << 20, left, http_ok, false);
        r.no_answer = !h.transport_ok;
        if (h.location.empty()) { r.why = http_problem(h); return r; }
        std::string loc = h.location.substr(0, h.location.find_first_of("?#"));
        if (!url_allowed(loc, http_ok)) { r.why = "redirect to a url that is not allowed: " + loc; return r; }
        const std::string T = "/releases/tag/";
        size_t t = loc.find(T);
        if (t != std::string::npos) {
            std::string tag = loc.substr(t + T.size());
            r.version = parse_semver(tag);
            if (!r.version.valid) { r.why = "release tag is not semver: " + tag; return r; }
            r.download_base = loc.substr(0, t) + "/releases/download/" + tag + "/";
            r.kind = Release::Found;
            return r;
        }
        if (ends_with(loc, "/releases")) { r.kind = Release::None; r.why = "no release published yet"; return r; }
        url = loc;   // renamed repository
    }
    r.why = "too many redirects";
    return r;
}

// Route 2 (fallback): the API, 60 anonymous requests per hour per IP address.
Release latest_from_api(const std::wstring &api, const std::wstring &repo, int tmo, int deadline, bool http_ok) {
    Release r;
    std::wstring url = api + L"/repos/" + repo + L"/releases/latest";
    log_linef("GET %s (timeout %d ms)", narrow(url).c_str(), tmo);
    HttpResult rel = http_get_string(url, tmo, 4u << 20, deadline, http_ok);
    r.no_answer = !rel.transport_ok;
    if (rel.transport_ok && rel.status == 404) { r.kind = Release::None; r.why = "no release published yet"; return r; }
    if (!rel.transport_ok || rel.status != 200) { r.why = http_problem(rel); return r; }
    r.kind = Release::Invalid;
    Json j;
    if (!json_parse(rel.body, j) || j.type != Json::Obj) { r.why = "release response is not valid JSON"; return r; }
    const Json *tag = j.get("tag_name");
    if (!tag || tag->type != Json::Str) { r.why = "release has no tag_name"; return r; }
    r.version = parse_semver(tag->str);
    if (!r.version.valid) { r.why = "release tag is not semver: " + tag->str; return r; }
    const Json *draft = j.get("draft"), *pre = j.get("prerelease");
    if ((draft && draft->b) || (pre && pre->b)) { r.kind = Release::None; r.why = "latest release is a draft/prerelease; ignored"; return r; }
    const Json *aj = j.get("assets");
    if (aj && aj->type == Json::Arr)
        for (auto &a : aj->arr) {
            const Json *n = a.get("name"), *u = a.get("browser_download_url"), *s = a.get("size");
            if (!n || !u || n->type != Json::Str || u->type != Json::Str || !safe_asset_name(n->str)) continue;
            Asset as;
            as.name = n->str; as.url = u->str; as.size = (s && s->type == Json::Num) ? (uint64_t)s->num : 0;
            r.assets[as.name] = as;
        }
    r.kind = Release::Found;
    return r;
}

int run_impl(const L4d2UpdOptions *o, L4d2UpdReport *r) {
    Paths p;
    if (!init_paths(o, p)) return finish(r, L4D2UPD_ERROR, "cannot determine the Documents folder");
    log_open(p.logs);

    bool repack = o->mode == L4D2UPD_MODE_REPACK;
    std::string own;
    if ((repack && (!o->repack || !o->repack->replace_mod_part)) || !own_version(o, own))
        return finish(r, L4D2UPD_ERROR, "repack mode needs valid L4d2UpdRepackOps (get_mod_version, replace_mod_part)");
    log_linef("start: mode=%s current=%s exe=%s", repack ? "repack" : "mod", own.c_str(), narrow(p.exe).c_str());

    cleanup_old(p);
    drop_legacy_state(p);
    Install in = read_install(p);
    prune_installs(p, in);
    SemVer cur = effective_current(own, in);
    if (!cur.valid) return finish(r, L4D2UPD_ERROR, "current version is not valid semver: " + own);
    copy_w(r->installed_version, 64, widen(semver_string(cur)));
    if (in.valid && in.overlay && compare_semver(cur, parse_semver(own)) > 0)
        log_linef("this install is read-only and already has %s in the cache", in.version.c_str());

    if (cmd_has_flag(p.cmd, {L"--updated"})) return finish(r, L4D2UPD_SKIPPED, "started right after an update; skipping the check");
    std::string why;
    if (deferred_by(o, p, why)) return finish(r, L4D2UPD_DEFERRED, "updates deferred (" + why + ")");

    // ---- 1. query latest release ----
    std::wstring repo = (o->repo && *o->repo) ? o->repo : kDefaultRepo;
    bool own_api = o->api_base && *o->api_base;
    std::wstring api = own_api ? o->api_base : kDefaultApi;
    std::wstring web = (o->web_base && *o->web_base) ? o->web_base : own_api ? api : kDefaultWeb;
    while (!api.empty() && api.back() == L'/') api.pop_back();
    while (!web.empty() && web.back() == L'/') web.pop_back();
    int tmo = o->timeout_ms > 0 ? o->timeout_ms : 3000;
    bool http_ok = o->allow_http != 0;
    ULONGLONG t0 = GetTickCount64();
    Release rel = latest_from_web(web, repo, tmo, tmo + 500, http_ok);   // the deadline covers both routes
    if (rel.kind == Release::Failed) {
        int left = tmo + 500 - (int)(GetTickCount64() - t0);
        if (left >= 300) {
            log_line("github.com route failed: " + rel.why + "; trying the API");
            std::string first = rel.why;
            rel = latest_from_api(api, repo, std::min(tmo, left), left, http_ok);
            if (rel.kind == Release::Failed) rel.why = "github.com: " + first + "; api: " + rel.why;
        }
    }
    if (rel.kind == Release::Failed) return finish(r, L4D2UPD_OFFLINE, "update check skipped, starting with the current version: " + rel.why);
    if (rel.kind == Release::Invalid) return finish(r, L4D2UPD_ERROR, rel.why);
    std::string latestStr = rel.version.valid ? semver_string(rel.version) : "";
    copy_w(r->latest_version, 64, widen(latestStr));
    if (rel.kind == Release::None) return finish(r, L4D2UPD_UP_TO_DATE, rel.why);
    if (compare_semver(rel.version, cur) <= 0) return finish(r, L4D2UPD_UP_TO_DATE, "up to date (" + semver_string(cur) + ", latest " + latestStr + ")");
    log_linef("newer release %s found (current %s)", latestStr.c_str(), semver_string(cur).c_str());

    // ---- 2. assets ----
    std::string zipName = kModZipPrefix + latestStr + ".zip";
    bool listed = rel.download_base.empty();   // the API lists the assets; the web route has fixed urls
    auto &assets = rel.assets;
    if (!listed)
        for (const std::string &n : {std::string(kChecksumsName), zipName, kStubName}) { Asset a; a.name = n; a.url = rel.download_base + n; assets[n] = a; }
    if (!assets.count(kChecksumsName)) return finish(r, L4D2UPD_CHECKSUM_FAILED, "release has no checksums.txt; nothing installed");
    if (!assets.count(zipName)) return finish(r, L4D2UPD_ERROR, "release has no asset " + zipName);

    std::wstring work = join(join(p.cache, L"update"), widen(latestStr));
    remove_tree(work);
    if (!mkdirs(work)) return finish(r, L4D2UPD_ERROR, "cannot create " + narrow(work));

    auto fetch = [&](const Asset &a, const std::wstring &dest, std::string &fail, bool &mismatch,
                     const std::map<std::string, std::string> &sums) -> bool {
        auto it = sums.find(a.name);
        if (it == sums.end()) { fail = "no checksum for " + a.name; mismatch = true; return false; }
        std::wstring part = dest + L".part";
        log_linef("download %s", a.url.c_str());
        HttpResult d = http_get_file(widen(a.url), part, 15000, 2ull << 30, http_ok);
        if (!d.transport_ok || d.status != 200) { fail = "download of " + a.name + " failed: " + http_problem(d); DeleteFileW(part.c_str()); return false; }
        std::string hex;
        if (!sha256_file(part, hex)) { fail = "cannot hash " + a.name; DeleteFileW(part.c_str()); return false; }
        if (hex != it->second) {
            fail = "SHA-256 mismatch for " + a.name + " (expected " + it->second + ", got " + hex + ")";
            mismatch = true; DeleteFileW(part.c_str());
            return false;
        }
        if (!MoveFileExW(part.c_str(), dest.c_str(), MOVEFILE_REPLACE_EXISTING)) { fail = "cannot finalize download"; return false; }
        return true;
    };

    HttpResult cs = http_get_string(widen(assets[kChecksumsName].url), 15000, 1u << 20, 0, http_ok);
    if (!cs.transport_ok || cs.status != 200) {
        remove_tree(work);
        if (!listed && cs.transport_ok && cs.status == 404) return finish(r, L4D2UPD_CHECKSUM_FAILED, "release has no checksums.txt; nothing installed");
        return finish(r, L4D2UPD_ERROR, "cannot download checksums.txt: " + http_problem(cs) + "; nothing installed");
    }
    auto sums = parse_checksums(cs.body);
    log_linef("checksums.txt: %d entries", (int)sums.size());

    std::wstring zipPath = join(work, widen(zipName));
    std::string fail;
    bool mismatch = false;
    if (!fetch(assets[zipName], zipPath, fail, mismatch, sums)) {
        remove_tree(work);
        return finish(r, mismatch ? L4D2UPD_CHECKSUM_FAILED : L4D2UPD_ERROR, fail + "; nothing installed");
    }
    log_line("checksum OK for " + zipName);

    // ---- 3. install ----
    // Read-only install folder: the new mod stays in the cache, in a folder of this install and this version.
    auto to_overlay = [&](const std::wstring &from, const std::string &msg) -> int {
        std::wstring overlay = in.overlay_dir(latestStr);
        std::string err;
        if (in.key.empty() || !mkdirs(in.overlays) ||
            !commit_dir(from, overlay, [](const std::wstring &) { return false; }, 3000, err)) {
            remove_tree(work);
            return finish(r, L4D2UPD_ERROR, "cannot move the mod to the cache: " + err);
        }
        write_install(p, in, latestStr, true);
        remove_tree(work);
        r->used_cache_fallback = 1;
        copy_w(r->active_mod_dir, 520, overlay);
        copy_w(r->installed_version, 64, widen(latestStr));
        return finish(r, L4D2UPD_UPDATED, msg + narrow(overlay));
    };
    if (!repack) {
        std::wstring stage = join(work, L"stage");
        std::vector<std::string> files;
        std::string err;
        if (!zip_extract(zipPath, stage, files, err)) { remove_tree(work); return finish(r, L4D2UPD_ERROR, "cannot unpack mod package: " + err + "; nothing installed"); }
        log_linef("unpacked %d files", (int)files.size());
        if (dir_writable(p.root)) {
            std::vector<std::wstring> olds;
            bool code = false;
            int changed = 0;
            if (apply_in_place(stage, files, p.root, p.exe, olds, code, changed, err) != 0) {
                remove_tree(work);
                return finish(r, L4D2UPD_ERROR, "install failed, rolled back: " + err);
            }
            add_cleanup(p, olds);
            write_install(p, in, latestStr, false);
            remove_tree(work);
            r->restart_required = code ? 1 : 0;
            copy_w(r->installed_version, 64, widen(latestStr));
            log_linef("installed %s in place: %d file(s) changed, restart %s", latestStr.c_str(), changed, code ? "required" : "not required");
            if (code && o->relaunch && relaunch(p)) return finish(r, L4D2UPD_RESTARTING, "updated to " + latestStr + "; restarted the new exe");
            return finish(r, L4D2UPD_UPDATED, "updated to " + latestStr + (code ? " (restart required)" : ""));
        }
        // read-only install dir: keep the new mod in the cache
        log_linef("install dir %s is not writable; using cache fallback", narrow(p.root).c_str());
        return to_overlay(stage, "updated to " + latestStr + " in the cache (install dir read-only); load mod files from ");
    }

    // repack: only replace the mod part and the stub (6.1). Both are downloaded and verified before anything is
    // replaced, so a failed download never leaves a new mod part with an old stub.
    std::wstring stubPath;
    if (o->repack->replace_stub && o->repack->get_stub_sha256 && assets.count(kStubName) && sums.count(kStubName)) {
        char cur_hex[65] = {};
        if (o->repack->get_stub_sha256(o->repack->user, cur_hex) == L4D2UPD_OPS_OK && lower(cur_hex) != sums[kStubName]) {
            stubPath = join(work, L"stub.exe");
            if (!fetch(assets[kStubName], stubPath, fail, mismatch, sums)) {
                remove_tree(work);
                return finish(r, mismatch ? L4D2UPD_CHECKSUM_FAILED : L4D2UPD_ERROR, fail + "; nothing installed");
            }
            log_line("checksum OK for " + kStubName);
        }
    }
    int rc = o->repack->replace_mod_part(o->repack->user, zipPath.c_str(), widen(latestStr).c_str());
    if (rc == L4D2UPD_OPS_READONLY) {
        log_line("repack location is read-only; using cache fallback");
        std::wstring stage = join(work, L"stage");
        std::vector<std::string> files;
        std::string err;
        if (!zip_extract(zipPath, stage, files, err)) { remove_tree(work); return finish(r, L4D2UPD_ERROR, "cannot unpack mod to cache: " + err); }
        return to_overlay(stage, "mod part " + latestStr + " placed in the cache (repack read-only): ");
    }
    if (rc != L4D2UPD_OPS_OK) { remove_tree(work); return finish(r, L4D2UPD_ERROR, "repack failed to replace the mod part; nothing changed"); }
    copy_w(r->installed_version, 64, widen(latestStr));
    r->restart_required = 1;

    if (!stubPath.empty())
        log_linef("replace_stub returned %d", o->repack->replace_stub(o->repack->user, stubPath.c_str(), widen(latestStr).c_str()));
    write_install(p, in, latestStr, false);
    remove_tree(work);
    log_linef("repack mod part updated to %s", latestStr.c_str());
    if (o->relaunch && relaunch(p)) return finish(r, L4D2UPD_RESTARTING, "mod part updated to " + latestStr + "; restarted the repack");
    return finish(r, L4D2UPD_UPDATED, "mod part updated to " + latestStr + " (restart required)");
}

} // namespace

extern "C" {

int l4d2upd_run(const L4d2UpdOptions *o, L4d2UpdReport *r) {
    if (!r) return L4D2UPD_ERROR;
    size_t sz = r->size;
    memset(r, 0, sizeof *r);
    r->size = sz ? sz : sizeof *r;
    r->status = L4D2UPD_ERROR;
    if (!o || o->size < sizeof(void *)) { copy_w(r->message, 512, L"invalid options"); return L4D2UPD_ERROR; }
    int rc = L4D2UPD_ERROR;
    try {
        rc = run_impl(o, r);
    } catch (const std::exception &e) {
        rc = finish(r, L4D2UPD_ERROR, std::string("internal error: ") + e.what());
    } catch (...) {
        rc = finish(r, L4D2UPD_ERROR, "internal error");
    }
    log_close();
    return rc;
}

int l4d2upd_active_overlay(const L4d2UpdOptions *o, wchar_t *buf, size_t cap) {
    Paths p;
    if (!o || !buf || !cap || !init_paths(o, p)) return 0;
    std::string own;
    Install in = read_install(p);
    if (!in.valid || !in.overlay || !own_version(o, own)) return 0;
    SemVer cur = parse_semver(own);
    if (cur.valid && compare_semver(parse_semver(in.version), cur) <= 0) return 0;
    copy_w(buf, cap, in.overlay_dir(in.version));
    return 1;
}

int l4d2upd_updates_deferred(const L4d2UpdOptions *o) {
    Paths p;
    if (!o || !init_paths(o, p)) return 0;
    std::string why;
    return deferred_by(o, p, why) ? 1 : 0;
}

int l4d2upd_replace_file_inplace(const wchar_t *target, const wchar_t *newfile) {
    if (!target || !newfile) return 0;
    std::wstring t = target, old = t + L".old";
    bool had = file_exists(t);
    if (had) {
        SetFileAttributesW(old.c_str(), FILE_ATTRIBUTE_NORMAL);
        DeleteFileW(old.c_str());
        if (!move_retry(t, old, 0)) return 0;
    }
    if (!move_retry(newfile, t, MOVEFILE_REPLACE_EXISTING | MOVEFILE_COPY_ALLOWED)) {
        DWORD e = GetLastError();
        if (had) move_retry(old, t, MOVEFILE_REPLACE_EXISTING);
        SetLastError(e);
        return 0;
    }
    return 1;
}

} // extern "C"
