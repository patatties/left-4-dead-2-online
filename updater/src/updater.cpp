#include "../include/l4d2_updater.h"
#include "internal.h"
#include <shellapi.h>
#include <cstdlib>
#include <cstring>
#include <algorithm>

using namespace upd;

namespace {

const wchar_t *kDefaultRepo = L"patatties/left-4-dead-2-online";
const wchar_t *kDefaultApi = L"https://api.github.com";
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

std::wstring state_path(const Paths &p) { return join(p.cache, L"updater.state"); }
struct State { std::string mod_version, overlay_dir; };
State read_state(const Paths &p) {
    auto m = read_kv(state_path(p));
    State s;
    if (m.count("mod_version")) s.mod_version = m["mod_version"];
    if (m.count("overlay_dir")) s.overlay_dir = m["overlay_dir"];
    return s;
}
void write_state(const Paths &p, const State &s) {
    mkdirs(p.cache);
    std::string t = "mod_version=" + s.mod_version + "\r\noverlay_dir=" + s.overlay_dir + "\r\n";
    write_file(state_path(p), t.data(), t.size());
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

std::string host_of(const std::string &url) {
    size_t s = url.find("://");
    if (s == std::string::npos) return "";
    s += 3;
    size_t e = url.find_first_of("/:?", s);
    return lower(url.substr(s, e == std::string::npos ? std::string::npos : e - s));
}
bool ends_with(const std::string &s, const std::string &x) { return s.size() >= x.size() && s.compare(s.size() - x.size(), x.size(), x) == 0; }
bool url_allowed(const std::string &url, bool allow_http) {
    if (allow_http) return url.compare(0, 7, "http://") == 0 || url.compare(0, 8, "https://") == 0;
    if (url.compare(0, 8, "https://") != 0) return false;
    std::string h = host_of(url);
    return h == "github.com" || ends_with(h, ".github.com") || ends_with(h, ".githubusercontent.com");
}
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
        if (it->had_old) MoveFileExW(it->old.c_str(), it->target.c_str(), MOVEFILE_REPLACE_EXISTING);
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
            if (!MoveFileExW(dst.c_str(), ap.old.c_str(), 0)) { err = "cannot rename " + rel + " to .old (err " + std::to_string(GetLastError()) + ")"; rollback(done); return 1; }
            ap.had_old = true;
        }
        done.push_back(ap);
        if (!MoveFileExW(src.c_str(), dst.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_COPY_ALLOWED)) {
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

SemVer effective_current(const std::string &compiled, const State &st) {
    SemVer c = parse_semver(compiled);
    SemVer s = parse_semver(st.mod_version);
    if (s.valid && (!c.valid || compare_semver(s, c) > 0)) return s;
    return c;
}

int run_impl(const L4d2UpdOptions *o, L4d2UpdReport *r) {
    Paths p;
    if (!init_paths(o, p)) return finish(r, L4D2UPD_ERROR, "cannot determine the Documents folder");
    log_open(p.logs);

    bool repack = o->mode == L4D2UPD_MODE_REPACK;
    std::string compiled;
    if (repack) {
        wchar_t vb[64] = {};
        if (!o->repack || !o->repack->get_mod_version || !o->repack->replace_mod_part || o->repack->get_mod_version(o->repack->user, vb, 64) != L4D2UPD_OPS_OK)
            return finish(r, L4D2UPD_ERROR, "repack mode needs valid L4d2UpdRepackOps (get_mod_version, replace_mod_part)");
        compiled = narrow(vb);
    } else {
        compiled = o->current_version ? narrow(o->current_version) : "";
    }
    log_linef("start: mode=%s current=%s exe=%ls", repack ? "repack" : "mod", compiled.c_str(), p.exe.c_str());

    cleanup_old(p);
    State st = read_state(p);
    SemVer cur = effective_current(compiled, st);
    if (!cur.valid) return finish(r, L4D2UPD_ERROR, "current version is not valid semver: " + compiled);
    copy_w(r->installed_version, 64, widen(semver_string(cur)));

    if (cmd_has_flag(p.cmd, {L"--updated"})) return finish(r, L4D2UPD_SKIPPED, "started right after an update; skipping the check");
    std::string why;
    if (deferred_by(o, p, why)) return finish(r, L4D2UPD_DEFERRED, "updates deferred (" + why + ")");

    // ---- 1. query latest release ----
    std::wstring repo = (o->repo && *o->repo) ? o->repo : kDefaultRepo;
    std::wstring api = (o->api_base && *o->api_base) ? o->api_base : kDefaultApi;
    while (!api.empty() && api.back() == L'/') api.pop_back();
    int tmo = o->timeout_ms > 0 ? o->timeout_ms : 3000;
    bool http_ok = o->allow_http != 0;
    std::wstring url = api + L"/repos/" + repo + L"/releases/latest";
    log_linef("GET %ls (timeout %d ms)", url.c_str(), tmo);
    HttpResult rel = http_get_string(url, tmo, 4u << 20, tmo + 500, http_ok);
    if (!rel.transport_ok)
        return finish(r, L4D2UPD_OFFLINE, "update check skipped: " + (rel.timed_out ? std::string("timeout") : rel.error) + " (win32 " + std::to_string(rel.werr) + ")");
    if (rel.status == 404) return finish(r, L4D2UPD_UP_TO_DATE, "no release published yet");
    if (rel.status != 200) return finish(r, L4D2UPD_OFFLINE, "update check skipped: HTTP " + std::to_string(rel.status) + " (rate limit or server problem)");
    Json j;
    if (!json_parse(rel.body, j) || j.type != Json::Obj) return finish(r, L4D2UPD_ERROR, "release response is not valid JSON");
    const Json *tag = j.get("tag_name");
    if (!tag || tag->type != Json::Str) return finish(r, L4D2UPD_ERROR, "release has no tag_name");
    const Json *draft = j.get("draft"), *pre = j.get("prerelease");
    SemVer latest = parse_semver(tag->str);
    if (!latest.valid) return finish(r, L4D2UPD_ERROR, "release tag is not semver: " + tag->str);
    std::string latestStr = semver_string(latest);
    copy_w(r->latest_version, 64, widen(latestStr));
    if ((draft && draft->b) || (pre && pre->b)) return finish(r, L4D2UPD_UP_TO_DATE, "latest release is a draft/prerelease; ignored");
    if (compare_semver(latest, cur) <= 0) return finish(r, L4D2UPD_UP_TO_DATE, "up to date (" + semver_string(cur) + ", latest " + latestStr + ")");
    log_linef("newer release %s found (current %s)", latestStr.c_str(), semver_string(cur).c_str());

    // ---- 2. assets ----
    std::map<std::string, Asset> assets;
    const Json *aj = j.get("assets");
    if (aj && aj->type == Json::Arr)
        for (auto &a : aj->arr) {
            const Json *n = a.get("name"), *u = a.get("browser_download_url"), *s = a.get("size");
            if (!n || !u || n->type != Json::Str || u->type != Json::Str || !safe_asset_name(n->str)) continue;
            Asset as;
            as.name = n->str; as.url = u->str; as.size = (s && s->type == Json::Num) ? (uint64_t)s->num : 0;
            assets[as.name] = as;
        }
    std::string zipName = kModZipPrefix + latestStr + ".zip";
    if (!assets.count(kChecksumsName)) return finish(r, L4D2UPD_CHECKSUM_FAILED, "release has no checksums.txt; nothing installed");
    if (!assets.count(zipName)) return finish(r, L4D2UPD_ERROR, "release has no asset " + zipName);

    std::wstring work = join(join(p.cache, L"update"), widen(latestStr));
    remove_tree(work);
    if (!mkdirs(work)) return finish(r, L4D2UPD_ERROR, "cannot create " + narrow(work));

    auto fetch = [&](const Asset &a, const std::wstring &dest, std::string &fail, bool &mismatch,
                     const std::map<std::string, std::string> &sums) -> bool {
        if (!url_allowed(a.url, http_ok)) { fail = "asset url not allowed: " + a.url; return false; }
        auto it = sums.find(a.name);
        if (it == sums.end()) { fail = "no checksum for " + a.name; mismatch = true; return false; }
        std::wstring part = dest + L".part";
        log_linef("download %s (%llu bytes)", a.name.c_str(), (unsigned long long)a.size);
        HttpResult d = http_get_file(widen(a.url), part, 15000, 2ull << 30, http_ok);
        if (!d.transport_ok || d.status != 200) { fail = "download failed: " + (d.error.empty() ? "HTTP " + std::to_string(d.status) : d.error); DeleteFileW(part.c_str()); return false; }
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
    if (!url_allowed(assets[kChecksumsName].url, http_ok) || !cs.transport_ok || cs.status != 200)
        return finish(r, L4D2UPD_ERROR, "cannot download checksums.txt; nothing installed");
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
    State ns = st;
    ns.mod_version = latestStr;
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
            ns.overlay_dir.clear();
            write_state(p, ns);
            remove_tree(join(p.cache, L"mod-overlay"));
            remove_tree(work);
            r->restart_required = code ? 1 : 0;
            copy_w(r->installed_version, 64, widen(latestStr));
            log_linef("installed %s in place: %d file(s) changed, restart %s", latestStr.c_str(), changed, code ? "required" : "not required");
            if (code && o->relaunch && relaunch(p)) return finish(r, L4D2UPD_RESTARTING, "updated to " + latestStr + "; restarted the new exe");
            return finish(r, L4D2UPD_UPDATED, "updated to " + latestStr + (code ? " (restart required)" : ""));
        }
        // read-only install dir: keep the new mod in the cache
        log_linef("install dir %ls is not writable; using cache fallback", p.root.c_str());
        std::wstring overlay = join(p.cache, L"mod-overlay");
        remove_tree(overlay);
        if (!MoveFileExW(stage.c_str(), overlay.c_str(), MOVEFILE_COPY_ALLOWED)) { remove_tree(work); return finish(r, L4D2UPD_ERROR, "cannot move mod to cache"); }
        ns.overlay_dir = narrow(overlay);
        write_state(p, ns);
        remove_tree(work);
        r->used_cache_fallback = 1;
        copy_w(r->active_mod_dir, 520, overlay);
        copy_w(r->installed_version, 64, widen(latestStr));
        return finish(r, L4D2UPD_UPDATED, "updated to " + latestStr + " in the cache (install dir read-only); load mod files from " + narrow(overlay));
    }

    // repack: only replace the mod part (6.1)
    int rc = o->repack->replace_mod_part(o->repack->user, zipPath.c_str(), widen(latestStr).c_str());
    if (rc == L4D2UPD_OPS_READONLY) {
        log_line("repack location is read-only; using cache fallback");
        std::wstring overlay = join(p.cache, L"mod-overlay");
        remove_tree(overlay);
        std::vector<std::string> files;
        std::string err;
        if (!zip_extract(zipPath, overlay, files, err)) { remove_tree(overlay); remove_tree(work); return finish(r, L4D2UPD_ERROR, "cannot unpack mod to cache: " + err); }
        ns.overlay_dir = narrow(overlay);
        write_state(p, ns);
        remove_tree(work);
        r->used_cache_fallback = 1;
        copy_w(r->active_mod_dir, 520, overlay);
        copy_w(r->installed_version, 64, widen(latestStr));
        return finish(r, L4D2UPD_UPDATED, "mod part " + latestStr + " placed in the cache (repack read-only)");
    }
    if (rc != L4D2UPD_OPS_OK) { remove_tree(work); return finish(r, L4D2UPD_ERROR, "repack failed to replace the mod part; nothing changed"); }
    ns.overlay_dir.clear();
    ns.mod_version = latestStr;
    write_state(p, ns);
    remove_tree(join(p.cache, L"mod-overlay"));
    copy_w(r->installed_version, 64, widen(latestStr));
    r->restart_required = 1;

    // optional: new stub as a separate asset
    if (o->repack->replace_stub && o->repack->get_stub_sha256 && assets.count(kStubName) && sums.count(kStubName)) {
        char cur_hex[65] = {};
        if (o->repack->get_stub_sha256(o->repack->user, cur_hex) == L4D2UPD_OPS_OK && lower(cur_hex) != sums[kStubName]) {
            std::wstring stubPath = join(work, L"stub.exe");
            std::string f2;
            bool mm = false;
            if (fetch(assets[kStubName], stubPath, f2, mm, sums)) {
                int sr = o->repack->replace_stub(o->repack->user, stubPath.c_str(), widen(latestStr).c_str());
                log_linef("replace_stub returned %d", sr);
            } else log_line("stub update skipped: " + f2);
        }
    }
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
    State st = read_state(p);
    SemVer ov = parse_semver(st.mod_version), cur = parse_semver(o->current_version ? narrow(o->current_version) : "");
    if (st.overlay_dir.empty() || !ov.valid) return 0;
    std::wstring d = widen(st.overlay_dir);
    if (!dir_exists(d) || (cur.valid && compare_semver(ov, cur) <= 0)) return 0;
    copy_w(buf, cap, d);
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
        if (!MoveFileExW(t.c_str(), old.c_str(), 0)) return 0;
    }
    if (!MoveFileExW(newfile, t.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_COPY_ALLOWED)) {
        DWORD e = GetLastError();
        if (had) MoveFileExW(old.c_str(), t.c_str(), MOVEFILE_REPLACE_EXISTING);
        SetLastError(e);
        return 0;
    }
    return 1;
}

} // extern "C"
