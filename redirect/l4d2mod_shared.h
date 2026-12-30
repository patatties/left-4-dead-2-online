// Shared between the launcher stub and the redirect DLL. Own code, no Valve code.
#pragma once
#include <windows.h>
#include <string>
#include <vector>

// Environment variables the launcher sets for the game process. The redirect DLL
// reads them in DllMain; if one is missing the DLL refuses to load.
#define L4D2MOD_ENV_ROOT     L"L4D2MOD_ROOT"      // Documents\My Games\Left 4 Dead 2
#define L4D2MOD_ENV_GAMEDIR  L"L4D2MOD_GAMEDIR"   // the -game dir (inside ROOT\cache)
#define L4D2MOD_ENV_STEAMDIR L"L4D2MOD_STEAMDIR"  // game root (Steam install, temp loader dir, or unpacked cache)
#define L4D2MOD_ENV_VFSEXE   L"L4D2MOD_VFS_EXE"   // repack .dat (up to v0.2.0 the exe): vanilla files are read from its .bin files (VFS)

#define L4D2MOD_REDIRECT_DLL L"l4d2mod_redirect.dll"

// Repack payload: <payload><footer> in <name>.dat; up to v0.2.0 behind the starter in the exe. See repack\build-repack.ps1.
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

// Repack container v2 (repack with the vanilla part):
//   <name>.exe = the released starter, byte for byte: its signature covers the whole file
//   <name>.dat = <mod part (zip)><vanilla reference (UTF-8 JSON)><L4D2ModContainerFooter2>
//                (up to v0.2.0 this was behind the starter in the exe)
//   <name>.bin, <name>.bin.001, ... = vanilla part: each file starts with L4D2RepackBinHeader, followed by
//   a slice of one logical stream (all vanilla files back to back, uncompressed, then a text index).
// The mod part and the stub can be replaced on their own (updater); the vanilla part never changes.
#define L4D2MOD_CONTAINER2_MAGIC "L4D2MOD-PAYLOAD2"   // exactly 16 bytes
#define L4D2MOD_BIN_MAGIC "L4D2REPACK-BIN-1"          // exactly 16 bytes
// Compiled into every stub that understands container v2. A new stub is only accepted by the
// updater callbacks if it contains this marker (an older stub would not find its vanilla part).
// Both markers: container2 (legacy unpack to cache, v0.1.0/0.1.1) and vfs-repack (no unpacking: vanilla read
// straight from the .bins by the VFS in the redirect DLL). Old stubs search for the container2 marker,
// new stubs for vfs-repack; keeping both lets an old repack take a new mod part (it then runs in cache mode).
// data-file: the starter finds its container in the .dat. Keep the first two in front: v0.2.0 searches for them as one text.
#define L4D2MOD_STUB_FEATURES "L4D2MOD-STUB-FEATURES:container2 L4D2MOD-STUB-FEATURES:vfs-repack L4D2MOD-STUB-FEATURES:data-file"
#define L4D2MOD_STUB_FEATURES_DAT "vfs-repack L4D2MOD-STUB-FEATURES:data-file"
#define L4D2MOD_STUB_FEATURES_VFS "L4D2MOD-STUB-FEATURES:vfs-repack"
#define L4D2MOD_REDIRECT_FEATURES "L4D2MOD-REDIRECT-FEATURES:vanilla-in-cache L4D2MOD-REDIRECT-FEATURES:vfs-repack"
#define L4D2MOD_REDIRECT_FEATURES_VFS "L4D2MOD-REDIRECT-FEATURES:vfs-repack"
#pragma pack(push, 1)
struct L4D2ModContainerFooter2 {
    char magic[16];
    unsigned long long modOffset, modSize;     // mod part (zip)
    unsigned char modSha256[32];
    unsigned long long vrefOffset, vrefSize;   // vanilla reference (JSON; may be empty)
    unsigned char vrefSha256[32];
    unsigned char reserved[16];
};
struct L4D2RepackBinHeader {
    char magic[16];
    unsigned char container[16];               // random id of this vanilla part build (also in the reference)
    unsigned int partIndex, partCount;
    unsigned long long streamOffset;           // logical stream offset of the first data byte in this file
    unsigned long long dataSize;               // data bytes after this header
    unsigned char reserved[8];
};
#pragma pack(pop)
static_assert(sizeof(L4D2ModContainerFooter2) == 128, "footer v2 must be 128 bytes");
static_assert(sizeof(L4D2RepackBinHeader) == 64, "bin header must be 64 bytes");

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
