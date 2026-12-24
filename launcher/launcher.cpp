// left-4-dead-2.exe - launcher stub for Left 4 Dead 2 Online (TwoFly entry, and the repack stub).
//
// Order of work on every start:
//   1. Resolve state root  Documents\My Games\Left 4 Dead 2\  (SHGetKnownFolderPath(FOLDERID_Documents))
//      and create config\ saves\ logs\ cache\.
//   2. Mod root: payload appended to this exe (repack) -> extracted to cache\mod\<hash>\,
//      otherwise the folder above this exe (mod package / build\package).
//      Repack with vanilla part (container v2): check the .bin files next to the exe.
//   3. Updater (RunUpdater -> l4d2upd_run from mod\updater, linked in), then mod-file check.
//   4. Steam client: started with -silent when it is not running, then wait for the login. Game root: the Steam install of L4D2 (registry + libraryfolders.vdf),
//      read-only; or, for a repack with vanilla part, its copy unpacked to cache\vanilla\<buildid>\.
//   5. Build the -game dir (cache\game\left4dead2) with display\tools\Build-DisplayOverlay.ps1.
//   6. Start left4dead2.exe SUSPENDED with -insecure -game <dir> ..., inject
//      l4d2mod_redirect.dll, resume. Refuse if -insecure cannot be guaranteed.
//
// Nothing is written into the Steam folder or next to this exe.

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <shellapi.h>
#include <shlobj.h>
#include <knownfolders.h>
#include <tlhelp32.h>
#include <bcrypt.h>
#include <winver.h>
#include <string>
#include <vector>
#include <cstdio>
#include <cstdarg>
#include <cwctype>
#include <atomic>
#include <thread>
#include <mutex>
#include <algorithm>
#include <unordered_map>
#include "../redirect/l4d2mod_shared.h"
#include "../updater/include/l4d2_updater.h"
#include "../updater/src/internal.h"   // upd::zip_extract, upd::json_parse

#ifndef L4D2MOD_VERSION
#define L4D2MOD_VERSION "0.0.0"
#endif
#ifndef L4D2MOD_COMMIT
#define L4D2MOD_COMMIT "nogit"
#endif
#ifndef L4D2MOD_RELEASE
#define L4D2MOD_RELEASE 0
#endif
#define W_(x) L##x
#define W(x) W_(x)

static const wchar_t* kTitle = L"Left 4 Dead 2 Online";
static const wchar_t* kExpectedBuild = L"26770911";

// Exit codes of the launcher.
enum {
    EXIT_OK = 0,
    EXIT_REFUSED = 10,      // a safety rule refused the start (-insecure, running game, ...)
    EXIT_SETUP = 11,        // paths, Steam install or mod files not found
    EXIT_INJECT = 12,       // redirect DLL could not be loaded; game was terminated
    EXIT_START = 13,        // CreateProcess failed
};


// ---------------------------------------------------------------- options
struct Options {
    bool dryRun = false, test = false, quiet = false, noUpdate = false, updateOnly = false, updated = false, verifyVanilla = false;
    std::wstring steamDir, documents, target, window, renderer, updateApi, lan;
    std::vector<std::wstring> gameArgs;
} opt;

struct Paths {
    std::wstring self, selfDir;
    std::wstring root, config, saves, logs, cache;
    std::wstring modRoot, redirectDll;
    std::wstring steamDir, gameExe, gameDir;
    bool repack = false;
} P;

// ---------------------------------------------------------------- logging
static std::wstring g_logBuf;
static HANDLE g_logFile = INVALID_HANDLE_VALUE;
static bool g_console = false;

static void Log(const wchar_t* fmt, ...) {
    wchar_t buf[4096];
    va_list ap; va_start(ap, fmt);
    _vsnwprintf_s(buf, _TRUNCATE, fmt, ap);
    va_end(ap);
    SYSTEMTIME st; GetLocalTime(&st);
    wchar_t line[4200];
    _snwprintf_s(line, _TRUNCATE, L"%02d:%02d:%02d %s\r\n", st.wHour, st.wMinute, st.wSecond, buf);
    if (g_console) {
        DWORD w; HANDLE h = GetStdHandle(STD_OUTPUT_HANDLE);
        if (h && h != INVALID_HANDLE_VALUE) {
            std::wstring s = line;
            int n = WideCharToMultiByte(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0, nullptr, nullptr);
            std::string u(n, '\0');
            WideCharToMultiByte(CP_UTF8, 0, s.c_str(), (int)s.size(), &u[0], n, nullptr, nullptr);
            WriteFile(h, u.data(), (DWORD)u.size(), &w, nullptr);
        }
    }
    if (g_logFile == INVALID_HANDLE_VALUE) { g_logBuf += line; return; }
    std::wstring s = line;
    int n = WideCharToMultiByte(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0, nullptr, nullptr);
    std::string u(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, s.c_str(), (int)s.size(), &u[0], n, nullptr, nullptr);
    DWORD w; WriteFile(g_logFile, u.data(), (DWORD)u.size(), &w, nullptr);
}

// After an update the old launcher starts the new one and only then exits, so both run for a moment.
// This version shares its log for renaming: the new launcher moves it to launcher.prev.log and the last lines of
// the old one still end up there. v0.1.0 and v0.1.1 do not share it: wait for them (they exit at once).
static void OpenLogFile() {
    std::wstring path = P.logs + L"launcher.log";
    const DWORD share = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
    ULONGLONG t0 = GetTickCount64(), limit = opt.updated ? 10000 : 500;
    for (;;) {
        bool moved = MoveFileExW(path.c_str(), (P.logs + L"launcher.prev.log").c_str(), MOVEFILE_REPLACE_EXISTING) != 0 ||
                     GetLastError() == ERROR_FILE_NOT_FOUND;
        if (moved) g_logFile = CreateFileW(path.c_str(), GENERIC_WRITE, share, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (g_logFile != INVALID_HANDLE_VALUE || GetTickCount64() - t0 >= limit) break;
        Sleep(50);
    }
    if (g_logFile == INVALID_HANDLE_VALUE) {
        // Still held (an old launcher whose game is running): never lose the log of this start.
        g_logFile = CreateFileW((P.logs + L"launcher.2.log").c_str(), GENERIC_WRITE, share, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        Log(L"launcher.log is in use by another program; writing launcher.2.log");
    }
    if (g_logFile != INVALID_HANDLE_VALUE && !g_logBuf.empty()) {
        std::wstring b; b.swap(g_logBuf);
        int n = WideCharToMultiByte(CP_UTF8, 0, b.c_str(), (int)b.size(), nullptr, 0, nullptr, nullptr);
        std::string u(n, '\0');
        WideCharToMultiByte(CP_UTF8, 0, b.c_str(), (int)b.size(), &u[0], n, nullptr, nullptr);
        DWORD w; WriteFile(g_logFile, u.data(), (DWORD)u.size(), &w, nullptr);
    }
}

static int g_failCode = EXIT_SETUP;   // code of the last Fail()
// Fatal error: log, and show a message box only in interactive use (never in --test/--quiet/--dry-run).
static int Fail(int code, const wchar_t* fmt, ...) {
    wchar_t buf[2048];
    va_list ap; va_start(ap, fmt);
    _vsnwprintf_s(buf, _TRUNCATE, fmt, ap);
    va_end(ap);
    Log(L"ERROR (%d): %s", code, buf);
    g_failCode = code;
    if (!opt.quiet && !opt.test && !opt.dryRun && !g_console)
        MessageBoxW(nullptr, buf, kTitle, MB_OK | MB_ICONERROR);
    return code;
}

// ---------------------------------------------------------------- small helpers
static bool EqI(const std::wstring& a, const wchar_t* b) { return l4d2mod::EqualsI(a, b); }
static bool FileExists(const std::wstring& p) { DWORD a = GetFileAttributesW(p.c_str()); return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY); }
static bool DirExists(const std::wstring& p) { DWORD a = GetFileAttributesW(p.c_str()); return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY); }
static std::wstring Parent(const std::wstring& p) { size_t c = p.find_last_of(L"\\/"); return c == std::wstring::npos ? L"" : p.substr(0, c); }
static std::wstring Leaf(const std::wstring& p) { size_t c = p.find_last_of(L"\\/"); return c == std::wstring::npos ? p : p.substr(c + 1); }
static std::wstring Slash(std::wstring p) { if (!p.empty() && p.back() != L'\\') p += L'\\'; return p; }
static std::wstring NoSlash(std::wstring p) { while (p.size() > 3 && (p.back() == L'\\' || p.back() == L'/')) p.pop_back(); return p; }
static bool StartsWithI(const std::wstring& s, const wchar_t* prefix) {
    size_t n = wcslen(prefix);
    return s.size() >= n && CompareStringOrdinal(s.c_str(), (int)n, prefix, (int)n, TRUE) == CSTR_EQUAL;
}
static bool g_vfsMode = false;              // repack: vanilla files are read from the .bins by the VFS in the redirect DLL
static std::wstring g_loaderDir;            // temp folder with the loader subset (removed when the game exits)
static std::unordered_map<std::wstring, size_t> g_vanMap;   // lowercase relative path -> index in V.entries
static std::wstring LowerW(std::wstring s) { for (auto& c : s) c = towlower(c); return s; }
static std::wstring Full(const std::wstring& p) {
    wchar_t buf[2048]; DWORD n = GetFullPathNameW(p.c_str(), 2048, buf, nullptr);
    return (n && n < 2048) ? NoSlash(buf) : p;
}

static bool MakeDirs(const std::wstring& dir) {
    if (dir.empty() || DirExists(dir)) return true;
    MakeDirs(Parent(dir));
    return CreateDirectoryW(dir.c_str(), nullptr) || GetLastError() == ERROR_ALREADY_EXISTS;
}

static bool ReadAll(const std::wstring& path, std::string& out) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER sz; GetFileSizeEx(h, &sz);
    out.resize((size_t)sz.QuadPart);
    DWORD got = 0; BOOL ok = sz.QuadPart == 0 || ReadFile(h, &out[0], (DWORD)sz.QuadPart, &got, nullptr);
    CloseHandle(h);
    return ok && got == (DWORD)sz.QuadPart;
}
static bool WriteAll(const std::wstring& path, const void* data, size_t len) {
    MakeDirs(Parent(path));
    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD w = 0; BOOL ok = len == 0 || WriteFile(h, data, (DWORD)len, &w, nullptr);
    CloseHandle(h);
    return ok && w == len;
}
static std::wstring FromUtf8(const std::string& s) {
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), &w[0], n);
    return w;
}
static std::string ToUtf8(const std::wstring& s) {
    int n = WideCharToMultiByte(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0, nullptr, nullptr);
    std::string u(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, s.data(), (int)s.size(), &u[0], n, nullptr, nullptr);
    return u;
}

static bool Sha256(const void* data, size_t len, unsigned char out[32]) {
    BCRYPT_ALG_HANDLE alg = nullptr; BCRYPT_HASH_HANDLE h = nullptr; bool ok = false;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) == 0) {
        if (BCryptCreateHash(alg, &h, nullptr, 0, nullptr, 0, 0) == 0) {
            ok = BCryptHashData(h, (PUCHAR)data, (ULONG)len, 0) == 0 && BCryptFinishHash(h, out, 32, 0) == 0;
            BCryptDestroyHash(h);
        }
        BCryptCloseAlgorithmProvider(alg, 0);
    }
    return ok;
}
static std::wstring Hex(const unsigned char* p, size_t n) {
    static const wchar_t* d = L"0123456789ABCDEF"; std::wstring s;
    for (size_t i = 0; i < n; ++i) { s += d[p[i] >> 4]; s += d[p[i] & 15]; }
    return s;
}

// Quote one argument for CreateProcess (MS C runtime rules).
static std::wstring Quote(const std::wstring& a) {
    if (!a.empty() && a.find_first_of(L" \t\"") == std::wstring::npos) return a;
    std::wstring r = L"\""; size_t bs = 0;
    for (wchar_t c : a) {
        if (c == L'\\') { ++bs; continue; }
        if (c == L'"') { r.append(bs * 2 + 1, L'\\'); r += c; bs = 0; continue; }
        r.append(bs, L'\\'); bs = 0; r += c;
    }
    r.append(bs * 2, L'\\'); r += L'"';
    return r;
}

// The engine reads its command line and gameinfo paths as ANSI. Make a path ANSI-safe.
static bool AnsiSafe(const std::wstring& in, std::wstring& out) {
    BOOL lossy = FALSE;
    WideCharToMultiByte(CP_ACP, WC_NO_BEST_FIT_CHARS, in.c_str(), -1, nullptr, 0, nullptr, &lossy);
    if (!lossy) { out = in; return true; }
    wchar_t buf[1024];
    DWORD n = GetShortPathNameW(in.c_str(), buf, 1024);
    if (!n || n >= 1024) return false;
    lossy = FALSE;
    WideCharToMultiByte(CP_ACP, WC_NO_BEST_FIT_CHARS, buf, -1, nullptr, 0, nullptr, &lossy);
    if (lossy) return false;
    out = buf;
    return true;
}

static bool ProcessRunning(const wchar_t* exe, DWORD exceptPid, DWORD* foundPid = nullptr) {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return false;
    PROCESSENTRY32W pe{ sizeof(pe) }; bool found = false;
    for (BOOL ok = Process32FirstW(snap, &pe); ok; ok = Process32NextW(snap, &pe)) {
        if (_wcsicmp(pe.szExeFile, exe) == 0 && pe.th32ProcessID != exceptPid) {
            found = true; if (foundPid) *foundPid = pe.th32ProcessID; break;
        }
    }
    CloseHandle(snap);
    return found;
}

// ---------------------------------------------------------------- arguments
static void PrintHelp() {
    Log(L"usage: left-4-dead-2.exe [launcher options] [game arguments]");
    Log(L"  --test             windowed 1280x720, -novid -nosound, no focus steal, no dialogs");
    Log(L"  --dry-run          resolve everything and print the command line, do not start");
    Log(L"  --quiet            no message boxes");
    Log(L"  --no-update        skip the updater hook");
    Log(L"  --update-only      run the updater, then exit without starting the game");
    Log(L"  --verify-vanilla   repack: re-hash every unpacked game file (repairs damaged files)");
    Log(L"  --update-api <url> tests only (with --test): use a local mock of the GitHub API");
    Log(L"  --renderer=vulkan|dx9            override config\\launcher.ini");
    Log(L"  --window=borderless|windowed|fullscreen|game");
    Log(L"  --lan, --lan=0|1   kept for old shortcuts; joining by IP works without it (see README, Multiplayer)");
    Log(L"  --steam-dir <dir>  Left 4 Dead 2 install dir (default: found via Steam)");
    Log(L"  --documents <dir>  replace the Documents folder (tests only)");
    Log(L"  --target <exe>     start this exe instead of left4dead2.exe (tests only)");
    Log(L"Game arguments are passed on. -insecure is always added; -secure and -game are refused.");
}

static bool ParseArgs(int& exitCode) {
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    for (int i = 1; i < argc; ++i) {
        std::wstring a = argv[i];
        auto next = [&](std::wstring& dst) { if (i + 1 < argc) dst = argv[++i]; };
        if (a == L"--dry-run") opt.dryRun = true;
        else if (a == L"--test") opt.test = true;
        else if (a == L"--quiet") opt.quiet = true;
        else if (a == L"--no-update" || a == L"--defer-updates") opt.noUpdate = true;   // read by the updater
        else if (a == L"--update-only") opt.updateOnly = true;
        else if (a == L"--verify-vanilla") opt.verifyVanilla = true;
        else if (a == L"--update-api") next(opt.updateApi);
        else if (a == L"--updated") opt.updated = true;                               // set by the updater on relaunch
        else if (a == L"--steam-dir") next(opt.steamDir);
        else if (a == L"--documents") next(opt.documents);
        else if (a == L"--target") next(opt.target);
        else if (a.rfind(L"--window=", 0) == 0) opt.window = a.substr(9);
        else if (a.rfind(L"--renderer=", 0) == 0) opt.renderer = a.substr(11);
        else if (a == L"--lan") opt.lan = L"1";
        else if (a.rfind(L"--lan=", 0) == 0) opt.lan = a.substr(6);
        else if (a == L"--help" || a == L"-?" ) { PrintHelp(); exitCode = EXIT_OK; LocalFree(argv); return false; }
        else if (a.rfind(L"--", 0) == 0) { exitCode = Fail(EXIT_REFUSED, L"Unknown launcher option %s", a.c_str()); LocalFree(argv); return false; }
        else if (EqI(a, L"-noupdate")) opt.noUpdate = true;                          // updater flag, not for the game
        else opt.gameArgs.push_back(a);
    }
    LocalFree(argv);
    if (!opt.updateApi.empty() && !opt.test) { exitCode = Fail(EXIT_REFUSED, L"--update-api is only allowed together with --test"); return false; }
    return true;
}

// ---------------------------------------------------------------- state root (§5.4)
static bool ResolveStateRoot() {
    std::wstring docs = opt.documents;
    if (docs.empty()) {
        PWSTR p = nullptr;
        if (FAILED(SHGetKnownFolderPath(FOLDERID_Documents, 0, nullptr, &p))) return false;
        docs = p; CoTaskMemFree(p);
    }
    P.root = Slash(Full(docs)) + L"My Games\\Left 4 Dead 2\\";
    P.config = P.root + L"config\\";
    P.saves = P.root + L"saves\\";
    P.logs = P.root + L"logs\\";
    P.cache = P.root + L"cache\\";
    P.gameDir = P.cache + L"game\\left4dead2";   // -game dir; leaf must be "left4dead2" (mod name)
    for (auto* d : { &P.config, &P.saves, &P.logs, &P.cache })
        if (!MakeDirs(NoSlash(*d))) return false;
    MakeDirs(P.config + L"cfg");
    MakeDirs(P.logs + L"crashdumps");
    MakeDirs(P.logs + L"dxvk");
    MakeDirs(P.cache + L"dxvk");
    return MakeDirs(P.gameDir);
}

// ---------------------------------------------------------------- launcher config
struct LauncherConfig { std::wstring renderer, window, updates, extraArgs, fpsMax, vpkAssoc, hudSafeZone, lan; } cfg;

static void LoadLauncherConfig() {
    std::wstring ini = P.config + L"launcher.ini";
    if (!FileExists(ini)) {
        const char* def =
            "; Left 4 Dead 2 Online - launcher settings. Edit while the game is closed.\r\n"
            "[launcher]\r\n"
            "; renderer: vulkan (default, DXVK in the game) or dx9 (fallback)\r\n"
            "renderer=vulkan\r\n"
            "; window: borderless, windowed, fullscreen, or game (keep the in-game choice)\r\n"
            "window=game\r\n"
            "; updates: on or off (off = do not run the updater, e.g. while testing)\r\n"
            "updates=on\r\n"
            "; fps_max: frame cap passed on every start (0 = uncapped; the game does not save it)\r\n"
            "fps_max=0\r\n"
            "; vpk_association: 1 = let the game register .vpk files (runs bin\\addoninstaller.exe as\r\n"
            ";   administrator = a UAC prompt); 0 = never ask (default)\r\n"
            "vpk_association=0\r\n"
            "; hud_safe_zone: 16:9 = on screens wider than 16:9 keep the HUD in a centred 16:9 zone\r\n"
            ";   (default); off = vanilla HUD at the screen edges\r\n"
            "hud_safe_zone=16:9\r\n"
            "; lan: no longer needed. A game you host with 'map' in the console can be joined with\r\n"
            ";   'connect <your IP>' on a LAN or a virtual LAN (Radmin VPN), with 0 (default) and with 1\r\n"
            "lan=0\r\n"
            "; extra game arguments, e.g. -console\r\n"
            "extra_args=\r\n";
        WriteAll(ini, def, strlen(def));
    }
    wchar_t buf[1024];
    GetPrivateProfileStringW(L"launcher", L"renderer", L"vulkan", buf, 1024, ini.c_str()); cfg.renderer = buf;
    GetPrivateProfileStringW(L"launcher", L"window", L"game", buf, 1024, ini.c_str()); cfg.window = buf;
    GetPrivateProfileStringW(L"launcher", L"updates", L"on", buf, 1024, ini.c_str()); cfg.updates = buf;
    GetPrivateProfileStringW(L"launcher", L"extra_args", L"", buf, 1024, ini.c_str()); cfg.extraArgs = buf;
    GetPrivateProfileStringW(L"launcher", L"fps_max", L"0", buf, 1024, ini.c_str()); cfg.fpsMax = buf;
    GetPrivateProfileStringW(L"launcher", L"vpk_association", L"0", buf, 1024, ini.c_str()); cfg.vpkAssoc = buf;
    GetPrivateProfileStringW(L"launcher", L"hud_safe_zone", L"16:9", buf, 1024, ini.c_str()); cfg.hudSafeZone = buf;
    GetPrivateProfileStringW(L"launcher", L"lan", L"0", buf, 1024, ini.c_str()); cfg.lan = buf;
    if (!opt.lan.empty()) cfg.lan = opt.lan;
    if (cfg.fpsMax.empty() || cfg.fpsMax.find_first_not_of(L"0123456789") != std::wstring::npos) {
        Log(L"fps_max '%s' is not a number, using 0", cfg.fpsMax.c_str());
        cfg.fpsMax = L"0";
    }
    if (!opt.renderer.empty()) cfg.renderer = opt.renderer;
    if (!opt.window.empty()) cfg.window = opt.window;
}

// ---------------------------------------------------------------- repack container (§6.1, §7)
// v1: <stub><mod zip><L4D2ModPayloadFooter>                          mod part only; game from Steam
// v2: <stub><mod zip><vanilla ref JSON><L4D2ModContainerFooter2>     vanilla part in <exe-base>.bin[.NNN]
// Plain stub (no footer): mod package / TwoFly mode.
static const char kStubFeatures[] = L4D2MOD_STUB_FEATURES;
static bool RemoveTree(const std::wstring& dir);

struct Container {
    int version = 0;              // 0 = plain stub, 1 or 2
    std::string stub, mod, vref;  // raw parts (the exe itself is small: stub + mod zip + reference)
} C;

static bool SplitContainerBytes(const std::string& self, Container& c, std::wstring& err) {
    c = Container{};
    unsigned char h[32];
    if (self.size() >= sizeof(L4D2ModContainerFooter2)) {
        L4D2ModContainerFooter2 f;
        memcpy(&f, self.data() + self.size() - sizeof(f), sizeof(f));
        if (memcmp(f.magic, L4D2MOD_CONTAINER2_MAGIC, 16) == 0) {
            unsigned long long end = self.size() - sizeof(f);
            if (f.modOffset > end || f.modSize > end - f.modOffset || f.vrefOffset != f.modOffset + f.modSize ||
                f.vrefSize != end - f.vrefOffset) { err = L"Repack exe is damaged (container sizes)."; return false; }
            c.stub = self.substr(0, (size_t)f.modOffset);
            c.mod = self.substr((size_t)f.modOffset, (size_t)f.modSize);
            c.vref = self.substr((size_t)f.vrefOffset, (size_t)f.vrefSize);
            if (!Sha256(c.mod.data(), c.mod.size(), h) || memcmp(h, f.modSha256, 32) != 0) { err = L"Repack exe is damaged (SHA-256 of the mod part)."; return false; }
            if (!Sha256(c.vref.data(), c.vref.size(), h) || memcmp(h, f.vrefSha256, 32) != 0) { err = L"Repack exe is damaged (SHA-256 of the vanilla reference)."; return false; }
            c.version = 2;
            return true;
        }
    }
    if (self.size() >= sizeof(L4D2ModPayloadFooter)) {
        L4D2ModPayloadFooter f;
        memcpy(&f, self.data() + self.size() - sizeof(f), sizeof(f));
        if (memcmp(f.magic, L4D2MOD_PAYLOAD_MAGIC, 16) == 0) {
            unsigned long long end = self.size() - sizeof(f);
            if (f.offset > end || f.size != end - f.offset) { err = L"Repack payload is damaged (size)."; return false; }
            c.stub = self.substr(0, (size_t)f.offset);
            c.mod = self.substr((size_t)f.offset, (size_t)f.size);
            if (!Sha256(c.mod.data(), c.mod.size(), h) || memcmp(h, f.sha256, 32) != 0) { err = L"Repack payload is damaged (SHA-256)."; return false; }
            c.version = 1;
            return true;
        }
    }
    return true;   // plain stub
}

// New container bytes. Version 2 when there is a vanilla reference, else version 1.
static std::string BuildContainer(const std::string& stub, const std::string& mod, const std::string& vref, bool v2) {
    std::string out = stub + mod;
    if (v2) {
        out += vref;
        L4D2ModContainerFooter2 f{};
        memcpy(f.magic, L4D2MOD_CONTAINER2_MAGIC, 16);
        f.modOffset = stub.size(); f.modSize = mod.size();
        Sha256(mod.data(), mod.size(), f.modSha256);
        f.vrefOffset = stub.size() + mod.size(); f.vrefSize = vref.size();
        Sha256(vref.data(), vref.size(), f.vrefSha256);
        out.append((const char*)&f, sizeof(f));
    } else {
        L4D2ModPayloadFooter f{};
        memcpy(f.magic, L4D2MOD_PAYLOAD_MAGIC, 16);
        f.offset = stub.size(); f.size = mod.size();
        Sha256(mod.data(), mod.size(), f.sha256);
        out.append((const char*)&f, sizeof(f));
    }
    return out;
}

// An unpacked mod part is usable when it was finished (.complete) and nobody removed its main files.
static bool ModPartUsable(const std::wstring& dir) {
    return FileExists(dir + L"\\.complete") && FileExists(dir + L"\\twofly.json") && FileExists(dir + L"\\launcher\\" L4D2MOD_REDIRECT_DLL);
}

// Temporary folders (<hash>.tmp<pid>) of earlier starts that were interrupted; not those of a running process.
static void RemoveStaleModTemps() {
    WIN32_FIND_DATAW fd;
    HANDLE f = FindFirstFileW((P.cache + L"mod\\*.tmp*").c_str(), &fd);
    if (f == INVALID_HANDLE_VALUE) return;
    do {
        std::wstring n = fd.cFileName;
        DWORD pid = wcstoul(n.c_str() + n.rfind(L".tmp") + 4, nullptr, 10);
        if (n.rfind(L".tmp") == std::wstring::npos || !(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || !pid) continue;
        HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
        DWORD code = 0;
        bool running = h && GetExitCodeProcess(h, &code) && code == STILL_ACTIVE;
        if (h) CloseHandle(h);
        if (running) continue;
        RemoveTree(P.cache + L"mod\\" + n);
    } while (FindNextFileW(f, &fd));
    FindClose(f);
}

// Repack: the mod part is the mod package zip (same format as the release asset).
static bool ExtractPayload() {
    if (C.mod.empty()) return true;
    unsigned char sha[32];
    Sha256(C.mod.data(), C.mod.size(), sha);
    std::wstring hex = Hex(sha, 8);
    std::wstring dst = P.cache + L"mod\\" + hex;
    P.modRoot = dst;
    RemoveStaleModTemps();
    if (ModPartUsable(dst)) { Log(L"mod part %s already extracted", hex.c_str()); return true; }
    std::wstring tmp = dst + L".tmp" + std::to_wstring(GetCurrentProcessId());
    std::wstring zip = tmp + L".zip";
    if (!WriteAll(zip, C.mod.data(), C.mod.size())) return Fail(EXIT_SETUP, L"cannot write %s", zip.c_str()), false;
    std::vector<std::string> files; std::string err;
    bool ok = upd::zip_extract(zip, tmp, files, err);
    DeleteFileW(zip.c_str());
    if (!ok) return Fail(EXIT_SETUP, L"Repack mod part cannot be unpacked: %s", FromUtf8(err).c_str()), false;
    WriteAll(tmp + L"\\.complete", "", 0);
    // Renaming a folder fails while any program (virus scanner, folder sync) has one of its new files open, and
    // also when a half-finished folder of an earlier start is in the way. Wait a moment and clear that folder;
    // if it still fails, this start simply uses the temporary folder.
    if (!upd::commit_dir(tmp, dst, ModPartUsable, 3000, err)) {
        if (!ModPartUsable(tmp)) return Fail(EXIT_SETUP, L"cannot move the mod part into %s (%s)", dst.c_str(), FromUtf8(err).c_str()), false;
        Log(L"cannot move the mod part into %s (%s); using %s for this start", dst.c_str(), FromUtf8(err).c_str(), tmp.c_str());
        P.modRoot = tmp;
        return true;
    }
    if (!err.empty()) Log(L"mod part: %s", FromUtf8(err).c_str());
    Log(L"mod part %s (%zu files) extracted to %s", hex.c_str(), files.size(), dst.c_str());
    return true;
}

static bool ResolveModRoot() {
    std::string self; std::wstring err;
    if (!ReadAll(P.self, self)) return Fail(EXIT_SETUP, L"cannot read %s", P.self.c_str()), false;
    if (!SplitContainerBytes(self, C, err)) return Fail(EXIT_SETUP, L"%s\n\nGet a fresh copy of %s.", err.c_str(), Leaf(P.self).c_str()), false;
    P.repack = C.version != 0;
    if (P.repack) { if (!ExtractPayload()) return false; }
    else P.modRoot = Parent(P.selfDir);   // <modroot>\launcher\left-4-dead-2.exe
    Log(L"mod root: %s (%s)", P.modRoot.c_str(),
        C.version == 2 ? L"repack with vanilla part" : C.version == 1 ? L"repack, mod part only" : L"mod package");
    return true;
}

static bool CheckModFiles() {
    P.redirectDll = P.modRoot + L"\\launcher\\" L4D2MOD_REDIRECT_DLL;
    if (!FileExists(P.redirectDll)) return Fail(EXIT_SETUP, L"%s not found.", P.redirectDll.c_str()), false;
    return true;
}

static std::wstring ModVersionFromTwofly(const std::wstring& modRoot) {
    std::string j;
    if (!ReadAll(modRoot + L"\\twofly.json", j)) return L"";
    upd::Json doc;
    if (!upd::json_parse(j, doc)) return L"";
    const upd::Json* v = doc.get("version");
    return v ? FromUtf8(v->as_string()) : L"";
}

// ---------------------------------------------------------------- updater (§6, §6.1)
// Repack container callbacks. Only the mod part or the stub change. The vanilla reference (and with
// it the .bin files) is carried over byte for byte: the vanilla part never changes through an update.
static bool ReloadContainer(Container& c) {
    std::string self; std::wstring err;
    return ReadAll(P.self, self) && SplitContainerBytes(self, c, err) && c.version != 0;
}
static int WriteNewExe(const std::string& bytes) {
    std::wstring tmp = P.self + L".new";
    if (!WriteAll(tmp, bytes.data(), bytes.size())) {
        DeleteFileW(tmp.c_str());
        Log(L"repack: cannot write next to the exe; cache fallback");
        return L4D2UPD_OPS_READONLY;
    }
    // The first replacement in this run moves the running exe to <exe>.old. A second one (stub after
    // mod part) replaces the new, not running file directly: <exe>.old is still the running image.
    static bool replacedOnce = false;
    bool ok = replacedOnce ? upd::move_retry(tmp, P.self, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)
                           : l4d2upd_replace_file_inplace(P.self.c_str(), tmp.c_str()) != 0;
    if (!ok) { Log(L"repack: cannot replace %s (error %lu)", P.self.c_str(), GetLastError()); DeleteFileW(tmp.c_str()); return L4D2UPD_OPS_READONLY; }
    replacedOnce = true;
    return L4D2UPD_OPS_OK;
}
static int OpsGetModVersion(void*, wchar_t* buf, size_t cap) {
    std::wstring v = ModVersionFromTwofly(P.modRoot);
    if (v.empty()) return L4D2UPD_OPS_FAIL;
    wcsncpy_s(buf, cap, v.c_str(), _TRUNCATE);
    return L4D2UPD_OPS_OK;
}
static std::string PatchStub(const std::string& stub, const std::wstring& ver, bool released);
static int OpsReplaceModPart(void*, const wchar_t* zipPath, const wchar_t* ver) {
    Container c; std::string zip;
    if (!ReloadContainer(c) || !ReadAll(zipPath, zip) || zip.size() < 4 || zip.compare(0, 2, "PK") != 0) return L4D2UPD_OPS_FAIL;
    if (c.version == 2) {
        // The game root of this repack lies in the cache; an older redirect DLL refuses that and the game
        // could not start any more. Only take a mod part whose DLL supports it.
        std::wstring tmp = P.cache + L"modcheck-" + std::to_wstring(GetCurrentProcessId());
        std::vector<std::string> files; std::string err, dll;
        bool ok = upd::zip_extract(zipPath, tmp, files, err) && ReadAll(tmp + L"\\launcher\\" L4D2MOD_REDIRECT_DLL, dll) &&
                  dll.find(L4D2MOD_REDIRECT_FEATURES) != std::string::npos;
        RemoveTree(tmp);
        if (!ok) {
            Log(L"repack: mod part %s does not support the unpacked game root (needs %S); kept the current mod part", ver, L4D2MOD_REDIRECT_FEATURES);
            return L4D2UPD_OPS_FAIL;
        }
    }
    int rc = WriteNewExe(BuildContainer(PatchStub(c.stub, ver, false), zip, c.vref, c.version == 2));
    if (rc == L4D2UPD_OPS_OK) Log(L"repack: mod part replaced in place with %s (vanilla part unchanged)", ver);
    return rc;
}
static int OpsGetStubSha256(void*, char* hex65) {
    Container c;
    if (!ReloadContainer(c)) return L4D2UPD_OPS_FAIL;
    unsigned char h[32]; if (!Sha256(c.stub.data(), c.stub.size(), h)) return L4D2UPD_OPS_FAIL;
    static const char* d = "0123456789abcdef";
    for (int i = 0; i < 32; ++i) { hex65[i * 2] = d[h[i] >> 4]; hex65[i * 2 + 1] = d[h[i] & 15]; }
    hex65[64] = 0;
    return L4D2UPD_OPS_OK;
}

// What Windows and TwoFly see of a repack exe comes from the resources of its stub:
//   - icon: a released stub has the icon of the mod launcher (the game icon never goes to GitHub), so a new stub gets
//     the icon resources of the running repack exe;
//   - version: FileVersion/ProductVersion always say which version the MOD PART has. The mod part and the stub are
//     replaced one by one, and a release can do without a new stub; so both replacements set it.
struct ResCopy { HANDLE upd; bool ok; };
static BOOL CALLBACK CopyResLang(HMODULE m, LPCWSTR type, LPCWSTR name, WORD lang, LONG_PTR p) {
    auto* c = (ResCopy*)p;
    HRSRC r = FindResourceExW(m, type, name, lang);
    HGLOBAL g = r ? LoadResource(m, r) : nullptr;
    void* data = g ? LockResource(g) : nullptr;
    if (!data || !UpdateResourceW(c->upd, type, name, lang, data, SizeofResource(m, r))) c->ok = false;
    return TRUE;
}
static BOOL CALLBACK CopyResName(HMODULE m, LPCWSTR type, LPWSTR name, LONG_PTR p) {
    EnumResourceLanguagesW(m, type, name, CopyResLang, p);
    return TRUE;
}
struct ResId { std::wstring type, name; WORD typeId, nameId, lang; };
static BOOL CALLBACK ListResLang(HMODULE, LPCWSTR type, LPCWSTR name, WORD lang, LONG_PTR p) {
    ResId r{}; r.lang = lang;
    if (IS_INTRESOURCE(type)) r.typeId = (WORD)(ULONG_PTR)type; else r.type = type;
    if (IS_INTRESOURCE(name)) r.nameId = (WORD)(ULONG_PTR)name; else r.name = name;
    ((std::vector<ResId>*)p)->push_back(r);
    return TRUE;
}
static BOOL CALLBACK ListResName(HMODULE m, LPCWSTR type, LPWSTR name, LONG_PTR p) {
    EnumResourceLanguagesW(m, type, name, ListResLang, p);
    return TRUE;
}

// One node of a VS_VERSIONINFO tree. Every node starts on 4 bytes, so padding inside it is correct as well.
static std::string VerNode(const wchar_t* key, WORD type, const void* value, size_t bytes, WORD valueLen, const std::vector<std::string>& children = {}) {
    std::string b(6, '\0');
    b.append((const char*)key, (wcslen(key) + 1) * sizeof(wchar_t));
    auto pad = [&b] { while (b.size() % 4) b += '\0'; };
    pad();
    b.append((const char*)value, bytes);
    for (auto& c : children) { pad(); b += c; }
    WORD h[3] = { (WORD)b.size(), valueLen, type };
    memcpy(&b[0], h, sizeof(h));
    return b;
}
static std::string VersionResource(const std::wstring& ver) {
    upd::SemVer v = upd::parse_semver(ToUtf8(ver));
    VS_FIXEDFILEINFO f{};
    f.dwSignature = 0xFEEF04BD; f.dwStrucVersion = 0x10000; f.dwFileOS = VOS_NT_WINDOWS32; f.dwFileType = VFT_APP;
    f.dwFileVersionMS = f.dwProductVersionMS = MAKELONG((WORD)v.minor, (WORD)v.major);
    f.dwFileVersionLS = f.dwProductVersionLS = MAKELONG(0, (WORD)v.patch);
    std::vector<std::string> strings;
    auto add = [&](const wchar_t* k, const std::wstring& s) { strings.push_back(VerNode(k, 1, s.c_str(), (s.size() + 1) * 2, (WORD)(s.size() + 1))); };
    add(L"CompanyName", L"patatties"); add(L"FileDescription", L"Left 4 Dead 2"); add(L"ProductName", L"Left 4 Dead 2");   // like build-repack.ps1
    add(L"OriginalFilename", L"Left 4 Dead 2.exe");
    add(L"FileVersion", ver); add(L"ProductVersion", ver); add(L"Comments", L"mod " + ver);
    std::string table = VerNode(L"040904B0", 1, nullptr, 0, 0, strings);
    DWORD tr = MAKELONG(0x409, 1200);
    std::string var = VerNode(L"Translation", 0, &tr, sizeof(tr), sizeof(tr));
    return VerNode(L"VS_VERSION_INFO", 0, &f, sizeof(f), sizeof(f),
                   { VerNode(L"StringFileInfo", 1, nullptr, 0, 0, { table }), VerNode(L"VarFileInfo", 1, nullptr, 0, 0, { var }) });
}

// Sets the version resource of the exe file "to"; with icons also the icon resources of the running exe.
static bool UpdateStubResources(const std::wstring& to, const std::wstring& ver, bool icons) {
    HMODULE src = nullptr;
    if (icons) {
        src = LoadLibraryExW(P.self.c_str(), nullptr, LOAD_LIBRARY_AS_DATAFILE | LOAD_LIBRARY_AS_IMAGE_RESOURCE);
        if (!src) return false;
        if (!FindResourceW(src, MAKEINTRESOURCEW(1), RT_GROUP_ICON)) icons = false;   // nothing to copy
    }
    // What the new stub has of these is removed first, so nothing of it stays next to ours.
    std::vector<ResId> old;
    if (HMODULE m = LoadLibraryExW(to.c_str(), nullptr, LOAD_LIBRARY_AS_DATAFILE | LOAD_LIBRARY_AS_IMAGE_RESOURCE)) {
        EnumResourceNamesW(m, RT_VERSION, ListResName, (LONG_PTR)&old);
        if (icons) { EnumResourceNamesW(m, RT_ICON, ListResName, (LONG_PTR)&old); EnumResourceNamesW(m, RT_GROUP_ICON, ListResName, (LONG_PTR)&old); }
        FreeLibrary(m);
    }
    HANDLE upd = BeginUpdateResourceW(to.c_str(), FALSE);
    if (!upd) { if (src) FreeLibrary(src); return false; }
    ResCopy c{ upd, true };
    for (auto& r : old)
        UpdateResourceW(upd, r.typeId ? MAKEINTRESOURCEW(r.typeId) : r.type.c_str(), r.nameId ? MAKEINTRESOURCEW(r.nameId) : r.name.c_str(), r.lang, nullptr, 0);
    if (icons) {
        EnumResourceNamesW(src, RT_ICON, CopyResName, (LONG_PTR)&c);
        EnumResourceNamesW(src, RT_GROUP_ICON, CopyResName, (LONG_PTR)&c);
    }
    if (src) FreeLibrary(src);
    std::string vi = VersionResource(ver);
    if (!UpdateResourceW(upd, RT_VERSION, MAKEINTRESOURCEW(1), 0x409, &vi[0], (DWORD)vi.size())) c.ok = false;
    return EndUpdateResourceW(upd, !c.ok) && c.ok;
}

// The stub with version "ver" (and, for a stub from a release, our icon). Unchanged if that fails.
static std::string PatchStub(const std::string& stub, const std::wstring& ver, bool released) {
    std::wstring tmp = P.cache + L"stub-" + std::to_wstring(GetCurrentProcessId()) + L".exe";
    std::string out;
    bool ok = false;
    for (int i = 0; i < 5 && !ok; ++i) {   // a virus scanner may hold a new exe for a moment
        if (i) Sleep(200);
        ok = WriteAll(tmp, stub.data(), stub.size()) && UpdateStubResources(tmp, ver, released) && ReadAll(tmp, out) && out.size() > 2;
    }
    if (!ok) Log(L"repack: could not set the %s of the stub (error %lu); using it as it is", released ? L"icon and version" : L"version", GetLastError());
    DeleteFileW(tmp.c_str());
    return ok ? out : stub;
}

static int OpsReplaceStub(void*, const wchar_t* stubPath, const wchar_t* ver) {
    Container c, as; std::string stub;
    if (!ReloadContainer(c) || !ReadAll(stubPath, stub)) return L4D2UPD_OPS_FAIL;
    if (stub.size() < 0x40 || stub.compare(0, 2, "MZ") != 0) { Log(L"repack: new stub %s is not an exe; kept the current stub", ver); return L4D2UPD_OPS_FAIL; }
    auto u32 = [&](size_t o) {
        return (unsigned int)(unsigned char)stub[o] | ((unsigned int)(unsigned char)stub[o + 1] << 8) |
               ((unsigned int)(unsigned char)stub[o + 2] << 16) | ((unsigned int)(unsigned char)stub[o + 3] << 24);
    };
    unsigned int pe = u32(0x3c);
    if (pe > stub.size() - 24 || memcmp(stub.data() + pe, "PE\0\0", 4) != 0) {
        Log(L"repack: new stub %s is not a PE executable; kept the current stub", ver);
        return L4D2UPD_OPS_FAIL;
    }
    // A release stub asset is a bare launcher exe. Reject a full repack container (stub + mod part +
    // vanilla reference + footer) or a damaged container, which would nest a container inside the stub.
    std::wstring err;
    if (!SplitContainerBytes(stub, as, err)) {
        Log(L"repack: new stub %s is damaged (%s); kept the current stub", ver, err.c_str());
        return L4D2UPD_OPS_FAIL;
    }
    if (as.version != 0) {
        Log(L"repack: new stub %s is a full repack container (v%d), not a bare stub; kept the current stub", ver, as.version);
        return L4D2UPD_OPS_FAIL;
    }
    if (stub.find(kStubFeatures) == std::string::npos) {
        Log(L"repack: new stub %s does not understand the vanilla part (container v2); kept the current stub", ver);
        return L4D2UPD_OPS_FAIL;
    }
    int rc = WriteNewExe(BuildContainer(PatchStub(stub, ver, true), c.mod, c.vref, c.version == 2));
    if (rc == L4D2UPD_OPS_OK) Log(L"repack: stub replaced in place with %s", ver);
    return rc;
}

// The single call point for the updater, before the game dir is built.
// Returns true if the launcher must exit now (a new exe was started).
static bool RunUpdater() {
    std::wstring cmd = GetCommandLineW();
    if (EqI(cfg.updates, L"off")) cmd += L" --no-update";      // launcher.ini: updates=off
    std::wstring dataDir = NoSlash(P.root);
    L4d2UpdRepackOps ops{};
    ops.size = sizeof(ops);
    ops.get_mod_version = OpsGetModVersion;
    ops.replace_mod_part = OpsReplaceModPart;
    ops.get_stub_sha256 = OpsGetStubSha256;
    ops.replace_stub = OpsReplaceStub;
    L4d2UpdOptions o{};
    o.size = sizeof(o);
    o.mode = P.repack ? L4D2UPD_MODE_REPACK : L4D2UPD_MODE_MOD;
    o.current_version = W(L4D2MOD_VERSION);
    o.exe_path = P.self.c_str();
    o.install_root = P.repack ? nullptr : P.modRoot.c_str();
    o.command_line = cmd.c_str();
    o.relaunch = 1;
    o.repack = P.repack ? &ops : nullptr;
    o.data_dir = dataDir.c_str();
    if (!opt.updateApi.empty()) {   // tests only (--test): local mock of the GitHub API
        o.api_base = opt.updateApi.c_str();
        o.allow_http = 1;
        Log(L"updater: test API %s", opt.updateApi.c_str());
    }
    if (opt.dryRun) {
        Log(L"updater: dry run, not contacted (deferred=%d)", l4d2upd_updates_deferred(&o));
    } else {
        L4d2UpdReport r{};
        r.size = sizeof(r);
        int st = l4d2upd_run(&o, &r);
        Log(L"updater: status %d, installed %s, latest %s: %s", st, r.installed_version, r.latest_version, r.message);
        if (st == L4D2UPD_RESTARTING) { Log(L"updater: new version started, exiting"); return true; }
        if (r.used_cache_fallback && r.active_mod_dir[0]) {
            P.modRoot = NoSlash(r.active_mod_dir);
            Log(L"updater: using mod files from cache fallback %s", P.modRoot.c_str());
            return false;
        }
    }
    wchar_t overlay[520];
    if (l4d2upd_active_overlay(&o, overlay, 520)) {
        P.modRoot = NoSlash(overlay);
        Log(L"updater: using newer mod files from %s", P.modRoot.c_str());
    }
    return false;
}

// ---------------------------------------------------------------- vanilla part (repack v2, §6.1, §7)
// The .bin files hold all vanilla files uncompressed, back to back, plus a text index
// ("<sha256> <size> <offset> <mtime> <path>" per file). The exe holds a small JSON reference with the
// container id, the part sizes and the SHA-256 of the index, so the exe and its .bin files are bound
// together: exe -> index hash -> per-file hashes -> file bytes.
//
// Start: check the .bin headers (cheap) and the index hash, then unpack once to
// cache\vanilla\<buildid>\ and reuse it on later starts. Reuse = every file's size and mtime match the
// index (a stat per file, no hashing). Missing or changed files are unpacked again (per file); every
// unpacked file is checked against its SHA-256 while it is written. --verify-vanilla re-hashes the cache.
struct VanillaPart { std::wstring path; unsigned long long size = 0; std::string sha; };
struct VanillaEntry { unsigned long long size = 0, offset = 0, mtime = 0; std::string sha; std::wstring rel; };
struct Vanilla {
    std::string container, indexSha;
    std::wstring buildid, dir;
    unsigned long long partSize = 0, indexOffset = 0, indexSize = 0, files = 0, bytes = 0, format = 0;
    bool singlePart = false;     // every file wholly inside one .bin part (needed for the VFS / direct mapping)
    std::vector<VanillaPart> parts;
    std::vector<unsigned long long> starts;   // logical stream offset of each .bin part (cumulative sizes)
    std::vector<VanillaEntry> entries;
} V;

static std::wstring BinName(size_t i) {
    std::wstring base = P.self;
    if (base.size() > 4 && EqI(base.substr(base.size() - 4), L".exe")) base.resize(base.size() - 4);
    if (i == 0) return base + L".bin";
    wchar_t sfx[16]; _snwprintf_s(sfx, _TRUNCATE, L".bin.%03u", (unsigned)i);
    return base + sfx;
}

static std::wstring BinList() {
    std::wstring s;
    for (size_t i = 0; i < V.parts.size(); ++i) { if (i) s += L", "; s += Leaf(V.parts[i].path); }
    return s;
}

static bool ParseVanillaRef(std::wstring& err) {
    upd::Json j;
    if (!upd::json_parse(C.vref, j) || j.type != upd::Json::Obj) { err = L"vanilla reference is not valid JSON"; return false; }
    auto num = [&](const char* k) -> unsigned long long { const upd::Json* v = j.get(k); return v && v->type == upd::Json::Num ? (unsigned long long)v->num : 0; };
    auto str = [&](const char* k) -> std::string { const upd::Json* v = j.get(k); return v ? v->as_string() : std::string(); };
    unsigned long long fmt = num("format");
    if (fmt != 1 && fmt != 2) { err = L"unknown vanilla reference format"; return false; }
    V.format = fmt;
    V.container = str("container"); V.indexSha = upd::lower(str("index_sha256"));
    V.buildid = FromUtf8(str("buildid"));
    V.partSize = num("part_size"); V.indexOffset = num("index_offset"); V.indexSize = num("index_size"); V.files = num("files"); V.bytes = num("bytes");
    const upd::Json* parts = j.get("parts");
    if (V.container.size() != 32 || V.indexSha.size() != 64 || !V.partSize || !parts || parts->type != upd::Json::Arr || parts->arr.empty()) {
        err = L"vanilla reference is incomplete"; return false;
    }
    unsigned long long total = 0;
    V.starts.clear();
    for (size_t i = 0; i < parts->arr.size(); ++i) {
        const upd::Json* s = parts->arr[i].get("size");
        VanillaPart p; p.path = BinName(i); p.size = s && s->type == upd::Json::Num ? (unsigned long long)s->num : 0;
        if (!p.size || p.size > V.partSize) { err = L"vanilla reference has bad part sizes"; return false; }
        if (fmt == 2) {
            const upd::Json* sh = parts->arr[i].get("sha256");
            p.sha = sh ? upd::lower(sh->as_string()) : std::string();
            if (p.sha.size() != 64) { err = L"vanilla reference has no part checksums"; return false; }
        }
        V.starts.push_back(total);
        total += p.size;
        V.parts.push_back(p);
    }
    if (V.indexOffset + V.indexSize != total) { err = L"vanilla reference does not match its parts"; return false; }
    for (wchar_t ch : V.buildid) if (!iswalnum(ch)) { err = L"bad build id"; return false; }
    if (V.buildid.empty()) V.buildid = L"unknown";
    return true;
}

static std::string ContainerHex(const unsigned char* p) {
    static const char* d = "0123456789abcdef"; std::string s;
    for (int i = 0; i < 16; ++i) { s += d[p[i] >> 4]; s += d[p[i] & 15]; }
    return s;
}

// Cheap check on every start: all .bin files present, right size, right header (container id, index).
static bool CheckBinParts() {
    std::wstring exeName = Leaf(P.self);
    unsigned long long cum = 0;
    for (size_t i = 0; i < V.parts.size(); ++i) {
        const VanillaPart& p = V.parts[i];
        std::wstring name = Leaf(p.path);
        WIN32_FILE_ATTRIBUTE_DATA a{};
        if (!GetFileAttributesExW(p.path.c_str(), GetFileExInfoStandard, &a) || (a.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
            return Fail(EXIT_SETUP, L"%s is missing.\n\n%s needs all its game data files next to it, from the same build:\n%s",
                        name.c_str(), exeName.c_str(), BinList().c_str()), false;
        unsigned long long sz = ((unsigned long long)a.nFileSizeHigh << 32) | a.nFileSizeLow;
        L4D2RepackBinHeader h{};
        HANDLE f = CreateFileW(p.path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
        DWORD got = 0;
        bool read = f != INVALID_HANDLE_VALUE && ReadFile(f, &h, sizeof(h), &got, nullptr) && got == sizeof(h);
        if (f != INVALID_HANDLE_VALUE) CloseHandle(f);
        bool ok = read && memcmp(h.magic, L4D2MOD_BIN_MAGIC, 16) == 0 && ContainerHex(h.container) == V.container &&
                  h.partIndex == i && h.partCount == V.parts.size() && h.dataSize == p.size &&
                  h.streamOffset == cum && sz == sizeof(h) + p.size;
        if (!ok) {
            Log(L"bin check: %s size %llu (expected %llu), header %s", name.c_str(), sz, sizeof(h) + p.size,
                read ? FromUtf8(ContainerHex(h.container)).c_str() : L"unreadable");
            return Fail(EXIT_SETUP, L"%s does not belong to this %s (other build, or damaged).\n\n"
                        L"Use the .exe and the .bin files of the same repack build together:\n%s",
                        name.c_str(), exeName.c_str(), BinList().c_str()), false;
        }
        cum += p.size;
    }
    Log(L"vanilla part: %zu .bin file(s) match (container %S, build %s, %llu files, %llu bytes)",
        V.parts.size(), V.container.c_str(), V.buildid.c_str(), V.files, V.bytes);
    return true;
}

// Reads from the logical stream over all .bin files. One reader per thread (own handles).
struct PartReader {
    std::vector<HANDLE> h;
    ~PartReader() { for (HANDLE x : h) if (x != INVALID_HANDLE_VALUE) CloseHandle(x); }
    bool Open() {
        for (auto& p : V.parts) {
            h.push_back(CreateFileW(p.path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr));
            if (h.back() == INVALID_HANDLE_VALUE) return false;
        }
        return true;
    }
    bool Read(unsigned long long off, void* buf, size_t n) {
        char* d = (char*)buf;
        while (n) {
            size_t i = 0;
            while (i < h.size() && !(off >= V.starts[i] && off < V.starts[i] + V.parts[i].size)) ++i;
            if (i >= h.size()) return false;
            unsigned long long in = off - V.starts[i];
            DWORD chunk = (DWORD)std::min<unsigned long long>(n, V.parts[i].size - in);
            unsigned long long fo = sizeof(L4D2RepackBinHeader) + in;
            OVERLAPPED ov{}; ov.Offset = (DWORD)fo; ov.OffsetHigh = (DWORD)(fo >> 32);
            DWORD got = 0;
            if (!ReadFile(h[i], d, chunk, &got, &ov) || got != chunk) return false;
            d += chunk; n -= chunk; off += chunk;
        }
        return true;
    }
};

static bool LoadVanillaIndex() {
    PartReader r;
    std::string idx((size_t)V.indexSize, '\0');
    if (!r.Open() || !r.Read(V.indexOffset, &idx[0], idx.size()))
        return Fail(EXIT_SETUP, L"The game data files (%s) cannot be read.", BinList().c_str()), false;
    std::string hex;
    if (!upd::sha256_buf(idx.data(), idx.size(), hex) || upd::lower(hex) != V.indexSha)
        return Fail(EXIT_SETUP, L"The game data files do not belong to %s (index checksum differs).\n\n"
                    L"Use the .exe and the .bin files of the same repack build together.", Leaf(P.self).c_str()), false;
    size_t pos = 0;
    auto line = [&](std::string& out) { size_t e = idx.find('\n', pos); if (e == std::string::npos) return false; out = idx.substr(pos, e - pos); pos = e + 1; return true; };
    std::string l;
    if (!line(l) || l != "L4D2REPACK-INDEX 1") return Fail(EXIT_SETUP, L"Unknown game data index format."), false;
    V.entries.reserve((size_t)V.files);
    while (line(l)) {
        if (l.empty()) continue;
        VanillaEntry e;
        char* p = &l[0];
        if (l.size() < 66 || l[64] != ' ') return Fail(EXIT_SETUP, L"Game data index is damaged."), false;
        e.sha = l.substr(0, 64);
        p += 65;
        e.size = _strtoui64(p, &p, 10); e.offset = _strtoui64(p, &p, 10); e.mtime = _strtoui64(p, &p, 10);
        if (*p != ' ') return Fail(EXIT_SETUP, L"Game data index is damaged."), false;
        std::string rel = upd::safe_rel_path(p + 1);
        if (rel.empty() || e.offset + e.size > V.indexOffset) return Fail(EXIT_SETUP, L"Game data index has a bad entry."), false;
        for (char& ch : rel) if (ch == '/') ch = '\\';
        e.rel = FromUtf8(rel);
        V.entries.push_back(std::move(e));
    }
    if (V.entries.size() != V.files) return Fail(EXIT_SETUP, L"Game data index is incomplete."), false;
    // VFS compatibility: every file must lie wholly inside one .bin part (direct read / zero-copy mapping).
    V.singlePart = true;
    g_vanMap.clear();
    g_vanMap.reserve(V.entries.size());
    for (size_t i = 0; i < V.entries.size(); ++i) {
        const VanillaEntry& e = V.entries[i];
        g_vanMap[LowerW(e.rel)] = i;
        unsigned long long cum = 0;
        bool fits = false;
        for (const auto& p : V.parts) {
            if (e.offset >= cum && e.offset + e.size <= cum + p.size) { fits = true; break; }
            cum += p.size;
        }
        if (!fits) V.singlePart = false;
    }
    Log(L"vanilla index: %zu files, format %llu, %s", V.entries.size(), V.format,
        V.singlePart ? L"every file inside one .bin part (VFS capable)" : L"files span .bin parts (legacy unpack only)");
    return true;
}

// ---------------------------------------------------------------- VFS helpers (repack v3, AGENTS.md 7.1)
// The .bins hold all vanilla files raw, each wholly inside one part, followed by the text index.
// The launcher extracts only the loader subset (left4dead2.exe, bin\, left4dead2\bin\) into
// %TEMP%\Left 4 Dead 2; the redirect DLL's VFS serves every other file of the game root from the .bins.
static const VanillaEntry* FindVanillaEntry(const std::wstring& rel) {
    auto it = g_vanMap.find(LowerW(rel));
    return it == g_vanMap.end() ? nullptr : &V.entries[it->second];
}

// Reads n bytes of an archived file (used for the display-overlay source files).
static bool ReadVanillaRange(const std::wstring& rel, unsigned long long off, void* buf, size_t n) {
    const VanillaEntry* e = FindVanillaEntry(rel);
    if (!e || off + n > e->size) { Log(L"overlay source: %s not in the index (%llu+%zu)", rel.c_str(), off, n); return false; }
    PartReader r;
    if (!r.Open()) { Log(L"overlay source: cannot open bins"); return false; }
    bool ok = r.Read(e->offset + off, buf, n);
    if (!ok) Log(L"overlay source: read failed %s (%llu+%zu)", rel.c_str(), off, n);
    return ok;
}
static bool ReadVanillaFileAll(const std::wstring& rel, std::string& out) {
    const VanillaEntry* e = FindVanillaEntry(rel);
    if (!e) return false;
    out.resize((size_t)e->size);
    return e->size == 0 || ReadVanillaRange(rel, 0, &out[0], out.size());
}

// Minimal VPK (v1/v2) directory reader: returns one file's bytes from a VPK inside the archive.
// Same layout/order rules as display\tools\Build-DisplayOverlay.ps1 (L4dVpk.Read).
static bool ReadFromVpk(const std::wstring& vpkRel, const std::string& wantLower, std::string& out) {
    std::string dir;
    if (!ReadVanillaFileAll(vpkRel, dir) || dir.size() < 12) return false;
    Log(L"overlay source: scanning %s (%zu bytes) for %S", vpkRel.c_str(), dir.size(), wantLower.c_str());
    auto b16 = [&](size_t o) -> unsigned { return (unsigned)(unsigned char)dir[o] | ((unsigned)(unsigned char)dir[o + 1] << 8); };
    auto b32 = [&](size_t o) -> unsigned {
        return (unsigned)(unsigned char)dir[o] | ((unsigned)(unsigned char)dir[o + 1] << 8) |
               ((unsigned)(unsigned char)dir[o + 2] << 16) | ((unsigned)(unsigned char)dir[o + 3] << 24);
    };
    if (b32(0) != 0x55AA1234u) return false;
    unsigned ver = b32(4), tree = b32(8);
    if (ver == 1) {} else if (ver == 2) {} else return false;
    size_t hdr = ver == 2 ? 28 : 12;
    if (hdr + (size_t)tree > dir.size()) return false;
    size_t p = hdr, end = hdr + tree;
    auto readZ = [&](std::string& s) -> bool {
        s.clear();
        while (p < end && dir[p]) s += dir[p++];
        if (p >= end) return false;
        ++p;
        return true;
    };
    std::string ext;
    while (readZ(ext)) {
        if (ext.empty()) break;
        std::string path;
        while (readZ(path)) {
            if (path.empty()) break;
            std::string name;
            while (readZ(name)) {
                if (name.empty()) break;
                size_t meta = p;
                if (p + 18 > end) return false;
                unsigned preload = b16(p + 4), arch = b16(p + 6), off = b32(p + 8), len = b32(p + 12);
                p += 18;
                std::string full = (path == " " ? "" : path + "/") + (name == " " ? "" : name) + (ext == " " ? "" : "." + ext);
                for (auto& c : full) c = (char)tolower((unsigned char)c);
                if (full == wantLower) {
                    Log(L"overlay source: found %S in %s (preload %u, archive %04x, offset %u, len %u)", wantLower.c_str(), vpkRel.c_str(), preload, arch, off, len);
                    out.clear();
                    if (preload) {
                        if (p + preload > end) return false;
                        out.append(dir.data() + p, preload);
                    }
                    if (len) {
                        std::wstring srcRel;
                        unsigned long long dataOff;
                        if (arch == 0x7FFF) { srcRel = vpkRel; dataOff = hdr + (unsigned long long)tree + off; }
                        else {
                            size_t dp = vpkRel.rfind(L"_dir.vpk");
                            if (dp == std::wstring::npos) return false;
                            wchar_t sfx[16]; _snwprintf_s(sfx, _TRUNCATE, L"_%03u.vpk", arch);
                            srcRel = vpkRel.substr(0, dp) + sfx;
                            dataOff = off;
                        }
                        size_t old = out.size();
                        out.resize(old + len);
                        if (!ReadVanillaRange(srcRel, dataOff, &out[old], len)) return false;
                    }
                    return true;
                }
                p = meta + 18 + preload;
            }
        }
    }
    return false;
}

// A vanilla file the display-overlay script needs: loose first, then pak01_dir.vpk, in engine order.
static bool ReadVanillaOverlayFile(const char* wantLower, std::string& out) {
    static const wchar_t* dirs[] = { L"update", L"left4dead2_dlc3", L"left4dead2_dlc2", L"left4dead2_dlc1", L"left4dead2" };
    std::wstring relW;
    for (const char* c = wantLower; *c; ++c) relW += (*c == '/') ? L'\\' : (wchar_t)(unsigned char)*c;
    std::string want = wantLower;
    for (auto& c : want) c = (char)tolower((unsigned char)c);
    for (auto d : dirs) {
        std::wstring loose = std::wstring(d) + L"\\" + relW;
        if (FindVanillaEntry(loose)) return ReadVanillaFileAll(loose, out);
        std::wstring vpk = std::wstring(d) + L"\\pak01_dir.vpk";
        if (FindVanillaEntry(vpk) && ReadFromVpk(vpk, want, out)) return true;
    }
    return false;
}

// True for the files Windows/the engine loader needs on disk before the hooks are active:
// left4dead2.exe, the top-level files of bin\ (engine and game DLLs) and of left4dead2\bin\.
static bool IsLoaderFile(const std::wstring& rel) {
    if (EqI(rel, L"left4dead2.exe")) return true;
    auto topLevel = [&](const wchar_t* prefix) {
        const wchar_t* rest = rel.c_str() + wcslen(prefix);
        return rel.size() > wcslen(prefix) && StartsWithI(rel, prefix) && wcschr(rest, L'\\') == nullptr;
    };
    if (topLevel(L"bin\\")) return true;
    if (topLevel(L"left4dead2\\bin\\")) return true;
    return false;
}

static bool ExtractLoaderFiles(const std::wstring& dir) {
    PartReader r;
    if (!r.Open()) return Fail(EXIT_SETUP, L"The game data files (.bin) cannot be opened."), false;
    DWORD t0 = GetTickCount();
    size_t count = 0;
    unsigned long long bytes = 0;
    for (const auto& e : V.entries) {
        if (!IsLoaderFile(e.rel)) continue;
        std::string buf(e.size, '\0');
        if (e.size && !r.Read(e.offset, &buf[0], buf.size()))
            return Fail(EXIT_SETUP, L"Cannot read %s from the game data files.", e.rel.c_str()), false;
        unsigned char h[32];
        if (!Sha256(buf.data(), buf.size(), h) || upd::lower(ToUtf8(Hex(h, 32))) != e.sha) {
            Log(L"loader check: checksum of %s differs", e.rel.c_str());
            return Fail(EXIT_SETUP, L"The game data in the .bin files is damaged (checksum of %s differs).\n\n"
                        L"Get a fresh copy of the repack (.exe and .bin files).", e.rel.c_str()), false;
        }
        std::wstring path = dir + L"\\" + e.rel;
        MakeDirs(Parent(path));
        if (!WriteAll(path, buf.data(), buf.size()))
            return Fail(EXIT_SETUP, L"Cannot write %s (error %lu).", path.c_str(), GetLastError()), false;
        count++; bytes += e.size;
    }
    Log(L"loader files extracted to %s: %zu files, %llu bytes in %lu ms (everything else stays in the .bins via VFS)",
        dir.c_str(), count, bytes, GetTickCount() - t0);
    return true;
}

static bool HashFileSha256(const std::wstring& path, std::string& outHex) {
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    BCRYPT_ALG_HANDLE alg = nullptr; BCRYPT_HASH_HANDLE hh = nullptr; bool ok = false;
    std::vector<char> buf(4 << 20);
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) == 0 &&
        BCryptCreateHash(alg, &hh, nullptr, 0, nullptr, 0, 0) == 0) {
        ok = true;
        for (;;) {
            DWORD got = 0;
            if (!ReadFile(f, buf.data(), (DWORD)buf.size(), &got, nullptr)) { ok = false; break; }
            if (!got) break;
            if (BCryptHashData(hh, (PUCHAR)buf.data(), got, 0) != 0) { ok = false; break; }
        }
        if (ok) {
            unsigned char h[32];
            ok = BCryptFinishHash(hh, h, 32, 0) == 0;
            if (ok) outHex = upd::lower(ToUtf8(Hex(h, 32)));
        }
        BCryptDestroyHash(hh);
    }
    if (alg) BCryptCloseAlgorithmProvider(alg, 0);
    CloseHandle(f);
    return ok;
}

// --verify-vanilla (VFS mode): re-hash every .bin file against the reference and the index.
static bool VerifyVfs() {
    DWORD t0 = GetTickCount();
    for (const auto& p : V.parts) {
        std::string h;
        if (!HashFileSha256(p.path, h) || h != p.sha)
            return Fail(EXIT_SETUP, L"The game data file %s is damaged (SHA-256 differs from the reference).\n\n"
                        L"Get a fresh copy of the repack (.exe and .bin files).", Leaf(p.path).c_str()), false;
    }
    Log(L"--verify-vanilla: %zu .bin file(s) match their SHA-256 and the index (%llu files) in %.1f s",
        V.parts.size(), V.entries.size(), (GetTickCount() - t0) / 1000.0);
    return true;
}

static bool DllHasFeature(const std::wstring& dll, const char* marker) {
    std::string d;
    return ReadAll(dll, d) && d.find(marker) != std::string::npos;
}

// VFS mode is possible when the container is format 2, every file lies inside one .bin part and
// the mod's redirect DLL has the VFS layer (older repacks keep the unpack-to-cache path).
static bool VfsEligible() {
    if (C.version != 2 || V.format < 2 || !V.singlePart) return false;
    return DllHasFeature(P.redirectDll, L4D2MOD_REDIRECT_FEATURES_VFS);
}

static std::wstring TempLoaderDir() {
    wchar_t tmp[MAX_PATH + 1];
    DWORD n = GetTempPathW(MAX_PATH + 1, tmp);
    if (!n) return L"";
    return Full(std::wstring(tmp) + L"Left 4 Dead 2");
}

static void CleanupLoader() {
    if (g_loaderDir.empty()) return;
    std::wstring dir = g_loaderDir;
    g_loaderDir.clear();
    DWORD t0 = GetTickCount();
    bool ok = RemoveTree(dir);
    if (ok) Log(L"temporary loader folder removed: %s (%lu ms)", dir.c_str(), GetTickCount() - t0);
    else Log(L"note: temporary loader folder %s could not be removed completely (removed on the next start)", dir.c_str());
}

static bool SetupVfsLoader() {
    std::wstring dir = TempLoaderDir();
    if (dir.empty()) return Fail(EXIT_SETUP, L"The TEMP folder could not be resolved."), false;
    if (ProcessRunning(L"left4dead2.exe", 0))
        return Fail(EXIT_REFUSED, L"left4dead2.exe is already running. Close it first."), false;
    if (DirExists(dir)) {
        if (opt.dryRun) Log(L"vfs: stale loader folder %s would be removed", dir.c_str());
        else { Log(L"vfs: removing stale loader folder %s (earlier start)", dir.c_str()); RemoveTree(dir); }
    }
    // Older repack builds unpacked 15 GB into cache\vanilla; VFS needs no such cache.
    std::wstring oldCache = P.cache + L"vanilla";
    if (DirExists(oldCache)) {
        if (opt.dryRun) Log(L"vfs: old vanilla cache %s would be removed", oldCache.c_str());
        else {
            DWORD t0 = GetTickCount();
            if (RemoveTree(oldCache)) Log(L"vfs: removed old vanilla cache %s (%.1f GB no longer unpacked)", oldCache.c_str(), V.bytes / 1e9);
            else Log(L"note: old vanilla cache %s could not be removed completely", oldCache.c_str());
            (void)t0;
        }
    }
    P.steamDir = dir;
    if (opt.dryRun) {
        Log(L"vfs: loader files would be extracted to %s; all other vanilla files are read from the .bin files", dir.c_str());
        return true;
    }
    if (!MakeDirs(dir)) return Fail(EXIT_SETUP, L"Cannot create %s.", dir.c_str()), false;
    g_loaderDir = dir;
    if (!ExtractLoaderFiles(dir)) return false;
    if (!FileExists(dir + L"\\left4dead2.exe")) return Fail(EXIT_SETUP, L"left4dead2.exe is missing from the game data."), false;
    Log(L"game root: %s (VFS repack, buildid %s)", dir.c_str(), V.buildid.c_str());
    return true;
}

// ---- progress window (interactive first start only; never in --test/--quiet)
static std::atomic<unsigned long long> g_progDone{ 0 };
static unsigned long long g_progTotal = 0;
static HWND g_progWnd = nullptr;
static LRESULT CALLBACK ProgressProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    switch (m) {
    case WM_TIMER: InvalidateRect(h, nullptr, FALSE); return 0;
    case WM_PAINT: {
        PAINTSTRUCT ps; HDC dc = BeginPaint(h, &ps);
        RECT rc; GetClientRect(h, &rc);
        FillRect(dc, &rc, (HBRUSH)(COLOR_WINDOW + 1));
        double f = g_progTotal ? (double)g_progDone.load() / (double)g_progTotal : 0;
        wchar_t t[256];
        _snwprintf_s(t, _TRUNCATE, L"First start: unpacking the game files to My Games\\Left 4 Dead 2\\cache.\n%.1f of %.1f GB (%d%%). This happens only once.",
                     g_progDone.load() / 1e9, g_progTotal / 1e9, (int)(f * 100));
        SelectObject(dc, GetStockObject(DEFAULT_GUI_FONT));
        SetBkMode(dc, TRANSPARENT);
        RECT tr{ 16, 12, rc.right - 16, 60 };
        DrawTextW(dc, t, -1, &tr, DT_LEFT | DT_WORDBREAK);
        RECT bar{ 16, 66, rc.right - 16, 86 };
        FrameRect(dc, &bar, (HBRUSH)GetStockObject(GRAY_BRUSH));
        RECT fill{ bar.left + 1, bar.top + 1, bar.left + 1 + (LONG)((bar.right - bar.left - 2) * f), bar.bottom - 1 };
        FillRect(dc, &fill, (HBRUSH)(COLOR_HIGHLIGHT + 1));
        EndPaint(h, &ps);
        return 0;
    }
    case WM_CLOSE: return 0;                     // cannot be cancelled halfway; closing is harmless anyway
    case WM_APP: DestroyWindow(h); return 0;
    case WM_DESTROY: PostQuitMessage(0); return 0;
    }
    return DefWindowProcW(h, m, w, l);
}
static void ProgressThread() {
    WNDCLASSW wc{}; wc.lpfnWndProc = ProgressProc; wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"L4D2RepackProgress"; wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hIcon = LoadIconW(wc.hInstance, MAKEINTRESOURCEW(1));
    RegisterClassW(&wc);
    int w = 460, h = 140;
    g_progWnd = CreateWindowExW(0, wc.lpszClassName, L"Left 4 Dead 2", WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX,
        (GetSystemMetrics(SM_CXSCREEN) - w) / 2, (GetSystemMetrics(SM_CYSCREEN) - h) / 2, w, h, nullptr, nullptr, wc.hInstance, nullptr);
    if (!g_progWnd) return;
    ShowWindow(g_progWnd, SW_SHOWNORMAL);
    SetTimer(g_progWnd, 1, 250, nullptr);
    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) { TranslateMessage(&msg); DispatchMessageW(&msg); }
}

// ---- unpack / verify workers
struct VanillaJob {
    std::vector<size_t> list;
    bool verifyOnly = false;                 // true: hash the cached files, collect mismatches
    std::atomic<size_t> next{ 0 };
    std::atomic<bool> failed{ false };
    std::mutex m;
    std::wstring err;
    std::vector<size_t> bad;                 // verifyOnly: entries that must be unpacked again
    void Error(const std::wstring& e) { std::lock_guard<std::mutex> g(m); if (!failed.exchange(true)) err = e; }
};

static void VanillaWorker(VanillaJob* job) {
    PartReader r;
    if (!job->verifyOnly && !r.Open()) { job->Error(L"The game data files (.bin) cannot be opened."); return; }
    BCRYPT_ALG_HANDLE alg = nullptr;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) != 0) { job->Error(L"SHA-256 is not available."); return; }
    std::vector<char> buf(1 << 20);
    static const char* d = "0123456789abcdef";
    for (;;) {
        if (job->failed) break;
        size_t k = job->next++;
        if (k >= job->list.size()) break;
        const VanillaEntry& e = V.entries[job->list[k]];
        std::wstring path = V.dir + L"\\" + e.rel;
        HANDLE f;
        if (job->verifyOnly) {
            f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
            if (f == INVALID_HANDLE_VALUE) { std::lock_guard<std::mutex> g(job->m); job->bad.push_back(job->list[k]); continue; }
        } else {
            f = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (f == INVALID_HANDLE_VALUE && GetLastError() == ERROR_ACCESS_DENIED) {
                SetFileAttributesW(path.c_str(), FILE_ATTRIBUTE_NORMAL);
                f = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            }
            if (f == INVALID_HANDLE_VALUE) { job->Error(L"Cannot write " + path + L" (error " + std::to_wstring(GetLastError()) + L")."); break; }
        }
        BCRYPT_HASH_HANDLE hh = nullptr;
        BCryptCreateHash(alg, &hh, nullptr, 0, nullptr, 0, 0);
        bool ok = true;
        for (unsigned long long off = 0; off < e.size && ok;) {
            DWORD n = (DWORD)std::min<unsigned long long>(buf.size(), e.size - off);
            DWORD io = 0;
            if (job->verifyOnly) ok = ReadFile(f, buf.data(), n, &io, nullptr) && io == n;
            else ok = r.Read(e.offset + off, buf.data(), n) && WriteFile(f, buf.data(), n, &io, nullptr) && io == n;
            if (!ok) break;
            BCryptHashData(hh, (PUCHAR)buf.data(), n, 0);
            off += n;
            g_progDone += n;
        }
        unsigned char h[32]; char hex[65];
        BCryptFinishHash(hh, h, 32, 0); BCryptDestroyHash(hh);
        for (int i = 0; i < 32; ++i) { hex[i * 2] = d[h[i] >> 4]; hex[i * 2 + 1] = d[h[i] & 15]; }
        hex[64] = 0;
        bool match = ok && e.sha == hex;
        if (job->verifyOnly) {
            CloseHandle(f);
            if (!match) { std::lock_guard<std::mutex> g(job->m); job->bad.push_back(job->list[k]); }
            continue;
        }
        if (!match) {
            CloseHandle(f); DeleteFileW(path.c_str());
            job->Error(ok ? L"The game data in the .bin files is damaged (checksum of " + e.rel + L" differs).\n\nGet a fresh copy of the repack (.exe and .bin files)."
                          : L"Cannot unpack " + e.rel + L" (read or write error " + std::to_wstring(GetLastError()) + L"; disk full?).");
            break;
        }
        FILETIME ft; ft.dwLowDateTime = (DWORD)e.mtime; ft.dwHighDateTime = (DWORD)(e.mtime >> 32);
        SetFileTime(f, nullptr, nullptr, &ft);   // last: a half-written file never matches the index
        CloseHandle(f);
    }
    BCryptCloseAlgorithmProvider(alg, 0);
}

static bool RunVanillaJob(VanillaJob& job, unsigned long long bytes, bool ui) {
    g_progDone = 0; g_progTotal = bytes;
    std::thread uiThread;
    if (ui) uiThread = std::thread(ProgressThread);
    SYSTEM_INFO si; GetSystemInfo(&si);
    unsigned n = std::max(2u, std::min(8u, (unsigned)si.dwNumberOfProcessors));
    std::vector<std::thread> th;
    for (unsigned i = 0; i < n; ++i) th.emplace_back(VanillaWorker, &job);
    DWORD lastLog = GetTickCount();
    for (auto& t : th) {
        while (true) {   // join with a progress line in the log every 5 s
            HANDLE hnd = (HANDLE)t.native_handle();
            if (WaitForSingleObject(hnd, 1000) == WAIT_OBJECT_0) break;
            if (GetTickCount() - lastLog >= 5000) {
                lastLog = GetTickCount();
                Log(L"vanilla: %.1f / %.1f GB", g_progDone.load() / 1e9, bytes / 1e9);
            }
        }
        t.join();
    }
    if (ui) { for (int i = 0; i < 50 && !g_progWnd; ++i) Sleep(20); if (g_progWnd) PostMessageW(g_progWnd, WM_APP, 0, 0); uiThread.join(); g_progWnd = nullptr; }
    return !job.failed;
}

static bool RemoveTree(const std::wstring& dir) {
    WIN32_FIND_DATAW fd;
    HANDLE f = FindFirstFileExW((dir + L"\\*").c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
    if (f != INVALID_HANDLE_VALUE) {
        do {
            std::wstring n = fd.cFileName;
            if (n == L"." || n == L"..") continue;
            std::wstring p = dir + L"\\" + n;
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) {   // never follow links
                if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) RemoveDirectoryW(p.c_str()); else DeleteFileW(p.c_str());
            } else if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) RemoveTree(p);
            else { if (fd.dwFileAttributes & FILE_ATTRIBUTE_READONLY) SetFileAttributesW(p.c_str(), FILE_ATTRIBUTE_NORMAL); DeleteFileW(p.c_str()); }
        } while (FindNextFileW(f, &fd));
        FindClose(f);
    }
    return RemoveDirectoryW(dir.c_str()) != 0;
}

// Makes sure cache\vanilla\<buildid>\ holds exactly the vanilla part of this repack. Sets P.steamDir.
// Cheap, before the updater: reference, .bin headers and the index checksum.
static DWORD g_vanillaPrepMs = 0;
static bool PrepareVanilla() {
    DWORD t0 = GetTickCount();
    std::wstring err;
    if (!ParseVanillaRef(err)) return Fail(EXIT_SETUP, L"%s is damaged: %s.", Leaf(P.self).c_str(), err.c_str()), false;
    if (!CheckBinParts()) return false;
    if (!LoadVanillaIndex()) return false;
    g_vanillaPrepMs = GetTickCount() - t0;
    Log(L"vanilla reference format %llu, %zu .bin file(s), index checked in %lu ms", V.format, V.parts.size(), g_vanillaPrepMs);
    return true;
}

static bool EnsureVanilla() {
    DWORD t0 = GetTickCount();
    DWORD tIndex = t0;
    std::wstring base = P.cache + L"vanilla";
    V.dir = base + L"\\" + V.buildid;
    P.steamDir = V.dir;
    std::string marker = "container=" + V.container + "\r\nindex_sha256=" + V.indexSha + "\r\n";
    std::wstring markerPath = V.dir + L"\\.repack-vanilla";
    std::string have;
    bool sameIndex = ReadAll(markerPath, have) && have == marker;
    if (!sameIndex && DirExists(V.dir)) {
        Log(L"vanilla: %s holds another vanilla part; removing it", V.dir.c_str());
        RemoveTree(V.dir);
    }
    if (opt.dryRun) {
        Log(L"vanilla: dry run, %s %s", V.dir.c_str(), sameIndex ? L"present (not checked)" : L"would be unpacked");
        return true;
    }
    MakeDirs(V.dir);
    // Quick check: size + mtime of every file (no hashing).
    std::vector<size_t> missing;
    unsigned long long missingBytes = 0;
    if (sameIndex) {
        for (size_t i = 0; i < V.entries.size(); ++i) {
            const VanillaEntry& e = V.entries[i];
            WIN32_FILE_ATTRIBUTE_DATA a{};
            bool ok = GetFileAttributesExW((V.dir + L"\\" + e.rel).c_str(), GetFileExInfoStandard, &a) && !(a.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY);
            if (ok) {
                unsigned long long sz = ((unsigned long long)a.nFileSizeHigh << 32) | a.nFileSizeLow;
                unsigned long long mt = ((unsigned long long)a.ftLastWriteTime.dwHighDateTime << 32) | a.ftLastWriteTime.dwLowDateTime;
                unsigned long long diff = mt > e.mtime ? mt - e.mtime : e.mtime - mt;
                ok = sz == e.size && diff <= 20000000ull;   // 2 s tolerance (FAT-style timestamps)
            }
            if (!ok) { missing.push_back(i); missingBytes += e.size; }
        }
    } else {
        for (size_t i = 0; i < V.entries.size(); ++i) { missing.push_back(i); missingBytes += V.entries[i].size; }
    }
    DWORD tCheck = GetTickCount();
    Log(L"vanilla: .bin + index check %lu ms, check of %zu files %lu ms: %zu to unpack (%.2f GB)",
        g_vanillaPrepMs, V.entries.size(), tCheck - tIndex, missing.size(), missingBytes / 1e9);
    if (opt.verifyVanilla && sameIndex) {
        VanillaJob vj; vj.verifyOnly = true;
        std::vector<bool> isMissing(V.entries.size(), false);
        for (size_t i : missing) isMissing[i] = true;
        unsigned long long bytes = 0;
        for (size_t i = 0; i < V.entries.size(); ++i) if (!isMissing[i]) { vj.list.push_back(i); bytes += V.entries[i].size; }
        DWORD tv = GetTickCount();
        RunVanillaJob(vj, bytes, false);
        Log(L"vanilla: --verify-vanilla hashed %zu files in %lu ms, %zu differ", vj.list.size(), GetTickCount() - tv, vj.bad.size());
        for (size_t i : vj.bad) { missing.push_back(i); missingBytes += V.entries[i].size; }
    }
    if (!missing.empty()) {
        ULARGE_INTEGER freeBytes{};
        if (GetDiskFreeSpaceExW(V.dir.c_str(), &freeBytes, nullptr, nullptr) && freeBytes.QuadPart < missingBytes + (512ull << 20))
            return Fail(EXIT_SETUP, L"Not enough free disk space to unpack the game files.\n\nNeeded: %.1f GB in %s\nFree: %.1f GB",
                        (missingBytes + (512ull << 20)) / 1e9, V.dir.c_str(), freeBytes.QuadPart / 1e9), false;
        if (!WriteAll(markerPath, marker.data(), marker.size()))
            return Fail(EXIT_SETUP, L"Cannot write to %s.", V.dir.c_str()), false;
        // Directories first (single thread), then the files in stream order with several workers.
        std::vector<std::wstring> dirs;
        for (size_t i : missing) { std::wstring p = Parent(V.dir + L"\\" + V.entries[i].rel); if (dirs.empty() || dirs.back() != p) dirs.push_back(p); }
        std::sort(dirs.begin(), dirs.end()); dirs.erase(std::unique(dirs.begin(), dirs.end()), dirs.end());
        for (auto& d : dirs) MakeDirs(d);
        VanillaJob job; job.list = missing;
        std::sort(job.list.begin(), job.list.end(), [](size_t a, size_t b) { return V.entries[a].offset < V.entries[b].offset; });
        bool ui = !opt.test && !opt.quiet && !g_console && missingBytes > (256ull << 20);
        DWORD tx = GetTickCount();
        if (!RunVanillaJob(job, missingBytes, ui)) return Fail(EXIT_SETUP, L"%s", job.err.c_str()), false;
        DWORD ms = GetTickCount() - tx;
        Log(L"vanilla: unpacked %zu files (%.2f GB) in %.1f s (%.0f MB/s)", missing.size(), missingBytes / 1e9, ms / 1000.0,
            ms ? missingBytes / 1e3 / ms : 0.0);
    }
    // Older vanilla parts (other builds) are our own cache: remove them.
    WIN32_FIND_DATAW fd;
    HANDLE f = FindFirstFileW((base + L"\\*").c_str(), &fd);
    if (f != INVALID_HANDLE_VALUE) {
        do {
            std::wstring n = fd.cFileName;
            if (n == L"." || n == L".." || !(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || EqI(n, V.buildid.c_str())) continue;
            Log(L"vanilla: removing old cache %s", n.c_str());
            RemoveTree(base + L"\\" + n);
        } while (FindNextFileW(f, &fd));
        FindClose(f);
    }
    if (!FileExists(V.dir + L"\\left4dead2.exe")) return Fail(EXIT_SETUP, L"left4dead2.exe is missing from the game data."), false;
    Log(L"vanilla: ready in %lu ms: %s", GetTickCount() - t0, V.dir.c_str());
    return true;
}

// ---------------------------------------------------------------- Steam client (AppID 550)
// The game needs a running Steam client with a logged-in account that owns Left 4 Dead 2.
// Not running: start the player's own steam.exe with -silent and wait for the login.
struct SteamState {
    bool running = false;      // a steam.exe process exists
    bool registered = false;   // ... and it is the one that wrote ActiveProcess\pid
    DWORD pid = 0, user = 0;
};

// Tests only (--test): another registry key and shorter waits, so the start route can be tested with a
// stand-in steam.exe without stopping the real client or logging anyone out.
static std::wstring TestEnv(const wchar_t* name) {
    wchar_t buf[256];
    DWORD n = opt.test ? GetEnvironmentVariableW(name, buf, 256) : 0;
    return n && n < 256 ? std::wstring(buf) : L"";
}
static std::wstring SteamKey() {
    std::wstring t = TestEnv(L"L4D2MOD_TEST_STEAM_KEY");
    return t.empty() ? L"Software\\Valve\\Steam" : t;
}

static SteamState QuerySteam() {
    SteamState s;
    std::wstring key = SteamKey() + L"\\ActiveProcess";
    DWORD pid = 0, sz = sizeof(DWORD);
    RegGetValueW(HKEY_CURRENT_USER, key.c_str(), L"pid", RRF_RT_REG_DWORD, nullptr, &pid, &sz);
    sz = sizeof(DWORD);
    RegGetValueW(HKEY_CURRENT_USER, key.c_str(), L"ActiveUser", RRF_RT_REG_DWORD, nullptr, &s.user, &sz);
    if (pid) {
        if (HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid)) {
            wchar_t img[MAX_PATH * 2]; DWORD n = MAX_PATH * 2; DWORD code = 0;
            s.registered = QueryFullProcessImageNameW(h, 0, img, &n) && EqI(Leaf(img), L"steam.exe") &&
                           GetExitCodeProcess(h, &code) && code == STILL_ACTIVE;
            CloseHandle(h);
        }
    }
    s.running = s.registered;
    if (s.registered) s.pid = pid;
    else if (TestEnv(L"L4D2MOD_TEST_STEAM_KEY").empty() && ProcessRunning(L"steam.exe", 0, &s.pid)) s.running = true;   // registry not (yet) updated
    return s;
}

static std::wstring FindSteamExe() {
    std::wstring key = SteamKey();
    wchar_t buf[1024]; DWORD sz = sizeof(buf);
    if (RegGetValueW(HKEY_CURRENT_USER, key.c_str(), L"SteamExe", RRF_RT_REG_SZ, nullptr, buf, &sz) == ERROR_SUCCESS && buf[0]) {
        std::wstring exe = Full(buf);
        if (EqI(Leaf(exe), L"steam.exe") && FileExists(exe)) return exe;
    }
    sz = sizeof(buf);
    if (RegGetValueW(HKEY_CURRENT_USER, key.c_str(), L"SteamPath", RRF_RT_REG_SZ, nullptr, buf, &sz) == ERROR_SUCCESS && buf[0]) {
        std::wstring exe = Full(buf) + L"\\steam.exe";
        if (FileExists(exe)) return exe;
    }
    return L"";
}

static bool StartSteamClient(const std::wstring& exe) {
    std::wstring cmd = Quote(exe) + L" -silent";
    std::wstring cwd = Parent(exe), desktop = L"WinSta0\\Default";   // a login window must be where the player can see it
    // Steam outlives the game: keep it out of a job object of whoever started us, when that job allows it.
    for (DWORD flags : { (DWORD)CREATE_BREAKAWAY_FROM_JOB, (DWORD)0 }) {
        STARTUPINFOW si{ sizeof(si) }; PROCESS_INFORMATION pi{};
        si.lpDesktop = &desktop[0];
        std::vector<wchar_t> buf(cmd.begin(), cmd.end()); buf.push_back(0);
        if (CreateProcessW(exe.c_str(), buf.data(), nullptr, nullptr, FALSE, flags, nullptr, cwd.c_str(), &si, &pi)) {
            CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
            return true;
        }
    }
    Log(L"starting Steam failed (error %lu)", GetLastError());
    return false;
}

static bool EnsureSteamRunning() {
    if (!opt.target.empty()) return true;   // tests with a fake game
    SteamState s = QuerySteam();
    if (s.running && s.user) {
        Log(L"Steam client running (pid %lu), user logged in", s.pid);
        return true;
    }

    // Waiting takes a while without a window, so a second click is likely: only one launcher waits.
    HANDLE once = CreateMutexW(nullptr, FALSE, L"Local\\L4D2ModWaitingForSteam");
    if (once && GetLastError() == ERROR_ALREADY_EXISTS) {
        CloseHandle(once);
        return Fail(EXIT_REFUSED, L"Left 4 Dead 2 is already starting: it is waiting for Steam."), false;
    }
    struct Closer { HANDLE h; ~Closer() { if (h) CloseHandle(h); } } closer{ once };

    DWORD limit = 60;                    // Steam runs, nobody logged in: time to finish the login
    bool started = false;
    // Steam ended without cleaning up (crash, power loss): the old ActiveUser says nothing about the new client.
    DWORD staleUser = 0;
    ULONGLONG registeredAt = 0;
    auto start = [&]() {
        std::wstring exe = FindSteamExe();
        if (exe.empty())
            return Fail(EXIT_SETUP, L"Steam is not running, and steam.exe was not found.\n\nLeft 4 Dead 2 needs the Steam client: install Steam, "
                        L"log in with the account that owns Left 4 Dead 2 (AppID 550), and start the game again."), false;
        Log(L"Steam not running: starting %s -silent", Quote(exe).c_str());
        staleUser = s.user;
        started = true;
        limit = 120;
        return StartSteamClient(exe) ||
               (Fail(EXIT_SETUP, L"Steam is not running and could not be started.\n\nStart Steam, log in with the account that owns "
                     L"Left 4 Dead 2 (AppID 550), and start the game again."), false);
    };
    if (!s.running) { if (!start()) return false; }
    else Log(L"Steam client running (pid %lu), no account logged in yet: waiting for the login", s.pid);
    std::wstring testLimit = TestEnv(L"L4D2MOD_TEST_STEAM_TIMEOUT");

    ULONGLONG t0 = GetTickCount64(), nextLog = 10;
    for (;;) {
        Sleep(250);
        s = QuerySteam();
        ULONGLONG now = GetTickCount64(), sec = (now - t0) / 1000;
        if (!s.running && !started) {    // it was just closing when we looked
            if (!start()) return false;
            t0 = now;
            continue;
        }
        if (s.registered && !registeredAt) registeredAt = now;
        if (!s.user || s.user != staleUser) staleUser = 0;
        bool fresh = !staleUser || (registeredAt && now - registeredAt > 15000);
        if (s.registered && s.user && fresh) {
            Log(L"Steam client running (pid %lu), user logged in (waited %.1f s)", s.pid, (now - t0) / 1000.0);
            return true;
        }
        if (sec >= (testLimit.empty() ? limit : (DWORD)_wtoi(testLimit.c_str()))) break;
        if (sec >= nextLog) {
            Log(L"waiting for Steam: %s (%llu s)", s.running ? L"no account logged in yet" : L"client not up yet", sec);
            nextLog += 10;
        }
    }
    Log(L"gave up waiting for Steam after %llu s", (GetTickCount64() - t0) / 1000);
    if (!s.running)
        return Fail(EXIT_SETUP, L"Steam is not running.\n\nLeft 4 Dead 2 needs the Steam client: start Steam, log in with the account "
                    L"that owns Left 4 Dead 2 (AppID 550), and start the game again."), false;
    return Fail(EXIT_SETUP, L"Steam is running, but no account is logged in.\n\nLog in to Steam with the account that owns "
                L"Left 4 Dead 2 (AppID 550), and start the game again."), false;
}

// ---------------------------------------------------------------- Steam install (read-only)
static std::vector<std::string> VdfValues(const std::string& text, const char* key) {
    std::vector<std::string> out;
    std::string k = std::string("\"") + key + "\"";
    size_t p = 0;
    while ((p = text.find(k, p)) != std::string::npos) {
        p += k.size();
        size_t a = text.find('"', p); if (a == std::string::npos) break;
        size_t b = a + 1; std::string v;
        while (b < text.size() && text[b] != '"') { if (text[b] == '\\' && b + 1 < text.size()) ++b; v += text[b++]; }
        out.push_back(v); p = b + 1;
    }
    return out;
}

static bool FindSteamInstall() {
    if (C.version == 2) {
        // Repack with vanilla part: the game root is the unpacked copy (legacy) or the temp loader
        // folder whose remaining files are served from the .bins by the VFS.
        P.gameExe = opt.target.empty() ? P.steamDir + L"\\left4dead2.exe" : Full(opt.target);
        Log(L"game root: %s (%s, buildid %s)", P.steamDir.c_str(),
            g_vfsMode ? L"repack VFS, no unpacking" : L"repack vanilla part", V.buildid.c_str());
        if (V.buildid != kExpectedBuild) Log(L"note: buildid differs from the tested build %s", kExpectedBuild);
        if (!FileExists(P.gameExe)) return Fail(EXIT_SETUP, L"%s not found.", P.gameExe.c_str()), false;
        return true;
    }
    if (!opt.steamDir.empty()) {
        P.steamDir = Full(opt.steamDir);
    } else {
        std::vector<std::wstring> libs;
        wchar_t buf[1024]; DWORD sz = sizeof(buf);
        if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Valve\\Steam", L"SteamPath", RRF_RT_REG_SZ, nullptr, buf, &sz) == ERROR_SUCCESS) {
            std::wstring steam = Full(buf);
            libs.push_back(steam);
            std::string vdf;
            if (ReadAll(steam + L"\\steamapps\\libraryfolders.vdf", vdf))
                for (auto& v : VdfValues(vdf, "path")) libs.push_back(Full(FromUtf8(v)));
        }
        for (auto& lib : libs) {
            std::string acf;
            if (!ReadAll(lib + L"\\steamapps\\appmanifest_550.acf", acf)) continue;
            auto dirs = VdfValues(acf, "installdir");
            auto builds = VdfValues(acf, "buildid");
            if (dirs.empty()) continue;
            P.steamDir = lib + L"\\steamapps\\common\\" + FromUtf8(dirs[0]);
            std::wstring b = builds.empty() ? L"?" : FromUtf8(builds[0]);
            Log(L"Steam install: %s (buildid %s)", P.steamDir.c_str(), b.c_str());
            if (b != kExpectedBuild) Log(L"note: buildid differs from the tested build %s", kExpectedBuild);
            break;
        }
    }
    if (P.steamDir.empty() || !FileExists(P.steamDir + L"\\left4dead2.exe"))
        return Fail(EXIT_SETUP, L"Left 4 Dead 2 (Steam AppID 550) was not found. Install it with Steam, or pass --steam-dir."), false;
    // State must never end up inside the Steam folder.
    std::wstring s = Slash(P.steamDir);
    if (CompareStringOrdinal(P.root.c_str(), (int)std::min(P.root.size(), s.size()), s.c_str(), (int)std::min(P.root.size(), s.size()), TRUE) == CSTR_EQUAL)
        return Fail(EXIT_REFUSED, L"The state folder lies inside the Steam folder; refusing."), false;
    P.gameExe = opt.target.empty() ? P.steamDir + L"\\left4dead2.exe" : Full(opt.target);
    if (!FileExists(P.gameExe)) return Fail(EXIT_SETUP, L"%s not found.", P.gameExe.c_str()), false;
    std::string exe;
    if (opt.target.empty() && ReadAll(P.gameExe, exe)) {
        unsigned char h[32]; Sha256(exe.data(), exe.size(), h);
        Log(L"left4dead2.exe sha256 %s", Hex(h, 32).c_str());
    }
    return true;
}

// ---------------------------------------------------------------- game dir (display layer)
static std::wstring ReadDisplayWindowArgs(const std::wstring& mode, std::vector<std::wstring>& args) {
    std::string j;
    if (!ReadAll(P.modRoot + L"\\display\\display.json", j)) return L"display.json missing";
    size_t p = j.find("\"launch_args_optional\"");
    if (p == std::string::npos) return L"launch_args_optional missing";
    std::string key = "\"" + ToUtf8(mode) + "\"";
    p = j.find(key, p);
    if (p == std::string::npos) return L"mode not in display.json";
    size_t a = j.find('[', p), b = j.find(']', p);
    if (a == std::string::npos || b == std::string::npos || b < a) return L"bad list";
    for (size_t q = a; (q = j.find('"', q)) != std::string::npos && q < b;) {
        size_t e = j.find('"', q + 1);
        args.push_back(FromUtf8(j.substr(q + 1, e - q - 1)));
        q = e + 1;
    }
    return L"";
}

// Screen size the game will most likely use: -w/-h from the game arguments or launcher.ini extra_args,
// else the saved resolution in config\cfg\video.txt, else the desktop. Returns false if unknown.
static bool GuessGameSize(int& w, int& h) {
    w = h = 0;
    std::vector<std::wstring> a = opt.gameArgs;
    for (auto& e : l4d2mod::SplitCommandLine(cfg.extraArgs.c_str())) a.push_back(e);
    for (size_t i = 0; i + 1 < a.size(); i++) {
        if (EqI(a[i], L"-w") || EqI(a[i], L"-width")) w = _wtoi(a[i + 1].c_str());
        if (EqI(a[i], L"-h") || EqI(a[i], L"-height")) h = _wtoi(a[i + 1].c_str());
    }
    if (w > 0 && h > 0) return true;
    std::string v;
    if (ReadAll(P.config + L"cfg\\video.txt", v)) {
        auto num = [&](const char* key) {
            size_t p = v.find(key);
            if (p == std::string::npos) return 0;
            p = v.find('"', p + strlen(key) + 1);
            return p == std::string::npos ? 0 : atoi(v.c_str() + p + 1);
        };
        int vw = num("\"setting.defaultres\""), vh = num("\"setting.defaultresheight\"");
        if (vw > 0 && vh > 0) { w = vw; h = vh; return true; }
    }
    DEVMODEW dm{}; dm.dmSize = sizeof(dm);
    if (EnumDisplaySettingsW(nullptr, ENUM_CURRENT_SETTINGS, &dm)) { w = (int)dm.dmPelsWidth; h = (int)dm.dmPelsHeight; return true; }
    return false;
}

// HUD safe zone: only on screens wider than 16:9 (the patched layout would push the HUD off a
// 16:10 or 4:3 screen). launcher.ini hud_safe_zone=off keeps the vanilla HUD.
static bool WantHudSafeZone() {
    if (EqI(cfg.hudSafeZone, L"off")) { Log(L"hud safe zone: off (launcher.ini)"); return false; }
    if (!EqI(cfg.hudSafeZone, L"16:9")) Log(L"hud_safe_zone '%s' unknown, using 16:9", cfg.hudSafeZone.c_str());
    int w, h;
    if (!GuessGameSize(w, h)) { Log(L"hud safe zone: screen size unknown, vanilla HUD"); return false; }
    bool on = (long long)w * 9 > (long long)h * 16 + h / 50;   // wider than 16:9 (small tolerance)
    Log(L"hud safe zone: %s (%dx%d)", on ? L"16:9" : L"not needed", w, h);
    return on;
}

static bool BuildGameDir() {
    std::wstring script = P.modRoot + L"\\display\\tools\\Build-DisplayOverlay.ps1";
    // Version label: the launcher's own version, unless the mod files in use are from another one (repack with
    // an updated mod part, or the cache overlay of a read-only install): then that version, without our commit hash.
    std::wstring modVer = W(L4D2MOD_VERSION);
    bool release = L4D2MOD_RELEASE != 0;
    {
        std::wstring v = ModVersionFromTwofly(P.modRoot);
        if (!v.empty() && v != modVer && v.find_first_not_of(L"0123456789.-abcdefghijklmnopqrstuvwxyz") == std::wstring::npos) { modVer = v; release = true; }
    }
    if (FileExists(script)) {
        // VFS repack: the game root (temp loader folder) has no VPKs on disk, so hand the vanilla
        // main menu / HUD layout to the overlay script as extracted files (launcher reads them
        // from the .bins, same order as the engine).
        std::wstring srcDir = P.cache + L"overlay-src";
        std::wstring mmFile, hudFile;
        bool hud = WantHudSafeZone();
        if (g_vfsMode) {
            MakeDirs(srcDir);
            std::string data;
            if (ReadVanillaOverlayFile("resource/ui/l4d360ui/mainmenu.res", data)) {
                mmFile = srcDir + L"\\mainmenu.res";
                if (WriteAll(mmFile, data.data(), data.size())) Log(L"overlay source: mainmenu.res (%zu bytes) from the .bins", data.size());
                else mmFile.clear();
            } else Log(L"overlay source: vanilla mainmenu.res not found in the .bins");
            if (hud && ReadVanillaOverlayFile("scripts/hudlayout.res", data)) {
                hudFile = srcDir + L"\\hudlayout.res";
                if (WriteAll(hudFile, data.data(), data.size())) Log(L"overlay source: hudlayout.res (%zu bytes) from the .bins", data.size());
                else hudFile.clear();
            }
        }
        wchar_t sys[MAX_PATH]; GetSystemDirectoryW(sys, MAX_PATH);
        std::wstring ps = std::wstring(sys) + L"\\WindowsPowerShell\\v1.0\\powershell.exe";
        std::wstring cmd = Quote(ps) + L" -NoProfile -NonInteractive -ExecutionPolicy Bypass -File " + Quote(script) +
            L" -Vanilla " + Quote(P.steamDir) + L" -OutDir " + Quote(P.gameDir) +
            L" -ModVersion " + modVer + L" -Hash " W(L4D2MOD_COMMIT);
        if (release) cmd += L" -Release";
        if (hud) cmd += L" -HudSafeZone";
        if (!mmFile.empty()) cmd += L" -MainMenuFile " + Quote(mmFile);
        if (!hudFile.empty()) cmd += L" -HudLayoutFile " + Quote(hudFile);
        Log(L"display overlay: %s", cmd.c_str());
        STARTUPINFOW si{ sizeof(si) }; PROCESS_INFORMATION pi{};
        std::vector<wchar_t> buf(cmd.begin(), cmd.end()); buf.push_back(0);
        if (CreateProcessW(ps.c_str(), buf.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
            DWORD code = 1;
            if (WaitForSingleObject(pi.hProcess, 180000) == WAIT_TIMEOUT) TerminateProcess(pi.hProcess, 1);
            GetExitCodeProcess(pi.hProcess, &code);
            CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
            if (code == 0) Log(L"display overlay: ok");
            else if (code == 2) Log(L"display overlay: exit 2, no version label; continuing");
            else Log(L"display overlay: exit %lu; using launcher fallback", code);
        } else {
            Log(L"display overlay: powershell start failed (%lu)", GetLastError());
        }
        if (g_vfsMode) RemoveTree(srcDir);
    } else {
        Log(L"display overlay: %s not found", script.c_str());
    }
    // Fallback for when the overlay script cannot run at all (PowerShell missing or blocked).
    // Without gameinfo.txt the engine cannot use our -game dir, so write the minimum ourselves.
    std::wstring gi = P.gameDir + L"\\gameinfo.txt";
    if (!FileExists(gi)) {
        std::string tpl;
        if (!ReadAll(P.modRoot + L"\\display\\gameinfo.template.txt", tpl))
            return Fail(EXIT_SETUP, L"display\\gameinfo.template.txt not found."), false;
        std::string van = ToUtf8(P.steamDir);
        for (size_t p; (p = tpl.find("@VANILLA@")) != std::string::npos;) tpl.replace(p, 9, van);
        if (!WriteAll(gi, tpl.data(), tpl.size())) return Fail(EXIT_SETUP, L"cannot write %s", gi.c_str()), false;
        Log(L"gameinfo.txt written by launcher fallback");
        for (auto* f : { L"cfg\\mod_display_defaults.cfg", L"dxvk.conf" }) {
            std::string data; std::wstring src = P.modRoot + L"\\display\\" + f;
            if (ReadAll(src, data)) WriteAll(P.gameDir + L"\\" + f, data.data(), data.size());
        }
    }
    return true;
}

static void SeedTestCloudChoice() {
    std::wstring reg = P.config + L"registry.txt";
    std::string t;
    ReadAll(reg, t);
    if (t.find("[Software\\Valve\\Steam\\Apps\\550]") != std::string::npos) return;
    t += "[Software\\Valve\\Steam\\Apps\\550]\r\n\"Cloud\"=dword:00000000\r\n";
    if (WriteAll(reg, t.data(), t.size())) Log(L"test: Steam Cloud choice preset to \"do not sync\" in config\\registry.txt");
}

// ---------------------------------------------------------------- command line
static bool BuildCommandLine(std::wstring& cmdline) {
    std::vector<std::wstring> args;
    std::wstring gameDirArg;
    if (!AnsiSafe(P.gameDir, gameDirArg))
        return Fail(EXIT_SETUP, L"The Documents path cannot be passed to the game (non-ANSI characters, no 8.3 name): %s", P.gameDir.c_str()), false;
    args.push_back(L"-insecure");                       // VAC guard; also enforced by the redirect DLL
    args.push_back(L"-game"); args.push_back(gameDirArg);
    args.push_back(L"-novid");
    if (!EqI(cfg.renderer, L"dx9")) {
        if (!EqI(cfg.renderer, L"vulkan")) Log(L"unknown renderer '%s', using vulkan", cfg.renderer.c_str());
        args.push_back(L"-vulkan");
    }
    bool firstRun = !FileExists(P.config + L"cfg\\config.cfg") && !FileExists(P.gameDir + L"\\cfg\\config.cfg");
    args.push_back(L"+fps_max"); args.push_back(cfg.fpsMax);   // not saved by the game: pass every start
    // The main menu runs bin\addoninstaller.exe /register (requireAdministrator) when .vpk has no file
    // association; CreateProcess fails with 740 and gameui retries with ShellExecute "runas" = a UAC
    // prompt that blocks the game until answered. Off by default (launcher.ini vpk_association=1 = vanilla).
    // Tests always keep it off.
    if (opt.test || cfg.vpkAssoc != L"1") { args.push_back(L"+cl_ignore_vpk_assocation"); args.push_back(L"1"); }
    // Multiplayer: the engine defaults are right for Steam lobbies and for a game hosted with "map" that
    // others join with "connect <ip>" (engine.dll 10097: sv_allow_lobby_connect_only only counts on a
    // dedicated server). lan=1 used to add sv_lan 1; with that the engine only accepts private addresses
    // (10/8, 172.16/12, 192.168/16) or the host's own first two bytes, so it rejects Radmin VPN (26/8).
    if (cfg.lan == L"1") {
        for (auto* a : { L"+sv_allow_lobby_connect_only", L"0" }) args.push_back(a);
        Log(L"lan=1: others may join with connect <ip> (LAN or virtual LAN)");
    } else if (!cfg.lan.empty() && cfg.lan != L"0") Log(L"lan '%s' is not 0 or 1, using 0", cfg.lan.c_str());
    if (opt.test) {
        // Small window by default; a test may choose its own size with -w/-h (e.g. an ultrawide check).
        bool ownSize = false;
        for (auto& g : opt.gameArgs) if (EqI(g, L"-w") || EqI(g, L"-h") || EqI(g, L"-width") || EqI(g, L"-height")) ownSize = true;
        args.push_back(L"-windowed"); args.push_back(L"-nosound");
        if (!ownSize) for (auto* a : { L"-w", L"1280", L"-h", L"720" }) args.push_back(a);
        // Test only: answer the one-time "Welcome to the Steam Cloud" dialog in advance with "do not
        // sync" (the engine reads HKCU\Software\Valve\Steam\Apps\550 "Cloud", which the redirect layer
        // serves from config\registry.txt). Players see the dialog and choose themselves.
        if (!opt.dryRun) SeedTestCloudChoice();
    } else {
        if (firstRun) {
            DEVMODEW dm{}; dm.dmSize = sizeof(dm);
            if (EnumDisplaySettingsW(nullptr, ENUM_CURRENT_SETTINGS, &dm)) {
                args.push_back(L"-w"); args.push_back(std::to_wstring(dm.dmPelsWidth));
                args.push_back(L"-h"); args.push_back(std::to_wstring(dm.dmPelsHeight));
                if (dm.dmDisplayFrequency > 1) { args.push_back(L"-freq"); args.push_back(std::to_wstring(dm.dmDisplayFrequency)); }
            }
        }
        std::wstring mode = cfg.window;
        if (firstRun && EqI(mode, L"game")) mode = L"borderless";
        if (!EqI(mode, L"game")) {
            std::vector<std::wstring> w;
            std::wstring err = ReadDisplayWindowArgs(mode, w);
            if (!err.empty()) Log(L"window mode '%s' ignored: %s", mode.c_str(), err.c_str());
            args.insert(args.end(), w.begin(), w.end());
        }
    }
    // vsync: "mat_vsync" is not a console variable in this build but setting.mat_vsync in video.txt,
    // and the engine only writes config\cfg\video.txt when the player saves video options. Until then
    // -forcenovsync keeps vsync off; after that the player's own choice in video.txt applies.
    if (!FileExists(P.config + L"cfg\\video.txt")) args.push_back(L"-forcenovsync");
    if (firstRun) { args.push_back(L"+exec"); args.push_back(L"mod_display_defaults.cfg"); }
    std::vector<std::wstring> user = opt.gameArgs;
    for (auto& e : l4d2mod::SplitCommandLine(cfg.extraArgs.c_str())) user.push_back(e);
    for (auto& a : user) {
        if (EqI(a, L"-secure")) return Fail(EXIT_REFUSED, L"-secure is not allowed: the mod only runs with -insecure (VAC protection)."), false;
        if (EqI(a, L"-game")) return Fail(EXIT_REFUSED, L"-game is set by the launcher and cannot be overridden."), false;
        if (EqI(a, L"-insecure")) continue;
        args.push_back(a);
    }
    cmdline = Quote(P.gameExe);
    for (auto& a : args) cmdline += L" " + Quote(a);
    // Final guard: the exact string handed to the game must parse as -insecure.
    if (!l4d2mod::IsInsecureCommandLine(cmdline.c_str()))
        return Fail(EXIT_REFUSED, L"Internal check failed: command line is not -insecure. Refusing to start."), false;
    return true;
}

// ---------------------------------------------------------------- start + inject
static bool InjectDll(HANDLE proc, const std::wstring& dll) {
    size_t bytes = (dll.size() + 1) * sizeof(wchar_t);
    void* mem = VirtualAllocEx(proc, nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!mem) return false;
    bool ok = false;
    if (WriteProcessMemory(proc, mem, dll.c_str(), bytes, nullptr)) {
        // Same bitness (x86) and same boot: kernel32 has the same base in the child.
        auto loadLib = (LPTHREAD_START_ROUTINE)GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "LoadLibraryW");
        HANDLE t = CreateRemoteThread(proc, nullptr, 0, loadLib, mem, 0, nullptr);
        if (t) {
            if (WaitForSingleObject(t, 30000) == WAIT_OBJECT_0) {
                DWORD code = 0; GetExitCodeThread(t, &code);
                ok = code != 0;   // HMODULE (truncated); 0 = DllMain refused or load failed
            }
            CloseHandle(t);
        }
    }
    VirtualFreeEx(proc, mem, 0, MEM_RELEASE);
    return ok;
}

static int StartGame(const std::wstring& cmdline) {
    if (ProcessRunning(Leaf(P.gameExe).c_str(), 0))
        return Fail(EXIT_REFUSED, L"%s is already running. Close it first.", Leaf(P.gameExe).c_str());

    SetEnvironmentVariableW(L"SteamAppId", L"550");
    SetEnvironmentVariableW(L"SteamGameId", L"550");
    SetEnvironmentVariableW(L4D2MOD_ENV_ROOT, NoSlash(P.root).c_str());
    SetEnvironmentVariableW(L4D2MOD_ENV_GAMEDIR, P.gameDir.c_str());
    SetEnvironmentVariableW(L4D2MOD_ENV_STEAMDIR, P.steamDir.c_str());
    SetEnvironmentVariableW(L4D2MOD_ENV_VFSEXE, g_vfsMode ? P.self.c_str() : nullptr);
    SetEnvironmentVariableW(L"__COMPAT_LAYER", L"HighDpiAware");
    // DXVK only exists on the Vulkan path (-vulkan loads bin\dxvk_d3d9.dll); with dx9 the game uses the
    // system d3d9.dll, so keep the environment vanilla there.
    bool vk = !EqI(cfg.renderer, L"dx9");
    SetEnvironmentVariableW(L"DXVK_CONFIG_FILE", vk ? (P.gameDir + L"\\dxvk.conf").c_str() : nullptr);
    SetEnvironmentVariableW(L"DXVK_STATE_CACHE_PATH", vk ? (P.cache + L"dxvk").c_str() : nullptr);
    SetEnvironmentVariableW(L"DXVK_LOG_PATH", vk ? (P.logs + L"dxvk").c_str() : nullptr);

    STARTUPINFOW si{ sizeof(si) };
    if (opt.test) {
        // No SW_SHOWNOACTIVATE: the engine ignores input while it is not the active app, so the
        // test hook could not dismiss the -insecure warning. Peter allows the game to take focus
        // briefly during tests; the hook still only posts messages to the game's own window.
        SetEnvironmentVariableW(L"L4D2MOD_TEST", L"1");   // enables the test hook in the redirect DLL
    } else {
        SetEnvironmentVariableW(L"L4D2MOD_TEST", nullptr);
    }
    PROCESS_INFORMATION pi{};
    std::vector<wchar_t> buf(cmdline.begin(), cmdline.end()); buf.push_back(0);
    std::wstring cwd = P.steamDir;   // like Steam does; tests use a fake Steam dir
    if (!CreateProcessW(P.gameExe.c_str(), buf.data(), nullptr, nullptr, FALSE, CREATE_SUSPENDED, nullptr, cwd.c_str(), &si, &pi))
        return Fail(EXIT_START, L"Could not start %s (error %lu).", P.gameExe.c_str(), GetLastError());

    if (!InjectDll(pi.hProcess, P.redirectDll)) {
        TerminateProcess(pi.hProcess, 1);
        CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
        return Fail(EXIT_INJECT, L"The redirect layer could not be loaded; the game was stopped so nothing is written to the Steam folder. See logs\\launcher.log.");
    }
    Log(L"redirect layer loaded, pid %lu", pi.dwProcessId);
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);
    DWORD start = GetTickCount();
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 0; GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess);
    DWORD ran = GetTickCount() - start;
    Log(L"game exited with %lu after %lu s", code, ran / 1000);

    // If the game handed itself over to Steam (a relaunch), that copy runs without our layer
    // and without -game: stop it so nothing is written to the Steam folder.
    if (opt.target.empty() && ran < 30000) {
        for (int i = 0; i < 40; ++i) {
            DWORD other = 0;
            if (ProcessRunning(L"left4dead2.exe", pi.dwProcessId, &other)) {
                Log(L"ERROR: a second left4dead2.exe (pid %lu) appeared: Steam relaunch without the mod layer. Stopping it.", other);
                if (HANDLE h = OpenProcess(PROCESS_TERMINATE, FALSE, other)) { TerminateProcess(h, 1); CloseHandle(h); }
                return Fail(EXIT_REFUSED, L"The game was relaunched by Steam without the mod layer and has been stopped. See logs\\launcher.log.");
            }
            Sleep(500);
        }
    }
    return (int)code;
}

// ---------------------------------------------------------------- main
int WINAPI wWinMain(HINSTANCE, HINSTANCE, LPWSTR, int) {
    if (AttachConsole(ATTACH_PARENT_PROCESS)) g_console = true;
    wchar_t self[MAX_PATH * 2];
    GetModuleFileNameW(nullptr, self, MAX_PATH * 2);
    P.self = self; P.selfDir = Parent(P.self);
    Log(L"%s launcher " W(L4D2MOD_VERSION) L" (" W(L4D2MOD_COMMIT) L")%s", kTitle, L4D2MOD_RELEASE ? L"" : L" dev");

    int code = EXIT_OK;
    if (!ParseArgs(code)) return code;
    if (!ResolveStateRoot()) return Fail(EXIT_SETUP, L"Cannot create Documents\\My Games\\Left 4 Dead 2.");
    OpenLogFile();
    Log(L"state root: %s", P.root.c_str());
    LoadLauncherConfig();
    Log(L"stub features: %S", kStubFeatures);
    if (!ResolveModRoot()) return EXIT_SETUP;
    if (C.version == 2 && !PrepareVanilla()) return EXIT_SETUP;   // .bin files present and matching?
    if (RunUpdater()) return EXIT_OK;
    if (opt.updateOnly) { Log(L"--update-only: done, game not started"); return EXIT_OK; }
    if (!CheckModFiles()) return EXIT_SETUP;
    if (C.version == 2) {
        g_vfsMode = VfsEligible();
        Log(L"vanilla mode: %s", g_vfsMode ? L"VFS (served from the .bins, nothing unpacked)"
                                           : L"unpack to cache (old container format or redirect DLL)");
        if (g_vfsMode && opt.verifyVanilla && !VerifyVfs()) return EXIT_SETUP;
    }
    if (!opt.dryRun && !EnsureSteamRunning()) return g_failCode;
    if (C.version == 2) {
        if (g_vfsMode) { if (!SetupVfsLoader()) { CleanupLoader(); return EXIT_SETUP; } }
        else if (!EnsureVanilla()) return EXIT_SETUP;
    }
    if (C.version == 2 && opt.dryRun && !FileExists(P.steamDir + L"\\left4dead2.exe")) {
        Log(L"dry run: game files not ready yet, game not started");
        CleanupLoader();
        return EXIT_OK;
    }
    if (!FindSteamInstall()) { CleanupLoader(); return EXIT_SETUP; }
    if (!BuildGameDir()) { CleanupLoader(); return EXIT_SETUP; }
    std::wstring cmdline;
    if (!BuildCommandLine(cmdline)) { CleanupLoader(); return EXIT_REFUSED; }
    Log(L"renderer=%s window=%s", cfg.renderer.c_str(), cfg.window.c_str());
    Log(L"command line: %s", cmdline.c_str());
    if (opt.dryRun) { Log(L"dry run: game not started"); CleanupLoader(); return EXIT_OK; }
    int rc = StartGame(cmdline);
    CleanupLoader();
    return rc;
}
