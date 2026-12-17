// l4d2mod_redirect.dll - file-system redirection layer for Left 4 Dead 2 Online.
//
// Loaded into left4dead2.exe by the launcher stub, ONLY when the game runs with -insecure
// (DllMain refuses otherwise, so the DLL unloads and nothing is hooked).
//
// What it does (IAT hooks on kernel32 file APIs in every loaded module):
//   * Paths inside the -game dir (L4D2MOD_GAMEDIR) are spread over the My Games layout:
//       cfg\...          -> config\cfg\...        (reads fall back to the game dir copy)
//       screenshots\...  -> saves\screenshots\...
//       demos\..., *.dem -> saves\demos\...
//       *.log (root), logs\... -> logs\..., logs\game\...
//   * *.mdmp anywhere in the game dir or the Steam dir -> logs\crashdumps\
//   * Safety net: any write inside the Steam install dir goes to cache\steam-overlay\<rel>
//     (copy-on-write); reads prefer an overlay copy of a file. Deleting or moving a real
//     Steam file is refused with ERROR_ACCESS_DENIED. The Steam folder is never modified.
//
// Own code, no Valve code.

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <psapi.h>
#include <string>
#include <vector>
#include <cstdarg>
#include <cstdio>
#include <exception>
#include <algorithm>
#include <unordered_set>
#include <intrin.h>
#include "l4d2mod_shared.h"
#include "vfs.h"
using namespace l4d2vfs;

namespace {

// ---------------------------------------------------------------- config
struct Config {
    std::wstring root, gamedir, steamdir;           // full paths, trailing backslash
    std::wstring config, saves, logs, cache, overlay;
} g;

HMODULE g_self = nullptr;
HMODULE g_k32 = nullptr, g_kb = nullptr;
bool g_active = false;
CRITICAL_SECTION g_logLock, g_patchLock;
HANDLE g_log = INVALID_HANDLE_VALUE;
LONG g_logLines = 0;
const LONG kMaxLogLines = 5000;

// ---------------------------------------------------------------- originals
#define ORIG(fn) decltype(&::fn) o_##fn = nullptr;
ORIG(CreateFileA) ORIG(CreateFileW)
ORIG(CreateDirectoryA) ORIG(CreateDirectoryW)
ORIG(GetFileAttributesA) ORIG(GetFileAttributesW)
ORIG(GetFileAttributesExA) ORIG(GetFileAttributesExW)
ORIG(SetFileAttributesA) ORIG(SetFileAttributesW)
ORIG(FindFirstFileA) ORIG(FindFirstFileW)
ORIG(FindFirstFileExA) ORIG(FindFirstFileExW)
ORIG(DeleteFileA) ORIG(DeleteFileW)
ORIG(RemoveDirectoryA) ORIG(RemoveDirectoryW)
ORIG(MoveFileA) ORIG(MoveFileW)
ORIG(MoveFileExA) ORIG(MoveFileExW)
ORIG(CopyFileA) ORIG(CopyFileW) ORIG(ReadFile) ORIG(GetOverlappedResult)
ORIG(SetFilePointer) ORIG(SetFilePointerEx) ORIG(GetFileSize) ORIG(GetFileSizeEx)
ORIG(GetFileInformationByHandle) ORIG(CloseHandle)
ORIG(CreateFileMappingA) ORIG(CreateFileMappingW) ORIG(MapViewOfFile) ORIG(MapViewOfFileEx) ORIG(UnmapViewOfFile)
ORIG(FindNextFileA) ORIG(FindNextFileW) ORIG(FindClose)
ORIG(GetProcAddress)
ORIG(LoadLibraryA) ORIG(LoadLibraryW) ORIG(LoadLibraryExA) ORIG(LoadLibraryExW)
ORIG(CreateProcessA) ORIG(CreateProcessW)
#undef ORIG

// ---------------------------------------------------------------- helpers
bool StartsWithI(const std::wstring& s, const std::wstring& prefix) {
    return s.size() >= prefix.size() &&
        CompareStringOrdinal(s.c_str(), (int)prefix.size(), prefix.c_str(), (int)prefix.size(), TRUE) == CSTR_EQUAL;
}
bool EndsWithI(const std::wstring& s, const wchar_t* suffix) {
    size_t n = wcslen(suffix);
    return s.size() >= n &&
        CompareStringOrdinal(s.c_str() + s.size() - n, (int)n, suffix, (int)n, TRUE) == CSTR_EQUAL;
}

bool g_trace = false;   // env L4D2MOD_TRACE=1: also log non-redirected writes and gameinfo/steam.inf reads
bool g_test = false;    // env L4D2MOD_TEST=1 (launcher --test): test hook thread

bool ContainsI(const std::wstring& s, const wchar_t* needle) {
    size_t n = wcslen(needle);
    for (size_t i = 0; i + n <= s.size(); ++i)
        if (CompareStringOrdinal(s.c_str() + i, (int)n, needle, (int)n, TRUE) == CSTR_EQUAL) return true;
    return false;
}

bool FullPath(const wchar_t* in, std::wstring& out) {
    if (!in || !*in) return false;
    if (in[0] == L'\\' && in[1] == L'\\' && in[2] == L'.' && in[3] == L'\\') return false;  // devices
    const wchar_t* p = in;
    if (wcsncmp(p, L"\\\\?\\", 4) == 0) {
        if (_wcsnicmp(p + 4, L"UNC\\", 4) == 0) return false;
        if (!(iswalpha(p[4]) && p[5] == L':')) return false;   // \\?\hid#..., volumes, devices
        p += 4;
    }
    DWORD n = GetFullPathNameW(p, 0, nullptr, nullptr);
    if (!n) return false;
    std::wstring buf(n, L'\0');
    n = GetFullPathNameW(p, n, &buf[0], nullptr);
    if (!n || n >= buf.size()) return false;
    buf.resize(n);
    out.swap(buf);
    return true;
}

bool ToWide(LPCSTR s, std::wstring& w) {
    if (!s) return false;
    UINT cp = AreFileApisANSI() ? CP_ACP : CP_OEMCP;
    int n = MultiByteToWideChar(cp, 0, s, -1, nullptr, 0);
    if (n <= 0) return false;
    w.assign(n, L'\0');
    MultiByteToWideChar(cp, 0, s, -1, &w[0], n);
    w.resize(n - 1);
    return true;
}

std::string ToUtf8(const std::wstring& s) {
    int n = WideCharToMultiByte(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0, nullptr, nullptr);
    std::string u(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, s.data(), (int)s.size(), &u[0], n, nullptr, nullptr);
    return u;
}
std::wstring FromUtf8(const std::string& s) {
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), &w[0], n);
    return w;
}

bool Exists(const std::wstring& p, DWORD* attr = nullptr) {
    DWORD a = o_GetFileAttributesW(p.c_str());
    if (attr) *attr = a;
    return a != INVALID_FILE_ATTRIBUTES;
}

void EnsureDirs(const std::wstring& dir) {
    if (dir.empty() || Exists(dir)) return;
    size_t cut = dir.find_last_of(L'\\');
    if (cut != std::wstring::npos && cut > 2) EnsureDirs(dir.substr(0, cut));
    o_CreateDirectoryW(dir.c_str(), nullptr);
}
void EnsureParent(const std::wstring& file) {
    size_t cut = file.find_last_of(L'\\');
    if (cut != std::wstring::npos) EnsureDirs(file.substr(0, cut));
}

// ---------------------------------------------------------------- log
void Log(const wchar_t* fmt, ...) {
    if (g_log == INVALID_HANDLE_VALUE) return;
    if (InterlockedIncrement(&g_logLines) > kMaxLogLines) return;
    wchar_t buf[2048];
    va_list ap; va_start(ap, fmt);
    _vsnwprintf_s(buf, _TRUNCATE, fmt, ap);
    va_end(ap);
    char out[6144];
    int n = WideCharToMultiByte(CP_UTF8, 0, buf, -1, out, sizeof(out) - 2, nullptr, nullptr);
    if (n <= 0) return;
    n -= 1; out[n++] = '\r'; out[n++] = '\n';
    DWORD w;
    EnterCriticalSection(&g_logLock);
    WriteFile(g_log, out, n, &w, nullptr);
    LeaveCriticalSection(&g_logLock);
}

// Redirect lines are logged once per (function, path): the engine re-reads the same cfg files often.
void LogOnce(const wchar_t* fn, const std::wstring& from, const std::wstring& to) {
    static std::unordered_set<std::wstring> seen;
    std::wstring key = std::wstring(fn) + L"|" + from;
    EnterCriticalSection(&g_logLock);
    bool fresh = seen.size() < 20000 && seen.insert(key).second;
    LeaveCriticalSection(&g_logLock);
    if (fresh) Log(L"%s %s -> %s", fn, from.c_str(), to.c_str());
}

// ---------------------------------------------------------------- mapping
enum Op {
    OpRead,           // open/stat for reading
    OpFind,           // FindFirstFile pattern
    OpWrite,          // create or overwrite
    OpWritePreserve,  // modify an existing file (append, truncate later, set attributes)
    OpCreateIfMissing,// OPEN_ALWAYS without write access
    OpDelete,         // delete / remove / move source
};

std::wstring Join(const std::wstring& base, const std::wstring& rest) {
    return rest.empty() ? base : base + L"\\" + rest;
}
std::wstring FileNameOf(const std::wstring& p) {
    size_t cut = p.find_last_of(L'\\');
    return cut == std::wstring::npos ? p : p.substr(cut + 1);
}

// Game-dir rules. Returns true and fills 'out' if 'rel' (relative to the game dir) moves.
bool MapGameRel(const std::wstring& rel, std::wstring& out) {
    size_t cut = rel.find(L'\\');
    std::wstring first = cut == std::wstring::npos ? rel : rel.substr(0, cut);
    std::wstring rest = cut == std::wstring::npos ? L"" : rel.substr(cut + 1);
    using l4d2mod::EqualsI;
    if (EqualsI(first, L"cfg"))         { out = Join(g.config + L"cfg", rest); return true; }
    if (EqualsI(first, L"screenshots")) { out = Join(g.saves + L"screenshots", rest); return true; }
    if (EqualsI(first, L"demos"))       { out = Join(g.saves + L"demos", rest); return true; }
    if (EqualsI(first, L"logs"))        { out = Join(g.logs + L"game", rest); return true; }
    if (rest.empty()) {
        if (EndsWithI(first, L".dem")) { out = g.saves + L"demos\\" + first; return true; }
        if (EndsWithI(first, L".log")) { out = g.logs + first; return true; }
    }
    return false;
}

// Core decision. Returns true if the call must use 'out' instead of the original path.
// Sets 'deny' if the call must fail with ERROR_ACCESS_DENIED.
bool MapPathImpl(const std::wstring& full, Op op, std::wstring& out, bool& deny) {
    deny = false;
    bool inGame = StartsWithI(full, g.gamedir);
    bool inSteam = !inGame && StartsWithI(full, g.steamdir);
    if (!inGame && !inSteam) {
        // GAME_ROOT is the parent of our game dir (cache\game\). The engine resolves some vanilla
        // files relative to it, e.g. the sv_consistency check of "left4dead2_dlc1/pak01_dir.vpk".
        // Reads/finds of files that do not exist there fall through to the Steam folder, read-only.
        if (op != OpRead && op != OpFind) return false;
        size_t cut = g.gamedir.find_last_of(L'\\', g.gamedir.size() - 2);
        if (cut == std::wstring::npos) return false;
        std::wstring root = g.gamedir.substr(0, cut + 1);
        if (!StartsWithI(full, root) || full.size() <= root.size()) return false;
        std::wstring rel = full.substr(root.size());
        std::wstring dst = g.steamdir + rel;
        if (op == OpRead) {
            if (Exists(full) || !(Exists(dst) || (VfsActive() && VfsExists(dst.c_str())))) return false;
        } else {
            size_t c2 = full.find_last_of(L'\\');
            if (c2 != std::wstring::npos && Exists(full.substr(0, c2))) return false;
            size_t c3 = dst.find_last_of(L'\\');
            if (c3 == std::wstring::npos) return false;
            std::wstring dd = dst.substr(0, c3);
            DWORD va = 0; uint64_t vsz = 0;
            bool vdir = VfsActive() && VfsGetAttributes(dd.c_str(), &va, &vsz) && (va & FILE_ATTRIBUTE_DIRECTORY);
            if (!Exists(dd) && !vdir) return false;
        }
        out = dst;
        return true;
    }
    std::wstring rel = full.substr(inGame ? g.gamedir.size() : g.steamdir.size());
    while (!rel.empty() && rel.back() == L'\\') rel.pop_back();
    if (rel.empty()) return false;

    if (EndsWithI(rel, L".mdmp")) { out = g.logs + L"crashdumps\\" + FileNameOf(rel); return true; }

    if (inGame) {
        std::wstring target;
        if (!MapGameRel(rel, target)) return false;
        // Read fallback: files the launcher/overlay build put in the game dir (e.g.
        // cfg\mod_display_defaults.cfg) stay visible until a state copy exists.
        if (op == OpRead) {
            if (!Exists(target) && Exists(full)) return false;
        } else if (op == OpFind) {
            size_t cut = target.find_last_of(L'\\');
            if (cut != std::wstring::npos && !Exists(target.substr(0, cut))) return false;
        } else if (op == OpWritePreserve || op == OpCreateIfMissing) {
            DWORD a;
            if (!Exists(target) && Exists(full, &a) && !(a & FILE_ATTRIBUTE_DIRECTORY)) {
                EnsureParent(target);
                o_CopyFileW(full.c_str(), target.c_str(), TRUE);
            }
        }
        out = target;
        return true;
    }

    // The engine's "Steam config directory" is <install>\left4dead2.exe\platform\config (a path
    // that never exists in the Steam folder). It holds user settings: serverbrowser.vdf (favourite
    // and recent servers, filters) and ingamedialogconfig.vdf. They belong in config\, not cache\.
    static const std::wstring kSteamCfg = L"left4dead2.exe\\platform\\config";
    if (StartsWithI(rel, kSteamCfg) && (rel.size() == kSteamCfg.size() || rel[kSteamCfg.size()] == L'\\')) {
        std::wstring tail = rel.substr(kSteamCfg.size());
        std::wstring target = g.config + L"platform" + tail;
        if (op != OpDelete && op != OpFind && !tail.empty() && !Exists(target)) {
            std::wstring old = g.overlay + rel;   // earlier builds kept it in the overlay
            DWORD a = 0;
            if (Exists(old, &a) && !(a & FILE_ATTRIBUTE_DIRECTORY)) { EnsureParent(target); o_CopyFileW(old.c_str(), target.c_str(), TRUE); }
        }
        out = target;
        return true;
    }

    // Inside the Steam folder: copy-on-write overlay, never touch the real files.
    std::wstring ov = g.overlay + rel;
    DWORD ovAttr = 0, realAttr = 0;
    bool ovExists = Exists(ov, &ovAttr);
    switch (op) {
    case OpRead:
        if (!ovExists) return false;
        if ((ovAttr & FILE_ATTRIBUTE_DIRECTORY) && Exists(full)) return false;  // real dir wins
        out = ov; return true;
    case OpFind: {
        std::wstring realDir = full.substr(0, full.find_last_of(L'\\'));
        std::wstring ovDir = ov.substr(0, ov.find_last_of(L'\\'));
        if (Exists(realDir) || !Exists(ovDir)) return false;
        out = ov; return true;
    }
    case OpCreateIfMissing:
        if (!ovExists && (Exists(full) || VfsExists(full.c_str()))) return false;  // plain read of an existing file
        // fall through
    case OpWritePreserve:
        if (!ovExists) {
            if (Exists(full, &realAttr) && !(realAttr & FILE_ATTRIBUTE_DIRECTORY)) {
                EnsureParent(ov);
                o_CopyFileW(full.c_str(), ov.c_str(), TRUE);
                o_SetFileAttributesW(ov.c_str(), FILE_ATTRIBUTE_NORMAL);
            } else if (!Exists(full)) {
                // A vanilla file of the VFS archive: materialise it into the overlay before the game edits it.
                DWORD va = 0; uint64_t vs = 0;
                if (VfsGetAttributes(full.c_str(), &va, &vs) && !(va & FILE_ATTRIBUTE_DIRECTORY)) {
                    VfsMaterialize(full.c_str(), ov);
                    o_SetFileAttributesW(ov.c_str(), FILE_ATTRIBUTE_NORMAL);
                }
            }
        }
        out = ov; return true;
    case OpWrite:
        out = ov; return true;
    case OpDelete:
        if (ovExists) { out = ov; return true; }
        if (Exists(full) || VfsExists(full.c_str())) { deny = true; }
        return false;
    }
    return false;
}

// No C++ exception may escape a file API hook into the game or the Windows loader.
bool MapPath(const std::wstring& full, Op op, std::wstring& out, bool& deny) {
    try {
        return MapPathImpl(full, op, out, deny);
    } catch (const std::exception& e) {
        Log(L"MapPath exception (%S) op=%d path=%s", e.what(), (int)op, full.c_str());
        deny = false;
        return false;
    } catch (...) {
        Log(L"MapPath unknown exception op=%d path=%s", (int)op, full.c_str());
        deny = false;
        return false;
    }
}

// Resolve a wide path; logs every redirect/deny. 'fn' is the API name for the log.
bool Resolve(const wchar_t* path, Op op, std::wstring& out, bool& deny, const wchar_t* fn) {
    deny = false;
    if (!g_active || !path) return false;
    DWORD savedErr = GetLastError();
    std::wstring full;
    bool r = FullPath(path, full) && MapPath(full, op, out, deny);
    if (r) {
        if (op != OpRead && op != OpFind) EnsureParent(out);
        LogOnce(fn, full, out);
    } else if (g_trace && !full.empty() && !deny &&
               (op != OpRead && op != OpFind || ContainsI(full, L"gameinfo") || ContainsI(full, L"steam.inf"))) {
        Log(L"trace %s op=%d %s", fn, (int)op, full.c_str());
    } else if (deny) {
        Log(L"%s DENIED (Steam folder is read-only) %s", fn, full.c_str());
    }
    SetLastError(savedErr);
    return r;
}
bool ResolveA(LPCSTR path, Op op, std::wstring& out, bool& deny, const wchar_t* fn) {
    deny = false;
    std::wstring w;
    if (!g_active || !path || !ToWide(path, w)) return false;
    return Resolve(w.c_str(), op, out, deny, fn);
}

const DWORD kWriteMask = GENERIC_WRITE | GENERIC_ALL | FILE_WRITE_DATA | FILE_APPEND_DATA |
                         FILE_WRITE_EA | FILE_WRITE_ATTRIBUTES | DELETE | WRITE_DAC | WRITE_OWNER;

Op CreateOp(DWORD access, DWORD disp, DWORD flags) {
    bool write = (access & kWriteMask) || (flags & FILE_FLAG_DELETE_ON_CLOSE);
    switch (disp) {
    case CREATE_ALWAYS: case CREATE_NEW: return OpWrite;
    case TRUNCATE_EXISTING: return OpWritePreserve;
    case OPEN_ALWAYS: return write ? OpWritePreserve : OpCreateIfMissing;
    default: return write ? OpWritePreserve : OpRead;
    }
}

void FindDataWtoA(const WIN32_FIND_DATAW& w, WIN32_FIND_DATAA* a) {
    a->dwFileAttributes = w.dwFileAttributes;
    a->ftCreationTime = w.ftCreationTime;
    a->ftLastAccessTime = w.ftLastAccessTime;
    a->ftLastWriteTime = w.ftLastWriteTime;
    a->nFileSizeHigh = w.nFileSizeHigh;
    a->nFileSizeLow = w.nFileSizeLow;
    a->dwReserved0 = w.dwReserved0;
    a->dwReserved1 = w.dwReserved1;
    UINT cp = AreFileApisANSI() ? CP_ACP : CP_OEMCP;
    WideCharToMultiByte(cp, 0, w.cFileName, -1, a->cFileName, MAX_PATH, nullptr, nullptr);
    WideCharToMultiByte(cp, 0, w.cAlternateFileName, -1, a->cAlternateFileName, 14, nullptr, nullptr);
}

#define DENY_RET(val) do { SetLastError(ERROR_ACCESS_DENIED); return (val); } while (0)

// ---------------------------------------------------------------- hooks
HANDLE WINAPI H_CreateFileW(LPCWSTR n, DWORD a, DWORD s, LPSECURITY_ATTRIBUTES sa, DWORD d, DWORD f, HANDLE t) {
    std::wstring out; bool deny;
    if (Resolve(n, CreateOp(a, d, f), out, deny, L"CreateFileW")) {
        // The target may be a virtual file (e.g. a GAME_ROOT fall-through to a vanilla file of the VFS).
        if (VfsActive()) {
            HANDLE vh = nullptr;
            if (VfsTryOpen(out.c_str(), a, d, f, &vh)) return vh;
        }
        return o_CreateFileW(out.c_str(), a, s, sa, d, f, t);
    }
    if (deny) DENY_RET(INVALID_HANDLE_VALUE);
    if (VfsActive()) {
        bool write = (a & kWriteMask) || (f & FILE_FLAG_DELETE_ON_CLOSE) || d == CREATE_ALWAYS || d == CREATE_NEW || d == TRUNCATE_EXISTING;
        if (!write) {
            HANDLE vh = nullptr;
            if (VfsTryOpen(n, a, d, f, &vh)) return vh;
        }
    }
    return o_CreateFileW(n, a, s, sa, d, f, t);
}
HANDLE WINAPI H_CreateFileA(LPCSTR n, DWORD a, DWORD s, LPSECURITY_ATTRIBUTES sa, DWORD d, DWORD f, HANDLE t) {
    std::wstring out; bool deny;
    if (ResolveA(n, CreateOp(a, d, f), out, deny, L"CreateFileA")) {
        if (VfsActive()) {
            HANDLE vh = nullptr;
            if (VfsTryOpen(out.c_str(), a, d, f, &vh)) return vh;
        }
        return o_CreateFileW(out.c_str(), a, s, sa, d, f, t);
    }
    if (deny) DENY_RET(INVALID_HANDLE_VALUE);
    if (VfsActive()) {
        bool write = (a & kWriteMask) || (f & FILE_FLAG_DELETE_ON_CLOSE) || d == CREATE_ALWAYS || d == CREATE_NEW || d == TRUNCATE_EXISTING;
        std::wstring w;
        if (!write && ToWide(n, w)) {
            HANDLE vh = nullptr;
            if (VfsTryOpen(w.c_str(), a, d, f, &vh)) return vh;
        }
    }
    return o_CreateFileA(n, a, s, sa, d, f, t);
}
BOOL WINAPI H_CreateDirectoryW(LPCWSTR n, LPSECURITY_ATTRIBUTES sa) {
    std::wstring out; bool deny;
    if (Resolve(n, OpWrite, out, deny, L"CreateDirectoryW")) return o_CreateDirectoryW(out.c_str(), sa);
    return o_CreateDirectoryW(n, sa);
}
BOOL WINAPI H_CreateDirectoryA(LPCSTR n, LPSECURITY_ATTRIBUTES sa) {
    std::wstring out; bool deny;
    if (ResolveA(n, OpWrite, out, deny, L"CreateDirectoryA")) return o_CreateDirectoryW(out.c_str(), sa);
    return o_CreateDirectoryA(n, sa);
}
DWORD WINAPI H_GetFileAttributesW(LPCWSTR n) {
    std::wstring out; bool deny;
    if (Resolve(n, OpRead, out, deny, L"GetFileAttributesW")) {
        DWORD a = o_GetFileAttributesW(out.c_str());
        if (a == INVALID_FILE_ATTRIBUTES && VfsActive()) {
            DWORD va = 0; uint64_t sz = 0;
            if (VfsGetAttributes(out.c_str(), &va, &sz)) return va;
        }
        return a;
    }
    DWORD a = o_GetFileAttributesW(n);
    if (a == INVALID_FILE_ATTRIBUTES && VfsActive()) {
        DWORD va = 0; uint64_t sz = 0;
        if (VfsGetAttributes(n, &va, &sz)) return va;
    }
    return a;
}
DWORD WINAPI H_GetFileAttributesA(LPCSTR n) {
    std::wstring out; bool deny;
    if (ResolveA(n, OpRead, out, deny, L"GetFileAttributesA")) {
        DWORD a = o_GetFileAttributesW(out.c_str());
        if (a == INVALID_FILE_ATTRIBUTES && VfsActive()) {
            DWORD va = 0; uint64_t sz = 0;
            if (VfsGetAttributes(out.c_str(), &va, &sz)) return va;
        }
        return a;
    }
    DWORD a = o_GetFileAttributesA(n);
    if (a == INVALID_FILE_ATTRIBUTES && VfsActive()) {
        std::wstring w;
        if (ToWide(n, w)) {
            DWORD va = 0; uint64_t sz = 0;
            if (VfsGetAttributes(w.c_str(), &va, &sz)) return va;
        }
    }
    return a;
}
BOOL WINAPI H_GetFileAttributesExW(LPCWSTR n, GET_FILEEX_INFO_LEVELS l, LPVOID i) {
    std::wstring out; bool deny;
    if (Resolve(n, OpRead, out, deny, L"GetFileAttributesExW")) {
        BOOL ok = o_GetFileAttributesExW(out.c_str(), l, i);
        if (!ok && VfsActive() && l == GetFileExInfoStandard) {
            DWORD va = 0; uint64_t sz = 0;
            if (VfsGetAttributes(out.c_str(), &va, &sz)) {
                auto* dt = (WIN32_FILE_ATTRIBUTE_DATA*)i;
                memset(dt, 0, sizeof *dt);
                dt->dwFileAttributes = va;
                dt->nFileSizeHigh = (DWORD)(sz >> 32);
                dt->nFileSizeLow = (DWORD)sz;
                return TRUE;
            }
        }
        return ok;
    }
    BOOL ok = o_GetFileAttributesExW(n, l, i);
    if (!ok && VfsActive() && l == GetFileExInfoStandard) {
        DWORD va = 0; uint64_t sz = 0;
        if (VfsGetAttributes(n, &va, &sz)) {
            auto* dt = (WIN32_FILE_ATTRIBUTE_DATA*)i;
            memset(dt, 0, sizeof *dt);
            dt->dwFileAttributes = va;
            dt->nFileSizeHigh = (DWORD)(sz >> 32);
            dt->nFileSizeLow = (DWORD)sz;
            return TRUE;
        }
    }
    return ok;
}
BOOL WINAPI H_GetFileAttributesExA(LPCSTR n, GET_FILEEX_INFO_LEVELS l, LPVOID i) {
    std::wstring out; bool deny;
    if (ResolveA(n, OpRead, out, deny, L"GetFileAttributesExA")) {
        BOOL ok = o_GetFileAttributesExW(out.c_str(), l, i);
        if (!ok && VfsActive() && l == GetFileExInfoStandard) {
            DWORD va = 0; uint64_t sz = 0;
            if (VfsGetAttributes(out.c_str(), &va, &sz)) {
                auto* dt = (WIN32_FILE_ATTRIBUTE_DATA*)i;
                memset(dt, 0, sizeof *dt);
                dt->dwFileAttributes = va;
                dt->nFileSizeHigh = (DWORD)(sz >> 32);
                dt->nFileSizeLow = (DWORD)sz;
                return TRUE;
            }
        }
        return ok;
    }
    BOOL ok = o_GetFileAttributesExA(n, l, i);
    if (!ok && VfsActive() && l == GetFileExInfoStandard) {
        std::wstring w;
        if (ToWide(n, w)) {
            DWORD va = 0; uint64_t sz = 0;
            if (VfsGetAttributes(w.c_str(), &va, &sz)) {
                auto* dt = (WIN32_FILE_ATTRIBUTE_DATA*)i;
                memset(dt, 0, sizeof *dt);
                dt->dwFileAttributes = va;
                dt->nFileSizeHigh = (DWORD)(sz >> 32);
                dt->nFileSizeLow = (DWORD)sz;
                return TRUE;
            }
        }
    }
    return ok;
}
BOOL WINAPI H_SetFileAttributesW(LPCWSTR n, DWORD a) {
    std::wstring out; bool deny;
    if (Resolve(n, OpWritePreserve, out, deny, L"SetFileAttributesW")) return o_SetFileAttributesW(out.c_str(), a);
    return o_SetFileAttributesW(n, a);
}
BOOL WINAPI H_SetFileAttributesA(LPCSTR n, DWORD a) {
    std::wstring out; bool deny;
    if (ResolveA(n, OpWritePreserve, out, deny, L"SetFileAttributesA")) return o_SetFileAttributesW(out.c_str(), a);
    return o_SetFileAttributesA(n, a);
}
HANDLE WINAPI H_FindFirstFileW(LPCWSTR n, LPWIN32_FIND_DATAW d) {
    std::wstring out; bool deny;
    // A find in the game root (temp loader dir) sees virtual archive entries, the extracted loader
    // files and the overlay merged; the VFS layer handles that before any path mapping.
    if (VfsActive()) {
        HANDLE vh = nullptr;
        if (VfsFindFirst(n, d, &vh)) return vh;
    }
    if (Resolve(n, OpFind, out, deny, L"FindFirstFileW")) {
        if (VfsActive()) { HANDLE vh = nullptr; if (VfsFindFirst(out.c_str(), d, &vh)) return vh; }
        return o_FindFirstFileW(out.c_str(), d);
    }
    return o_FindFirstFileW(n, d);
}
HANDLE WINAPI H_FindFirstFileA(LPCSTR n, LPWIN32_FIND_DATAA d) {
    std::wstring out; bool deny;
    if (VfsActive()) {
        std::wstring w;
        if (ToWide(n, w)) {
            WIN32_FIND_DATAW wd{};
            HANDLE vh = nullptr;
            if (VfsFindFirst(w.c_str(), &wd, &vh)) { FindDataWtoA(wd, d); return vh; }
        }
    }
    if (ResolveA(n, OpFind, out, deny, L"FindFirstFileA")) {
        WIN32_FIND_DATAW wd;
        HANDLE h = INVALID_HANDLE_VALUE;
        if (VfsActive() && VfsFindFirst(out.c_str(), &wd, &h)) { FindDataWtoA(wd, d); return h; }
        h = o_FindFirstFileW(out.c_str(), &wd);
        if (h != INVALID_HANDLE_VALUE) FindDataWtoA(wd, d);
        return h;   // FindNextFileA works on any find handle
    }
    return o_FindFirstFileA(n, d);
}
HANDLE WINAPI H_FindFirstFileExW(LPCWSTR n, FINDEX_INFO_LEVELS l, LPVOID d, FINDEX_SEARCH_OPS so, LPVOID sf, DWORD fl) {
    std::wstring out; bool deny;
    if (VfsActive()) {
        WIN32_FIND_DATAW wd{};
        HANDLE vh = nullptr;
        if (VfsFindFirst(n, &wd, &vh)) {
            if (l == FindExInfoStandard) {
                auto* fd = (WIN32_FIND_DATAW*)d;
                *fd = wd;
            } else if (l == FindExInfoBasic) {
                auto* fd = (WIN32_FIND_DATAW*)d;
                *fd = wd;
                fd->cAlternateFileName[0] = 0;
            }
            return vh;
        }
    }
    if (Resolve(n, OpFind, out, deny, L"FindFirstFileExW")) {
        if (VfsActive()) {
            WIN32_FIND_DATAW wd{};
            HANDLE vh = nullptr;
            if (VfsFindFirst(out.c_str(), &wd, &vh)) {
                auto* fd = (WIN32_FIND_DATAW*)d;
                *fd = wd;
                if (l == FindExInfoBasic) fd->cAlternateFileName[0] = 0;
                return vh;
            }
        }
        return o_FindFirstFileExW(out.c_str(), l, d, so, sf, fl);
    }
    return o_FindFirstFileExW(n, l, d, so, sf, fl);
}
HANDLE WINAPI H_FindFirstFileExA(LPCSTR n, FINDEX_INFO_LEVELS l, LPVOID d, FINDEX_SEARCH_OPS so, LPVOID sf, DWORD fl) {
    std::wstring out; bool deny;
    if (VfsActive()) {
        std::wstring w;
        if (ToWide(n, w)) {
            WIN32_FIND_DATAW wd{};
            HANDLE vh = nullptr;
            if (VfsFindFirst(w.c_str(), &wd, &vh)) { FindDataWtoA(wd, (WIN32_FIND_DATAA*)d); return vh; }
        }
    }
    if (ResolveA(n, OpFind, out, deny, L"FindFirstFileExA")) {
        if (VfsActive()) {
            WIN32_FIND_DATAW wd{};
            HANDLE vh = nullptr;
            if (VfsFindFirst(out.c_str(), &wd, &vh)) { FindDataWtoA(wd, (WIN32_FIND_DATAA*)d); return vh; }
        }
        WIN32_FIND_DATAW wd;
        HANDLE h = o_FindFirstFileExW(out.c_str(), l, &wd, so, sf, fl);
        if (h != INVALID_HANDLE_VALUE) FindDataWtoA(wd, (WIN32_FIND_DATAA*)d);
        return h;
    }
    return o_FindFirstFileExA(n, l, d, so, sf, fl);
}
BOOL WINAPI H_FindNextFileW(HANDLE h, LPWIN32_FIND_DATAW d) {
    if (VfsIsFindHandle(h)) return VfsFindNext(h, d) ? TRUE : FALSE;
    return o_FindNextFileW(h, d);
}
BOOL WINAPI H_FindNextFileA(HANDLE h, LPWIN32_FIND_DATAA d) {
    if (VfsIsFindHandle(h)) {
        WIN32_FIND_DATAW wd{};
        if (!VfsFindNext(h, &wd)) return FALSE;
        FindDataWtoA(wd, d);
        return TRUE;
    }
    return o_FindNextFileA(h, d);
}
BOOL WINAPI H_FindClose(HANDLE h) {
    if (VfsFindClose(h)) return TRUE;
    return o_FindClose(h);
}
BOOL WINAPI H_DeleteFileW(LPCWSTR n) {
    std::wstring out; bool deny;
    if (Resolve(n, OpDelete, out, deny, L"DeleteFileW")) return o_DeleteFileW(out.c_str());
    if (deny) DENY_RET(FALSE);
    return o_DeleteFileW(n);
}
BOOL WINAPI H_DeleteFileA(LPCSTR n) {
    std::wstring out; bool deny;
    if (ResolveA(n, OpDelete, out, deny, L"DeleteFileA")) return o_DeleteFileW(out.c_str());
    if (deny) DENY_RET(FALSE);
    return o_DeleteFileA(n);
}
BOOL WINAPI H_RemoveDirectoryW(LPCWSTR n) {
    std::wstring out; bool deny;
    if (Resolve(n, OpDelete, out, deny, L"RemoveDirectoryW")) return o_RemoveDirectoryW(out.c_str());
    if (deny) DENY_RET(FALSE);
    return o_RemoveDirectoryW(n);
}
BOOL WINAPI H_RemoveDirectoryA(LPCSTR n) {
    std::wstring out; bool deny;
    if (ResolveA(n, OpDelete, out, deny, L"RemoveDirectoryA")) return o_RemoveDirectoryW(out.c_str());
    if (deny) DENY_RET(FALSE);
    return o_RemoveDirectoryA(n);
}

// Two-path calls: map both sides; if either changes, call the W original with both.
template <class F>
BOOL TwoPathsW(LPCWSTR src, LPCWSTR dst, Op srcOp, const wchar_t* fn, F call) {
    std::wstring s, d; bool ds = false, dd = false;
    bool ms = Resolve(src, srcOp, s, ds, fn);
    bool md = Resolve(dst, OpWrite, d, dd, fn);
    if (ds) DENY_RET(FALSE);
    if (!ms && !md) return call(src, dst);
    return call(ms ? s.c_str() : src, md ? d.c_str() : dst);
}
template <class FA, class FW>
BOOL TwoPathsA(LPCSTR src, LPCSTR dst, Op srcOp, const wchar_t* fn, FA callA, FW callW) {
    std::wstring ws, wd;
    if (!g_active || !ToWide(src, ws) || !ToWide(dst, wd)) return callA(src, dst);
    std::wstring s, d; bool ds = false, dd = false;
    bool ms = Resolve(ws.c_str(), srcOp, s, ds, fn);
    bool md = Resolve(wd.c_str(), OpWrite, d, dd, fn);
    if (ds) DENY_RET(FALSE);
    if (!ms && !md) return callA(src, dst);
    return callW(ms ? s.c_str() : ws.c_str(), md ? d.c_str() : wd.c_str());
}

BOOL WINAPI H_MoveFileW(LPCWSTR a, LPCWSTR b) {
    return TwoPathsW(a, b, OpDelete, L"MoveFileW", [](LPCWSTR x, LPCWSTR y) { return o_MoveFileW(x, y); });
}
BOOL WINAPI H_MoveFileA(LPCSTR a, LPCSTR b) {
    return TwoPathsA(a, b, OpDelete, L"MoveFileA",
        [](LPCSTR x, LPCSTR y) { return o_MoveFileA(x, y); },
        [](LPCWSTR x, LPCWSTR y) { return o_MoveFileW(x, y); });
}
BOOL WINAPI H_MoveFileExW(LPCWSTR a, LPCWSTR b, DWORD f) {
    if (!b) {  // delete-on-reboot
        std::wstring out; bool deny;
        if (Resolve(a, OpDelete, out, deny, L"MoveFileExW")) return o_MoveFileExW(out.c_str(), nullptr, f);
        if (deny) DENY_RET(FALSE);
        return o_MoveFileExW(a, b, f);
    }
    return TwoPathsW(a, b, OpDelete, L"MoveFileExW", [f](LPCWSTR x, LPCWSTR y) { return o_MoveFileExW(x, y, f); });
}
BOOL WINAPI H_MoveFileExA(LPCSTR a, LPCSTR b, DWORD f) {
    if (!b) {
        std::wstring out; bool deny;
        if (ResolveA(a, OpDelete, out, deny, L"MoveFileExA")) return o_MoveFileExW(out.c_str(), nullptr, f);
        if (deny) DENY_RET(FALSE);
        return o_MoveFileExA(a, b, f);
    }
    return TwoPathsA(a, b, OpDelete, L"MoveFileExA",
        [f](LPCSTR x, LPCSTR y) { return o_MoveFileExA(x, y, f); },
        [f](LPCWSTR x, LPCWSTR y) { return o_MoveFileExW(x, y, f); });
}
BOOL WINAPI H_CopyFileW(LPCWSTR a, LPCWSTR b, BOOL fail) {
    return TwoPathsW(a, b, OpRead, L"CopyFileW", [fail](LPCWSTR x, LPCWSTR y) { return o_CopyFileW(x, y, fail); });
}
BOOL WINAPI H_CopyFileA(LPCSTR a, LPCSTR b, BOOL fail) {
    return TwoPathsA(a, b, OpRead, L"CopyFileA",
        [fail](LPCSTR x, LPCSTR y) { return o_CopyFileA(x, y, fail); },
        [fail](LPCWSTR x, LPCWSTR y) { return o_CopyFileW(x, y, fail); });
}

// ---- VFS on virtual handles: every operation on a handle served from the archive is answered
// from the .bin files; the handle itself is a real disk handle so CRT/engine checks accept it.
BOOL WINAPI H_CloseHandle(HANDLE h) {
    if (VfsIsHandle(h) && VfsClose(h)) return TRUE;
    if (VfsIsFindHandle(h) && VfsFindClose(h)) return TRUE;
    if (VfsIsMapHandle(h) && VfsClose(h)) return TRUE;
    return o_CloseHandle(h);
}
BOOL WINAPI H_ReadFile(HANDLE h, LPVOID buf, DWORD n, LPDWORD got, LPOVERLAPPED ov) {
    if (VfsIsHandle(h)) {
        DWORD g = 0;
        BOOL ok;
        if (ov) {
            // Positional read: the engine reads VPK archives with an OVERLAPPED offset. Serve it at
            // that offset without moving the file pointer (the handle is synchronous, like the API
            // allows for a handle opened without FILE_FLAG_OVERLAPPED).
            uint64_t off = ((uint64_t)(DWORD)ov->OffsetHigh << 32) | (DWORD)ov->Offset;
            ok = VfsReadAt(h, off, buf, n, &g) ? TRUE : FALSE;
            if (ok) {
                ov->Internal = 0;
                ov->InternalHigh = g;
                if (ov->hEvent) SetEvent(ov->hEvent);   // engine may wait on the event (overlapped I/O style)
            }
        } else {
            ok = VfsRead(h, buf, n, &g) ? TRUE : FALSE;
        }
        if (got) *got = g;
        return ok;
    }
    return o_ReadFile(h, buf, n, got, ov);
}
BOOL WINAPI H_GetOverlappedResult(HANDLE h, LPOVERLAPPED ov, LPDWORD got, BOOL wait) {
    if (VfsIsHandle(h)) {
        // Our ReadFile completes immediately and fills ov->InternalHigh with the byte count.
        if (!ov || !got) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
        *got = (DWORD)ov->InternalHigh;
        return TRUE;
    }
    return o_GetOverlappedResult(h, ov, got, wait);
}
DWORD WINAPI H_SetFilePointer(HANDLE h, LONG dist, PLONG high, DWORD method) {
    if (VfsIsHandle(h)) {
        int64_t d = (int64_t)dist;
        if (high) d |= ((int64_t)*high << 32);
        int64_t np = 0;
        if (!VfsSeek(h, d, method, &np)) return INVALID_SET_FILE_POINTER;
        if (high) *high = (LONG)((uint64_t)np >> 32);
        return (DWORD)((uint64_t)np & 0xFFFFFFFFu);
    }
    return o_SetFilePointer(h, dist, high, method);
}
BOOL WINAPI H_SetFilePointerEx(HANDLE h, LARGE_INTEGER dist, PLARGE_INTEGER newPos, DWORD method) {
    if (VfsIsHandle(h)) {
        int64_t np = 0;
        if (!VfsSeek(h, dist.QuadPart, method, &np)) return FALSE;
        if (newPos) newPos->QuadPart = np;
        return TRUE;
    }
    return o_SetFilePointerEx(h, dist, newPos, method);
}
DWORD WINAPI H_GetFileSize(HANDLE h, LPDWORD high) {
    if (VfsIsHandle(h)) {
        uint64_t sz = 0;
        if (!VfsSize(h, &sz)) return INVALID_FILE_SIZE;
        if (high) *high = (DWORD)(sz >> 32);
        return (DWORD)(sz & 0xFFFFFFFFu);
    }
    return o_GetFileSize(h, high);
}
BOOL WINAPI H_GetFileSizeEx(HANDLE h, PLARGE_INTEGER sz) {
    if (VfsIsHandle(h)) {
        uint64_t s = 0;
        if (!VfsSize(h, &s)) return FALSE;
        sz->QuadPart = (LONGLONG)s;
        return TRUE;
    }
    return o_GetFileSizeEx(h, sz);
}
BOOL WINAPI H_GetFileInformationByHandle(HANDLE h, LPBY_HANDLE_FILE_INFORMATION info) {
    if (VfsIsHandle(h)) return VfsInfo(h, info) ? TRUE : FALSE;
    return o_GetFileInformationByHandle(h, info);
}
HANDLE WINAPI H_CreateFileMappingW(HANDLE h, LPSECURITY_ATTRIBUTES sa, DWORD prot, DWORD hi, DWORD lo, LPCWSTR name) {
    if (VfsIsHandle(h)) {
        HANDLE m = nullptr;
        if (VfsCreateMapping(h, &m)) return m;
        SetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return nullptr;
    }
    return o_CreateFileMappingW(h, sa, prot, hi, lo, name);
}
HANDLE WINAPI H_CreateFileMappingA(HANDLE h, LPSECURITY_ATTRIBUTES sa, DWORD prot, DWORD hi, DWORD lo, LPCSTR name) {
    if (VfsIsHandle(h)) {
        HANDLE m = nullptr;
        if (VfsCreateMapping(h, &m)) return m;
        SetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return nullptr;
    }
    return o_CreateFileMappingA(h, sa, prot, hi, lo, name);
}
LPVOID WINAPI H_MapViewOfFile(HANDLE hMap, DWORD access, DWORD hi, DWORD lo, SIZE_T bytes) {
    if (VfsIsMapHandle(hMap)) {
        uint64_t off = ((uint64_t)hi << 32) | lo;
        void* p = nullptr;
        if (VfsMapView(hMap, off, bytes, &p)) return p;
        SetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return nullptr;
    }
    return o_MapViewOfFile(hMap, access, hi, lo, bytes);
}
LPVOID WINAPI H_MapViewOfFileEx(HANDLE hMap, DWORD access, DWORD hi, DWORD lo, SIZE_T bytes, LPVOID base) {
    if (VfsIsMapHandle(hMap)) {
        uint64_t off = ((uint64_t)hi << 32) | lo;
        void* p = nullptr;
        if (VfsMapView(hMap, off, bytes, &p)) return p;
        SetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return nullptr;
    }
    return o_MapViewOfFileEx(hMap, access, hi, lo, bytes, base);
}
BOOL WINAPI H_UnmapViewOfFile(LPCVOID p) {
    if (VfsUnmapView(const_cast<void*>(p))) return TRUE;
    return o_UnmapViewOfFile(p);
}

void PatchAllModules();

// A re-spawned left4dead2.exe (engine restart) gets the same layer; if that fails it is stopped.
bool IsGameExe(const wchar_t* app, const wchar_t* cmd) {
    std::wstring s = app ? app : L"";
    if (s.empty() && cmd) { auto a = l4d2mod::SplitCommandLine(cmd); if (!a.empty()) s = a[0]; }
    return EndsWithI(s, L"left4dead2.exe") || EndsWithI(s, L"left4dead2");
}
bool InjectSelf(HANDLE proc) {
    wchar_t dll[MAX_PATH * 2];
    DWORD n = GetModuleFileNameW(g_self, dll, MAX_PATH * 2);
    if (!n) return false;
    size_t bytes = (n + 1) * sizeof(wchar_t);
    void* mem = VirtualAllocEx(proc, nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!mem) return false;
    bool ok = false;
    if (WriteProcessMemory(proc, mem, dll, bytes, nullptr)) {
        HANDLE t = CreateRemoteThread(proc, nullptr, 0, (LPTHREAD_START_ROUTINE)o_LoadLibraryW, mem, 0, nullptr);
        if (t) {
            DWORD code = 0;
            if (WaitForSingleObject(t, 30000) == WAIT_OBJECT_0 && GetExitCodeThread(t, &code)) ok = code != 0;
            CloseHandle(t);
        }
    }
    VirtualFreeEx(proc, mem, 0, MEM_RELEASE);
    return ok;
}
template <class F>
BOOL SpawnWithLayer(bool game, DWORD flags, LPPROCESS_INFORMATION pi, F create) {
    if (!game) return create(flags);
    if (!create(flags | CREATE_SUSPENDED)) return FALSE;
    if (!InjectSelf(pi->hProcess)) {
        Log(L"CreateProcess: layer injection into child pid %lu FAILED, child stopped", pi->dwProcessId);
        TerminateProcess(pi->hProcess, 1);
        CloseHandle(pi->hThread); CloseHandle(pi->hProcess);
        SetLastError(ERROR_ACCESS_DENIED);
        return FALSE;
    }
    Log(L"CreateProcess: layer injected into child pid %lu", pi->dwProcessId);
    if (!(flags & CREATE_SUSPENDED)) ResumeThread(pi->hThread);
    return TRUE;
}
BOOL WINAPI H_CreateProcessW(LPCWSTR app, LPWSTR cmd, LPSECURITY_ATTRIBUTES pa, LPSECURITY_ATTRIBUTES ta, BOOL inh,
                             DWORD flags, LPVOID env, LPCWSTR cwd, LPSTARTUPINFOW si, LPPROCESS_INFORMATION pi) {
    Log(L"CreateProcessW app=%s cmd=%s", app ? app : L"-", cmd ? cmd : L"-");
    return SpawnWithLayer(IsGameExe(app, cmd), flags, pi, [&](DWORD f) { return o_CreateProcessW(app, cmd, pa, ta, inh, f, env, cwd, si, pi); });
}
BOOL WINAPI H_CreateProcessA(LPCSTR app, LPSTR cmd, LPSECURITY_ATTRIBUTES pa, LPSECURITY_ATTRIBUTES ta, BOOL inh,
                             DWORD flags, LPVOID env, LPCSTR cwd, LPSTARTUPINFOA si, LPPROCESS_INFORMATION pi) {
    std::wstring wa, wc;
    if (app) ToWide(app, wa);
    if (cmd) ToWide(cmd, wc);
    Log(L"CreateProcessA app=%s cmd=%s", app ? wa.c_str() : L"-", cmd ? wc.c_str() : L"-");
    return SpawnWithLayer(IsGameExe(app ? wa.c_str() : nullptr, cmd ? wc.c_str() : nullptr), flags, pi,
                          [&](DWORD f) { return o_CreateProcessA(app, cmd, pa, ta, inh, f, env, cwd, si, pi); });
}

HMODULE WINAPI H_LoadLibraryA(LPCSTR n) { HMODULE h = o_LoadLibraryA(n); if (h) PatchAllModules(); return h; }
HMODULE WINAPI H_LoadLibraryW(LPCWSTR n) { HMODULE h = o_LoadLibraryW(n); if (h) PatchAllModules(); return h; }
HMODULE WINAPI H_LoadLibraryExA(LPCSTR n, HANDLE f, DWORD fl) { HMODULE h = o_LoadLibraryExA(n, f, fl); if (h) PatchAllModules(); return h; }
HMODULE WINAPI H_LoadLibraryExW(LPCWSTR n, HANDLE f, DWORD fl) { HMODULE h = o_LoadLibraryExW(n, f, fl); if (h) PatchAllModules(); return h; }
FARPROC WINAPI H_GetProcAddress(HMODULE m, LPCSTR name);

// ---------------------------------------------------------------- hook table
bool IsKernelImport(const char* dll);
#define ORIG_FN(fn) decltype(&::fn) o_##fn = nullptr;
#include "regvirt.inl"

struct Hook { const char* name; void* hook; void** orig; void* real[2]; const wchar_t* dll; };
#define H(fn) { #fn, (void*)&H_##fn, (void**)&o_##fn, { nullptr, nullptr }, L"kernel32.dll" }
#define HA(fn) { #fn, (void*)&H_##fn, (void**)&o_##fn, { nullptr, nullptr }, L"advapi32.dll" }
Hook g_hooks[] = {
    H(CreateFileA), H(CreateFileW), H(CreateDirectoryA), H(CreateDirectoryW),
    H(GetFileAttributesA), H(GetFileAttributesW), H(GetFileAttributesExA), H(GetFileAttributesExW),
    H(SetFileAttributesA), H(SetFileAttributesW),
    H(FindFirstFileA), H(FindFirstFileW), H(FindFirstFileExA), H(FindFirstFileExW),
    H(FindNextFileA), H(FindNextFileW), H(FindClose),
    H(ReadFile), H(GetOverlappedResult), H(SetFilePointer), H(SetFilePointerEx), H(GetFileSize), H(GetFileSizeEx),
    H(GetFileInformationByHandle), H(CloseHandle),
    H(CreateFileMappingA), H(CreateFileMappingW), H(MapViewOfFile), H(MapViewOfFileEx), H(UnmapViewOfFile),
    H(DeleteFileA), H(DeleteFileW), H(RemoveDirectoryA), H(RemoveDirectoryW),
    H(MoveFileA), H(MoveFileW), H(MoveFileExA), H(MoveFileExW), H(CopyFileA), H(CopyFileW),
    H(GetProcAddress), H(LoadLibraryA), H(LoadLibraryW), H(LoadLibraryExA), H(LoadLibraryExW),
    H(CreateProcessA), H(CreateProcessW),
    HA(RegOpenKeyExA), HA(RegOpenKeyExW), HA(RegCreateKeyExA), HA(RegCreateKeyExW),
    HA(RegOpenKeyA), HA(RegOpenKeyW), HA(RegCreateKeyA), HA(RegCreateKeyW),
    HA(RegQueryValueExA), HA(RegQueryValueExW), HA(RegSetValueExA), HA(RegSetValueExW),
    HA(RegDeleteValueA), HA(RegDeleteValueW), HA(RegDeleteKeyA), HA(RegDeleteKeyW), HA(RegCloseKey),
    HA(RegEnumValueA), HA(RegEnumValueW), HA(RegEnumKeyExA), HA(RegEnumKeyExW),
    HA(RegQueryInfoKeyA), HA(RegQueryInfoKeyW), HA(RegFlushKey),
};
#undef H
#undef HA
HMODULE g_adv = nullptr;

Hook* FindHookByName(const char* name) {
    for (auto& h : g_hooks) if (strcmp(h.name, name) == 0) return &h;
    return nullptr;
}
Hook* FindHookByAddr(void* p) {
    if (!p) return nullptr;
    for (auto& h : g_hooks) if (p == h.real[0] || p == h.real[1]) return &h;
    return nullptr;
}

FARPROC WINAPI H_GetProcAddress(HMODULE m, LPCSTR name) {
    FARPROC p = o_GetProcAddress(m, name);
    if (p && g_active && !IS_INTRESOURCE(name) && (m == g_k32 || m == g_kb || (m && m == g_adv))) {
        if (Hook* h = FindHookByName(name)) return (FARPROC)h->hook;
    }
    return p;
}

bool IsKernelImport(const char* dll) {
    return _stricmp(dll, "kernel32.dll") == 0 || _stricmp(dll, "kernelbase.dll") == 0 ||
           _stricmp(dll, "advapi32.dll") == 0 ||
           _strnicmp(dll, "api-ms-win-core-", 16) == 0;
}

// Diagnostics only: env L4D2MOD_DIAG_SKIP=a;b skips modules whose path contains a or b.
bool DiagSkip(HMODULE mod) {
    static std::wstring skip = [] { wchar_t b[512] = L""; GetEnvironmentVariableW(L"L4D2MOD_DIAG_SKIP", b, 512); return std::wstring(b); }();
    if (skip.empty()) return false;
    wchar_t p[MAX_PATH * 2] = L"";
    GetModuleFileNameW(mod, p, MAX_PATH * 2);
    for (size_t s = 0; s <= skip.size();) {
        size_t e = skip.find(L';', s); if (e == std::wstring::npos) e = skip.size();
        if (e > s && ContainsI(p, skip.substr(s, e - s).c_str())) return true;
        s = e + 1;
    }
    return false;
}

int PatchModule(HMODULE mod) {
    if (!mod || mod == g_self || mod == g_k32 || mod == g_kb || (g_adv && mod == g_adv) || mod == GetModuleHandleW(L"ntdll.dll")) return 0;
    if (DiagSkip(mod)) return 0;
    int patched = 0;
    __try {
        BYTE* base = (BYTE*)mod;
        auto dos = (IMAGE_DOS_HEADER*)base;
        if (dos->e_magic != IMAGE_DOS_SIGNATURE) return 0;
        auto nt = (IMAGE_NT_HEADERS*)(base + dos->e_lfanew);
        if (nt->Signature != IMAGE_NT_SIGNATURE) return 0;
        auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
        if (!dir.VirtualAddress || !dir.Size) return 0;
        for (auto imp = (IMAGE_IMPORT_DESCRIPTOR*)(base + dir.VirtualAddress); imp->Name; ++imp) {
            if (!IsKernelImport((const char*)(base + imp->Name))) continue;
            auto iat = (IMAGE_THUNK_DATA*)(base + imp->FirstThunk);
            auto names = imp->OriginalFirstThunk ? (IMAGE_THUNK_DATA*)(base + imp->OriginalFirstThunk) : nullptr;
            for (size_t i = 0; iat[i].u1.Function; ++i) {
                void* cur = (void*)(ULONG_PTR)iat[i].u1.Function;
                Hook* h = nullptr;
                if (names && !IMAGE_SNAP_BY_ORDINAL(names[i].u1.Ordinal)) {
                    auto ibn = (IMAGE_IMPORT_BY_NAME*)(base + names[i].u1.AddressOfData);
                    h = FindHookByName((const char*)ibn->Name);
                } else {
                    h = FindHookByAddr(cur);
                }
                if (!h || cur == h->hook) continue;
                DWORD old;
                if (VirtualProtect(&iat[i].u1.Function, sizeof(void*), PAGE_READWRITE, &old)) {
                    iat[i].u1.Function = (decltype(iat[i].u1.Function))(ULONG_PTR)h->hook;
                    VirtualProtect(&iat[i].u1.Function, sizeof(void*), old, &old);
                    ++patched;
                }
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return patched;
    }
    __try { PatchLauncherDll(mod); } __except (EXCEPTION_EXECUTE_HANDLER) {}
    return patched;
}

void PatchAllModules() {
    if (!g_active) return;
    EnterCriticalSection(&g_patchLock);
    HMODULE mods[1024]; DWORD needed = 0;
    if (K32EnumProcessModules(GetCurrentProcess(), mods, sizeof(mods), &needed)) {
        DWORD n = needed / sizeof(HMODULE);
        if (n > 1024) n = 1024;
        for (DWORD i = 0; i < n; ++i) {
            int c = PatchModule(mods[i]);
            if (c) {
                wchar_t name[MAX_PATH] = L"?";
                K32GetModuleBaseNameW(GetCurrentProcess(), mods[i], name, MAX_PATH);
                Log(L"hooked %d imports in %s", c, name);
            }
        }
    }
    LeaveCriticalSection(&g_patchLock);
}

// Catch modules loaded by code paths we do not see (e.g. system DLLs loading others).
typedef struct { ULONG Flags; const void* FullDllName; const void* BaseDllName; PVOID DllBase; ULONG SizeOfImage; } LDR_NOTIF_DATA;
typedef VOID(CALLBACK* LDR_NOTIF_FN)(ULONG, const LDR_NOTIF_DATA*, PVOID);
typedef LONG(NTAPI* LdrRegisterDllNotification_t)(ULONG, LDR_NOTIF_FN, PVOID, PVOID*);
VOID CALLBACK OnDllNotification(ULONG reason, const LDR_NOTIF_DATA* data, PVOID) {
    if (reason == 1 /*LOADED*/ && data && g_trace && data->FullDllName) {
        struct US { USHORT len, max; PWSTR buf; };
        auto s = (const US*)data->FullDllName;
        Log(L"trace dll loaded %.*s", (int)(s->len / 2), s->buf);
    }
    if (reason == 1 /*LOADED*/ && data && g_active) PatchModule((HMODULE)data->DllBase);
}

// ---------------------------------------------------------------- init
std::wstring EnvDir(const wchar_t* name) {
    wchar_t buf[2048];
    DWORD n = GetEnvironmentVariableW(name, buf, 2048);
    if (!n || n >= 2048) return L"";
    std::wstring full;
    if (!FullPath(buf, full)) return L"";
    if (full.back() != L'\\') full += L'\\';
    return full;
}

bool LoadConfig() {
    g.root = EnvDir(L4D2MOD_ENV_ROOT);
    g.gamedir = EnvDir(L4D2MOD_ENV_GAMEDIR);
    g.steamdir = EnvDir(L4D2MOD_ENV_STEAMDIR);
    if (g.root.empty() || g.gamedir.empty() || g.steamdir.empty()) return false;
    // Misconfiguration guard: state must never be inside the Steam folder.
    if (StartsWithI(g.root, g.steamdir) || StartsWithI(g.gamedir, g.steamdir)) return false;
    // The game root may lie inside the state folder only as the repack's unpacked vanilla part
    // (ROOT\cache\vanilla\<build>\); never in config\ saves\ logs\ or the -game dir.
    if (StartsWithI(g.steamdir, g.root) && !StartsWithI(g.steamdir, g.root + L"cache\\vanilla\\")) return false;
    if (StartsWithI(g.steamdir, g.gamedir)) return false;
    g.config = g.root + L"config\\";
    g.saves = g.root + L"saves\\";
    g.logs = g.root + L"logs\\";
    g.cache = g.root + L"cache\\";
    g.overlay = g.cache + L"steam-overlay\\";
    return true;
}

const char* g_resolveFail = nullptr;
bool ResolveOriginals() {
    g_k32 = GetModuleHandleW(L"kernel32.dll");
    g_kb = GetModuleHandleW(L"kernelbase.dll");
    if (!g_k32) return false;
    // advapi32 is not imported by this DLL and the game loads it later; load it now (KnownDLL)
    // so the registry hooks have their originals. It is never unloaded.
    g_adv = LoadLibraryW(L"advapi32.dll");
    o_GetModuleFileNameA = (decltype(o_GetModuleFileNameA))GetProcAddress(g_k32, "GetModuleFileNameA");
    for (auto& h : g_hooks) {
        HMODULE src = GetModuleHandleW(h.dll);
        if (!src) { g_resolveFail = h.name; return false; }
        void* p = (void*)GetProcAddress(src, h.name);
        if (!p) { g_resolveFail = h.name; return false; }
        *h.orig = p;
        h.real[0] = p;
        h.real[1] = g_kb ? (void*)GetProcAddress(g_kb, h.name) : nullptr;
    }
    return true;
}

// ---------------------------------------------------------------- test hook (launcher --test only)
// Never active without L4D2MOD_TEST=1, which only the launcher's --test sets. It posts window
// messages to the game's OWN main window (no SendInput, nothing goes to the desktop):
//   * auto: confirms the "-insecure" warning (VGUI dialog) by posting Enter once the
//     window has been up for L4D2MOD_TEST_OK_DELAY ms (default 25000), repeated a few times
//     until L4D2MOD_TEST_OK_UNTIL ms (default 0 = only once);
//   * control file <cache>\testhook.txt, one command per line, read as it grows:
//       key <VK hex|RETURN|ESCAPE|SPACE|TAB|UP|DOWN>   post WM_KEYDOWN/WM_KEYUP
//       click <x> <y>                                  post mouse move + left click (client coords)
//       close                                          post WM_CLOSE
struct FindWnd { DWORD pid; HWND best; LONG area; };
BOOL CALLBACK EnumMainWnd(HWND h, LPARAM lp) {
    auto* f = (FindWnd*)lp;
    DWORD pid = 0; GetWindowThreadProcessId(h, &pid);
    if (pid != f->pid || !IsWindowVisible(h) || GetWindow(h, GW_OWNER)) return TRUE;
    RECT r; GetClientRect(h, &r);
    LONG a = (r.right - r.left) * (r.bottom - r.top);
    if (a > f->area) { f->area = a; f->best = h; }
    return TRUE;
}
HWND MainWindow() { FindWnd f{ GetCurrentProcessId(), nullptr, 0 }; EnumWindows(EnumMainWnd, (LPARAM)&f); return f.best; }

UINT VkFromName(const std::wstring& s) {
    using l4d2mod::EqualsI;
    if (EqualsI(s, L"RETURN") || EqualsI(s, L"ENTER")) return VK_RETURN;
    if (EqualsI(s, L"ESCAPE") || EqualsI(s, L"ESC")) return VK_ESCAPE;
    if (EqualsI(s, L"SPACE")) return VK_SPACE;
    if (EqualsI(s, L"TAB")) return VK_TAB;
    if (EqualsI(s, L"UP")) return VK_UP;
    if (EqualsI(s, L"DOWN")) return VK_DOWN;
    return (UINT)wcstoul(s.c_str(), nullptr, 16);
}
void PostKey(HWND w, UINT vk) {
    UINT sc = MapVirtualKeyW(vk, MAPVK_VK_TO_VSC);
    PostMessageW(w, WM_KEYDOWN, vk, 1 | (sc << 16));
    Sleep(60);
    PostMessageW(w, WM_KEYUP, vk, 1 | (sc << 16) | (1u << 30) | (1u << 31));
}
DWORD EnvMs(const wchar_t* name, DWORD def) {
    wchar_t b[32]; DWORD n = GetEnvironmentVariableW(name, b, 32);
    return (n && n < 32) ? wcstoul(b, nullptr, 10) : def;
}
// SEH helpers (no C++ objects allowed in functions with __try).
DWORD CaptureThreadStack(HANDLE t, DWORD* eip, DWORD* vals, DWORD max) {
    DWORD n = 0;
    if (SuspendThread(t) == (DWORD)-1) return 0;
    CONTEXT c{}; c.ContextFlags = CONTEXT_CONTROL;
    if (GetThreadContext(t, &c)) {
        *eip = c.Eip;
        const DWORD* sp = (const DWORD*)(ULONG_PTR)c.Esp;
        __try { for (; n < max; ++n) vals[n] = sp[n]; } __except (EXCEPTION_EXECUTE_HANDLER) {}
    }
    ResumeThread(t);
    return n;
}
bool LooksLikeReturn(DWORD a) {
    const BYTE* p = (const BYTE*)(ULONG_PTR)a;
    __try { return p[-5] == 0xE8 || (p[-6] == 0xFF && p[-5] == 0x15) || (p[-2] == 0xFF && (p[-1] & 0xF8) == 0xD0) || (p[-3] == 0xFF && (p[-2] & 0x38) == 0x10); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

// Test only ("stack" in testhook.txt): where is the game's UI thread? Suspends it for a moment,
// records EIP and the return-address-like values on its stack (module+offset), resumes, logs.
// Nothing that can take a lock is called while the thread is suspended.
void LogUiThreadStack(HWND w) {
    struct Mod { BYTE* base; DWORD size; wchar_t name[64]; };
    std::vector<Mod> mods;
    HMODULE hm[1024]; DWORD needed = 0;
    if (K32EnumProcessModules(GetCurrentProcess(), hm, sizeof(hm), &needed)) {
        for (DWORD i = 0; i < needed / sizeof(HMODULE) && i < 1024; ++i) {
            MODULEINFO mi{}; Mod m{};
            if (!K32GetModuleInformation(GetCurrentProcess(), hm[i], &mi, sizeof(mi))) continue;
            m.base = (BYTE*)mi.lpBaseOfDll; m.size = mi.SizeOfImage;
            K32GetModuleBaseNameW(GetCurrentProcess(), hm[i], m.name, 64);
            mods.push_back(m);
        }
    }
    DWORD tid = GetWindowThreadProcessId(w, nullptr);
    HANDLE t = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT, FALSE, tid);
    if (!t) { Log(L"testhook: stack: OpenThread failed"); return; }
    static DWORD vals[4096];
    DWORD eip = 0, n = CaptureThreadStack(t, &eip, vals, 4096);
    CloseHandle(t);
    auto where = [&](DWORD a, wchar_t* out, size_t cap) -> bool {
        for (auto& m : mods) if ((BYTE*)(ULONG_PTR)a >= m.base && (BYTE*)(ULONG_PTR)a < m.base + m.size) {
            swprintf_s(out, cap, L"%s+%lx", m.name, (DWORD)((BYTE*)(ULONG_PTR)a - m.base)); return true;
        }
        return false;
    };
    wchar_t buf[128];
    Log(L"testhook: stack of UI thread %lu: eip %s", tid, where(eip, buf, 128) ? buf : L"?");
    int shown = 0;
    for (DWORD i = 0; i < n && shown < 48; ++i) {
        // a return address points just after a call (E8 rel32 or FF /2)
        if (!where(vals[i], buf, 128) || !LooksLikeReturn(vals[i])) continue;
        Log(L"testhook:   [esp+%lx] %s", i * 4, buf);
        ++shown;
    }
}

DWORD WINAPI TestHookThread(LPVOID) {
    DWORD okDelay = EnvMs(L"L4D2MOD_TEST_OK_DELAY", 25000), okUntil = EnvMs(L"L4D2MOD_TEST_OK_UNTIL", 0);
    std::wstring ctl = g.cache + L"testhook.txt";
    size_t consumed = 0;
    DWORD seenAt = 0, lastOk = 0;
    for (;;) {
        Sleep(250);
        HWND w = MainWindow();
        if (!w) continue;
        DWORD now = GetTickCount();
        if (!seenAt) { seenAt = now; Log(L"testhook: main window %p", (void*)w); }
        DWORD up = now - seenAt;
        bool due = lastOk == 0 ? up >= okDelay : (okUntil && up <= okUntil && now - lastOk >= 5000);
        if (due) { PostKey(w, VK_RETURN); lastOk = now; Log(L"testhook: auto Enter for the -insecure warning (window up %lu ms)", up); }
        HANDLE h = o_CreateFileW(ctl.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
        if (h == INVALID_HANDLE_VALUE) continue;
        char buf[4096]; DWORD got = 0;
        ReadFile(h, buf, sizeof(buf) - 1, &got, nullptr);
        CloseHandle(h);
        buf[got] = 0;
        if (got < consumed) consumed = 0;   // file was rewritten
        std::string text(buf + consumed, got - consumed);
        size_t nl;
        while ((nl = text.find('\n')) != std::string::npos) {
            std::string line = text.substr(0, nl);
            text.erase(0, nl + 1);
            consumed += nl + 1;
            while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
            std::wstring wl(line.begin(), line.end());
            auto a = l4d2mod::SplitCommandLine(wl.c_str());
            if (a.empty()) continue;
            if (l4d2mod::EqualsI(a[0], L"key") && a.size() > 1) PostKey(w, VkFromName(a[1]));
            else if (l4d2mod::EqualsI(a[0], L"click") && a.size() > 2) {
                LPARAM p = MAKELPARAM(_wtoi(a[1].c_str()), _wtoi(a[2].c_str()));
                PostMessageW(w, WM_MOUSEMOVE, 0, p); Sleep(50);
                PostMessageW(w, WM_LBUTTONDOWN, MK_LBUTTON, p); Sleep(80);
                PostMessageW(w, WM_LBUTTONUP, 0, p);
            } else if (l4d2mod::EqualsI(a[0], L"close")) PostMessageW(w, WM_CLOSE, 0, 0);
            else if (l4d2mod::EqualsI(a[0], L"stack")) LogUiThreadStack(w);
            else { Log(L"testhook: unknown command %s", wl.c_str()); continue; }
            Log(L"testhook: %s", wl.c_str());
        }
    }
}

} // namespace

// Log handle for the VFS module (same redirect.log).
namespace l4d2vfs {
HANDLE VfsLogHandle() { return g_log; }
}

extern "C" __declspec(dllexport) int L4D2ModRedirectIsActive() { return g_active ? 1 : 0; }

BOOL APIENTRY DllMain(HMODULE h, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_DETACH) {
        // The static C++ state of this DLL is destroyed on detach while other DLLs (gdi32full, the engine)
        // may still call our hooks during process teardown. Stop serving and pass everything through.
        g_active = false;
        l4d2vfs::VfsShutdown();
        return TRUE;
    }
    if (reason != DLL_PROCESS_ATTACH) return TRUE;
    g_self = h;
    DisableThreadLibraryCalls(h);
    // VAC guard: never hook anything unless the game runs with -insecure.
    if (!l4d2mod::IsInsecureCommandLine(GetCommandLineW())) return FALSE;
    if (!LoadConfig()) return FALSE;
    InitializeCriticalSection(&g_logLock);
    InitializeCriticalSection(&g_patchLock);
    std::wstring logPath = g.logs + L"redirect.log";   // logs\ is created by the launcher
    g_log = CreateFileW(logPath.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                          OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (!ResolveOriginals()) {
        std::wstring n; if (g_resolveFail) ToWide(g_resolveFail, n);
        Log(L"--- l4d2mod_redirect NOT loaded: cannot resolve %s", n.c_str());
        CloseHandle(g_log); g_log = INVALID_HANDLE_VALUE;
        return FALSE;
    }
    Log(L"--- l4d2mod_redirect active (pid %lu)", GetCurrentProcessId());
    static const char kFeatures[] = L4D2MOD_REDIRECT_FEATURES;
    Log(L"root=%s gamedir=%s steamdir=%s (%S)", g.root.c_str(), g.gamedir.c_str(), g.steamdir.c_str(), kFeatures);

    InitializeCriticalSection(&g_regLock);
    g_regFile = g.config + L"registry.txt";
    {
        wchar_t app[16] = L"550";
        GetEnvironmentVariableW(L"SteamAppId", app, 16);
        g_overlayKey = std::wstring(L"Software\\Valve\\Steam\\Apps\\") + app;
    }
    EnsureDirs(g.config.substr(0, g.config.size() - 1));
    LoadRegistry();
    // Diagnostics only: L4D2MOD_NO_REGVIRT=1 leaves the registry alone (the game then writes the real
    // HKCU\Software\Valve\Source, like vanilla). Used to isolate the DX9 start problem.
    g_regReady = GetEnvironmentVariableW(L"L4D2MOD_NO_REGVIRT", nullptr, 0) == 0;
    if (!g_regReady) Log(L"registry virtualisation OFF (L4D2MOD_NO_REGVIRT)");
    g_trace = EnvMs(L"L4D2MOD_TRACE", 0) != 0;
    g_test = EnvMs(L"L4D2MOD_TEST", 0) != 0;
    Log(L"cmdline: %s", GetCommandLineW());
    {
        std::wstring vfsExe = EnvDir(L4D2MOD_ENV_VFSEXE);
        while (!vfsExe.empty() && vfsExe.back() == L'\\') vfsExe.pop_back();   // it is a file path, not a folder
        if (!vfsExe.empty()) {
            Log(L"vfs exe: %s", vfsExe.c_str());
            if (l4d2vfs::VfsInit(g.steamdir, vfsExe, g.overlay))
                Log(L"vfs active: game files served directly from the repack .exe/.bins (%s)", g.steamdir.c_str());
            else
                Log(L"vfs init FAILED: vanilla files are not available");
        }
    }
    g_active = true;
    PatchAllModules();
    if (auto reg = (LdrRegisterDllNotification_t)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "LdrRegisterDllNotification")) {
        PVOID cookie = nullptr;
        reg(0, OnDllNotification, nullptr, &cookie);
    }
    if (g_test) {
        Log(L"testhook: enabled (launcher --test)");
        if (HANDLE t = CreateThread(nullptr, 0, TestHookThread, nullptr, 0, nullptr)) CloseHandle(t);
    }
    return TRUE;
}
