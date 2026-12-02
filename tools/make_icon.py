#!/usr/bin/env python3
# tools/make_icon.py —— 从设计稿生成干净的、多尺寸 Windows ICO
#
# 为什么要有这一步：设计稿是在白色背景上导出的，圆角外面留了一圈约 4px
# （512 图上约 16px）的近白描边，四角还带半透明白。直接嵌进 exe 会在深色
# 任务栏上出现一圈白色光晕。这里做的是：
#
#   1. mask：从四边 flood fill，把「与边缘连通的亮像素」判成背景；
#      亮 = alpha 低 或 亮度 >= --white；再补一遍相邻过渡带（120..white）。
#   2. grow：实体向外膨胀 --grow 像素，让图标视觉尺寸回到原样（原图的白边
#      本身就是「视觉留白」，抠掉会显得变小）。膨胀优先向外，撞到画布边界
#      的像素丢弃，不缩图。
#   3. fill：膨胀出来的新像素用已知邻居的多趟均值扩散填色，不外插杂色。
#   4. feather：alpha 走两趟 3x3 高斯，边界不再有硬锯齿。
#   5. down：Lanczos 降到各尺寸，打包成 PNG 条目的 ICO（Vista+ 原生支持）。
#
# 用法：
#   python tools/make_icon.py assets/icons-src/xxx-512x512.ico assets/app.ico
#   python tools/make_icon.py --white 210 --grow 18 src.png out.ico
#
import argparse
import io
import os
import sys

import numpy as np
from PIL import Image

SIZES = [256, 128, 64, 48, 40, 32, 24, 20, 16]


def load_rgba(path):
    """读源图。ICO 只取最大的那一帧，PNG 直接读。"""
    im = Image.open(path)
    if im.format == "ICO":
        # PIL 会挑一个接近 256 的帧；为了拿到最大帧，直接问 ico 插件。
        try:
            src = im.ico.getimage((512, 512))
        except Exception:
            src = None
        if src is None:
            best = None
            for s in sorted(im.ico.sizes(), reverse=True):
                if best is None or s[0] > best[0]:
                    best = s
            src = im.ico.getimage(best) if best else im
        im = src
    return im.convert("RGBA")


def flood_bg(alpha, lum, white, soft):
    """从四边 flood fill 出与边缘连通的亮像素；再吞掉一圈相邻过渡带。"""
    h, w = lum.shape
    seed = (alpha < 16) | (lum >= white)
    bg = np.zeros((h, w), dtype=bool)

    # 只有与边缘连通的才算背景，图内部的白色高光要保留。
    stack = []
    for x in range(w):
        for y in (0, h - 1):
            if seed[y, x] and not bg[y, x]:
                bg[y, x] = True
                stack.append((y, x))
    for y in range(h):
        for x in (0, w - 1):
            if seed[y, x] and not bg[y, x]:
                bg[y, x] = True
                stack.append((y, x))

    while stack:
        y, x = stack.pop()
        for dy, dx in ((-1, 0), (1, 0), (0, -1), (0, 1)):
            ny, nx = y + dy, x + dx
            if 0 <= ny < h and 0 <= nx < w and seed[ny, nx] and not bg[ny, nx]:
                bg[ny, nx] = True
                stack.append((ny, nx))

    # 过渡带：紧贴背景、亮度在 soft..white 之间的抗锯齿像素也归背景。
    for _ in range(2):
        nb = np.zeros_like(bg)
        nb[1:, :] |= bg[:-1, :]
        nb[:-1, :] |= bg[1:, :]
        nb[:, 1:] |= bg[:, :-1]
        nb[:, :-1] |= bg[:, 1:]
        ring = nb & (~bg) & (lum >= soft)
        if not ring.any():
            break
        bg |= ring
    return bg


def dilate(mask, radius):
    """圆形结构元膨胀。纯 numpy，避免依赖 scipy。"""
    if radius <= 0:
        return mask.copy()
    h, w = mask.shape
    out = mask.copy()
    for dy in range(-radius, radius + 1):
        for dx in range(-radius, radius + 1):
            if dx * dx + dy * dy > radius * radius:
                continue
            ys = slice(max(0, dy), h + min(0, dy))
            xs = slice(max(0, dx), w + min(0, dx))
            yd = slice(max(0, -dy), h + min(0, -dy))
            xd = slice(max(0, -dx), w + min(0, -dx))
            out[ys, xs] |= mask[yd, xd]
    return out


def erode(mask, radius):
    """圆形结构元侵蚀 = 对补集膨胀再取反。"""
    return ~dilate(~mask, radius)


def spread_fill(rgb, known, target, passes=64):
    """用已知像素多趟均值扩散，把 target 里未知的颜色填上。"""
    h, w, _ = rgb.shape
    need = target & (~known)
    for _ in range(passes):
        if not need.any():
            break
        acc = np.zeros_like(rgb, dtype=np.float64)
        cnt = np.zeros((h, w), dtype=np.float64)
        kf = known.astype(np.float64)
        for dy, dx in ((-1, 0), (1, 0), (0, -1), (0, 1),
                       (-1, -1), (-1, 1), (1, -1), (1, 1)):
            ys = slice(max(0, dy), h + min(0, dy))
            xs = slice(max(0, dx), w + min(0, dx))
            yd = slice(max(0, -dy), h + min(0, -dy))
            xd = slice(max(0, -dx), w + min(0, -dx))
            k = kf[yd, xd]
            acc[ys, xs] += rgb[yd, xd] * k[..., None]
            cnt[ys, xs] += k
        got = need & (cnt > 0)
        if not got.any():
            break
        rgb[got] = (acc[got] / cnt[got][:, None]).round().astype(np.uint8)
        known |= got
        need &= ~got
    return rgb


def feather(alpha, passes=2):
    a = alpha.astype(np.float64)
    k = np.array([[1, 2, 1], [2, 4, 2], [1, 2, 1]], dtype=np.float64) / 16.0
    for _ in range(passes):
        p = np.pad(a, 1, mode="edge")
        out = np.zeros_like(a)
        for dy in range(3):
            for dx in range(3):
                out += k[dy, dx] * p[dy:dy + a.shape[0], dx:dx + a.shape[1]]
        a = out
    return a


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("source")
    ap.add_argument("out")
    ap.add_argument("--white", type=int, default=200,
                    help="亮度下限，>= 它且与边缘连通就算白底（0..255）")
    ap.add_argument("--soft", type=int, default=120,
                    help="过渡带下限，吃掉抗锯齿的白边")
    ap.add_argument("--grow", type=int, default=None,
                    help="向外膨胀像素（默认按源图边长自动：size/32）")
    ap.add_argument("--preview", default=None, help="另存一张 128 预览 PNG")
    args = ap.parse_args()

    im = load_rgba(args.source)
    w, h = im.size
    arr = np.array(im, dtype=np.uint8)
    rgb = arr[:, :, :3].astype(np.uint8)
    alpha = arr[:, :, 3].astype(np.int32)

    lum = rgb.astype(np.float64).mean(axis=2)

    bg = flood_bg(alpha, lum, args.white, args.soft)
    solid = ~bg

    grow = args.grow
    if grow is None:
        grow = max(2, round(min(w, h) / 32))

    # 先侵蚀再膨胀：原图白边和黑框之间那条抗锯齿过渡带（亮度 ~0xd0）
    # 已被 flood fill 判成背景，但它的像素本身还带着白，膨胀会把它扩散成
    # 一圈灰毛刺。先往里削 --trim 像素把过渡带整体丢掉，再膨胀 --grow 补回
    # 视觉尺寸，边界就只落在纯色像素上了。
    trim = max(1, round(grow * 0.5))
    core = erode(solid, trim)
    if core.sum() < solid.sum() * 0.5:
        core = solid          # 图太细，侵蚀会吃掉主体，放弃这一步
        trim = 0
    grown = dilate(core, grow + trim)

    rgb2 = rgb.copy()
    rgb2 = spread_fill(rgb2, core.copy(), grown)

    a = np.where(grown, 255.0, 0.0)
    a = feather(a, passes=2)
    a = np.clip(np.round(a), 0, 255).astype(np.uint8)
    # 内部实心区域不允许被打薄：用侵蚀后的 core，不用带白边的 solid
    a[core & (a < 255)] = 255

    clean = Image.fromarray(np.dstack([rgb2, a]), mode="RGBA")

    os.makedirs(os.path.dirname(os.path.abspath(args.out)) or ".", exist_ok=True)

    frames = []
    for s in SIZES:
        frames.append(clean.resize((s, s), Image.LANCZOS))

    out = os.path.abspath(args.out)
    # PIL 写 ICO 时会自己挑尺寸；显式给 sizes 保证全部写进去。
    frames[0].save(out, format="ICO", sizes=[(s, s) for s in SIZES],
                   append_images=frames[1:])

    prev = args.preview or (os.path.splitext(out)[0] + ".png")
    clean.resize((256, 256), Image.LANCZOS).save(prev)

    print("[icon] source : %s  %dx%d" % (args.source, w, h))
    print("[icon] grow   : %dpx   white>=%d  soft>=%d" % (grow, args.white, args.soft))
    print("[icon] wrote  : %s  %d bytes" % (out, os.path.getsize(out)))
    print("[icon] sizes  : %s" % ", ".join(str(s) for s in SIZES))
    print("[icon] preview: %s" % prev)


if __name__ == "__main__":
    sys.exit(main())
