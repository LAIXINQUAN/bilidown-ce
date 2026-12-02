// theme.cpp —— 调色板实现
// 色值全部取自原版 app.9bf0b7a7.css 的 :root 变量（见 docs/CONTRACT.md）。
#include "ui/theme.h"

namespace bd {
namespace theme {

namespace {

// ---------------- 浅色（= 原版 Electron 皮肤，逐项对照 CSS 变量） ----------------
Palette makeLight() {
    Palette p;
    p.bg           = 0xffffff;   // --main-bg: #fff
    p.bgAlt        = 0xfafafa;
    p.menuBg       = 0xeaeaea;   // --left-menu-bg
    p.menuIcon     = 0x626262;   // --app-left-menu-icon
    p.menuSvg      = 0x787878;   // --app-left-menu-svg
    p.menuActive   = 0x33a06f;   // --app-left-menu-active
    p.menuActiveBg = 0xd2d2d2;   // --app-left-menu-active-bg
    p.menuHoverBg  = 0xd9d9d9;   // --app-left-menu-hover-bg
    p.barBg        = 0xeaeaea;   // --app-bar-bg
    p.barIcon      = 0x929292;   // --app-bar-icon
    p.text         = 0x141414;   // --search-input / 正文
    p.textSub      = 0x606266;   // el 默认次级文字
    p.textMuted    = 0x909399;
    p.border       = 0xdcdcdc;
    p.borderLight  = 0xf0f0f0;
    p.inputBg      = 0xffffff;
    p.inputBorder  = 0xb9b9b9;   // --search-input-border
    p.cardBg       = 0xffffff;
    p.cardBorder   = 0xe8e8e8;
    p.toastBg      = 0x2e2e2e;   // --toast-bg
    p.toastText    = 0xf9f9f9;   // --toast
    p.scrollThumb  = 0xdcdcdc;   // --scroll-thumb
    p.scrollTrack  = 0xf0f0f0;   // --scroll-track
    p.logo         = 0x666666;   // --logo
    return p;
}

// ---------------- 深色（协调自浅色，accent 不变） ----------------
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

std::atomic<bool> gDark{ false };

} // namespace

const Palette& light() {
    static const Palette p = makeLight();
    return p;
}

const Palette& dark() {
    static const Palette p = makeDark();
    return p;
}

const Palette& get(bool d) { return d ? dark() : light(); }

void setDark(bool d) { gDark.store(d, std::memory_order_relaxed); }
bool isDark() { return gDark.load(std::memory_order_relaxed); }

// ---------------- 派生色 ----------------
Color c(std::uint32_t rgb, float a) { return C(rgb, a); }
Color accent(float a)   { return C(ACCENT, a); }
Color text(float a)     { return C(get(isDark()).text, a); }
Color textSub(float a)  { return C(get(isDark()).textSub, a); }
Color danger(float a)   { return C(DANGER, a); }
Color bg(float a)       { return C(get(isDark()).bg, a); }
Color card(float a)     { return C(get(isDark()).cardBg, a); }
Color border(float a)   { return C(get(isDark()).border, a); }

} // namespace theme
} // namespace bd
