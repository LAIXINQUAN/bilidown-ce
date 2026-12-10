@echo off
rem nettest 的编译脚本。它和主程序共用同一套 third_party（curl/zlib/openssl），
rem 口径必须一致，否则「测试过了」证明不了「主程序也没问题」。
rem 产物落在本脚本所在目录，不往 E:\Temp 写死路径 —— 换个 clone 位置也能编。
setlocal

set HERE=%~dp0
pushd "%HERE%..\.."
set REPO=%CD%
popd
set THIRD=%REPO%\third_party

set LLVM=E:\bilidown-re\toolchain\llvm\llvm-mingw-20261117-ucrt-x86_64\bin
set CXX=%LLVM%\clang++.exe
if not exist "%CXX%" (
  echo [ERROR] clang++ 不在 %CXX%
  exit /b 1
)

rem -DCURL_STATICLIB 必须给：否则 curl 头按 dllimport 声明，链接静态库
rem 会报「symbol 在 libcurl.a 里但不是 import library」这种反直觉错误。
rem 不给 -municode：本文件的入口是 int main()，不是 wmain。
"%CXX%" -std=c++23 -O2 -DCURL_STATICLIB ^
  -I"%REPO%\src" -I"%THIRD%" -I"%THIRD%\curl\include" -I"%THIRD%\zlib\include" -I"%THIRD%\openssl\include" ^
  "%HERE%nettest.cpp" ^
  "%REPO%\src\core\http.cpp" "%REPO%\src\core\http_dl.cpp" "%REPO%\src\core\log.cpp" ^
  "%REPO%\src\core\str.cpp" "%REPO%\src\core\json.cpp" "%REPO%\src\core\md5.cpp" ^
  "%REPO%\src\core\settings.cpp" "%REPO%\src\dl\ffmpeg.cpp" "%REPO%\src\dl\mp4remux.cpp" "%REPO%\src\dl\mfaudio.cpp" ^
  -o "%HERE%nettest.exe" ^
  -mconsole -static -static-libgcc -Wl,--stack,4194304 ^
  -lws2_32 -lcrypt32 -lbcrypt -luserenv -lole32 -ladvapi32 -luuid ^
  -lmfplat -lmfreadwrite -lmfuuid ^
  -L"%THIRD%\curl\lib" -lcurl ^
  -L"%THIRD%\zlib\lib" -lzlibstatic ^
  -L"%THIRD%\openssl\lib" -lcrypto
if errorlevel 1 (
  echo [BUILD FAILED]
  exit /b 1
)

echo [OK] %HERE%nettest.exe
endlocal
