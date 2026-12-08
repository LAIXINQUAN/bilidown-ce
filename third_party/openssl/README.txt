OpenSSL 4.1.1 (libcrypto.a) for llvm-mingw
===========================================

来源
----
mingw-w64-ucrt-x86_64-openssl 4.1.1-2
https://repo.msys2.org/mingw/ucrt64/mingw-w64-ucrt-x86_64-openssl-4.1.1-2-any.pkg.tar.zst

本目录只放构建 bilidown.exe 需要的两样东西：
  include/openssl/*.h   —— 144 个头，原样从包里的 ucrt64/include/openssl 拷来
  lib/libcrypto.a       —— 静态库，10.0 MB

为什么不自己编
--------------
自己编 OpenSSL 需要 perl + nasm + make 完整的一套构建工具，而这台机器上
既没有 nasm/make，git 自带的 perl 又缺一半核心模块（ExtUtils::MakeMaker、
Carp、Exporter、Pod::Usage 都不在），补它是几十个 CPAN 包的无底洞。
MSYS2 的包是用同一族 mingw-w64 工具链（ucrt、GCC 导出、相同的 w64 运行时
约定）交叉编出来的 .a，llvm-mingw 能直接吃，实测链接与运行都正常：

  d41d8cd98f00b204e9800998ecf8427e  ""
  900150983cd24fb0d6963f7d28e17f72  "abc"
  9e107d9d372bb6826bd81d3542a419d6  "The quick brown fox..."

限制
----
* 只放了 libcrypto，没放 libssl —— 项目不做 TLS，签名只要摘要算法。
* 这个 .a 是 GCC 编的。链接它需要额外带 -lws2_32 -lcrypt32 -lbcrypt
  -luserenv -lole32（libcrypto 内部依赖它们取随机数、读系统证书库），
  build.bat 的 LDFLAGS 里已经列齐。
* 库内部会有自己的构造期初始化（OpenSSL 的 atexit 清理与 provider 装载），
  静态链接时会一起进 exe，体积约 +3.5 MB。这是用户明确接受的代价。
