// Test-only stand-in for left4dead2.exe. Started by the launcher with --target.
// Performs the kinds of file operations the Source engine does and checks what it reads back.
// The test script (run-tests.ps1) then checks where the files really ended up.
//   fakegame.exe ... -game <dir>         : run the scenario (cwd = fake Steam dir)
//   fakegame.exe --loadtest <dll>        : exit 0 if LoadLibrary(<dll>) is REFUSED
#include <windows.h>
#include <cstdio>
#include <string>

static FILE* g_out;
static int g_fail = 0;
static void Check(bool ok, const char* what) {
    fprintf(g_out, "%s %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) ++g_fail;
}
static std::string ReadText(const std::string& p) {
    FILE* f = fopen(p.c_str(), "rb"); if (!f) return "<missing>";
    char b[512]; size_t n = fread(b, 1, sizeof(b), f); fclose(f);
    return std::string(b, n);
}
static bool WriteText(const std::string& p, const char* mode, const char* t) {
    FILE* f = fopen(p.c_str(), mode); if (!f) return false;
    fputs(t, f); fclose(f); return true;
}

int main(int argc, char** argv) {
    if (argc >= 3 && strcmp(argv[1], "--loadtest") == 0) {
        HMODULE h = LoadLibraryA(argv[2]);
        return h ? 1 : 0;
    }
    std::string G;
    for (int i = 1; i + 1 < argc; ++i) if (_stricmp(argv[i], "-game") == 0) G = argv[i + 1];
    if (G.empty()) return 100;
    CreateDirectoryA((G + "\\logs").c_str(), nullptr);
    g_out = fopen((G + "\\logs\\fakegame-result.txt").c_str(), "w");
    if (!g_out) return 101;

    // 1. config.cfg round trip in the -game dir
    Check(WriteText(G + "\\cfg\\config.cfg", "wb", "bind w +forward\n"), "write cfg/config.cfg");
    Check(ReadText(G + "\\cfg\\config.cfg") == "bind w +forward\n", "read back cfg/config.cfg");
    // 2. read fallback to a file that exists only in the game dir
    Check(ReadText(G + "\\cfg\\mod_display_defaults.cfg").find("fps_max") != std::string::npos, "read fallback cfg/mod_display_defaults.cfg");
    // 3. screenshots
    CreateDirectoryA((G + "\\screenshots").c_str(), nullptr);
    HANDLE h = CreateFileA((G + "\\screenshots\\shot0001.jpg").c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    Check(h != INVALID_HANDLE_VALUE, "create screenshots/shot0001.jpg");
    if (h != INVALID_HANDLE_VALUE) { DWORD w; WriteFile(h, "JPG", 3, &w, nullptr); CloseHandle(h); }
    // 4. demo and console.log
    Check(WriteText(G + "\\test1.dem", "wb", "HL2DEMO"), "write test1.dem");
    Check(WriteText(G + "\\console.log", "a", "console line\n"), "append console.log");
    // 5. relative write into the (fake) Steam dir -> overlay
    Check(WriteText("left4dead2\\cfg\\config.cfg", "wb", "steam-side\n"), "write Steam-relative left4dead2/cfg/config.cfg");
    Check(ReadText("left4dead2\\cfg\\config.cfg") == "steam-side\n", "read back Steam-relative file via overlay");
    // 5a. engine "Steam config directory" <install>\left4dead2.exe\platform\config -> config\platform
    CreateDirectoryA("left4dead2.exe", nullptr); CreateDirectoryA("left4dead2.exe\\platform", nullptr);
    CreateDirectoryA("left4dead2.exe\\platform\\config", nullptr);
    Check(WriteText("left4dead2.exe\\platform\\config\\serverbrowser.vdf", "wb", "\"Filters\"{}\n"), "write Steam config dir serverbrowser.vdf");
    Check(ReadText("left4dead2.exe\\platform\\config\\serverbrowser.vdf") == "\"Filters\"{}\n", "read back serverbrowser.vdf");
    // 5b. GAME_ROOT (parent of the -game dir) falls through to the Steam folder for reads (sv_consistency)
    Check(ReadText(G + "\\..\\left4dead2_dlc1\\pak01_dir.vpk") == "vpk", "read via GAME_ROOT falls through to Steam");
    // 6. append to an existing Steam file -> copy-on-write
    Check(WriteText("left4dead2\\cfg\\existing.cfg", "a", "+mod"), "append existing Steam file");
    Check(ReadText("left4dead2\\cfg\\existing.cfg") == "orig+mod", "read back copy-on-write file");
    // 7. delete of a real Steam file is refused
    Check(!DeleteFileA("left4dead2\\cfg\\config_default.cfg") && GetLastError() == ERROR_ACCESS_DENIED, "delete Steam file refused");
    // 8. crash dump
    h = CreateFileW(L"crash_left4dead2.exe_test.mdmp", GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    Check(h != INVALID_HANDLE_VALUE, "create crash dump in Steam dir");
    if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
    // 9. dynamically resolved CreateFileW
    typedef HANDLE(WINAPI * CF)(LPCWSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE);
    CF cf = (CF)GetProcAddress(GetModuleHandleA("kernel32.dll"), "CreateFileW");
    std::wstring wg(G.begin(), G.end());
    h = cf((wg + L"\\cfg\\dynamic.cfg").c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    Check(h != INVALID_HANDLE_VALUE, "write via GetProcAddress(CreateFileW)");
    if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
    // 10. a DLL loaded after start (like engine.dll)
    char self[MAX_PATH]; GetModuleFileNameA(nullptr, self, MAX_PATH);
    std::string dir(self); dir = dir.substr(0, dir.find_last_of('\\'));
    HMODULE late = LoadLibraryA((dir + "\\latedll.dll").c_str());
    typedef BOOL(*WV)(const wchar_t*, const char*);
    WV wv = late ? (WV)GetProcAddress(late, "WriteViaLateDll") : nullptr;
    Check(wv && wv((wg + L"\\cfg\\late.cfg").c_str(), "late"), "write via late-loaded DLL");
    // 11. enumeration of the redirected cfg dir
    WIN32_FIND_DATAA fd; int found = 0;
    HANDLE fh = FindFirstFileA((G + "\\cfg\\*.cfg").c_str(), &fd);
    if (fh != INVALID_HANDLE_VALUE) { do { if (_stricmp(fd.cFileName, "config.cfg") == 0) ++found; } while (FindNextFileA(fh, &fd)); FindClose(fh); }
    Check(found == 1, "FindFirstFile cfg/*.cfg finds config.cfg");

    // 12. registry: HKCU\Software\Valve\Source is virtual (config\registry.txt), the rest is real
    HKEY k = nullptr; DWORD disp = 0;
    LONG rc = RegCreateKeyExA(HKEY_CURRENT_USER, "Software\\Valve\\Source\\l4d2mod_fakegame\\Settings", 0, nullptr, 0, KEY_ALL_ACCESS, nullptr, &k, &disp);
    Check(rc == ERROR_SUCCESS, "RegCreateKeyEx virtual key");
    DWORD val = 1234;
    Check(k && RegSetValueExA(k, "ScreenWidth", 0, REG_DWORD, (BYTE*)&val, 4) == ERROR_SUCCESS, "RegSetValueEx DWORD");
    Check(k && RegSetValueExA(k, "Name", 0, REG_SZ, (const BYTE*)"Coach", 6) == ERROR_SUCCESS, "RegSetValueEx SZ");
    if (k) RegCloseKey(k);
    HKEY k2 = nullptr; DWORD got = 0, cb = 4, type = 0; char name[32] = {}; DWORD ncb = sizeof(name);
    Check(RegOpenKeyExA(HKEY_CURRENT_USER, "Software\\Valve\\Source\\l4d2mod_fakegame\\Settings", 0, KEY_READ, &k2) == ERROR_SUCCESS, "RegOpenKeyEx virtual key");
    Check(k2 && RegQueryValueExA(k2, "ScreenWidth", nullptr, &type, (BYTE*)&got, &cb) == ERROR_SUCCESS && got == 1234 && type == REG_DWORD, "RegQueryValueEx DWORD");
    Check(k2 && RegQueryValueExA(k2, "Name", nullptr, &type, (BYTE*)name, &ncb) == ERROR_SUCCESS && strcmp(name, "Coach") == 0, "RegQueryValueEx SZ");
    if (k2) RegCloseKey(k2);
    HKEY k3 = nullptr;
    Check(RegOpenKeyExA(HKEY_CURRENT_USER, "Software\\Microsoft\\Windows\\CurrentVersion", 0, KEY_READ, &k3) == ERROR_SUCCESS, "non-virtual key passes through");
    if (k3) RegCloseKey(k3);
    // 13. overlay key HKCU\Software\Valve\Steam\Apps\<appid>: writes virtual, real key untouched
    HKEY k4 = nullptr; DWORD cloud = 0, ccb = 4;
    Check(RegCreateKeyExW(HKEY_CURRENT_USER, L"Software\\Valve\\Steam\\Apps\\550", 0, nullptr, 0, KEY_ALL_ACCESS, nullptr, &k4, nullptr) == ERROR_SUCCESS, "overlay key opens");
    Check(k4 && RegSetValueExW(k4, L"L4d2modTestCloud", 0, REG_DWORD, (BYTE*)&cloud, 4) == ERROR_SUCCESS, "overlay value set");
    Check(k4 && RegQueryValueExW(k4, L"L4d2modTestCloud", nullptr, nullptr, (BYTE*)&cloud, &ccb) == ERROR_SUCCESS, "overlay value reads back");
    if (k4) RegCloseKey(k4);

    fprintf(g_out, "DONE failures=%d\n", g_fail);
    fclose(g_out);
    return g_fail;
}
