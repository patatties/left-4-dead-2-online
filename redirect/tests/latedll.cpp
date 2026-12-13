// Test-only: a DLL loaded late (like engine.dll) that writes through its own IAT.
#include <windows.h>
extern "C" __declspec(dllexport) BOOL WriteViaLateDll(const wchar_t* path, const char* text) {
    HANDLE h = CreateFileW(path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return FALSE;
    DWORD w; WriteFile(h, text, (DWORD)strlen(text), &w, nullptr);
    CloseHandle(h);
    return TRUE;
}
