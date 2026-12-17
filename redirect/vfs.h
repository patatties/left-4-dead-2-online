// Virtual filesystem for the repack: serves the vanilla game files straight from the
// repack .exe/.bin archive (raw stored data, each file wholly inside one .bin part)
// without unpacking them to disk. Only the small loader subset (left4dead2.exe,
// bin\, left4dead2\bin\) is extracted by the launcher to %TEMP%\Left 4 Dead 2;
// everything else (VPKs, maps, materials, sounds, ...) is opened/read/mapped through these hooks.
#pragma once
#include <windows.h>
#include <string>

namespace l4d2vfs {

bool VfsInit(const std::wstring& gameRoot, const std::wstring& repackExe, const std::wstring& overlayRoot);
bool VfsActive();
void VfsShutdown();   // DLL_PROCESS_DETACH: stop serving (the static state may already be destroyed) 

bool VfsTryOpen(const wchar_t* path, DWORD access, DWORD disposition, DWORD flags, HANDLE* out);
bool VfsPrepareWrite(const wchar_t* path);
bool VfsGetAttributes(const wchar_t* path, DWORD* attrs, uint64_t* size);
bool VfsExists(const wchar_t* path);                               // archive file or directory under the root
bool VfsMaterialize(const wchar_t* path, const std::wstring& dst); // copy an archive file to dst
bool VfsIsHandle(HANDLE h);
bool VfsRead(HANDLE h, void* buf, DWORD n, DWORD* got);
bool VfsReadAt(HANDLE h, uint64_t off, void* buf, DWORD n, DWORD* got);   // positional read (OVERLAPPED), keeps the file pointer
bool VfsSeek(HANDLE h, int64_t dist, DWORD method, int64_t* newPos);
bool VfsSize(HANDLE h, uint64_t* size);
bool VfsInfo(HANDLE h, BY_HANDLE_FILE_INFORMATION* info);
bool VfsClose(HANDLE h);
bool VfsCreateMapping(HANDLE hFile, HANDLE* outMap);
bool VfsMapView(HANDLE hMap, uint64_t off, uint64_t bytes, void** outPtr);
bool VfsUnmapView(void* ptr);
bool VfsFindFirst(const wchar_t* pattern, WIN32_FIND_DATAW* out, HANDLE* outHandle);
bool VfsFindNext(HANDLE h, WIN32_FIND_DATAW* out);
bool VfsFindClose(HANDLE h);
bool VfsIsFindHandle(HANDLE h);
bool VfsIsMapHandle(HANDLE h);

HANDLE VfsLogHandle();   // the redirect layer's log file, defined in redirect.cpp

} // namespace l4d2vfs
