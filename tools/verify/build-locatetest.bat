@echo off
rem Build locatetest (and fakeffmpeg, the decoy used by scenario C).
rem
rem locateFFmpeg() only needs three translation units:
rem   settings.cpp  (Settings::get; pulls in json.cpp + third_party/nlohmann)
rem   str.cpp       (ws2u8, test-only; ffmpeg.cpp has its own converters)
rem   log.cpp       (logf)
rem NOTE: keep this file ASCII-only. cmd.exe reads .bat as the OEM codepage,
rem and UTF-8 Chinese comments get shredded into bogus commands.
setlocal

set HERE=%~dp0
pushd "%HERE%..\.."
set "REPO=%CD%"
popd
set "THIRD=%REPO%\third_party"

set "LLVM=E:\bilidown-re\toolchain\llvm\llvm-mingw-20261117-ucrt-x86_64\bin"
set "CXX=%LLVM%\clang++.exe"
if not exist "%CXX%" (
  echo [ERROR] clang++ not found: %CXX%
  exit /b 1
)

"%CXX%" -std=c++23 -O2 -I"%REPO%\src" -I"%THIRD%" "%HERE%fakeffmpeg.cpp" -o "%HERE%fakeffmpeg.exe" -mconsole -static -static-libgcc
if errorlevel 1 (
  echo [BUILD FAILED] fakeffmpeg
  exit /b 1
)

"%CXX%" -std=c++23 -O2 -I"%REPO%\src" -I"%THIRD%" "%HERE%locatetest.cpp" "%REPO%\src\core\settings.cpp" "%REPO%\src\core\str.cpp" "%REPO%\src\core\log.cpp" "%REPO%\src\core\json.cpp" "%REPO%\src\dl\ffmpeg.cpp" -o "%HERE%locatetest.exe" -mconsole -static -static-libgcc -Wl,--stack,4194304 -lws2_32 -lole32 -ladvapi32 -luuid -lmfplat -lmfreadwrite -lmfuuid
if errorlevel 1 (
  echo [BUILD FAILED] locatetest
  exit /b 1
)

echo [OK] locatetest.exe + fakeffmpeg.exe
