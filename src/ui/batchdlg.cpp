// ui/batchdlg.cpp —— 待下载的批量面板
//
// 交互约定：
//   · 下载页「待下载」tab 上每张卡左侧有勾选框（见 dlpage.cpp），工具条「批量」按钮打开本面板。
//   · 面板里改的三组东西互不影响，点「应用」时按需分别下发：
//       1) 画质 / 音质   -> Shell::applyBatchQuality（只对 Queued/Paused 生效，会重新取流）
//       2) 仅下载音频     -> Shell::applyBatchMode（切成/切回 mp3）
//       3) 附加产物       -> 直接改 extras 掩码 + Shell::applyBatchExtras 立刻补下
//   · 画质/音质选中「不改」时下发 0，Shell 侧会沿用任务原来的值。
#include "ui/pages.h"
#include "ui/shell.h"
#include "ui/theme.h"
#include "bili/api.h"
#include "core/log.h"
#include "core/str.h"

#include <string>
#include <vector>

namespace bd {

namespace {
constexpr wchar_t kFont[] = L"Microsoft YaHei UI";
constexpr float   kCardW  = 460.0f;
constexpr float   kCardH  = 430.0f;
constexpr float   kRadius = 10.0f;

constexpr int kQnList[]   = { 127, 126, 125, 120, 116, 112, 80, 74, 64, 32, 16 };
constexpr int kAqList[]   = { 192, 132, 64 };

// 附加产物：与 dl/extras.h 的位掩码对齐
struct ExtraOpt { uint32_t bit; const wchar_t* label; };
constexpr ExtraOpt kExtras[] = {
    { 1u << 0, L"封面" },
    { 1u << 1, L"弹幕 xml" },
    { 1u << 2, L"弹幕 ass" },
    { 1u << 3, L"nfo 刮削" },
    { 1u << 5, L"音乐 mp3" },
};
constexpr int kExtraOptCount = static_cast<int>(sizeof(kExtras) / sizeof(kExtras[0]));

// 字幕单独一组：一种语言可以同时出多份
struct SubOpt { const wchar_t* label; int kind; };   // kind 0=srt 1=ass 2=xml
constexpr SubOpt kSubOpts[] = { { L"srt", 0 }, { L"ass", 1 }, { L"xml", 2 } };
constexpr int kSubOptCount = static_cast<int>(sizeof(kSubOpts) / sizeof(kSubOpts[0]));

// 面板状态跨帧存活（每帧 UI 都重建，只能放静态）
struct BatchState {
    bool open = false;
    int  qn = 0;        // 0 = 不改
    int  aq = 0;        // 0 = 不改
    int  mode = 0;      // 0 = 不改 / 1 = 仅下载音频 / 2 = 下载视频
    uint32_t extrasMask = 0;
    bool extrasTouched = false;
    bool subSrt = true;
    bool subAss = false;
    bool subXml = false;
    bool subTouched = false;
};
BatchState& bs() { static BatchState s; return s; }

void resetState() {
    BatchState& s = bs();
    s.qn = 0;
    s.aq = 0;
    s.mode = 0;
    s.extrasMask = 0;
    s.extrasTouched = false;
    s.subSrt = true;
    s.subAss = false;
    s.subXml = false;
    s.subTouched = false;
}

// 小圆角按钮：返回是否点了
bool pillBtn(UI& ui, Graphics& g, const RectF& r, const std::wstring& label, bool sel) {
    const auto& pal = theme::get(theme::isDark());
    const bool hov = ui.hovered(r);
    g.fillRound(r, sel ? theme::c(theme::ACCENT, 0.16f)
                       : theme::c(hov ? pal.borderLight : pal.bgAlt, 1.0f), 13.0f);
    g.strokeRound(r, sel ? theme::c(theme::ACCENT, 0.65f) : theme::c(pal.border), 13.0f, 1.0f);
    auto* f = g.fmt(kFont, 12.0f, sel ? 500 : 400, 1, 1);
    g.text(label, r, f, sel ? theme::c(theme::ACCENT) : theme::c(pal.textSub));
    return hov && ui.in.mouseReleased && r.has(ui.in.relMx, ui.in.relMy);
}
} // namespace

void drawBatchDialog(PageContext& ctx) {
    Graphics& g = ctx.g;
    UI& ui = ctx.ui;
    AppState& st = ctx.st;
    const auto& pal = theme::get(theme::isDark());
    const RectF body = ctx.body;
    BatchState& s = bs();

    // ---- 遮罩
    g.fillRect(body, theme::c(0x000000, 0.45f));

    // ---- 居中卡片
    RectF card = R(body.x + (body.w - kCardW) * 0.5f,
                   body.y + (body.h - kCardH) * 0.5f,
                   kCardW, kCardH);
    if (card.y < body.y + 8.0f) card.y = body.y + 8.0f;
    g.fillRound(card, theme::c(pal.cardBg), kRadius);
    g.strokeRound(card.shrink(0.5f), theme::c(pal.border), kRadius, 1.0f);
    g.pushClip(card.shrink(1.0f));

    const float padX = 24.0f;
    const float innerW = card.w - padX * 2.0f;
    float y = card.y + 20.0f;

    // ---- 标题
    {
        auto* fTitle = g.fmt(kFont, 17.0f, 600, 0, 0);
        g.text(L"批量调整", R(card.x + padX, y, innerW, 26.0f), fTitle, theme::c(pal.text));
        y += 26.0f;

        const int n = static_cast<int>(st.dlSel.size());
        auto* fSub = g.fmt(kFont, 12.0f, 400, 0, 0);
        std::wstring sub = n > 0 ? (L"已勾选 " + std::to_wstring(n) + L" 个任务，只对「待下载」里的排队/暂停任务生效")
                                 : std::wstring(L"还没勾选任务：先在列表里勾上再回来");
        g.text(sub, R(card.x + padX, y, innerW, 20.0f), fSub, theme::c(pal.textMuted));
        y += 26.0f;
    }

    g.fillRect(R(card.x + padX, y, innerW, 1.0f), theme::c(pal.border));
    y += 14.0f;

    // ---- 画质
    {
        auto* lf = g.fmt(kFont, 12.5f, 400, 0, 1);
        g.text(L"视频画质", R(card.x + padX, y, 90.0f, 24.0f), lf, theme::c(pal.textSub));

        float cx = card.x + padX + 92.0f;
        const float right = card.x + padX + innerW;
        float cy = y;

        auto place = [&](const std::wstring& lab, bool sel, int value) {
            auto* f = g.fmt(kFont, 12.0f, 400, 1, 1);
            const float w = g.textWidth(lab, f) + 22.0f;
            if (cx + w > right && cx > card.x + padX + 92.0f) { cx = card.x + padX + 92.0f; cy += 30.0f; }
            RectF r = R(cx, cy, w, 24.0f);
            if (pillBtn(ui, g, r, lab, sel)) {
                s.qn = value;
                ctx.shell.invalidate();
            }
            cx = r.r() + 6.0f;
        };

        place(L"不改", s.qn == 0, 0);
        for (int qn : kQnList) place(u82ws(qualityLabel(qn)), s.qn == qn, qn);
        y = cy + 32.0f;
    }

    // ---- 音质
    {
        auto* lf = g.fmt(kFont, 12.5f, 400, 0, 1);
        g.text(L"音频音质", R(card.x + padX, y, 90.0f, 24.0f), lf, theme::c(pal.textSub));

        float cx = card.x + padX + 92.0f;
        float cy = y;
        auto place = [&](const std::wstring& lab, bool sel, int value) {
            auto* f = g.fmt(kFont, 12.0f, 400, 1, 1);
            const float w = g.textWidth(lab, f) + 22.0f;
            RectF r = R(cx, cy, w, 24.0f);
            if (pillBtn(ui, g, r, lab, sel)) {
                s.aq = value;
                ctx.shell.invalidate();
            }
            cx = r.r() + 6.0f;
        };
        place(L"不改", s.aq == 0, 0);
        for (int aq : kAqList) place(u82ws(audioQnLabel(aq)), s.aq == aq, aq);
        y = cy + 32.0f;
    }

    // ---- 下载形态
    {
        auto* lf = g.fmt(kFont, 12.5f, 400, 0, 1);
        g.text(L"下载内容", R(card.x + padX, y, 90.0f, 24.0f), lf, theme::c(pal.textSub));

        float cx = card.x + padX + 92.0f;
        const float cy = y;
        const wchar_t* labels[3] = { L"不改", L"仅音频 mp3", L"视频 + 音频" };
        for (int i = 0; i < 3; ++i) {
            auto* f = g.fmt(kFont, 12.0f, 400, 1, 1);
            const float w = g.textWidth(labels[i], f) + 22.0f;
            RectF r = R(cx, cy, w, 24.0f);
            if (pillBtn(ui, g, r, labels[i], s.mode == i)) {
                s.mode = i;
                ctx.shell.invalidate();
            }
            cx = r.r() + 6.0f;
        }
        y = cy + 32.0f;
    }

    // ---- 附加产物
    {
        auto* lf = g.fmt(kFont, 12.5f, 400, 0, 1);
        g.text(L"补下载项", R(card.x + padX, y, 90.0f, 24.0f), lf, theme::c(pal.textSub));

        float cx = card.x + padX + 92.0f;
        const float right = card.x + padX + innerW;
        float cy = y;
        for (int i = 0; i < kExtraOptCount; ++i) {
            auto* f = g.fmt(kFont, 12.0f, 400, 1, 1);
            const float w = g.textWidth(kExtras[i].label, f) + 22.0f;
            if (cx + w > right && cx > card.x + padX + 92.0f) { cx = card.x + padX + 92.0f; cy += 30.0f; }
            RectF r = R(cx, cy, w, 24.0f);
            const bool sel = (s.extrasMask & kExtras[i].bit) != 0;
            if (pillBtn(ui, g, r, kExtras[i].label, sel)) {
                s.extrasMask ^= kExtras[i].bit;
                s.extrasTouched = true;
                ctx.shell.invalidate();
            }
            cx = r.r() + 6.0f;
        }
        y = cy + 32.0f;
    }

    // ---- 字幕格式（位 1<<4 的细分）
    {
        auto* lf = g.fmt(kFont, 12.5f, 400, 0, 1);
        g.text(L"字幕格式", R(card.x + padX, y, 90.0f, 24.0f), lf, theme::c(pal.textSub));

        float cx = card.x + padX + 92.0f;
        const float cy = y;
        auto place = [&](const wchar_t* lab, bool& flag) {
            auto* f = g.fmt(kFont, 12.0f, 400, 1, 1);
            const float w = g.textWidth(lab, f) + 22.0f;
            RectF r = R(cx, cy, w, 24.0f);
            if (pillBtn(ui, g, r, lab, flag)) {
                flag = !flag;
                s.subTouched = true;
                if (!s.subSrt && !s.subAss && !s.subXml) s.subSrt = true;   // 至少留一个
                if (!(s.extrasMask & (1u << 4))) {
                    s.extrasMask |= (1u << 4);                             // 勾格式就等于要字幕
                    s.extrasTouched = true;
                }
                ctx.shell.invalidate();
            }
            cx = r.r() + 6.0f;
        };
        place(L"srt", s.subSrt);
        place(L"ass", s.subAss);
        place(L"xml", s.subXml);
        y = cy + 32.0f;
    }

    // ---- 底部按钮
    const float btnY = card.b() - 52.0f;
    RectF applyR = R(card.x + padX, btnY, 120.0f, 34.0f);
    RectF closeR = R(card.r() - padX - 88.0f, btnY, 88.0f, 34.0f);

    const int selCount = static_cast<int>(st.dlSel.size());
    const bool canApply = selCount > 0 &&
        (s.qn != 0 || s.aq != 0 || s.mode != 0 || (s.extrasTouched && s.extrasMask != 0));

    if (ui.button(applyR, L"应用到已选", true,
                  canApply)) {
        if (selCount > 0) {
            const std::vector<int> ids = st.dlSel;
            if (s.qn != 0 || s.aq != 0) {
                ctx.shell.applyBatchQuality(ids, s.qn, s.aq);
            }
            if (s.mode == 1) {
                ctx.shell.applyBatchMode(ids, true);
            } else if (s.mode == 2) {
                ctx.shell.applyBatchMode(ids, false);
            }
            if (s.extrasTouched && s.extrasMask != 0) {
                for (int id : ids) setExtras(id, extrasOf(id) | s.extrasMask);
                SubtitleOpts so;
                so.srt = s.subSrt;
                so.ass = s.subAss;
                so.xml = s.subXml;
                ctx.shell.applyBatchExtras(ids, s.extrasMask, so);
            }
            logf("[batch] apply ids=%d qn=%d aq=%d mode=%d extras=0x%X sub=%d%d%d",
                 selCount, s.qn, s.aq, s.mode, static_cast<unsigned>(s.extrasMask),
                 s.subSrt ? 1 : 0, s.subAss ? 1 : 0, s.subXml ? 1 : 0);
        }
        resetState();
        st.batchOpen = false;
        ctx.shell.invalidate();
    }
    if (ui.button(closeR, L"取消", false)) {
        resetState();
        st.batchOpen = false;
        ctx.shell.invalidate();
    }

    // ---- 清空勾选（放在左下角，方便一键重来）
    RectF clearR = R(closeR.x - 96.0f, btnY, 88.0f, 34.0f);
    if (ui.button(clearR, L"清空勾选", false, selCount > 0)) {
        st.dlSelClear();
        ctx.shell.invalidate();
    }

    g.popClip();

    // ── 打开面板的那一帧：mouseReleased 还停在「点了『批量』」这件事上，
    //    不吞掉它，下面「点空白关闭」会立刻命中，面板一闪而过。
    const bool swallow = st.batchJustOpened;
    st.batchJustOpened = false;

    // 点遮罩空白处关闭
    const auto& in = ctx.ui.in;
    if (!swallow && in.mouseReleased && !card.has(in.relMx, in.relMy) && body.has(in.relMx, in.relMy)) {
        resetState();
        st.batchOpen = false;
        ctx.shell.invalidate();
    }
}

} // namespace bd
