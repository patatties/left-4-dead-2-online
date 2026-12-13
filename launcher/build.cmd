@echo off
rem Builds launcher + redirect DLL (x86) with VS 2022 Build Tools and the bundled CMake/Ninja.
rem Usage: build.cmd [builddir]   (extra cmake options: set L4D2MOD_CMAKE_ARGS=-DX=Y ...)
setlocal
set "SRC=%~dp0"
set "BUILD=%~1"
if "%BUILD%"=="" set "BUILD=%~dp0..\build\native"
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
set "VS="
"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath > "%TEMP%\l4d2mod-vs.txt"
set /p VS=<"%TEMP%\l4d2mod-vs.txt"
if not defined VS ( echo MSVC not found & exit /b 1 )
call "%VS%\VC\Auxiliary\Build\vcvarsall.bat" x64_x86 >nul 2>nul || exit /b 1
set "PATH=%VS%\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin;%VS%\Common7\IDE\CommonExtensions\Microsoft\CMake\Ninja;%PATH%"
cmake -S "%SRC%." -B "%BUILD%" -G Ninja -DCMAKE_BUILD_TYPE=Release %L4D2MOD_CMAKE_ARGS% || exit /b 1
cmake --build "%BUILD%" || exit /b 1
echo Built: %BUILD%\package
