// Shared between the launcher stub and the redirect DLL. Own code, no Valve code.
#pragma once
#include <windows.h>
#include <string>
#include <vector>

// Environment variables the launcher sets for the game process. The redirect DLL
// reads them in DllMain; if one is missing the DLL refuses to load.
#define L4D2MOD_ENV_ROOT     L"L4D2MOD_ROOT"      // Documents\My Games\Left 4 Dead 2
#define L4D2MOD_ENV_GAMEDIR  L"L4D2MOD_GAMEDIR"   // the -game dir (inside ROOT\cache)
#define L4D2MOD_ENV_STEAMDIR L"L4D2MOD_STEAMDIR"  // Steam install dir (read-only)

#define L4D2MOD_REDIRECT_DLL L"l4d2mod_redirect.dll"

// Repack payload: <stub exe bytes><payload><footer>. See repack\build-repack.ps1.
#define L4D2MOD_PAYLOAD_MAGIC "L4D2MOD-PAYLOAD1"   // exactly 16 bytes
#pragma pack(push, 1)
struct L4D2ModPayloadFooter {
    char magic[16];
    unsigned long long offset;   // file offset of the payload
    unsigned long long size;     // payload size in bytes
    unsigned char sha256[32];    // SHA-256 of the payload bytes
};
#pragma pack(pop)
static_assert(sizeof(L4D2ModPayloadFooter) == 64, "footer must be 64 bytes");

namespace l4d2mod {

// Splits a command line the way the MS C runtime does (quotes, backslashes),
// without shell32, so it is safe to call from DllMain.
inline std::vector<std::wstring> SplitCommandLine(const wchar_t* s) {
    std::vector<std::wstring> out;
    if (!s) return out;
    while (*s) {
        while (*s == L' ' || *s == L'\t') ++s;
        if (!*s) break;
        std::wstring cur;
        bool inQ = false;
        while (*s && (inQ || (*s != L' ' && *s != L'\t'))) {
            if (*s == L'\\') {
                size_t n = 0;
                while (*s == L'\\') { ++n; ++s; }
                if (*s == L'"') {
                    cur.append(n / 2, L'\\');
                    if (n % 2) { cur += L'"'; ++s; }
                } else {
                    cur.append(n, L'\\');
                }
            } else if (*s == L'"') {
                if (inQ && s[1] == L'"') { cur += L'"'; s += 2; continue; }
                inQ = !inQ; ++s;
            } else {
                cur += *s++;
            }
        }
        out.push_back(cur);
    }
    return out;
}

inline bool EqualsI(const std::wstring& a, const wchar_t* b) {
    return CompareStringOrdinal(a.c_str(), (int)a.size(), b, -1, TRUE) == CSTR_EQUAL;
}

// True only if the command line has "-insecure" and no "-secure".
// This is the VAC guard: hooks never activate without it.
inline bool IsInsecureCommandLine(const wchar_t* cmdline) {
    bool insecure = false;
    for (const auto& a : SplitCommandLine(cmdline)) {
        if (EqualsI(a, L"-insecure")) insecure = true;
        if (EqualsI(a, L"-secure")) return false;
    }
    return insecure;
}

} // namespace l4d2mod
