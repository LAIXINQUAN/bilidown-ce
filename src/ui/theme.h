#pragma once
#include "core/base.h"

namespace bd {
namespace theme {

// 取自原版 app.9bf0b7a7.css 的 --theme: #33a06f
inline constexpr uint32_t ACCENT      = 0x33a06f;
inline constexpr uint32_t ACCENT_HI   = 0x47b483;
inline constexpr uint32_t ACCENT_LO   = 0x1f8c5b;
inline constexpr uint32_t DANGER      = 0xf56c6c;
inline constexpr uint32_t WARN        = 0xe6a23c;
inline constexpr uint32_t LINK        = 0x0071e3;

struct Palette {
    uint32_t bg          = 0xffffff;
    uint32_t bgAlt       = 0xfafafa;
    uint32_t menuBg      = 0xeaeaea;
    uint32_t menuIcon    = 0x626262;
    uint32_t menuSvg     = 0x787878;
    uint32_t menuActive  = 0x33a06f;
    uint32_t menuActiveBg= 0xd2d2d2;
    uint32_t menuHoverBg = 0xd9d9d9;
    uint32_t barBg       = 0xf5f5f5;
    uint32_t barIcon     = 0x626262;
    uint32_t text        = 0x141414;
    uint32_t textSub     = 0x606266;
    uint32_t textMuted   = 0x909399;
    uint32_t border      = 0xdcdcdc;
    uint32_t borderLight = 0xf0f0f0;
    uint32_t inputBg     = 0xffffff;
    uint32_t inputBorder = 0xb9b9b9;
    uint32_t cardBg      = 0xffffff;
    uint32_t cardBorder  = 0xe8e8e8;
    uint32_t toastBg     = 0x2e2e2e;
    uint32_t toastText   = 0xf9f9f9;
    uint32_t scrollThumb = 0xdcdcdc;
    uint32_t scrollTrack = 0xf0f0f0;
    uint32_t logo        = 0x666666;
};

const Palette& light();
const Palette& dark();
const Palette& get(bool dark);
void setDark(bool dark);
bool isDark();

// 派生色
Color c(std::uint32_t rgb, float a = 1.0f);
Color accent(float a = 1.0f);
Color text(float a = 1.0f);
Color textSub(float a = 1.0f);
Color danger(float a = 1.0f);
Color bg(float a = 1.0f);
Color card(float a = 1.0f);
Color border(float a = 1.0f);

} // namespace theme
} // namespace bd