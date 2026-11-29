@echo off
setlocal
cd /d "%~dp0"

set "VS64=C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat"
if not exist "%VS64%" set "VS64=C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat"
if not exist "%VS64%" (
    echo ERROR: Visual Studio x64 Build Tools not found!
    exit /b 1
)

call "%VS64%" >nul || exit /b 1

if not exist build\obj64 mkdir build\obj64

cl /nologo /O2 /GL /Gw /MT /EHsc /W4 /WX- /std:c++20 /utf-8 /DNDEBUG /DNOMINMAX ^
    /Ithird_party\dlss\include /Isrc ^
    /Fobuild\obj64\ ^
    src\dlss64\dlss64_main.cpp ^
    /link /LTCG /SUBSYSTEM:WINDOWS /OPT:REF /OPT:ICF ^
    /OUT:build\ModernDisplayDLSS64.exe ^
    third_party\dlss\lib\nvsdk_ngx_s.lib ^
    d3d11.lib dxgi.lib shell32.lib advapi32.lib user32.lib kernel32.lib || exit /b 1

echo OK: "build\ModernDisplayDLSS64.exe"
