#!/usr/bin/env python3
"""编译 remux 独立校验程序。

为什么要单独一个 exe
    remux 的正确性要能脱离主程序验证。塞进 bilidown.exe 里测，就成了
    「用主程序的代码证明主程序对」—— 反而看不出问题出在 remux 还是调用方。
    这个 exe 只做一件事：拿两个分片，跑一遍 remuxFragmentedMp4，吐个 mp4。

用法
    python tools/verify/build-remuxtest.py

退出码就是编译器退出码；产物 tools/verify/remuxtest.exe。
"""

import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
LLVM = Path(r'E:\bilidown-re\toolchain\llvm\llvm-mingw-20261117-ucrt-x86_64\bin')
CXX = LLVM / 'clang++.exe'
OUT = ROOT / 'tools' / 'verify' / 'remuxtest.exe'

SOURCES = [
    'tools/verify/remuxtest.cpp',
    'src/dl/mp4remux.cpp',
    'src/core/json.cpp',      # settings.cpp 依赖 JsonValue
    'src/core/log.cpp',
    'src/core/settings.cpp',   # log.cpp 引用 Settings::get().maxLogMb，必须带
    'src/core/str.cpp',
]

# 链接项与主程序保持同一套：多出来的库往往是协议/系统服务的依赖，
# 少一个不会当场报错，而是在某个分支上崩 —— 所以照抄主构建。
LIBS = ['-lole32', '-luuid', '-lshell32', '-lshlwapi', '-luser32']


def main():
    if not CXX.exists():
        print(f'[FAIL] 找不到编译器 {CXX}')
        return 2

    cmd = [
        str(CXX), '-std=c++23', '-O2', '-municode',
        '-Isrc', '-Ithird_party',
        *SOURCES,
        '-o', str(OUT),
        '-static', '-static-libgcc',
        *LIBS,
    ]

    proc = subprocess.run(cmd, cwd=str(ROOT))
    if proc.returncode != 0:
        print(f'[FAIL] 编译失败 exit={proc.returncode}')
        return proc.returncode

    if not OUT.exists():
        print('[FAIL] 编译返回 0 但没有产物')
        return 1

    print(f'[OK] {OUT.relative_to(ROOT)}  {OUT.stat().st_size} bytes')
    return 0


if __name__ == '__main__':
    sys.exit(main())
