#!/usr/bin/env python3
"""locateFFmpeg() 的回归驱动。

为什么要单独一个驱动：locatetest.exe 只能验「这一次挑中了谁」，而挑选逻辑
的风险点是「候选里混了坏东西」。所以这里造出三种现场，各跑一遍：

  A 假壳独占：exe 同目录 bin\\ffmpeg.exe 是个名字叫 ffmpeg、退出码 0、
    输出却不是 ffmpeg 的壳，PATH 也清空 —— 必须不采纳它。
  B 真货在场：同一个位置换成真 ffmpeg —— 必须命中它，且版本行对。
  C 空文件：同一个位置放 0 字节文件 —— 必须跳过（fileExists 都不该过）。

A 的期望写成 NOT:（而不是 NONE），因为机器上可能还留着原 Electron 版
%LOCALAPPDATA%\\Programs\\bilidown\\resources\\bin\\ffmpeg.exe，那是个好
ffmpeg，回落到它是正确行为。断言只关心「别把假壳当真的」。

用法：python tools\\verify\\locate_regression.py
退出码 0 = 全过。
"""
import os
import shutil
import subprocess
import sys
from pathlib import Path

VERIFY = Path(__file__).resolve().parent
ROOT = VERIFY.parent.parent
LOCATE = VERIFY / 'locatetest.exe'
FAKE = VERIFY / 'fakeffmpeg.exe'
SLOT = VERIFY / 'bin' / 'ffmpeg.exe'
BUILD = VERIFY / 'build-locatetest.bat'

# 场景 B 用的真货：优先随包精简包，退到 dist 里的那份。
REAL_CANDIDATES = [
    ROOT / 'build' / 'portable' / 'bin' / 'ffmpeg.exe',
    ROOT / 'dist' / 'bin' / 'ffmpeg.exe',
]

CLEAN_PATH = r'C:\Windows\System32;C:\Windows'


def say(msg=''):
    print(msg, flush=True)


def run_locate(expect, path_env=None):
    """跑 locatetest.exe，返回 (退出码, 输出文本)。"""
    env = dict(os.environ)
    if path_env is not None:
        env['PATH'] = path_env
    p = subprocess.run([str(LOCATE), expect], capture_output=True, env=env)
    raw = p.stdout + p.stderr
    try:
        text = raw.decode('utf-8')
    except UnicodeDecodeError:
        text = raw.decode('gbk', 'replace')
    return p.returncode, text.strip()


def read_version_line(text):
    for line in text.splitlines():
        if line.startswith('version='):
            return line[len('version='):]
    return ''


def main():
    if not LOCATE.exists() or not FAKE.exists():
        say(f'缺少 locatetest.exe / fakeffmpeg.exe，先编：{BUILD.name}')
        p = subprocess.run(['cmd', '/c', str(BUILD)], capture_output=True)
        if p.returncode != 0:
            say((p.stdout + p.stderr).decode('gbk', 'replace')[-2000:])
            return 1

    real = next((c for c in REAL_CANDIDATES if c.exists()), None)
    if real is None:
        say('[SKIP] 找不到任何真 ffmpeg，只跑假壳场景')
        say('       期望位置: ' + ' 或 '.join(str(c) for c in REAL_CANDIDATES))

    SLOT.parent.mkdir(parents=True, exist_ok=True)
    failures = []

    def check(name, expect, want_rc, path_env=None, want_version=None):
        rc, out = run_locate(expect, path_env)
        ok = rc == want_rc
        if ok and want_version is not None:
            ok = want_version in read_version_line(out)
        say(f'--- {name} ---')
        say(out)
        if ok:
            say('[PASS] ' + name)
        else:
            say('[FAIL] ' + name + f'（退出码 {rc}，期望 {want_rc}）')
            failures.append(name)
        say()

    try:
        # A：假壳独占。PATH 清空，把「别采纳假壳」本身当断言。
        shutil.copyfile(FAKE, SLOT)
        check('A 假壳独占（PATH 干净）', f'NOT:{SLOT}', 0, path_env=CLEAN_PATH)

        # C：0 字节。fileExists 就该拦住，连 -version 都不跑。
        SLOT.write_bytes(b'')
        check('C 零字节文件', f'NOT:{SLOT}', 0, path_env=CLEAN_PATH)

        # B：真货在场，必须精确命中，且版本行里带 Copyright。
        if real is not None:
            shutil.copyfile(real, SLOT)
            check('B 真 ffmpeg 在场', str(SLOT), 0,
                  path_env=CLEAN_PATH, want_version='Copyright')
    finally:
        SLOT.unlink(missing_ok=True)
        # bin 空了就删掉，别在仓库里留一个空目录。
        try:
            SLOT.parent.rmdir()
        except OSError:
            pass

    if failures:
        say(f'=== FAILED（{len(failures)} 项）: ' + ', '.join(failures) + ' ===')
        return 1
    say('=== LOCATE PASSED ===')
    return 0


if __name__ == '__main__':
    sys.exit(main())
