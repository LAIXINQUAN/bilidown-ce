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
set FLAGS=-std=c++23 -O2 -municode -DUNICODE -D_UNICODE -D_WIN32_WINNT=0x0A00 -DWINVER=0x0A00 -fexec-charset=UTF-8 -finput-charset=UTF-8 -Wall -Wno-unused-function -Wno-unused-variable -Wno-unused-parameter -Wno-missing-field-initializers -Wno-deprecated-declarations -Wno-switch -g
rem -mwindows : link as a Windows GUI subsystem binary. Without it clang++ defaults
rem             to the console subsystem, so double-clicking the exe flashes a
rem             black console window before (and behind) the real UI.
set LDFLAGS=-mwindows -static -static-libgcc -Wl,--stack,4194304 -lole32 -loleaut32 -luuid -lcomctl32 -lgdi32 -luser32 -lshell32 -lshlwapi -lwinhttp -lurlmon -ld2d1 -ldwrite -lwindowscodecs -luxtheme -ldwmapi -lversion -lwinmm -lshcore -lpropsys -ladvapi32 -lws2_32 -lbcrypt -lcrypt32 -lsetupapi -ldbghelp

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

rem Link to a fresh name first, then copy it over the old one. Copying fails
rem while the user is running the app, and that is fine: we leave the new build
rem beside the old one instead of killing the window under them.
set NEWEXE=%OUT%\bilidown.new.exe
if exist "%NEWEXE%" del "%NEWEXE%" >nul 2>&1

"%CXX%" %FLAGS% -I"%SRC%" @"%RSP%" "%RES%" -o "%NEWEXE%" %LDFLAGS% 2>&1
if errorlevel 1 (
  echo [BUILD FAILED]
  exit /b 1
)

copy /y "%NEWEXE%" "%OUT%\bilidown.exe" >nul 2>&1
if errorlevel 1 goto locked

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
