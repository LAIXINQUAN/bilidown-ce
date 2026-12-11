#!/usr/bin/env python3
"""tools/verify 下独立测试程序的共用编译件。

为什么 tools/verify 下的程序各自编译、不跟 build.bat 走：build.bat 收 src 下
全部 .cpp，拿来做单测会把整个 UI 层（user32/shell32/comctl32）拖进来，
既慢又掩盖真正的链接依赖。

代价是每个程序都带一份最小源码清单，依赖一变就得同步。src/dl/ffmpeg.cpp
加了对 settings.h 的依赖时，nettest 和 remuxtest 各漏过一次（ld.lld
undefined symbol: bd::Settings::get()）。所以 ffmpeg.cpp 只要还在调
Settings::get()，core/settings.cpp 就必须在每个清单里。

这个模块只做一件事：给定「入口 .cpp + 额外源文件」，把 exe 编出来。
"""

import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
VERIFY = ROOT / 'tools' / 'verify'
OUT = ROOT / 'build' / 'out'

CXX = Path(r'E:\bilidown-re\toolchain\llvm\llvm-mingw-20261117-ucrt-x86_64\bin\clang++.exe')
THIRD = ROOT / 'third_party'

# vendored zlib（不是系统 zlib，别指望 clang 自己找到）。主程序 build.bat 里
# curl 依赖它，测试程序里跟着带上，免得哪天某个测试用到又要改清单。
ZLIB_INC = THIRD / 'zlib' / 'include'
ZLIB_LIB = THIRD / 'zlib' / 'lib'

# 所有调 ffmpeg 的测试都要这套：ffmpeg.cpp 本身 + 它依赖的配置/JSON/日志/字符串。
FFMPEG_DEPS = [
    ROOT / 'src' / 'dl' / 'ffmpeg.cpp',
    ROOT / 'src' / 'core' / 'settings.cpp',
    ROOT / 'src' / 'core' / 'json.cpp',
    ROOT / 'src' / 'core' / 'log.cpp',
    ROOT / 'src' / 'core' / 'str.cpp',
]

FLAGS = [
    '-std=c++23', '-O1', '-municode',
    '-DUNICODE', '-D_UNICODE', '-D_WIN32_WINNT=0x0A00', '-DWINVER=0x0A00',
    '-fexec-charset=UTF-8', '-finput-charset=UTF-8',
    '-I', str(ROOT / 'src'), '-I', str(THIRD), '-I', str(ZLIB_INC),
]

LIBS = [
    '-static', '-static-libgcc',
    '-lole32', '-loleaut32', '-luuid', '-lws2_32', '-lcrypt32', '-lbcrypt',
    '-ladvapi32', '-luser32', '-lshell32', '-lshlwapi', '-lversion',
    # zlib 放最后：静态库的符号解析是按顺序的
    '-L', str(ZLIB_LIB), '-lzlibstatic',
]


def build(name, main_cpp, extra_sources=(), quiet=False):
    """编译 <name>.exe，源文件 = main_cpp + extra_sources。返回 exit code。"""
    OUT.mkdir(parents=True, exist_ok=True)
    exe = OUT / f'{name}.exe'
    sources = [Path(main_cpp), *extra_sources]
    cmd = [str(CXX), *FLAGS, *[str(s) for s in sources], '-o', str(exe), *LIBS]
    if not quiet:
        print(' '.join(cmd))
    r = subprocess.run(cmd)
    if r.returncode != 0:
        print('BUILD FAILED', r.returncode)
        return r.returncode
    print(f'[OK] {exe}  {exe.stat().st_size} bytes')
    return 0


if __name__ == '__main__':
    print('这是共用模块，用 build-mp3test.py / build-mergetest.py 之类的薄壳调它。')
    sys.exit(2)
