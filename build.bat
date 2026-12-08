@echo off
setlocal enabledelayedexpansion
rem ============================================================
rem  bilidown-native build script
rem  ASCII only: cmd.exe reads this file with the OEM code page,
rem  so non-ASCII comments would break on a cp936 console.
rem ============================================================
set ROOT=%~dp0
if "%ROOT:~-1%"=="\" set ROOT=%ROOT:~0,-1%

set LLVM=E:\bilidown-re\toolchain\llvm\llvm-mingw-20261117-ucrt-x86_64\bin
set CXX=%LLVM%\clang++.exe
set RC=%LLVM%\windres.exe
set OUT=%ROOT%\build\out
set SRC=%ROOT%\src
rem Vendored, header-only or single-TU dependencies live here. Only qrcodegen
rem has a .cpp; nlohmann is header-only and needs the include path alone.
set THIRD=%ROOT%\third_party

if not exist "%CXX%" (
  echo [ERROR] clang++ not found: %CXX%
  exit /b 1
)
if not exist "%OUT%" mkdir "%OUT%"

rem -g          : emit DWARF (.debug_line) so llvm-symbolizer can map
rem               a crash offset to a source file and line. Without it the
rem               crash report can only name the enclosing function.
rem -ldbghelp   : crash.cpp calls the real MiniDumpWriteDump, statically
rem               imported, so a minidump is always produced.
set FLAGS=-std=c++23 -O2 -municode -DUNICODE -D_UNICODE -D_WIN32_WINNT=0x0A00 -DWINVER=0x0A00 -DCURL_STATICLIB -fexec-charset=UTF-8 -finput-charset=UTF-8 -Wall -Wno-unused-function -Wno-unused-variable -Wno-unused-parameter -Wno-missing-field-initializers -Wno-deprecated-declarations -Wno-switch -g
rem -mwindows : link as a Windows GUI subsystem binary. Without it clang++ defaults
rem             to the console subsystem, so double-clicking the exe flashes a
rem             black console window before (and behind) the real UI.
rem -lcurl / -lzlibstatic : vendored static libraries. They must come after the
rem                        object list on the command line (clang++ puts %LDFLAGS%
rem                        last) because a static archive only contributes the
rem                        members that resolve symbols still undefined at that
rem                        point. -DCURL_STATICLIB in FLAGS is what stops curl.h
rem                        from decorating its prototypes with dllimport.
set LDFLAGS=-mwindows -static -static-libgcc -Wl,--stack,4194304 -lole32 -loleaut32 -luuid -lcomctl32 -lgdi32 -luser32 -lshell32 -lshlwapi -lurlmon -ld2d1 -ldwrite -lwindowscodecs -luxtheme -ldwmapi -lversion -lwinmm -lshcore -lpropsys -ladvapi32 -lws2_32 -lcrypt32 -lbcrypt -lsetupapi -ldbghelp -lmfplat -lmfreadwrite -lmfuuid -luserenv -L"%THIRD%\curl\lib" -lcurl -L"%THIRD%\zlib\lib" -lzlibstatic -L"%THIRD%\openssl\lib" -lcrypto

rem Do NOT taskkill bilidown.exe here. The linker cannot overwrite a running
rem image, but killing the user's live window mid-session looks exactly like a
rem crash. If the exe is locked, build to a temp name and tell the user to
rem close the app.

rem Resource compile: app.rc only carries the window/tray icon (IDI_APP).
rem It is compiled from the repo root so the ICON path inside the .rc
rem ("assets/app.ico") resolves without depending on windres' cwd quirks.
set RES=%OUT%\app.res.o
if exist "%RC%" (
  "%RC%" --input="%SRC%\app\app.rc" --output="%RES%" --output-format=coff -I"%SRC%" 2>&1
  if errorlevel 1 (
    echo [ERROR] resource compile failed
    exit /b 1
  )
) else (
  echo [WARN] windres not found, building without icon
  set RES=
)

rem The response file lists one source per line with / separators and no
rem quotes: inside an rsp file clang treats backslash as an escape, so a
rem quoted Windows path would lose its separators and no source would load.
set RSP=%OUT%\sources.rsp
if exist "%RSP%" del "%RSP%"
for /r "%SRC%" %%F in (*.cpp) do (
  set "P=%%~fF"
  set "P=!P:\=/!"
  >>"%RSP%" echo !P!
)
rem third_party sources are outside src/, so the /r sweep above misses them.
rem qrcodegen.cpp is the only C++ one; adding future vendored .cpp files here
rem keeps the rsp as the single place that decides what gets compiled.
for /r "%THIRD%\qrcodegen" %%F in (*.cpp) do (
  set "P=%%~fF"
  set "P=!P:\=/!"
  >>"%RSP%" echo !P!
)

rem quirc is plain C (it uses designated initializers and implicit void*
rem conversions that clang++ would reject). Compile it with the C driver
rem into object files, then feed those objects to the final link through the
rem same rsp: clang infers "object file" from the extension, so no extra flags.
set CC=%LLVM%\clang.exe
set QUIRCOBJ=%OUT%\quirc
if not exist "%QUIRCOBJ%" mkdir "%QUIRCOBJ%"
for %%F in ("%THIRD%\quirc\quirc.c" "%THIRD%\quirc\decode.c" "%THIRD%\quirc\identify.c" "%THIRD%\quirc\version_db.c") do (
  set "P=%%~fF"
  set "P=!P:\=/!"
  set "OBJ=%QUIRCOBJ%\%%~nF.o"
  "%CC%" -std=c11 -O2 -I"%THIRD%\quirc" -c "!P!" -o "!OBJ!" 2>&1
  if errorlevel 1 (
    echo [ERROR] quirc compile failed: %%~nxF
    exit /b 1
  )
  set "QO=!OBJ:\=/!"
  >>"%RSP%" echo !QO!
)

rem Link to a fresh name first, then copy it over the old one. Copying fails
rem while the user is running the app, and that is fine: we leave the new build
rem beside the old one instead of killing the window under them.
set NEWEXE=%OUT%\bilidown.new.exe
if exist "%NEWEXE%" del "%NEWEXE%" >nul 2>&1

rem curl keeps its headers in <pkg>/include/curl, so the include root has to be
rem third_party\curl\include for <curl/curl.h> to resolve. zlib puts zlib.h and
rem zconf.h straight into <pkg>/include (both generated at build time), and is
rem only reached through curl, so its path is added here too.
"%CXX%" %FLAGS% -I"%SRC%" -I"%THIRD%" -I"%THIRD%\curl\include" -I"%THIRD%\zlib\include" -I"%THIRD%\openssl\include" @"%RSP%" "%RES%" -o "%NEWEXE%" %LDFLAGS% 2>&1
if errorlevel 1 (
  echo [BUILD FAILED]
  exit /b 1
)

copy /y "%NEWEXE%" "%OUT%\bilidown.exe" >nul 2>&1
if errorlevel 1 goto locked

rem Strip the installed copy, not the fresh link: keeping the unstripped
rem bilidown.new.exe around is what makes a crash report readable. Stripping
rem drops the exe from ~27 MB to ~7 MB (the -g debug info is the bulk of it).
"%LLVM%\llvm-strip.exe" "%OUT%\bilidown.exe" 2>&1
if errorlevel 1 echo [warn] llvm-strip failed, exe keeps its debug info

del "%NEWEXE%" >nul 2>&1
echo [OK] %OUT%\bilidown.exe
for %%A in ("%OUT%\bilidown.exe") do echo size=%%~zA bytes
endlocal
exit /b 0

:locked
echo [BUILD OK] bilidown.exe is in use by a running window.
echo            new build kept at: %NEWEXE%
for %%A in ("%NEWEXE%") do echo size=%%~zA bytes
echo            close the app and run build.bat again to install it.
endlocal
exit /b 0
