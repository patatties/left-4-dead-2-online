@echo off
rem Builds updater.lib, updater_host.exe and updater_tests.exe into build\ (MSVC Build Tools, x64, no external deps).
rem Usage: build.cmd [test]   ("test" also runs the unit tests)
setlocal
set "VCVARS=%ProgramFiles(x86)%\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat"
if not exist "%VCVARS%" set "VCVARS=%ProgramFiles%\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat"
if not exist "%VCVARS%" ( echo vcvars64.bat not found & exit /b 1 )
call "%VCVARS%" >nul || exit /b 1
cd /d "%~dp0"
if not exist build mkdir build
set CF=/nologo /std:c++17 /O2 /W4 /EHsc /utf-8 /DUNICODE /D_UNICODE /DWIN32_LEAN_AND_MEAN /MT /Fo:build\
cl %CF% /c src\util.cpp src\json.cpp src\zip.cpp src\http.cpp src\updater.cpp || exit /b 1
lib /nologo /OUT:build\updater.lib build\util.obj build\json.obj build\zip.obj build\http.obj build\updater.obj || exit /b 1
cl %CF% tools\updater_host.cpp /Fe:build\updater_host.exe build\updater.lib winhttp.lib bcrypt.lib shell32.lib ole32.lib user32.lib || exit /b 1
cl %CF% tests\test_main.cpp /Fe:build\updater_tests.exe build\updater.lib winhttp.lib bcrypt.lib shell32.lib ole32.lib ws2_32.lib || exit /b 1
if /i "%1"=="test" build\updater_tests.exe
exit /b %errorlevel%
