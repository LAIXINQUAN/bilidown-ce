// ============================================================================
//  pages.cpp —— bilidown-native 的搜索页 / 账号页 / 设置页
//
//  只负责 ctx.body 内部的绘制：背景、左侧菜单、标题栏由 shell.cpp 负责。
//  所有副作用都走 Shell 现成接口（startParse / startDownload / pollLogin ...），
//  绘制函数里绝不发起阻塞网络请求。
//
//  下载页在 dlpage.cpp（卡片样式对齐原版 Electron 版）。
// ============================================================================

#include "ui/pages.h"
#include "core/log.h"
#include "ui/shell.h"
#include "ui/theme.h"
#include "core/str.h"
#include "core/settings.h"
#include "core/version.h"
#include "bili/api.h"
#include "dl/ffmpeg.h"
#include <dl/downloader.h>

#include <objbase.h>
#include <shobjidl.h>
#include <algorithm>
#include <cmath>
#include <ctime>
#include <cwchar>
#include <string>
#include <unordered_map>
#include <vector>

namespace bd {
namespace {

// ---------------------------------------------------------------- 常量
constexpr float kPadX = 24.0f;                       // 页面左/上内边距
constexpr wchar_t kFont[] = L"Microsoft YaHei UI";   // 全局正文字体

// 画质候选：从高到低（与原版 videoQnVipMapping + videoQnLoginMapping 的并集一致）
constexpr int kQnList[] = { 127, 126, 125, 120, 116, 112, 80, 74, 64, 32, 16 };
// 音质候选：原版 setting 页 64K / 132K / 192K
constexpr int kAudioQnList[] = { 192, 132, 64 };

// ---------------------------------------------------------------- 文本工具
// 按像素宽度截断，超宽补省略号。f 必须已是目标字号。
std::wstring ellipsize(Graphics& g, const std::wstring& s, IDWriteTextFormat* f, float maxW) {
    if (s.empty() || maxW <= 1.0f) return std::wstring();
    if (g.textWidth(s, f) <= maxW) return s;

    const std::wstring tail = L"…";
    float tailW = g.textWidth(tail, f);
    if (tailW >= maxW) return tail;

    int lo = 0, hi = static_cast<int>(s.size());
    while (lo < hi) {
        int mid = (lo + hi + 1) / 2;
        if (g.textWidth(s.substr(0, static_cast<size_t>(mid)), f) + tailW <= maxW) lo = mid;
        else hi = mid - 1;
    }
    return s.substr(0, static_cast<size_t>(lo)) + tail;
}

// 画到 rect 里并做一次宽度截断（rect 自身不带裁剪时用）
void textFit(Graphics& g, const std::wstring& s, const RectF& r, IDWriteTextFormat* f, Color c) {
    g.text(ellipsize(g, s, f, r.w), r, f, c);
}

// ---------------------------------------------------------------- 图片
// 原版封面/二维码都是 HTTP 图片。缓存只放在 Graphics 里（d2d.cpp 的 Cache::imgs），
// 那里 shutdown() 会随 RT 一起释放 bitmap。
// 这里曾另有一层 static map 缓存同一批 ID2D1Bitmap*：RT 重建时 Graphics 会 Release
// 掉旧图，外层 map 若还留着指针（新 RT 恰好分配到同一地址时会误判「没换」），
// DrawBitmap 就会读悬空内存。所以只做透传，不做第二次缓存。
ID2D1Bitmap* cachedImage(Graphics& g, const std::wstring& path) {
    if (path.empty()) return nullptr;
    return g.loadImage(path);   // 失败返回 nullptr；Graphics 内部同样缓存，避免每帧重解
}

// ---------------------------------------------------------------- 基础控件
// 转圈 spinner：8 个点绕圈，按 UI::nowSeconds() 步进
void drawSpinner(Graphics& g, float cx, float cy, float radius) {
    int step = static_cast<int>(UI::nowSeconds() * 8.0) & 7;
    for (int i = 0; i < 8; ++i) {
        float ang = -1.5707964f + static_cast<float>(i) * 0.7853982f;  // 从 12 点开始
        int dist = (step - i + 8) % 8;
        float a = 0.12f + 0.88f * (1.0f - static_cast<float>(dist) / 8.0f);
        float px = cx + std::cos(ang) * radius;
        float py = cy + std::sin(ang) * radius;
        g.fillCircle(px, py, 3.4f, theme::accent(a));
    }
}

// chip（画质 / 音质 / 分P 选项）的宽度
float chipWidth(Graphics& g, const std::wstring& label, float fontSize, bool withLock) {
    auto* f = g.fmt(kFont, fontSize, 400, 0, 1);
    return g.textWidth(label, f) + 26.0f + (withLock ? 20.0f : 0.0f);
}

void drawChip(UI& ui, Graphics& g, const RectF& r, const std::wstring& label,
              float fontSize, bool sel, bool locked) {
    const auto& pal = theme::get(theme::isDark());
    bool hov = ui.hovered(r);

    Color bg = theme::c(pal.bgAlt);
    if (sel)                 bg = theme::c(theme::ACCENT, 0.12f);
    else if (hov && !locked) bg = theme::c(pal.borderLight);
    if (locked)              bg = theme::c(pal.bgAlt, 0.55f);

    Color bd = sel ? theme::c(theme::ACCENT) : theme::c(pal.border);
    if (locked) bd = theme::c(pal.border, 0.55f);

    Color fg = theme::c(pal.textSub);
    if (sel)    fg = theme::c(theme::ACCENT);
    if (locked) fg = theme::c(pal.textMuted, 0.5f);

    g.fillRound(r, bg, 6.0f);
    g.strokeRound(r, bd, 6.0f, sel ? 1.4f : 1.0f);

    auto* f = g.fmt(kFont, fontSize, sel ? 500 : 400, 1, 1);
    g.text(label, r, f, fg);

    if (locked) {
        auto* lf = g.fmt(L"Segoe MDL2 Assets", 10.0f, 400, 1, 1);
        g.text(L"\uE72E", R(r.r() - 22.0f, r.y, 16.0f, r.h), lf,
               theme::c(pal.textMuted, 0.55f));
    }
}

bool chipHit(UI& ui, const RectF& r, bool locked, bool interactive) {
    if (!interactive || locked) return false;
    return ui.in.mouseReleased && ui.hovered(r) && r.has(ui.in.relMx, ui.in.relMy);
}

// 小灰按钮
bool smallBtn(UI& ui, Graphics& g, const RectF& r, const std::wstring& label,
              bool enabled = true, bool interactive = true) {
    const auto& pal = theme::get(theme::isDark());
    bool hov = interactive && enabled && ui.hovered(r);
    g.fillRound(r, hov ? theme::c(pal.borderLight) : theme::c(pal.bgAlt), 6.0f);
    g.strokeRound(r, theme::c(pal.border), 6.0f, 1.0f);
    auto* f = g.fmt(kFont, 12.0f, 400, 1, 1);
    g.text(label, r, f, enabled ? theme::c(pal.textSub) : theme::c(pal.textMuted, 0.55f));
    return enabled && hov && ui.in.mouseReleased && r.has(ui.in.relMx, ui.in.relMy);
}

// - n + 步进器：28 | 76 | 28
bool stepper(UI& ui, Graphics& g, float x, float y, int& v, int lo, int hi) {
    const auto& pal = theme::get(theme::isDark());
    const float bh = 28.0f;
    bool changed = false;

    RectF minus = R(x, y, bh, bh);
    RectF box   = R(x + bh, y, 76.0f, bh);
    RectF plus  = R(x + bh + 76.0f, y, bh, bh);

    bool canMinus = v > lo;
    bool canPlus  = v < hi;

    if (smallBtn(ui, g, minus, L"−", canMinus) && canMinus) { --v; changed = true; }
    if (smallBtn(ui, g, plus,  L"+", canPlus)  && canPlus)  { ++v; changed = true; }

    g.fillRound(box, theme::c(pal.inputBg), 0.0f);
    g.strokeRect(box, theme::c(pal.border), 1.0f);
    auto* f = g.fmt(kFont, 14.0f, 500, 1, 1);
    g.text(std::to_wstring(v), box, f, theme::c(pal.text));
    return changed;
}

// 深色气泡提示（--toop-tip-bg:#3c3c3c）
void drawTooltip(Graphics& g, const RectF& body, float x, float y, const std::wstring& s) {
    auto* f = g.fmt(kFont, 12.0f, 400, 0, 1);
    float tw = g.textWidth(s, f) + 20.0f;
    float th = 26.0f;
    float tx = x;
    if (tx + tw > body.r() - 4.0f) tx = body.r() - 4.0f - tw;
    if (tx < body.x + 4.0f) tx = body.x + 4.0f;
    float ty = y - th - 6.0f;
    if (ty < body.y + 4.0f) ty = y + 24.0f;

    RectF r = R(tx, ty, tw, th);
    g.fillRound(r, theme::c(0x3c3c3c, 0.96f), 6.0f);
    g.text(s, r, f, theme::c(0xffffff));
}

// unix 秒 -> 2026-12-01
std::wstring dateText(int64_t sec) {
    if (sec <= 0) return std::wstring();
    std::time_t t = static_cast<std::time_t>(sec);
    std::tm tmv{};
    if (localtime_s(&tmv, &t) != 0) return std::wstring();
    wchar_t buf[32];
    std::swprintf(buf, 32, L"%04d-%02d-%02d", tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday);
    return std::wstring(buf);
}

// ffmpeg 探测只做一次（每帧去查文件系统太浪费）
const FFmpegInfo& ffmpegCached() {
    static FFmpegInfo info = locateFFmpeg();
    return info;
}

// 选目录：IFileDialog + FOS_PICKFOLDERS（CoInitialize 由 main 做过）
bool pickFolder(std::wstring& out) {
    IFileOpenDialog* dlg = nullptr;
    HRESULT hr = CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER,
                                  IID_PPV_ARGS(&dlg));
    if (FAILED(hr) || dlg == nullptr) return false;

    bool ok = false;
    DWORD opts = 0;
    if (SUCCEEDED(dlg->GetOptions(&opts))) {
        dlg->SetOptions(opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
    }
    if (SUCCEEDED(dlg->Show(nullptr))) {
        IShellItem* item = nullptr;
        if (SUCCEEDED(dlg->GetResult(&item)) && item != nullptr) {
            PWSTR p = nullptr;
            if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &p)) && p != nullptr) {
                out = p;
                CoTaskMemFree(p);
                ok = true;
            }
            item->Release();
        }
    }
    dlg->Release();
    return ok;
}

// 画质锁：未登录锁 80+，非大会员锁 112+
bool qnLocked(int qn, bool login, bool vip) {
    if (!login) return qn >= 80;
    return !vip && qn >= 112;
}

static constexpr char kIdSearch[] = "p100-search";

// ============================================================================
//  多选列表：分P / 合集（条目数 > 1 时展开）
// ============================================================================
void drawPickList(PageContext& ctx, float x0, float cw, float top) {
    Graphics& g = ctx.g;
    UI& ui = ctx.ui;
    AppState& st = ctx.st;
    const auto& pal = theme::get(st.dark);
    const RectF body = ctx.body;
    const int n = static_cast<int>(st.pickItems.size());
    if (n <= 0) return;

    // ---- 顶部：已选择 [ n / total ] + 全选
    {
        auto* hf = g.fmt(kFont, 12.5f, 400, 0, 1);
        std::wstring s = L"已选择 [ " + std::to_wstring(st.pickCount()) + L" / " +
                         std::to_wstring(n) + L" ]";
        g.text(s, R(x0, top, cw - 90.0f, 22.0f), hf, theme::c(pal.textSub));

        RectF allR = R(x0 + cw - 68.0f, top, 68.0f, 22.0f);
        auto* cf = g.fmt(kFont, 12.0f, 400, 0, 1);
        g.text(L"全选", R(allR.x, allR.y, allR.w - 26.0f, allR.h), cf, theme::c(pal.textSub));

        RectF box = R(allR.r() - 20.0f, allR.y + 1.0f, 18.0f, 18.0f);
        const bool allSel = st.pickAllSelected();
        const bool hov = ui.hovered(allR);
        g.fillRound(box, allSel ? theme::c(theme::ACCENT) : theme::c(0x000000, 0.0f), 4.0f);
        g.strokeRound(box, allSel ? theme::c(theme::ACCENT) : theme::c(pal.border), 4.0f, 1.4f);
        if (allSel) {
            auto* kf = g.fmt(L"Segoe MDL2 Assets", 10.0f, 400, 1, 1);
            g.text(L"\uE73E", box, kf, theme::c(0xffffff));
        }
        if (hov && ui.in.mouseReleased && allR.has(ui.in.relMx, ui.in.relMy)) {
            const char v = allSel ? 0 : 1;
            for (char& c : st.pickSel) c = v;
            ctx.shell.invalidate();
        }
    }

    // ---- 列表
    const float y0 = top + 30.0f;
    const float availH = body.b() - y0 - 56.0f;
    const float listH = availH > 72.0f ? availH : 72.0f;
    RectF listR = R(x0, y0, cw, listH);

    const float rowH = 40.0f, gap = 6.0f;
    const float contentH = static_cast<float>(n) * (rowH + gap) - gap;
    float maxScroll = contentH - listR.h;
    if (maxScroll < 0.0f) maxScroll = 0.0f;

    if (ui.hovered(listR) && ui.in.wheel != 0.0f) st.pickScroll -= ui.in.wheel * 64.0f;
    if (st.pickScroll < 0.0f) st.pickScroll = 0.0f;
    if (st.pickScroll > maxScroll) st.pickScroll = maxScroll;

    g.pushClip(listR);
    auto* rf = g.fmt(kFont, 13.0f, 400, 0, 1);
    auto* df = g.fmt(kFont, 11.5f, 400, 2, 1);
    for (int i = 0; i < n; ++i) {
        float ry = listR.y + static_cast<float>(i) * (rowH + gap) - st.pickScroll;
        if (ry + rowH < listR.y - 4.0f || ry > listR.b() + 4.0f) continue;

        RectF row = R(listR.x, ry, listR.w - 10.0f, rowH);
        const bool on = (i < static_cast<int>(st.pickSel.size())) && st.pickSel[i] != 0;
        const bool hov = ui.hovered(row);

        g.fillRound(row, on ? theme::c(theme::ACCENT, 0.10f)
                            : theme::c(pal.bgAlt, hov ? 1.0f : 0.8f), 6.0f);
        g.strokeRound(row, on ? theme::c(theme::ACCENT, 0.55f) : theme::c(pal.cardBorder),
                      6.0f, 1.0f);

        RectF box = R(row.x + 12.0f, row.y + (rowH - 18.0f) * 0.5f, 18.0f, 18.0f);
        g.fillRound(box, on ? theme::c(theme::ACCENT) : theme::c(0x000000, 0.0f), 4.0f);
        g.strokeRound(box, on ? theme::c(theme::ACCENT) : theme::c(pal.border), 4.0f, 1.4f);
        if (on) {
            auto* kf = g.fmt(L"Segoe MDL2 Assets", 10.0f, 400, 1, 1);
            g.text(L"\uE73E", box, kf, theme::c(0xffffff));
        }

        const PickItem& it = st.pickItems[i];
        std::wstring lab = L"第 " + std::to_wstring(it.page) + L" 集｜" + u82ws(it.title);
        const float durW = 56.0f;
        const float tx = box.r() + 12.0f;
        const float tw = row.r() - 12.0f - durW - 8.0f - tx;
        textFit(g, lab, R(tx, row.y, tw > 20.0f ? tw : 20.0f, rowH), rf, theme::c(pal.text));
        if (it.duration > 0) {
            g.text(u82ws(humanTime(it.duration)),
                   R(row.r() - 12.0f - durW, row.y, durW, rowH), df, theme::c(pal.textMuted));
        }

        if (hov && ui.in.mouseReleased && row.has(ui.in.relMx, ui.in.relMy) &&
            i < static_cast<int>(st.pickSel.size())) {
            st.pickSel[i] = st.pickSel[i] ? 0 : 1;
            ctx.shell.invalidate();
        }
    }
    g.popClip();

    // ---- 滚动条
    if (maxScroll > 0.5f) {
        RectF track = R(listR.r() - 6.0f, listR.y, 6.0f, listR.h);
        st.pickScroll = ui.scrollbar("p100-pick", track, contentH, listR.h, st.pickScroll);
        if (st.pickScroll < 0.0f) st.pickScroll = 0.0f;
        if (st.pickScroll > maxScroll) st.pickScroll = maxScroll;
    }

    // ---- 底部：下一步
    RectF nextR = R(x0 + cw - 120.0f, body.b() - 44.0f, 120.0f, 40.0f);
    const bool can = st.pickCount() > 0;
    const bool nh = can && ui.hovered(nextR);
    g.fillRound(nextR, theme::c(theme::ACCENT, can ? (nh ? 0.95f : 0.85f) : 0.45f), 8.0f);
    auto* bf = g.fmt(kFont, 14.0f, 500, 1, 1);
    g.text(L"下一步", nextR, bf, theme::c(0xffffff, can ? 1.0f : 0.62f));
    if (can && nh && ui.in.mouseReleased && nextR.has(ui.in.relMx, ui.in.relMy)) {
        st.pickConfirmed = true;
        ctx.shell.invalidate();
    }
}

// ============================================================================
//  确认卡：选完条目（单视频也一样）后不再进独立画质/音质页，
//  在这里一次性确认，直接入队。
// ============================================================================
void drawConfirmCard(PageContext& ctx, const VideoInfo& vi, float top) {
    Graphics& g = ctx.g;
    UI& ui = ctx.ui;
    AppState& st = ctx.st;
    const auto& pal = theme::get(st.dark);
    const RectF body = ctx.body;

    const float x0 = body.x + kPadX;
    const float cw = body.w - kPadX * 2.0f;

    const int picked = st.pickCount();
    if (picked <= 0) return;

    const bool login = st.user.isLogin;
    const bool vip   = st.user.vipStatus > 0;
    const int  selQn = st.selectedQn > 0 ? st.selectedQn : ctx.shell.cfg().videoQn;
    const int  selAq = st.selectedAudioQn > 0 ? st.selectedAudioQn : ctx.shell.cfg().audioQn;

    // 高度按内容累加，最后和可视高度取小
    float need = 18.0f + 26.0f + 22.0f + 14.0f + 24.0f + 32.0f;
    if (!st.onlyAudio) need += 24.0f + 32.0f;
    need += 26.0f + 20.0f + 52.0f + 16.0f;

    RectF card = R(x0, top, cw, need);
    if (card.b() > body.b() - 8.0f) card.h = std::max(140.0f, body.b() - 8.0f - card.y);

    g.fillRound(card, theme::c(pal.cardBg), 10.0f);
    g.strokeRound(card, theme::c(pal.cardBorder), 10.0f, 1.0f);
    g.pushClip(card.shrink(1.0f));

    const float padX = 20.0f;
    float y = card.y + 18.0f;

    // ---- 标题
    auto* hf = g.fmt(kFont, 16.5f, 600, 0, 1);
    g.text(L"确认下载", R(card.x + padX, y, card.w - padX * 2.0f, 26.0f), hf,
           theme::c(pal.text));
    y += 26.0f;

    // ---- 副标题：条数 + 标题预览
    {
        std::wstring sub = L"已选 " + std::to_wstring(picked) + L" 个视频";
        if (st.pickItems.size() == 1 && !st.pickItems.front().title.empty()) {
            sub += L" · " + u82ws(st.pickItems.front().title);
        }
        auto* sf = g.fmt(kFont, 12.5f, 400, 0, 1);
        textFit(g, sub, R(card.x + padX, y, card.w - padX * 2.0f, 22.0f), sf,
                theme::c(pal.textSub));
        y += 22.0f + 14.0f;
    }

    // ---- 画质
    {
        auto* lf = g.fmt(kFont, 12.5f, 400, 0, 1);
        g.text(L"画质", R(card.x + padX, y, 60.0f, 22.0f), lf, theme::c(pal.textSub));

        float cx = card.x + padX;
        float cy = y + 24.0f;
        for (int qn : kQnList) {
            const bool locked = qnLocked(qn, login, vip);
            std::wstring lab = u82ws(qualityLabel(qn));
            const float w = chipWidth(g, lab, 12.5f, locked);
            if (cx + w > card.r() - padX && cx > card.x + padX) { cx = card.x + padX; cy += 34.0f; }
            RectF cr = R(cx, cy, w, 28.0f);
            drawChip(ui, g, cr, lab, 12.5f, qn == selQn && !locked, locked);
            if (chipHit(ui, cr, locked, true)) {
                if (locked) st.toast(login ? L"大会员专享" : L"请登录后使用");
                else        st.selectedQn = qn;
                ctx.shell.invalidate();
            }
            cx = cr.r() + 8.0f;
        }
        y = cy + 28.0f + 10.0f;
    }

    // ---- 音质
    if (!st.onlyAudio) {
        auto* lf = g.fmt(kFont, 12.5f, 400, 0, 1);
        g.text(L"音质", R(card.x + padX, y, 60.0f, 22.0f), lf, theme::c(pal.textSub));

        float cx = card.x + padX;
        float cy = y + 24.0f;
        for (int aq : kAudioQnList) {
            std::wstring lab = u82ws(audioQnLabel(aq));
            const float w = chipWidth(g, lab, 12.5f, false);
            if (cx + w > card.r() - padX && cx > card.x + padX) { cx = card.x + padX; cy += 34.0f; }
            RectF cr = R(cx, cy, w, 28.0f);
            drawChip(ui, g, cr, lab, 12.5f, aq == selAq, false);
            if (chipHit(ui, cr, false, true)) {
                st.selectedAudioQn = aq;
                ctx.shell.invalidate();
            }
            cx = cr.r() + 8.0f;
        }
        y = cy + 28.0f + 10.0f;
    }

    // ---- 仅下载音频
    {
        RectF cb = R(card.x + padX, y, 180.0f, 26.0f);
        if (ui.checkbox(cb, L"仅下载音频", st.onlyAudio)) ctx.shell.invalidate();
        y = cb.b() + 20.0f;
    }

    // ---- 底部按钮
    RectF okR   = R(card.r() - padX - 120.0f, card.b() - 56.0f, 120.0f, 40.0f);
    RectF backR = R(okR.x - 76.0f, okR.y + 10.0f, 64.0f, 20.0f);

    {
        const bool okh = ui.hovered(okR);
        g.fillRound(okR, theme::c(theme::ACCENT, okh ? 0.95f : 0.85f), 8.0f);
        auto* bf = g.fmt(kFont, 14.0f, 500, 1, 1);
        g.text(L"确认下载", okR, bf, theme::c(0xffffff));
        if (okh && ui.in.mouseReleased && okR.has(ui.in.relMx, ui.in.relMy)) {
            std::vector<int> idxs;
            for (size_t i = 0; i < st.pickSel.size(); ++i) {
                if (st.pickSel[i]) idxs.push_back(static_cast<int>(i));
            }
            if (idxs.empty()) {
                st.toast(L"请至少选择一个视频");
            } else if (st.pickItems.size() == 1) {
                // 单视频 / 单集：沿用「单视频_」目录命名
                ctx.shell.startDownload(st.selectedPage, selQn, selAq, st.onlyAudio);
            } else {
                ctx.shell.startDownloadMulti(idxs, selQn, selAq, st.onlyAudio);
            }
            ctx.shell.invalidate();
        }

        const bool bh = ui.hovered(backR);
        auto* bf2 = g.fmt(kFont, 12.0f, 400, 1, 1);
        g.text(L"取消", backR, bf2, theme::c(bh ? pal.text : pal.textMuted));
        if (bh && ui.in.mouseReleased && backR.has(ui.in.relMx, ui.in.relMy)) {
            // 单条：退回解析结果；多条：退回条目列表
            if (st.pickItems.size() == 1) st.pickReset();
            else                          st.pickConfirmed = false;
            ctx.shell.invalidate();
        }
    }

    g.popClip();
}

// ============================================================================
//  解析结果卡
// ============================================================================
void drawSearchCard(PageContext& ctx, const VideoInfo& vi, float top) {
    Graphics& g = ctx.g;
    UI& ui = ctx.ui;
    AppState& st = ctx.st;
    const auto& pal = theme::get(st.dark);
    const RectF body = ctx.body;

    const float x0 = body.x + kPadX;
    const float cw = body.w - kPadX * 2.0f;

    // 已确认 → 整页只画确认卡（不再有独立的「选画质/音质」页）
    if (st.pickMode && st.pickConfirmed) {
        drawConfirmCard(ctx, vi, top);
        return;
    }

    // 多条待选：只画列表；单条直接看下面的结果卡
    if (st.pickMode && st.pickItems.size() > 1) {
        drawPickList(ctx, x0, cw, top);
        return;
    }

    // ---------------- 封面卡
    RectF card = R(x0, top, cw, 166.0f);
    g.fillRound(card, theme::c(pal.cardBg), 10.0f);
    g.strokeRound(card, theme::c(pal.cardBorder), 10.0f, 1.0f);

    RectF cover = R(card.x + 12.0f, card.y + 8.0f, 240.0f, 150.0f);
    {
        ID2D1Bitmap* bmp = cachedImage(g, u82ws(vi.cover));
        if (bmp) {
            g.drawImage(bmp, cover, 8.0f);
        } else {
            g.fillRound(cover, theme::c(pal.bgAlt), 8.0f);
            g.strokeRound(cover, theme::c(pal.cardBorder), 8.0f, 1.0f);
            auto* cf = g.fmt(kFont, 12.0f, 400, 1, 1);
            g.text(L"封面", cover, cf, theme::c(pal.textMuted));
        }
    }

    const float tx = cover.r() + 16.0f;
    const float tw = card.r() - 16.0f - tx;

    // 标题最多 2 行
    auto* tf = g.fmt(kFont, 18.0f, 600, 0, 0);
    {
        std::wstring t = u82ws(vi.title);
        std::vector<std::wstring> lines = g.wrapText(t, tf, tw);
        if (lines.size() > 2) {
            lines.resize(2);
            float tailW = g.textWidth(L"…", tf);
            std::wstring l2 = lines[1];
            while (!l2.empty() && g.textWidth(l2, tf) + tailW > tw) l2.pop_back();
            lines[1] = l2 + L"…";
        }
        float y = card.y + 14.0f;
        for (const std::wstring& ln : lines) {
            g.text(ln, R(tx, y, tw, 26.0f), tf, theme::c(pal.text));
            y += 26.0f;
        }
    }

    auto* sf = g.fmt(kFont, 12.5f, 400, 0, 1);
    std::wstring up = vi.uploader.empty() ? L"未知 UP 主" : u82ws(vi.uploader);
    textFit(g, L"UP 主：" + up, R(tx, card.y + 74.0f, tw, 20.0f), sf, theme::c(pal.textSub));

    std::wstring meta = L"时长 " + u82ws(humanTime(vi.duration));
    meta += L" · 发布 " + dateText(vi.pubdate);
    meta += L" · " + u82ws(vi.bvid);
    textFit(g, meta, R(tx, card.y + 98.0f, tw, 20.0f), sf, theme::c(pal.textMuted));

    if (vi.isSeason && vi.seasonCount > 1) {
        textFit(g, L"合集·" + u82ws(vi.seasonTitle) + L"（共 " +
                       std::to_wstring(vi.seasonCount) + L" 集）",
                R(tx, card.y + 122.0f, tw, 20.0f), sf, theme::c(theme::ACCENT));
    }

    float y = card.b() + 16.0f;

    // ---------------- 分P（单选横向滚动；多选模式走列表）
    if (vi.pages.size() > 1 && !st.pickMode) {
        RectF strip = R(x0, y + 22.0f, cw, 32.0f);
        auto* lf = g.fmt(kFont, 12.5f, 400, 0, 1);
        g.text(L"分P", R(x0, y, 60.0f, 22.0f), lf, theme::c(pal.textSub));

        static float pageScroll = 0.0f;
        if (ui.hovered(strip) && ui.in.wheel != 0.0f) pageScroll += ui.in.wheel * 48.0f;
        if (pageScroll < 0.0f) pageScroll = 0.0f;

        g.pushClip(strip);
        float cx = strip.x - pageScroll;
        for (size_t i = 0; i < vi.pages.size(); ++i) {
            std::wstring lab = L"P" + std::to_wstring(vi.pages[i].page) + L" " +
                               u82ws(vi.pages[i].title);
            float w = chipWidth(g, lab, 12.5f, false);
            if (w > 220.0f) w = 220.0f;
            RectF cr = R(cx, strip.y, w, 30.0f);
            const bool sel = (static_cast<int>(i) == st.selectedPage);
            drawChip(ui, g, cr, ellipsize(g, lab, lf, w - 24.0f), 12.5f, sel, false);
            if (chipHit(ui, cr, false, true)) {
                st.selectedPage = static_cast<int>(i);
                st.playCache.clear();     // 换 P 后流信息失效
                ctx.shell.invalidate();
            }
            cx = cr.r() + 8.0f;
        }
        g.popClip();
        y = strip.b() + 14.0f;
    }

    // ---------------- 画质 / 音质 / 仅下载音频
    // 确认流程（单视频 / 已选多集）里画质音质都在确认卡上选；这里只是没解析时的兜底
    if (!st.pickMode) {
        auto* lf = g.fmt(kFont, 12.5f, 400, 0, 1);
        g.text(L"画质", R(x0, y, 60.0f, 22.0f), lf, theme::c(pal.textSub));

        const bool login = st.user.isLogin;
        const bool vip   = st.user.vipStatus > 0;
        const int selQn  = st.selectedQn > 0 ? st.selectedQn : ctx.shell.cfg().videoQn;

        float cx = x0;
        float cy = y + 24.0f;
        const float maxX = x0 + cw;
        std::wstring tipText;
        bool showTip = false;
        RectF tipAt{};

        for (int qn : kQnList) {
            const bool locked = qnLocked(qn, login, vip);
            std::wstring lab = u82ws(qualityLabel(qn));
            float w = chipWidth(g, lab, 12.5f, locked);
            if (cx + w > maxX && cx > x0) { cx = x0; cy += 34.0f; }
            RectF cr = R(cx, cy, w, 28.0f);
            drawChip(ui, g, cr, lab, 12.5f, qn == selQn && !locked, locked);

            if (locked && ui.hovered(cr)) {
                tipText = (!login) ? L"请登录后使用" : L"大会员专享";
                showTip = true;
                tipAt = cr;
            }
            if (chipHit(ui, cr, locked, true)) {
                st.selectedQn = qn;
                ctx.shell.invalidate();
            }
            cx = cr.r() + 8.0f;
        }
        if (showTip) drawTooltip(g, body, tipAt.x, tipAt.y, tipText);
        y = cy + 30.0f;

        // ---- 音质
        if (!st.onlyAudio) {
            g.text(L"音质", R(x0, y, 60.0f, 22.0f), lf, theme::c(pal.textSub));

            const int selAq = st.selectedAudioQn > 0 ? st.selectedAudioQn : ctx.shell.cfg().audioQn;
            cx = x0;
            cy = y + 24.0f;
            for (int aq : kAudioQnList) {
                std::wstring lab = u82ws(audioQnLabel(aq));
                float w = chipWidth(g, lab, 12.5f, false);
                if (cx + w > maxX && cx > x0) { cx = x0; cy += 34.0f; }
                RectF cr = R(cx, cy, w, 28.0f);
                drawChip(ui, g, cr, lab, 12.5f, aq == selAq, false);
                if (chipHit(ui, cr, false, true)) {
                    st.selectedAudioQn = aq;
                    ctx.shell.invalidate();
                }
                cx = cr.r() + 8.0f;
            }
            y = cy + 30.0f;
        }

        // ---- 仅下载音频
        RectF cb = R(x0, y, 180.0f, 26.0f);
        ui.checkbox(cb, L"仅下载音频", st.onlyAudio);
        y = cb.b() + 18.0f;
    }

    // ---------------- 操作
    {
        RectF startR = R(x0 + cw - 120.0f, y, 120.0f, 40.0f);
        const bool sh = ui.hovered(startR);
        g.fillRound(startR, theme::c(theme::ACCENT, sh ? 0.95f : 0.85f), 8.0f);
        auto* sbf = g.fmt(kFont, 14.0f, 500, 1, 1);
        g.text(st.pickMode ? L"下一步" : L"开始下载", startR, sbf, theme::c(0xffffff));
        if (sh && ui.in.mouseReleased && startR.has(ui.in.relMx, ui.in.relMy)) {
            const int qn = st.selectedQn > 0 ? st.selectedQn : ctx.shell.cfg().videoQn;
            const int aq = st.selectedAudioQn > 0 ? st.selectedAudioQn : ctx.shell.cfg().audioQn;
            if (st.pickMode) {
                // 单视频：直接进确认卡（多选的「下一步」在 drawPickList 里）
                st.pickConfirmed = true;
            } else {
                ctx.shell.startDownload(st.selectedPage, qn, aq, st.onlyAudio);
            }
            ctx.shell.invalidate();
        }

        RectF clearR = R(startR.x - 84.0f, startR.y + 11.0f, 64.0f, 20.0f);
        const bool ch = ui.hovered(clearR);
        auto* cf = g.fmt(kFont, 12.0f, 400, 1, 1);
        g.text(L"清空", clearR, cf, theme::c(ch ? pal.text : pal.textMuted));
        if (ch && ui.in.mouseReleased && clearR.has(ui.in.relMx, ui.in.relMy)) {
            st.pickReset();
            st.video.reset();
            st.playCache.clear();
            st.parseError.clear();
            st.selectedPage = 0;
            st.searchTip = L"粘贴 B 站链接或输入 BV 号，回车开始解析";
            ctx.shell.invalidate();
        }
    }
}

} // namespace

// ============================================================================
//  1) 搜索页
// ============================================================================
void drawSearchPage(PageContext& ctx) {
    Graphics& g = ctx.g;
    UI& ui = ctx.ui;
    AppState& st = ctx.st;
    const auto& pal = theme::get(st.dark);
    const RectF body = ctx.body;

    const bool hasVideo = st.video != nullptr;
    const bool busy = st.parsing || !st.parseError.empty();
    const bool compact = hasVideo || busy;   // 有内容时搜索框上移

    // ---------------- 搜索框（CSS: 宽 54%、高 44、居中、上边距 140、圆角 8、边框 2px）
    const float topY = compact ? body.y + 18.0f : body.y + 140.0f;
    const float boxW = body.w * 0.54f;
    const float boxX = body.x + (body.w - boxW) * 0.5f;
    RectF box = R(boxX, topY, boxW, 44.0f);

    const bool focused = UI::isFocus(kIdSearch);
    Color bd = focused ? theme::c(theme::ACCENT, 0.6f) : theme::c(pal.inputBorder);
    g.fillRound(box, theme::c(pal.inputBg), 8.0f);
    g.strokeRound(box, bd, 8.0f, 2.0f);
    if (focused) g.strokeRound(box.shrink(-1.0f), theme::c(theme::ACCENT, 0.28f), 9.0f, 3.0f);

    // 输入热区覆盖整框（除右侧按钮），避免点在 2px 内边距上不聚焦
    RectF inR = R(box.x + 14.0f, box.y + 4.0f, box.w - 28.0f - 96.0f, 36.0f);
    (void)ui.textInput(kIdSearch, inR, st.searchInput, L"https://www.bilibili.com/video/BV...");

    // 清空小圆钮
    if (!st.searchInput.empty()) {
        RectF xr = R(inR.r() - 22.0f, box.y + 13.0f, 18.0f, 18.0f);
        const bool xh = ui.hovered(xr);
        g.fillRound(xr, theme::c(pal.border, xh ? 1.0f : 0.7f), 9.0f);
        auto* xf = g.fmt(L"Segoe MDL2 Assets", 8.0f, 400, 1, 1);
        g.text(L"\uE711", xr, xf, theme::c(pal.textMuted));
        if (xh && ui.in.mouseReleased && xr.has(ui.in.relMx, ui.in.relMy)) {
            st.searchInput.clear();
            UI::setFocus(kIdSearch);
            ctx.shell.invalidate();
        }
    }

    // 内嵌「解析」按钮
    RectF btn = R(box.r() - 88.0f, box.y + 6.0f, 80.0f, 32.0f);
    bool btnHover = ui.hovered(btn);
    g.fillRound(btn, theme::c(theme::ACCENT, btnHover ? 0.95f : 0.85f), 6.0f);
    auto* bf = g.fmt(kFont, 13.0f, 500, 1, 1);
    g.text(L"解析", btn, bf, theme::c(0xffffff));

    // 回车即解析（输入框有焦点；textInput 不吞 Enter），或点右侧按钮
    bool go = false;
    if (ui.in.keyEnter && UI::isFocus(kIdSearch) && !st.searchInput.empty()) go = true;
    if (btnHover && ui.in.mouseReleased && btn.has(ui.in.relMx, ui.in.relMy) &&
        !st.searchInput.empty()) {
        go = true;
    }
    if (go) {
        UI::clearFocus();
        ctx.shell.startParse(st.searchInput);
        ctx.shell.invalidate();
    }

    // ---------------- 提示（已出结果时不画，否则会压在列表/卡片上）
    float cy = box.b() + 22.0f;
    if (!hasVideo) {
        auto* hf = g.fmt(kFont, 13.0f, 400, 1, 1);
        g.text(st.searchTip, R(body.x, cy, body.w, 22.0f), hf, theme::c(pal.textSub));

        auto* sf2 = g.fmt(kFont, 12.0f, 400, 1, 1);
        g.text(L"支持 视频 / 番剧 / 合集 / 分P 链接，也可直接粘贴 BV 号",
               R(body.x, cy + 24.0f, body.w, 20.0f), sf2, theme::c(pal.textMuted, 0.9f));
    }

    if (st.parsing) {
        drawSpinner(g, body.x + body.w * 0.5f, cy + 78.0f, 14.0f);
        auto* tf = g.fmt(kFont, 14.0f, 400, 1, 1);
        g.text(L"正在解析…", R(body.x, cy + 100.0f, body.w, 24.0f), tf,
               theme::c(pal.textSub));

        const double elapsed = UI::nowSeconds() - st.parseStartedAt;
        if (elapsed > 4.0 && elapsed < 600.0) {
            auto* ef = g.fmt(kFont, 12.0f, 400, 1, 1);
            std::wstring s = L"已等待 " + std::to_wstring(static_cast<long long>(elapsed)) + L" 秒";
            g.text(s, R(body.x, cy + 128.0f, body.w, 20.0f), ef, theme::c(pal.textMuted));
        }
        return;
    }

    if (!st.parseError.empty()) {
        auto* ef = g.fmt(kFont, 13.5f, 400, 1, 1);
        g.text(u82ws(st.parseError), R(body.x + 40.0f, cy + 40.0f, body.w - 80.0f, 24.0f),
               ef, theme::c(theme::DANGER));
        return;
    }

    if (hasVideo) {
        drawSearchCard(ctx, *st.video, box.b() + 18.0f);
    }
}

// ============================================================================
//  3) 账号页
// ============================================================================

std::wstring loginStatusText(const AppState& st, Color& col) {
    const auto& pal = theme::get(st.dark);
    switch (st.loginState) {
    case 1: col = theme::c(pal.textSub);  return L"等待扫码…";
    case 2: col = theme::c(theme::ACCENT); return L"已扫码，请在手机上确认";
    case 3: col = theme::c(theme::ACCENT); return L"登录成功";
    case 4: col = theme::c(theme::WARN);   return L"二维码已过期，请刷新";
    case 5: col = theme::c(theme::DANGER);
        return st.loginError.empty() ? std::wstring(L"获取二维码失败") : u82ws(st.loginError);
    default: col = theme::c(pal.textMuted); return L"点击下方按钮获取二维码";
    }
}

void drawAccountPage(PageContext& ctx) {
    Graphics& g = ctx.g;
    UI& ui = ctx.ui;
    AppState& st = ctx.st;
    const auto& pal = theme::get(st.dark);
    const RectF body = ctx.body;

    const float cw = body.w - kPadX * 2.0f;
    float top = body.y + kPadX;

    if (!st.user.isLogin) {
        // ---------------- 未登录：扫码卡
        RectF card = R(body.x + kPadX, top, cw, body.h - kPadX * 2.0f - 40.0f);
        if (card.h < 420.0f) card.h = 420.0f;
        if (card.h > 560.0f) card.h = 560.0f;

        g.fillRound(card, theme::c(pal.cardBg), 12.0f);
        g.strokeRound(card, theme::c(pal.cardBorder), 12.0f, 1.0f);

        auto* tf = g.fmt(kFont, 17.0f, 600, 1, 1);
        g.text(L"扫码登录", R(card.x, card.y + 18.0f, card.w, 26.0f), tf, theme::c(pal.text));

        float qrSide = 200.0f;
        if (qrSide > card.w - 48.0f) qrSide = card.w - 48.0f;
        RectF qr = R(card.x + (card.w - qrSide) * 0.5f, card.y + 52.0f, qrSide, qrSide);

        ID2D1Bitmap* bmp = cachedImage(g, st.loginQrPath);
        if (bmp) {
            g.fillRound(qr.shrink(-6.0f), theme::c(theme::ACCENT, 0.6f), 10.0f);
            g.fillRound(qr, theme::c(0xffffff), 8.0f);
            g.drawImage(bmp, qr.shrink(6.0f), 4.0f);
        } else {
            g.fillRound(qr, theme::c(pal.bgAlt), 8.0f);
            g.strokeRound(qr, theme::c(pal.border), 8.0f, 1.0f);
            auto* qf = g.fmt(kFont, 13.0f, 400, 1, 1);
            g.text(L"点击获取二维码", qr, qf, theme::c(pal.textMuted));
            if (ui.hovered(qr) && ui.in.mouseReleased && qr.has(ui.in.relMx, ui.in.relMy)) {
                ctx.shell.beginLogin();
            }
        }

        Color stCol{};
        std::wstring stText = loginStatusText(st, stCol);
        auto* sf = g.fmt(kFont, 13.0f, 400, 1, 1);
        g.text(ellipsize(g, stText, sf, card.w - 32.0f),
               R(card.x + 16.0f, qr.b() + 10.0f, card.w - 32.0f, 20.0f), sf, stCol);

        RectF btnR = R(card.x + (card.w - 136.0f) * 0.5f, card.b() - 54.0f, 136.0f, 34.0f);
        bool hv = ui.hovered(btnR);
        g.fillRound(btnR, theme::c(theme::ACCENT, hv ? 0.95f : 0.85f), 8.0f);
        auto* bf = g.fmt(kFont, 13.0f, 500, 1, 1);
        g.text(st.loginQrPath.empty() ? L"获取二维码" : L"刷新二维码", btnR, bf,
               theme::c(0xffffff));
        if (hv && ui.in.mouseReleased && btnR.has(ui.in.relMx, ui.in.relMy)) {
            ctx.shell.beginLogin();
        }
    } else {
        // ---------------- 已登录：资料卡
        float cw2 = 520.0f;
        if (cw2 > cw) cw2 = cw;
        float cx = body.x + (body.w - cw2) * 0.5f;

        // 头像 96 圆角（radius=48 近似圆形裁剪）
        RectF avatar = R(cx, top, 96.0f, 96.0f);
        ID2D1Bitmap* ab = cachedImage(g, u82ws(st.user.face));
        if (ab) {
            g.drawImage(ab, avatar, 48.0f);
        } else {
            g.fillRound(avatar, theme::c(theme::ACCENT, 0.14f), 48.0f);
            std::wstring ini = st.user.uname.empty() ? L"?" : u82ws(st.user.uname).substr(0, 1);
            auto* af = g.fmt(kFont, 34.0f, 600, 1, 1);
            g.text(ini, avatar, af, theme::c(theme::ACCENT));
        }

        // 昵称 / 大会员 pill + UID
        float tx = avatar.r() + 20.0f;
        float ty = top + 8.0f;
        std::wstring uname = st.user.uname.empty() ? L"未命名用户" : u82ws(st.user.uname);
        auto* nf = g.fmt(kFont, 20.0f, 600, 0, 1);
        g.text(ellipsize(g, uname, nf, cw2 - 136.0f), R(tx, ty, cw2 - 136.0f, 28.0f), nf,
               theme::c(pal.text));

        float metaX = tx, metaY = ty + 36.0f;
        if (st.user.vipStatus > 0) {
            auto* vf = g.fmt(kFont, 11.0f, 500, 1, 1);
            float vw = g.textWidth(L"大会员", vf) + 20.0f;
            ui.pill(R(metaX, metaY, vw, 20.0f), L"大会员", 0xd9a32b, 0xffffff);
            metaX += vw + 10.0f;
        }
        auto* uf = g.fmt(kFont, 12.0f, 400, 0, 1);
        g.text(L"UID " + std::to_wstring(st.user.mid), R(metaX, metaY, 200.0f, 20.0f), uf,
               theme::c(pal.textMuted));

        // 刷新 / 退出登录
        top += 120.0f;
        RectF refresh = R(cx, top, 96.0f, 32.0f);
        RectF logout = R(cx + 108.0f, top, 96.0f, 32.0f);
        if (smallBtn(ui, g, refresh, L"刷新资料")) ctx.shell.refreshUser();
        {
            const bool lh = ui.hovered(logout);
            g.fillRound(logout, theme::c(theme::DANGER, lh ? 0.14f : 0.08f), 6.0f);
            g.strokeRound(logout, theme::c(theme::DANGER, 0.55f), 6.0f, 1.0f);
            auto* lf2 = g.fmt(kFont, 12.5f, 400, 1, 1);
            g.text(L"退出登录", logout, lf2, theme::c(theme::DANGER));
            if (lh && ui.in.mouseReleased && logout.has(ui.in.relMx, ui.in.relMy)) {
                ctx.shell.logout();
            }
        }
    }

    // 底部声明
    auto* df = g.fmt(kFont, 12.0f, 400, 1, 1);
    g.text(L"本软件与哔哩哔哩官方无关，仅供学习交流",
           R(body.x, body.b() - 34.0f, body.w, 20.0f), df, theme::c(pal.textMuted, 0.9f));
}

// ============================================================================
//  4) 设置页
// ============================================================================
void drawSettingPage(PageContext& ctx) {
    Graphics& g = ctx.g;
    UI& ui = ctx.ui;
    AppState& st = ctx.st;
    Settings& cfg = ctx.shell.cfg();
    const auto& pal = theme::get(st.dark);
    const RectF body = ctx.body;

    const float x0 = body.x + kPadX;
    const float cw = body.w - kPadX * 2.0f;
    const float ctlX = x0 + 170.0f;
    const float ctlW = cw - 190.0f;

    // 表单区裁剪：窗口过矮时不允许压到底部按钮
    const float formBottom = body.b() - kPadX - 48.0f;

    auto rowLabel = [&](const wchar_t* s, float y) {
        auto* f = g.fmt(kFont, 13.0f, 400, 0, 1);
        g.text(s, R(x0, y, 160.0f, 28.0f), f, theme::c(pal.textSub));
    };

    float y = body.y + kPadX;

    // ---------------- 下载目录
    {
        rowLabel(L"下载目录", y);
        RectF pathBox = R(ctlX, y, ctlW - 96.0f, 30.0f);
        g.fillRound(pathBox, theme::c(pal.inputBg), 6.0f);
        g.strokeRound(pathBox, theme::c(pal.border), 6.0f, 1.0f);
        auto* pf = g.fmt(kFont, 12.5f, 400, 0, 1);
        textFit(g, cfg.downDirectory, R(pathBox.x + 10.0f, pathBox.y, pathBox.w - 20.0f, pathBox.h),
                pf, theme::c(pal.text));

        const float bw = 86.0f;
        RectF browse = R(pathBox.r() + 10.0f, y + 1.0f, bw, 30.0f);
        if (smallBtn(ui, g, browse, L"浏览…")) {
            std::wstring picked;
            if (pickFolder(picked)) {
                cfg.downDirectory = picked;
                ctx.shell.applySettings();      // 目录改动立即落盘（applySettings 内部 save()）
                st.settingsDirty = false;
            }
        }
        y += 46.0f;
    }

    // ---------------- 最大同时下载数（1..8）
    {
        rowLabel(L"最大同时下载数", y);
        int v = cfg.maxDownCount;
        if (stepper(ui, g, ctlX, y, v, 1, 8)) {
            cfg.maxDownCount = v;
            Downloader::get().setMaxConcurrent(v);
            st.settingsDirty = true;
        }
        y += 44.0f;
    }

    // ---------------- 每任务连接数（1..32，立即生效）
    {
        rowLabel(L"每任务连接数", y);
        int v = cfg.connections;
        if (stepper(ui, g, ctlX, y, v, 1, 32)) {
            cfg.connections = v;
            Downloader::get().setConnections(v);
            st.settingsDirty = true;
        }
        y += 44.0f;
    }

    // ---------------- 默认画质
    {
        rowLabel(L"默认画质", y);
        const bool login = st.user.isLogin;
        const bool vip   = st.user.vipStatus > 0;
        float cx = ctlX;
        float cy = y;
        for (int qn : kQnList) {
            const bool locked = qnLocked(qn, login, vip);
            std::wstring lab = u82ws(qualityLabel(qn));
            float w = chipWidth(g, lab, 12.0f, locked);
            if (cx + w > x0 + cw && cx > ctlX) { cx = ctlX; cy += 32.0f; }
            RectF cr = R(cx, cy, w, 26.0f);
            drawChip(ui, g, cr, lab, 12.0f, cfg.videoQn == qn, locked);
            if (chipHit(ui, cr, locked, true)) {
                cfg.videoQn = qn;
                st.settingsDirty = true;
                ctx.shell.invalidate();
            }
            cx = cr.r() + 8.0f;
        }
        y = cy + 40.0f;
    }

    // ---------------- 默认音质
    {
        rowLabel(L"默认音质", y);
        float cx = ctlX;
        for (int aq : kAudioQnList) {
            std::wstring lab = u82ws(audioQnLabel(aq));
            float w = chipWidth(g, lab, 12.0f, false);
            RectF cr = R(cx, y, w, 26.0f);
            drawChip(ui, g, cr, lab, 12.0f, cfg.audioQn == aq, false);
            if (chipHit(ui, cr, false, true)) {
                cfg.audioQn = aq;
                st.settingsDirty = true;
                ctx.shell.invalidate();
            }
            cx = cr.r() + 8.0f;
        }
        y += 40.0f;
    }

    // ---------------- 深色主题
    {
        rowLabel(L"深色主题", y);
        RectF tg = R(ctlX, y + 3.0f, 46.0f, 22.0f);
        bool dark = cfg.darkTheme;
        if (ui.toggle(tg, dark)) {
            cfg.darkTheme = dark;
            theme::setDark(dark);
            st.dark = dark;
            st.settingsDirty = true;
            ctx.shell.invalidate();
        }
        y += 40.0f;
    }

    // ---------------- 联网说明（重构版不发任何统计请求，这里只做明示）
    if (y + 30.0f < formBottom) {
        rowLabel(L"联网行为", y);
        auto* hf = g.fmt(kFont, 11.5f, 400, 0, 1);
        g.text(L"重构版不发送任何统计/遥测请求，仅访问哔哩哔哩接口下载你选择的视频",
               R(ctlX, y + 4.0f, ctlW, 18.0f), hf, theme::c(pal.textSub));
        y += 44.0f;
    }

    // ---------------- 信息区
    {
        const FFmpegInfo& ff = ffmpegCached();
        auto* inf = g.fmt(kFont, 11.5f, 400, 0, 1);
        std::wstring ver = L"版本 " + u82ws(BD_VERSION) + L" (native)";
        textFit(g, ver, R(x0, y, cw - 110.0f, 20.0f), inf, theme::c(pal.textMuted));

        // 检查更新：走 GitHub 的 releases/latest（仓库见 core/update.cpp），
        // 只提示不自动下载安装。
        RectF updR = R(x0 + cw - 104.0f, y - 3.0f, 104.0f, 24.0f);
        if (smallBtn(ui, g, updR, st.updChecking ? L"检查中…" : L"检查更新",
                     !st.updChecking)) {
            ctx.shell.checkUpdate();
        }

        std::wstring ffLine = ff.found ? (L"ffmpeg: " + ff.path)
                                      : std::wstring(L"ffmpeg: 未找到");
        textFit(g, ffLine, R(x0, y + 20.0f, cw, 20.0f), inf,
                ff.found ? theme::c(pal.textMuted) : theme::c(theme::WARN));

        textFit(g, L"配置: " + cfg.profilePath(), R(x0, y + 40.0f, cw, 20.0f), inf,
                theme::c(pal.textMuted));

        if (!st.updTip.empty()) {
            textFit(g, st.updTip, R(x0, y + 60.0f, cw - 92.0f, 20.0f), inf,
                    st.updNewer ? theme::c(theme::ACCENT) : theme::c(pal.textMuted));
            // 有新版本时给一个直达发布页的入口
            if (st.updNewer && !st.updUrl.empty()) {
                RectF goR = R(x0 + cw - 84.0f, y + 58.0f, 84.0f, 22.0f);
                if (smallBtn(ui, g, goR, L"打开下载页", true)) {
                    ctx.shell.openUrl(st.updUrl);
                }
            }
        }
    }

    // ---------------- 底部按钮
    {
        RectF openR = R(x0, body.b() - kPadX - 40.0f, 120.0f, 34.0f);
        RectF saveR = R(x0 + 132.0f, body.b() - kPadX - 40.0f, 96.0f, 34.0f);

        if (smallBtn(ui, g, openR, L"打开配置目录", !cfg.profilePath().empty())) {
            ctx.shell.openFolder(appDataDir());
        }

        const bool dirty = st.settingsDirty;
        RectF sr = saveR;
        g.fillRound(sr, theme::c(theme::ACCENT, dirty ? 0.9f : 0.4f), 8.0f);
        auto* sf = g.fmt(kFont, 13.0f, 500, 1, 1);
        g.text(L"保存", sr, sf, theme::c(0xffffff, dirty ? 1.0f : 0.65f));
        if (dirty && ui.hovered(sr) && ui.in.mouseReleased && sr.has(ui.in.relMx, ui.in.relMy)) {
            ctx.shell.applySettings();
            st.settingsDirty = false;
            st.toast(L"设置已保存");
        }
    }
}

} // namespace bd
