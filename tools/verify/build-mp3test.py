#!/usr/bin/env python3
"""编译 mp3test.exe —— 转 mp3 路径（含 libmp3lame -> mp3_mf 回退）的验证程序。"""

import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import _build

if __name__ == '__main__':
    sys.exit(_build.build('mp3test', _build.VERIFY / 'mp3test.cpp', _build.FFMPEG_DEPS))
