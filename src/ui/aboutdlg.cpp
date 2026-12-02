// ui/aboutdlg.cpp —— 关于弹窗（独立文件，不改 pages.cpp 既有函数体）
//
// 结构：ctx.body 铺一层 45% 黑遮罩，中间 380x260 圆角卡片。
// 点遮罩空白处或「关闭」按钮都关掉。
#include "ui/pages.h"
#include "ui/shell.h"
#include "ui/theme.h"
#include "core/log.h"
#include "core/str.h"
#include "core/version.h"

namespace bd {

namespace {
constexpr wchar_t kFont[] = L"Microsoft YaHei UI";
constexpr float   kCardW  = 380.0f;
constexpr float   kCardH  = 260.0f;
constexpr float   kRadius = 10.0f;
} // namespace

void drawAboutDialog(PageContext& ctx) {
    Graphics& g = ctx.g;
    AppState& st = ctx.st;
    const auto& pal = theme::get(theme::isDark());
    const RectF body = ctx.body;

    // ---- 遮罩
    g.fillRect(body, theme::c(0x000000, 0.45f));

    // ---- 居中卡片
    RectF card = R(body.x + (body.w - kCardW) * 0.5f,
                   body.y + (body.h - kCardH) * 0.5f,
                   kCardW, kCardH);
    g.fillRound(card, theme::c(pal.cardBg), kRadius);
    g.strokeRound(card.shrink(0.5f), theme::c(pal.border), kRadius, 1.0f);

    const float padX = 28.0f;
    float y = card.y + 26.0f;

    // 标题
    auto* fTitle = g.fmt(kFont, 20.0f, 600, 0, 0);
    g.text(L"bilidown-ce", R(card.x + padX, y, card.w - padX * 2, 28.0f), fTitle,
           theme::c(pal.text));
    y += 32.0f;

    // 版本
    auto* fVer = g.fmt(kFont, 12.5f, 400, 0, 0);
    g.text(L"原生重构版 " + u82ws(BD_VERSION), R(card.x + padX, y, card.w - padX * 2, 20.0f), fVer,
           theme::c(pal.textMuted));
    y += 26.0f;

    // 简介
    auto* fBody = g.fmt(kFont, 13.0f, 400, 0, 0);
    g.text(L"一个简洁好用，免费纯净的 B站视频下载软件",
           R(card.x + padX, y, card.w - padX * 2, 22.0f), fBody, theme::c(pal.textSub));
    y += 24.0f;

    // 维护者（不是原作者：这个仓库是原项目的一个迭代分支）
    g.text(L"维护：LAQB", R(card.x + padX, y, card.w - padX * 2, 22.0f), fBody,
           theme::c(pal.textSub));
    y += 24.0f;

    // 免责 + 来源说明（这是原项目的重构迭代分支，不是原作者）
    auto* fSmall = g.fmt(kFont, 11.0f, 400, 0, 0);
    g.text(L"基于 bilidown 原项目重构迭代，非原作者",
           R(card.x + padX, y, card.w - padX * 2, 18.0f), fSmall, theme::c(pal.textMuted));
    g.text(L"仅供学习交流，与哔哩哔哩官方无关",
           R(card.x + padX, y + 17.0f, card.w - padX * 2, 18.0f), fSmall, theme::c(pal.textMuted));

    // ---- 底部按钮
    const float btnY = card.b() - 52.0f;
    RectF home = R(card.x + padX, btnY, 92.0f, 32.0f);
    RectF repo = R(card.x + padX + 100.0f, btnY, 92.0f, 32.0f);
    RectF close = R(card.r() - padX - 80.0f, btnY, 80.0f, 32.0f);

    if (ctx.ui.button(home, L"访问主页", true)) {
        logf("[about] open home page");
        ctx.shell.openUrl(L"https://laixinquan.github.io/");
    }
    if (ctx.ui.button(repo, L"源代码", false)) {
        logf("[about] open repo");
        ctx.shell.openUrl(L"https://github.com/LAIXINQUAN/bilidown-ce");
    }
    if (ctx.ui.button(close, L"关闭", false)) {
        logf("[about] close");
        st.aboutOpen = false;
        ctx.shell.invalidate();
    }

    // ---- 点遮罩空白处关闭（卡片外、且不是本帧刚点按钮）
    const auto& in = ctx.ui.in;
    if (in.mouseReleased && !card.has(in.relMx, in.relMy)
        && body.has(in.relMx, in.relMy)) {
        logf("[about] close by mask click");
        st.aboutOpen = false;
        ctx.shell.invalidate();
    }
}

} // namespace bd
