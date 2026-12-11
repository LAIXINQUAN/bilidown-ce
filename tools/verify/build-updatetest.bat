@echo off
rem updatetest build script. Same third_party setup as nettest.
rem NOTE: log.cpp calls bd::Settings::get() (to find the log dir), so
rem settings.cpp must be in the link list or ld.lld fails with
rem "undefined symbol: bd::Settings::get()". Same trap as nettest/remuxtest.
setlocal

set HERE=%~dp0
pushd "%HERE%..\.."
set REPO=%CD%
popd
set THIRD=%REPO%\third_party

set LLVM=E:\bilidown-re\toolchain\llvm\llvm-mingw-20261117-ucrt-x86_64\bin
set CXX=%LLVM%\clang++.exe
if not exist "%CXX%" (
  echo [ERROR] clang++ not found at %CXX%
  exit /b 1
)

"%CXX%" -std=c++23 -O2 -DCURL_STATICLIB ^
  -I"%REPO%\src" -I"%THIRD%" -I"%THIRD%\curl\include" -I"%THIRD%\zlib\include" -I"%THIRD%\openssl\include" ^
  "%HERE%updatetest.cpp" ^
  "%REPO%\src\core\update.cpp" "%REPO%\src\core\http.cpp" "%REPO%\src\core\log.cpp" ^
  "%REPO%\src\core\str.cpp" "%REPO%\src\core\json.cpp" "%REPO%\src\core\settings.cpp" ^
  -o "%HERE%updatetest.exe" ^
  -mconsole -static -static-libgcc -Wl,--stack,4194304 ^
  -lws2_32 -lcrypt32 -lbcrypt -luserenv -lole32 -ladvapi32 -luuid ^
  -L"%THIRD%\curl\lib" -lcurl ^
  -L"%THIRD%\zlib\lib" -lzlibstatic ^
  -L"%THIRD%\openssl\lib" -lcrypto
if errorlevel 1 (
  echo [BUILD FAILED]
  exit /b 1
)

echo [OK] %HERE%updatetest.exe
endlocal