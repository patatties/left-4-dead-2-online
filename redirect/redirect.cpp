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
#include "l4d2mod_shared.h"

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
ORIG(CopyFileA) ORIG(CopyFileW)
ORIG(GetProcAddress)
ORIG(LoadLibraryA) ORIG(LoadLibraryW) ORIG(LoadLibraryExA) ORIG(LoadLibraryExW)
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

bool FullPath(const wchar_t* in, std::wstring& out) {
    if (!in || !*in) return false;
    if (in[0] == L'\\' && in[1] == L'\\' && in[2] == L'.' && in[3] == L'\\') return false;  // devices
    const wchar_t* p = in;
    if (wcsncmp(p, L"\\\\?\\", 4) == 0) {
        if (_wcsnicmp(p + 4, L"UNC\\", 4) == 0) return false;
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
bool MapPath(const std::wstring& full, Op op, std::wstring& out, bool& deny) {
    deny = false;
    bool inGame = StartsWithI(full, g.gamedir);
    bool inSteam = !inGame && StartsWithI(full, g.steamdir);
    if (!inGame && !inSteam) return false;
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
        if (!ovExists && Exists(full)) return false;  // plain read of an existing file
        // fall through
    case OpWritePreserve:
        if (!ovExists && Exists(full, &realAttr) && !(realAttr & FILE_ATTRIBUTE_DIRECTORY)) {
            EnsureParent(ov);
            o_CopyFileW(full.c_str(), ov.c_str(), TRUE);
            o_SetFileAttributesW(ov.c_str(), FILE_ATTRIBUTE_NORMAL);
        }
        out = ov; return true;
    case OpWrite:
        out = ov; return true;
    case OpDelete:
        if (ovExists) { out = ov; return true; }
        if (Exists(full)) { deny = true; }
        return false;
    }
    return false;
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
        Log(L"%s %s -> %s", fn, full.c_str(), out.c_str());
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
    if (Resolve(n, CreateOp(a, d, f), out, deny, L"CreateFileW")) return o_CreateFileW(out.c_str(), a, s, sa, d, f, t);
    if (deny) DENY_RET(INVALID_HANDLE_VALUE);
    return o_CreateFileW(n, a, s, sa, d, f, t);
}
HANDLE WINAPI H_CreateFileA(LPCSTR n, DWORD a, DWORD s, LPSECURITY_ATTRIBUTES sa, DWORD d, DWORD f, HANDLE t) {
    std::wstring out; bool deny;
    if (ResolveA(n, CreateOp(a, d, f), out, deny, L"CreateFileA")) return o_CreateFileW(out.c_str(), a, s, sa, d, f, t);
    if (deny) DENY_RET(INVALID_HANDLE_VALUE);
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
    if (Resolve(n, OpRead, out, deny, L"GetFileAttributesW")) return o_GetFileAttributesW(out.c_str());
    return o_GetFileAttributesW(n);
}
DWORD WINAPI H_GetFileAttributesA(LPCSTR n) {
    std::wstring out; bool deny;
    if (ResolveA(n, OpRead, out, deny, L"GetFileAttributesA")) return o_GetFileAttributesW(out.c_str());
    return o_GetFileAttributesA(n);
}
BOOL WINAPI H_GetFileAttributesExW(LPCWSTR n, GET_FILEEX_INFO_LEVELS l, LPVOID i) {
    std::wstring out; bool deny;
    if (Resolve(n, OpRead, out, deny, L"GetFileAttributesExW")) return o_GetFileAttributesExW(out.c_str(), l, i);
    return o_GetFileAttributesExW(n, l, i);
}
BOOL WINAPI H_GetFileAttributesExA(LPCSTR n, GET_FILEEX_INFO_LEVELS l, LPVOID i) {
    std::wstring out; bool deny;
    if (ResolveA(n, OpRead, out, deny, L"GetFileAttributesExA")) return o_GetFileAttributesExW(out.c_str(), l, i);
    return o_GetFileAttributesExA(n, l, i);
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
    if (Resolve(n, OpFind, out, deny, L"FindFirstFileW")) return o_FindFirstFileW(out.c_str(), d);
    return o_FindFirstFileW(n, d);
}
HANDLE WINAPI H_FindFirstFileA(LPCSTR n, LPWIN32_FIND_DATAA d) {
    std::wstring out; bool deny;
    if (ResolveA(n, OpFind, out, deny, L"FindFirstFileA")) {
        WIN32_FIND_DATAW wd;
        HANDLE h = o_FindFirstFileW(out.c_str(), &wd);
        if (h != INVALID_HANDLE_VALUE) FindDataWtoA(wd, d);
        return h;   // FindNextFileA works on any find handle
    }
    return o_FindFirstFileA(n, d);
}
HANDLE WINAPI H_FindFirstFileExW(LPCWSTR n, FINDEX_INFO_LEVELS l, LPVOID d, FINDEX_SEARCH_OPS so, LPVOID sf, DWORD fl) {
    std::wstring out; bool deny;
    if (Resolve(n, OpFind, out, deny, L"FindFirstFileExW")) return o_FindFirstFileExW(out.c_str(), l, d, so, sf, fl);
    return o_FindFirstFileExW(n, l, d, so, sf, fl);
}
HANDLE WINAPI H_FindFirstFileExA(LPCSTR n, FINDEX_INFO_LEVELS l, LPVOID d, FINDEX_SEARCH_OPS so, LPVOID sf, DWORD fl) {
    std::wstring out; bool deny;
    if (ResolveA(n, OpFind, out, deny, L"FindFirstFileExA")) {
        WIN32_FIND_DATAW wd;
        HANDLE h = o_FindFirstFileExW(out.c_str(), l, &wd, so, sf, fl);
        if (h != INVALID_HANDLE_VALUE) FindDataWtoA(wd, (WIN32_FIND_DATAA*)d);
        return h;
    }
    return o_FindFirstFileExA(n, l, d, so, sf, fl);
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

void PatchAllModules();

HMODULE WINAPI H_LoadLibraryA(LPCSTR n) { HMODULE h = o_LoadLibraryA(n); if (h) PatchAllModules(); return h; }
HMODULE WINAPI H_LoadLibraryW(LPCWSTR n) { HMODULE h = o_LoadLibraryW(n); if (h) PatchAllModules(); return h; }
HMODULE WINAPI H_LoadLibraryExA(LPCSTR n, HANDLE f, DWORD fl) { HMODULE h = o_LoadLibraryExA(n, f, fl); if (h) PatchAllModules(); return h; }
HMODULE WINAPI H_LoadLibraryExW(LPCWSTR n, HANDLE f, DWORD fl) { HMODULE h = o_LoadLibraryExW(n, f, fl); if (h) PatchAllModules(); return h; }
FARPROC WINAPI H_GetProcAddress(HMODULE m, LPCSTR name);

// ---------------------------------------------------------------- hook table
struct Hook { const char* name; void* hook; void** orig; void* real[2]; };
#define H(fn) { #fn, (void*)&H_##fn, (void**)&o_##fn, { nullptr, nullptr } }
Hook g_hooks[] = {
    H(CreateFileA), H(CreateFileW), H(CreateDirectoryA), H(CreateDirectoryW),
    H(GetFileAttributesA), H(GetFileAttributesW), H(GetFileAttributesExA), H(GetFileAttributesExW),
    H(SetFileAttributesA), H(SetFileAttributesW),
    H(FindFirstFileA), H(FindFirstFileW), H(FindFirstFileExA), H(FindFirstFileExW),
    H(DeleteFileA), H(DeleteFileW), H(RemoveDirectoryA), H(RemoveDirectoryW),
    H(MoveFileA), H(MoveFileW), H(MoveFileExA), H(MoveFileExW), H(CopyFileA), H(CopyFileW),
    H(GetProcAddress), H(LoadLibraryA), H(LoadLibraryW), H(LoadLibraryExA), H(LoadLibraryExW),
};
#undef H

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
    if (p && g_active && !IS_INTRESOURCE(name) && (m == g_k32 || m == g_kb)) {
        if (Hook* h = FindHookByName(name)) return (FARPROC)h->hook;
    }
    return p;
}

bool IsKernelImport(const char* dll) {
    return _stricmp(dll, "kernel32.dll") == 0 || _stricmp(dll, "kernelbase.dll") == 0 ||
           _strnicmp(dll, "api-ms-win-core-", 16) == 0;
}

int PatchModule(HMODULE mod) {
    if (!mod || mod == g_self || mod == g_k32 || mod == g_kb || mod == GetModuleHandleW(L"ntdll.dll")) return 0;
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
    if (StartsWithI(g.steamdir, g.root)) return false;
    g.config = g.root + L"config\\";
    g.saves = g.root + L"saves\\";
    g.logs = g.root + L"logs\\";
    g.cache = g.root + L"cache\\";
    g.overlay = g.cache + L"steam-overlay\\";
    return true;
}

bool ResolveOriginals() {
    g_k32 = GetModuleHandleW(L"kernel32.dll");
    g_kb = GetModuleHandleW(L"kernelbase.dll");
    if (!g_k32) return false;
    for (auto& h : g_hooks) {
        void* p = (void*)GetProcAddress(g_k32, h.name);
        if (!p) return false;
        *h.orig = p;
        h.real[0] = p;
        h.real[1] = g_kb ? (void*)GetProcAddress(g_kb, h.name) : nullptr;
    }
    return true;
}

} // namespace

extern "C" __declspec(dllexport) int L4D2ModRedirectIsActive() { return g_active ? 1 : 0; }

BOOL APIENTRY DllMain(HMODULE h, DWORD reason, LPVOID) {
    if (reason != DLL_PROCESS_ATTACH) return TRUE;
    g_self = h;
    DisableThreadLibraryCalls(h);
    // VAC guard: never hook anything unless the game runs with -insecure.
    if (!l4d2mod::IsInsecureCommandLine(GetCommandLineW())) return FALSE;
    if (!LoadConfig()) return FALSE;
    if (!ResolveOriginals()) return FALSE;
    InitializeCriticalSection(&g_logLock);
    InitializeCriticalSection(&g_patchLock);

    EnsureDirs(g.logs.substr(0, g.logs.size() - 1));
    std::wstring logPath = g.logs + L"redirect.log";
    g_log = o_CreateFileW(logPath.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                          OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    Log(L"--- l4d2mod_redirect active (pid %lu)", GetCurrentProcessId());
    Log(L"root=%s gamedir=%s steamdir=%s", g.root.c_str(), g.gamedir.c_str(), g.steamdir.c_str());

    g_active = true;
    PatchAllModules();
    if (auto reg = (LdrRegisterDllNotification_t)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "LdrRegisterDllNotification")) {
        PVOID cookie = nullptr;
        reg(0, OnDllNotification, nullptr, &cookie);
    }
    return TRUE;
}
