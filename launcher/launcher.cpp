// left-4-dead-2.exe - launcher stub for Left 4 Dead 2 Online (TwoFly entry, and the repack stub).
//
// Order of work on every start:
//   1. Resolve state root  Documents\My Games\Left 4 Dead 2\  (SHGetKnownFolderPath(FOLDERID_Documents))
//      and create config\ saves\ logs\ cache\.
//   2. Mod root: payload appended to this exe (repack) -> extracted to cache\mod\<hash>\,
//      otherwise the folder above this exe (mod package / build\package).
//   3. Updater (RunUpdater -> l4d2upd_run from mod\updater, linked in), then mod-file check.
//   4. Locate the Steam install of L4D2 (registry + libraryfolders.vdf), read-only.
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
#include <string>
#include <vector>
#include <cstdio>
#include <cstdarg>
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
    bool dryRun = false, test = false, quiet = false, noUpdate = false;
    std::wstring steamDir, documents, target, window, renderer;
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

static void OpenLogFile() {
    std::wstring path = P.logs + L"launcher.log";
    MoveFileExW(path.c_str(), (P.logs + L"launcher.prev.log").c_str(), MOVEFILE_REPLACE_EXISTING);
    g_logFile = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (g_logFile != INVALID_HANDLE_VALUE && !g_logBuf.empty()) {
        std::wstring b; b.swap(g_logBuf);
        int n = WideCharToMultiByte(CP_UTF8, 0, b.c_str(), (int)b.size(), nullptr, 0, nullptr, nullptr);
        std::string u(n, '\0');
        WideCharToMultiByte(CP_UTF8, 0, b.c_str(), (int)b.size(), &u[0], n, nullptr, nullptr);
        DWORD w; WriteFile(g_logFile, u.data(), (DWORD)u.size(), &w, nullptr);
    }
}

// Fatal error: log, and show a message box only in interactive use (never in --test/--quiet/--dry-run).
static int Fail(int code, const wchar_t* fmt, ...) {
    wchar_t buf[2048];
    va_list ap; va_start(ap, fmt);
    _vsnwprintf_s(buf, _TRUNCATE, fmt, ap);
    va_end(ap);
    Log(L"ERROR (%d): %s", code, buf);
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
    Log(L"  --renderer=vulkan|dx9            override config\\launcher.ini");
    Log(L"  --window=borderless|windowed|fullscreen|game");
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
        else if (a == L"--updated") {}                                                // set by the updater on relaunch
        else if (a == L"--steam-dir") next(opt.steamDir);
        else if (a == L"--documents") next(opt.documents);
        else if (a == L"--target") next(opt.target);
        else if (a.rfind(L"--window=", 0) == 0) opt.window = a.substr(9);
        else if (a.rfind(L"--renderer=", 0) == 0) opt.renderer = a.substr(11);
        else if (a == L"--help" || a == L"-?" ) { PrintHelp(); exitCode = EXIT_OK; LocalFree(argv); return false; }
        else if (a.rfind(L"--", 0) == 0) { exitCode = Fail(EXIT_REFUSED, L"Unknown launcher option %s", a.c_str()); LocalFree(argv); return false; }
        else if (EqI(a, L"-noupdate")) opt.noUpdate = true;                          // updater flag, not for the game
        else opt.gameArgs.push_back(a);
    }
    LocalFree(argv);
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
struct LauncherConfig { std::wstring renderer, window, updates, extraArgs, fpsMax, vpkAssoc, hudSafeZone; } cfg;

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
    if (cfg.fpsMax.empty() || cfg.fpsMax.find_first_not_of(L"0123456789") != std::wstring::npos) {
        Log(L"fps_max '%s' is not a number, using 0", cfg.fpsMax.c_str());
        cfg.fpsMax = L"0";
    }
    if (!opt.renderer.empty()) cfg.renderer = opt.renderer;
    if (!opt.window.empty()) cfg.window = opt.window;
}

// ---------------------------------------------------------------- mod root / repack payload (§6.1, §7)
static bool ReadPayloadFooter(const std::string& self, L4D2ModPayloadFooter& f) {
    if (self.size() < sizeof(f)) return false;
    memcpy(&f, self.data() + self.size() - sizeof(f), sizeof(f));
    return memcmp(f.magic, L4D2MOD_PAYLOAD_MAGIC, 16) == 0;
}

// Repack: the payload is the mod package zip (same format as the release asset).
static bool ExtractPayload(bool& hasPayload) {
    hasPayload = false;
    std::string self;
    L4D2ModPayloadFooter f;
    if (!ReadAll(P.self, self) || !ReadPayloadFooter(self, f)) return true;   // plain stub (mod package)
    hasPayload = true;
    if (f.offset + f.size + sizeof(f) != self.size()) { Fail(EXIT_SETUP, L"Repack payload is damaged (size)."); return false; }
    const char* pay = self.data() + f.offset;
    unsigned char sha[32];
    if (!Sha256(pay, (size_t)f.size, sha) || memcmp(sha, f.sha256, 32) != 0) { Fail(EXIT_SETUP, L"Repack payload is damaged (SHA-256)."); return false; }
    std::wstring hex = Hex(sha, 8);
    std::wstring dst = P.cache + L"mod\\" + hex;
    P.modRoot = dst;
    if (FileExists(dst + L"\\.complete")) { Log(L"payload %s already extracted", hex.c_str()); return true; }
    std::wstring tmp = dst + L".tmp" + std::to_wstring(GetCurrentProcessId());
    std::wstring zip = tmp + L".zip";
    if (!WriteAll(zip, pay, (size_t)f.size)) return Fail(EXIT_SETUP, L"cannot write %s", zip.c_str()), false;
    std::vector<std::string> files; std::string err;
    bool ok = upd::zip_extract(zip, tmp, files, err);
    DeleteFileW(zip.c_str());
    if (!ok) return Fail(EXIT_SETUP, L"Repack payload cannot be unpacked: %s", FromUtf8(err).c_str()), false;
    WriteAll(tmp + L"\\.complete", "", 0);
    if (!MoveFileExW(tmp.c_str(), dst.c_str(), 0) && !FileExists(dst + L"\\.complete"))
        return Fail(EXIT_SETUP, L"cannot move payload into %s", dst.c_str()), false;
    Log(L"payload %s (%zu files) extracted to %s", hex.c_str(), files.size(), dst.c_str());
    return true;
}

static bool ResolveModRoot() {
    if (!ExtractPayload(P.repack)) return false;
    if (!P.repack) P.modRoot = Parent(P.selfDir);   // <modroot>\launcher\left-4-dead-2.exe
    Log(L"mod root: %s (%s)", P.modRoot.c_str(), P.repack ? L"repack payload" : L"mod package");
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
// Repack container callbacks: <stub><payload zip><footer>. Only the payload (mod part) or the
// stub change; Left 4 Dead 2 itself is never part of the container (Steam install, read-only).
static std::wstring WriteContainer(const std::string& stub, const std::string& payload) {
    std::string out = stub + payload;
    L4D2ModPayloadFooter f{};
    memcpy(f.magic, L4D2MOD_PAYLOAD_MAGIC, 16);
    f.offset = stub.size(); f.size = payload.size();
    Sha256(payload.data(), payload.size(), f.sha256);
    out.append((const char*)&f, sizeof(f));
    std::wstring tmp = P.self + L".new";
    if (!WriteAll(tmp, out.data(), out.size())) return L"";
    return tmp;
}
static bool SplitContainer(std::string& stub, std::string& payload) {
    std::string self; L4D2ModPayloadFooter f;
    if (!ReadAll(P.self, self) || !ReadPayloadFooter(self, f)) return false;
    stub = self.substr(0, (size_t)f.offset);
    payload = self.substr((size_t)f.offset, (size_t)f.size);
    return true;
}
static int OpsGetModVersion(void*, wchar_t* buf, size_t cap) {
    std::wstring v = ModVersionFromTwofly(P.modRoot);
    if (v.empty()) return L4D2UPD_OPS_FAIL;
    wcsncpy_s(buf, cap, v.c_str(), _TRUNCATE);
    return L4D2UPD_OPS_OK;
}
static int OpsReplaceModPart(void*, const wchar_t* zipPath, const wchar_t* ver) {
    std::string stub, oldPayload, zip;
    if (!SplitContainer(stub, oldPayload) || !ReadAll(zipPath, zip)) return L4D2UPD_OPS_FAIL;
    std::wstring tmp = WriteContainer(stub, zip);
    if (tmp.empty()) { Log(L"repack: cannot write next to the exe; cache fallback"); return L4D2UPD_OPS_READONLY; }
    if (!l4d2upd_replace_file_inplace(P.self.c_str(), tmp.c_str())) { DeleteFileW(tmp.c_str()); return L4D2UPD_OPS_READONLY; }
    Log(L"repack: mod part replaced with %s", ver);
    return L4D2UPD_OPS_OK;
}
static int OpsGetStubSha256(void*, char* hex65) {
    std::string stub, payload;
    if (!SplitContainer(stub, payload)) return L4D2UPD_OPS_FAIL;
    unsigned char h[32]; if (!Sha256(stub.data(), stub.size(), h)) return L4D2UPD_OPS_FAIL;
    static const char* d = "0123456789abcdef";
    for (int i = 0; i < 32; ++i) { hex65[i * 2] = d[h[i] >> 4]; hex65[i * 2 + 1] = d[h[i] & 15]; }
    hex65[64] = 0;
    return L4D2UPD_OPS_OK;
}
static int OpsReplaceStub(void*, const wchar_t* stubPath, const wchar_t* ver) {
    std::string oldStub, payload, stub;
    if (!SplitContainer(oldStub, payload) || !ReadAll(stubPath, stub)) return L4D2UPD_OPS_FAIL;
    std::wstring tmp = WriteContainer(stub, payload);
    if (tmp.empty()) return L4D2UPD_OPS_READONLY;
    if (!l4d2upd_replace_file_inplace(P.self.c_str(), tmp.c_str())) { DeleteFileW(tmp.c_str()); return L4D2UPD_OPS_READONLY; }
    Log(L"repack: stub replaced with %s", ver);
    return L4D2UPD_OPS_OK;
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
    if (FileExists(script)) {
        wchar_t sys[MAX_PATH]; GetSystemDirectoryW(sys, MAX_PATH);
        std::wstring ps = std::wstring(sys) + L"\\WindowsPowerShell\\v1.0\\powershell.exe";
        std::wstring cmd = Quote(ps) + L" -NoProfile -NonInteractive -ExecutionPolicy Bypass -File " + Quote(script) +
            L" -Vanilla " + Quote(P.steamDir) + L" -OutDir " + Quote(P.gameDir) +
            L" -ModVersion " W(L4D2MOD_VERSION) L" -Hash " W(L4D2MOD_COMMIT);
        if (L4D2MOD_RELEASE) cmd += L" -Release";
        if (WantHudSafeZone()) cmd += L" -HudSafeZone";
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
    if (!ResolveModRoot()) return EXIT_SETUP;
    if (RunUpdater()) return EXIT_OK;
    if (!CheckModFiles()) return EXIT_SETUP;
    if (!FindSteamInstall()) return EXIT_SETUP;
    if (!BuildGameDir()) return EXIT_SETUP;
    std::wstring cmdline;
    if (!BuildCommandLine(cmdline)) return EXIT_REFUSED;
    Log(L"renderer=%s window=%s", cfg.renderer.c_str(), cfg.window.c_str());
    Log(L"command line: %s", cmdline.c_str());
    if (opt.dryRun) { Log(L"dry run: game not started"); return EXIT_OK; }
    return StartGame(cmdline);
}
