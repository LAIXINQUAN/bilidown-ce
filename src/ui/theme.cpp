// theme.cpp —— 调色板与派生色的实现。
// 两套配色都以 docs/CONTRACT.md 里记的原版 CSS 变量为准，改动前先核对那份文档。
#include "ui/theme.h"

namespace bd {
namespace theme {
namespace {

Palette makeLight() {
    Palette p;
    p.bg           = 0xffffff;
    p.bgAlt        = 0xfafafa;
    p.menuBg       = 0xeaeaea;
    p.menuIcon     = 0x626262;
    p.menuSvg      = 0x787878;
    p.menuActive   = 0x33a06f;
    p.menuActiveBg = 0xd2d2d2;
    p.menuHoverBg  = 0xd9d9d9;
    p.barBg        = 0xeaeaea;
    p.barIcon      = 0x929292;
    // 正文用 141414 而不是纯黑：原版在浅底上也是这个值，纯黑在 4K 屏上偏硬。
    p.text         = 0x141414;
    p.textSub      = 0x606266;
    p.textMuted    = 0x909399;
    p.border       = 0xdcdcdc;
    p.borderLight  = 0xf0f0f0;
    p.inputBg      = 0xffffff;
    p.inputBorder  = 0xb9b9b9;
    p.cardBg       = 0xffffff;
    p.cardBorder   = 0xe8e8e8;
    p.toastBg      = 0x2e2e2e;
    p.toastText    = 0xf9f9f9;
    p.scrollThumb  = 0xdcdcdc;
    p.scrollTrack  = 0xf0f0f0;
    p.logo         = 0x666666;
    return p;
}

// 深色不是把浅色整体取反：卡片要比页面底色亮一档，否则卡片边界会糊；
// 强调色沿用同一个 #33a06f，深底上对比度仍然够。
Palette makeDark() {
    Palette p;
    p.bg           = 0x1e1e1e;
    p.bgAlt        = 0x252526;
    p.menuBg       = 0x252526;
    p.menuIcon     = 0xb0b0b0;
    p.menuSvg      = 0xc0c0c0;
    p.menuActive   = 0x33a06f;
    p.menuActiveBg = 0x3a3a3a;
    p.menuHoverBg  = 0x333333;
    p.barBg        = 0x252526;
    p.barIcon      = 0xa8a8a8;
    p.text         = 0xe8e8e8;
    p.textSub      = 0xa8a8a8;
    p.textMuted    = 0x7a7a7a;
    p.border       = 0x3c3c3c;
    p.borderLight  = 0x333333;
    p.inputBg      = 0x1b1b1b;
    p.inputBorder  = 0x4a4a4a;
    p.cardBg       = 0x2a2a2a;
    p.cardBorder   = 0x3a3a3a;
    p.toastBg      = 0x3a3a3a;
    p.toastText    = 0xf9f9f9;
    p.scrollThumb  = 0x4a4a4a;
    p.scrollTrack  = 0x2a2a2a;
    p.logo         = 0x999999;
    return p;
}

// 两份调色板在进程启动时一次建好，之后只翻下标。
// 原来是函数内的 static 懒初始化，每次调用取色都要过一遍初始化 guard 检查；
// 静态数组没有这个开销，取值就是一次数组下标。
const Palette kPalettes[2] = { makeLight(), makeDark() };
std::atomic<int> gWhich{ 0 };

// 派生色的取法完全一样：从当前调色板取一个字段，配一个 alpha。
// 与其给每种颜色写一遍同样的函数体，不如记下字段位置。
Color tint(std::uint32_t Palette::*field, float a) {
    return C(kPalettes[gWhich.load(std::memory_order_relaxed)].*field, a);
}

} // namespace

const Palette& light() { return kPalettes[0]; }
const Palette& dark()  { return kPalettes[1]; }

const Palette& get(bool d) { return kPalettes[d ? 1 : 0]; }

void setDark(bool d) { gWhich.store(d ? 1 : 0, std::memory_order_relaxed); }

bool isDark() { return gWhich.load(std::memory_order_relaxed) != 0; }

Color c(std::uint32_t rgb, float a) { return C(rgb, a); }
Color accent(float a) { return C(ACCENT, a); }
Color danger(float a) { return C(DANGER, a); }

Color text(float a)    { return tint(&Palette::text, a); }
Color textSub(float a) { return tint(&Palette::textSub, a); }
Color bg(float a)      { return tint(&Palette::bg, a); }
Color card(float a)    { return tint(&Palette::cardBg, a); }
Color border(float a)  { return tint(&Palette::border, a); }

} // namespace theme
} // namespace bd
