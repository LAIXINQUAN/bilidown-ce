#!/usr/bin/env python3
"""编译 mergetest.exe —— 混流路径（runFFmpegMerge，含 -progress 降级）的验证程序。"""

import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import _build

if __name__ == '__main__':
    sys.exit(_build.build('mergetest', _build.VERIFY / 'mergetest.cpp', _build.FFMPEG_DEPS))
