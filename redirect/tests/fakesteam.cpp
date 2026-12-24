// Test-only stand-in for steam.exe (never shipped): behaves like the client as far as the launcher can see it.
// It writes ActiveProcess\pid and, after a while, ActiveProcess\ActiveUser under the test key in HKCU.
// Settings are read from that key: FakePidDelay, FakeLoginDelay (ms, absent = never logs in), FakeStop (1 = quit).
#include <windows.h>
#include <string>

static std::wstring key;
static DWORD Get(const wchar_t* name, DWORD def) {
    DWORD v = def, sz = sizeof(v);
    return RegGetValueW(HKEY_CURRENT_USER, key.c_str(), name, RRF_RT_REG_DWORD, nullptr, &v, &sz) == ERROR_SUCCESS ? v : def;
}
static void Set(const wchar_t* sub, const wchar_t* name, DWORD v) {
    RegSetKeyValueW(HKEY_CURRENT_USER, (key + sub).c_str(), name, REG_DWORD, &v, sizeof(v));
}

int WINAPI wWinMain(HINSTANCE, HINSTANCE, LPWSTR, int) {
    wchar_t buf[256];
    DWORD n = GetEnvironmentVariableW(L"L4D2MOD_TEST_STEAM_KEY", buf, 256);
    if (!n || n >= 256) return 1;
    key = buf;
    std::wstring cmd = GetCommandLineW();
    RegSetKeyValueW(HKEY_CURRENT_USER, key.c_str(), L"FakeCmdLine", REG_SZ, cmd.c_str(), (DWORD)((cmd.size() + 1) * sizeof(wchar_t)));
    Set(L"", L"FakeStarts", Get(L"FakeStarts", 0) + 1);
    ULONGLONG t0 = GetTickCount64();
    DWORD pidDelay = Get(L"FakePidDelay", 200), login = Get(L"FakeLoginDelay", INFINITE);
    bool up = false, in = false;
    while (GetTickCount64() - t0 < 90000 && !Get(L"FakeStop", 0)) {
        DWORD t = (DWORD)(GetTickCount64() - t0);
        if (!up && t >= pidDelay) { Set(L"\\ActiveProcess", L"ActiveUser", 0); Set(L"\\ActiveProcess", L"pid", GetCurrentProcessId()); up = true; }
        if (up && !in && login != INFINITE && t >= login) { Set(L"\\ActiveProcess", L"ActiveUser", 1234); in = true; }
        Sleep(50);
    }
    Set(L"\\ActiveProcess", L"pid", 0);
    Set(L"\\ActiveProcess", L"ActiveUser", 0);
    return 0;
}
