// ============================================================================
//  dlpage.cpp —— 下载页（对齐原版 Electron 版的卡片样式）
//
//  卡片结构（左→右）：封面缩略图 / 标题·体积·发布·时长·简介·状态 / 功能 chip + 音质画质下拉框
//  顶部：待下载 / 下载中 / 已下载 三个 tab；工具条：存储路径胶囊 + 全选 / 批量 / 开始下载 / 全部开始 / 清空
//
//  本文件自带所需的文本与布局小工具，不依赖 pages.cpp 里的匿名命名空间。
// ============================================================================

#include "ui/pages.h"
#include "ui/covercache.h"
#include "core/log.h"
#include "core/settings.h"
#include "core/str.h"
#include "ui/shell.h"
#include "ui/theme.h"
#include "bili/api.h"
#include "dl/downloader.h"
#include "dl/extras.h"

#include <string>
#include <unordered_map>
#include <vector>

namespace bd {
namespace {

constexpr wchar_t kFont[] = L"Microsoft YaHei UI";

// 画质候选：从高到低（与原版 videoQnVipMapping + videoQnLoginMapping 的并集一致）
constexpr int kQnList[] = { 127, 126, 125, 120, 116, 112, 80, 74, 64, 32, 16 };
constexpr int kAudioQnList[] = { 192, 132, 64 };

// 功能 chip：原版卡片右侧那一排绿描边小标签
constexpr const wchar_t* kExtraChips[] = {
    L"封面", L"xml弹幕", L"ass弹幕", L"nfo刮削", L"中文", L"音乐", L"下载",
};
constexpr int kExtraCount = static_cast<int>(sizeof(kExtraChips) / sizeof(kExtraChips[0]));

// 把 bit 下标转成给用户看的名字（复用卡片上的 chip 文案）
std::wstring extrasBitName(int bit) {
    if (bit >= 0 && bit < kExtraCount) return kExtraChips[bit];
    return L"附加产物";
}

// ---------------------------------------------------------------- 文本工具
// B 站简介是带换行的多行文本，制表符也不少见。卡片上每一行只给了一个 rect 的高度，
// 换行符交给 DWrite 会硬折行、把下面的状态行压掉，所以这里先压成空格再量宽。
// 连续空白（`\n\n`、缩进的 `\t`）折成一个空格，否则卡片上会出现一段莫名的空白。
// 这个函数只服务于「一行内显示」的场合；要保留分行的（比如 EULA 正文）别用。
std::wstring oneLine(std::wstring_view s) {
    std::wstring out;
    out.reserve(s.size());
    bool prevSpace = false;
    for (const wchar_t ch : s) {
        const bool ws = (ch == L'\r' || ch == L'\n' || ch == L'\t' || ch == L' ');
        if (ws) {
            if (!prevSpace && !out.empty()) out.push_back(L' ');
            prevSpace = true;
            continue;
        }
        prevSpace = false;
        out.push_back(ch);
    }
    while (!out.empty() && out.back() == L' ') out.pop_back();
    return out;
}

std::wstring ellipsize(Graphics& g, const std::wstring& raw, IDWriteTextFormat* f, float maxW) {
    if (raw.empty() || maxW <= 1.0f) return std::wstring();
    const std::wstring s = oneLine(raw);
    if (g.textWidth(s, f) <= maxW) return s;
    const std::wstring tail = L"…";
    size_t lo = 0, hi = s.size();
    while (lo < hi) {
        const size_t mid = (lo + hi + 1) / 2;
        if (g.textWidth(s.substr(0, mid) + tail, f) <= maxW) lo = mid;
        else hi = mid - 1;
    }
    return s.substr(0, lo) + tail;
}

void textFit(Graphics& g, const std::wstring& s, const RectF& r, IDWriteTextFormat* f, Color c) {
    if (r.w <= 2.0f) return;
    g.text(ellipsize(g, s, f, r.w), r, f, c);
}

// unix 秒 -> 2024-6-21（原版不带前导零）
std::wstring dateShort(int64_t sec) {
    if (sec <= 0) return std::wstring();
    std::time_t t = static_cast<std::time_t>(sec);
    std::tm tmv{};
    if (localtime_s(&tmv, &t) != 0) return std::wstring();
    return std::to_wstring(tmv.tm_year + 1900) + L"-" +
           std::to_wstring(tmv.tm_mon + 1) + L"-" +
           std::to_wstring(tmv.tm_mday);
}

// 秒 -> 3分钟45秒 / 1小时2分钟
std::wstring durationText(int sec) {
    if (sec <= 0) return L"—";
    const int h = sec / 3600, m = (sec % 3600) / 60, s = sec % 60;
    std::wstring out;
    if (h > 0) out += std::to_wstring(h) + L"小时";
    if (m > 0) out += std::to_wstring(m) + L"分钟";
    if (s > 0 || out.empty()) out += std::to_wstring(s) + L"秒";
    return out;
}

// 画质锁：未登录锁 80+，非大会员锁 112+
bool qnLocked(int qn, bool login, bool vip) {
    if (!login) return qn >= 80;
    return !vip && qn >= 112;
}

// ---------------------------------------------------------------- 跨帧状态
CoverCache& covers() { static CoverCache c; return c; }

// 功能 chip 勾选位掩码（taskId -> bits）：定义在下面的公共区（批量面板也要用）
std::unordered_map<int, uint32_t>& extraMasksRef() {
    static std::unordered_map<int, uint32_t> m;
    return m;
}

// 下拉框展开态（UI 每帧重建，只能放静态表）
struct ComboState { bool open = false; };
std::unordered_map<std::string, ComboState>& comboStatesRef() {
    static std::unordered_map<std::string, ComboState> m;
    return m;
}

// 本帧待画的浮层：卡片画完再统一画，否则会被后面的卡片盖住
struct PendingPopup {
    std::string               id;
    RectF                     anchor;      // 下拉框本体
    RectF                     box;         // 已算好位置的浮层
    std::vector<std::wstring> items;
    std::vector<int>          values;
    int                       sel = 0;
    int                       taskId = 0;
    int                       kind = 0;    // 0 画质 / 1 音质
};
std::vector<PendingPopup>& pendingsRef() {
    static std::vector<PendingPopup> v;
    return v;
}

// 浮层高度与位置：向下放不下就向上翻
RectF popupRect(const RectF& anchor, int n, const RectF& body) {
    const float itemH = 24.0f;
    float h = itemH * static_cast<float>(n) + 8.0f;
    const float below = body.b() - anchor.b() - 8.0f;
    const float above = anchor.y - body.y - 8.0f;

    if (h <= below) return R(anchor.x, anchor.b() + 4.0f, anchor.w, h);

    float hh = (above > 60.0f) ? above : 60.0f;
    if (h > hh) h = hh;
    return R(anchor.x, anchor.y - 4.0f - h, anchor.w, h);
}

// ---------------------------------------------------------------- 小按钮
bool smallBtn(UI& ui, Graphics& g, const RectF& r, const std::wstring& label,
              bool enabled = true, bool interactive = true) {
    const auto& pal = theme::get(theme::isDark());
    const bool hov = interactive && enabled && ui.hovered(r);
    g.fillRound(r, hov ? theme::c(pal.borderLight) : theme::c(pal.bgAlt), 6.0f);
    g.strokeRound(r, theme::c(pal.border), 6.0f, 1.0f);
    auto* f = g.fmt(kFont, 12.0f, 400, 1, 1);
    g.text(label, r, f, enabled ? theme::c(pal.textSub) : theme::c(pal.textMuted, 0.55f));
    return hov && ui.in.mouseReleased && r.has(ui.in.relMx, ui.in.relMy);
}

// 实心圆角按钮（工具条用）
bool solidBtn(UI& ui, Graphics& g, const RectF& r, const std::wstring& label,
              uint32_t rgb, bool enabled = true, bool interactive = true) {
    const bool hov = interactive && enabled && ui.hovered(r);
    const float a = !enabled ? 0.45f : (hov ? 0.95f : 0.85f);
    g.fillRound(r, theme::c(rgb, a), 6.0f);
    auto* f = g.fmt(kFont, 12.5f, 500, 1, 1);
    g.text(label, r, f, theme::c(0xffffff, enabled ? 1.0f : 0.7f));
    return enabled && hov && ui.in.mouseReleased && r.has(ui.in.relMx, ui.in.relMy);
}

} // namespace

// ============================================================================
//  附加产物勾选（跨文件：批量面板也要读写）
// ============================================================================
uint32_t extrasOf(int taskId) {
    auto& m = extraMasksRef();
    auto it = m.find(taskId);
    if (it != m.end()) return it->second;
    const uint32_t all = (1u << kExtraCount) - 1u;
    m.emplace(taskId, all);
    return all;
}
void setExtras(int taskId, uint32_t v) { extraMasksRef()[taskId] = v; }
void eraseExtras(int taskId) { extraMasksRef().erase(taskId); }

// ============================================================================
//  下拉框
// ============================================================================
int comboBox(UI& ui, Graphics& g, const ComboSlot& s) {
    const auto& pal = theme::get(theme::isDark());
    ComboState& cs = comboStatesRef()[s.id];
    if (!s.enabled) cs.open = false;

    const bool hov = s.enabled && ui.hovered(s.box);

    Color bg = theme::c(pal.inputBg);
    if (!s.enabled)   bg = theme::c(pal.bgAlt, 0.55f);
    else if (cs.open) bg = theme::c(theme::ACCENT, 0.08f);
    else if (hov)     bg = theme::c(pal.borderLight);

    Color bd = cs.open ? theme::c(theme::ACCENT) : theme::c(pal.border);
    if (!s.enabled) bd = theme::c(pal.border, 0.45f);

    g.fillRound(s.box, bg, 5.0f);
    g.strokeRound(s.box, bd, 5.0f, cs.open ? 1.4f : 1.0f);

    const float arrowW = 15.0f;
    const std::wstring cur = s.items.empty()
        ? std::wstring(L"—")
        : s.items[static_cast<size_t>(s.sel < 0 ? 0 : s.sel)];

    auto* f = g.fmt(kFont, 11.5f, cs.open ? 500 : 400, 0, 1);
    Color fg = s.enabled ? theme::c(cs.open ? theme::ACCENT : pal.text)
                         : theme::c(pal.textMuted, 0.7f);
    textFit(g, cur, R(s.box.x + 8.0f, s.box.y, s.box.w - 16.0f - arrowW, s.box.h), f, fg);

    {
        auto* af = g.fmt(L"Segoe MDL2 Assets", 8.0f, 400, 1, 1);
        g.text(cs.open ? L"\uE70E" : L"\uE70D",
               R(s.box.r() - arrowW, s.box.y, arrowW, s.box.h), af, theme::c(pal.textMuted));
    }

    if (!s.enabled) return -1;

    if (hov && ui.in.mouseReleased && s.box.has(ui.in.relMx, ui.in.relMy)) {
        cs.open = !cs.open;
        if (cs.open) {
            for (auto& kv : comboStatesRef()) {
                if (kv.first != s.id) kv.second.open = false;
            }
        }
        return -1;
    }

    if (cs.open) {
        PendingPopup p;
        p.id     = s.id;
        p.anchor = s.box;
        p.items  = s.items;
        p.values = s.values;
        p.sel    = s.sel;
        p.taskId = s.taskId;
        p.kind   = s.kind;
        pendingsRef().push_back(std::move(p));
    }
    return -1;
}

void comboClose() {
    for (auto& kv : comboStatesRef()) kv.second.open = false;
    pendingsRef().clear();
}

void comboPopups(PageContext& ctx) {
    auto& vec = pendingsRef();
    if (vec.empty()) return;

    Graphics& g = ctx.g;
    UI& ui = ctx.ui;
    const auto& pal = theme::get(ctx.st.dark);

    int pickValue = -1, pickTask = 0, pickKind = 0;
    RectF hitBox{};

    for (PendingPopup& p : vec) {
        p.box = popupRect(p.anchor, static_cast<int>(p.items.size()), ctx.body);
        hitBox = p.box;

        g.fillRound(p.box, theme::c(pal.cardBg), 6.0f);
        g.strokeRound(p.box, theme::c(pal.border), 6.0f, 1.0f);
        g.pushClip(p.box.shrink(1.0f));

        const float itemH = 24.0f;
        for (size_t i = 0; i < p.items.size(); ++i) {
            RectF ir = R(p.box.x + 4.0f, p.box.y + 4.0f + itemH * static_cast<float>(i),
                         p.box.w - 8.0f, itemH);
            if (ir.b() > p.box.b() - 2.0f) break;

            const bool isSel = (static_cast<int>(i) == p.sel);
            const bool isHov = ir.has(ui.in.mx, ui.in.my);

            if (isSel)      g.fillRound(ir, theme::c(theme::ACCENT), 4.0f);
            else if (isHov) g.fillRound(ir, theme::c(0x000000, 0.06f), 4.0f);

            auto* f = g.fmt(kFont, 11.5f, isSel ? 600 : 400, 0, 1);
            textFit(g, p.items[i], R(ir.x + 8.0f, ir.y, ir.w - 16.0f, ir.h), f,
                    isSel ? theme::c(0xffffff) : theme::c(pal.text));

            if (isHov && ui.in.mouseReleased && ir.has(ui.in.relMx, ui.in.relMy)) {
                pickValue = (i < p.values.size()) ? p.values[i] : -1;
                pickTask  = p.taskId;
                pickKind  = p.kind;
            }
        }
        g.popClip();
    }

    const bool insideAny = hitBox.has(ui.in.mx, ui.in.my);

    if (pickValue >= 0) {
        if (pickKind == 0) ctx.shell.applyTaskQuality(pickTask, pickValue, 0);
        else               ctx.shell.applyTaskQuality(pickTask, 0, pickValue);
        comboClose();
        ctx.shell.invalidate();
    } else if (ui.in.mouseReleased && !insideAny) {
        comboClose();
        ctx.shell.invalidate();
    }
    vec.clear();
}

// ============================================================================
//  任务卡
// ============================================================================
namespace {

void drawTaskCard(PageContext& ctx, const DownloadTask& t, RectF r, bool interactive,
                  bool selectable = false) {
    Graphics& g = ctx.g;
    UI& ui = ctx.ui;
    const auto& pal = theme::get(ctx.st.dark);

    // 可勾选时把整张卡往右让出 26px，勾选框画在让出来的位置
    if (selectable) {
        const bool checked = ctx.st.dlSelHas(t.id);
        RectF box = R(r.x + 3.0f, r.y + r.h * 0.5f - 9.0f, 18.0f, 18.0f);
        const bool hov = ui.hovered(box);
        g.fillRound(box, checked ? theme::c(theme::ACCENT)
                                 : theme::c(hov ? pal.borderLight : pal.bgAlt), 4.0f);
        g.strokeRound(box.shrink(0.5f), theme::c(checked ? theme::ACCENT : pal.border), 4.0f, 1.0f);
        if (checked) {
            auto* ck = g.fmt(kFont, 12.0f, 700, 1, 1);
            g.text(L"✓", box, ck, theme::c(0xffffff));
        }
        if (interactive && hov && ui.in.mouseReleased && box.has(ui.in.relMx, ui.in.relMy)) {
            ctx.st.dlSelToggle(t.id);
            ctx.shell.invalidate();
        }
        r.x += 26.0f;
        r.w -= 26.0f;
    }

    g.fillRound(r, theme::c(pal.cardBg), 8.0f);
    g.strokeRound(r, theme::c(pal.cardBorder), 8.0f, 1.0f);

    const float pad = 13.0f;

    // ---------------- 左：封面
    const float coverW = 158.0f, coverH = 89.0f;
    RectF cover = R(r.x + pad, r.y + pad, coverW, coverH);
    {
        const std::wstring local = covers().get(t.cover);
        ID2D1Bitmap* bmp = local.empty() ? nullptr : g.loadImage(local);
        if (bmp) {
            g.drawImage(bmp, cover, 6.0f);
        } else {
            g.fillRound(cover, theme::c(pal.bgAlt), 6.0f);
            g.strokeRound(cover, theme::c(pal.cardBorder), 6.0f, 1.0f);
            auto* cf = g.fmt(kFont, 12.0f, 400, 1, 1);
            g.text(L"封面", cover, cf, theme::c(pal.textMuted));
        }
    }

    // ---------------- 右列宽度
    float rightW = r.w * 0.46f;
    if (rightW > 420.0f) rightW = 420.0f;
    if (rightW < 236.0f) rightW = 236.0f;
    const float rightX = r.r() - pad - rightW;

    const float textX = cover.r() + 14.0f;
    float textW = rightX - 10.0f - textX;
    if (textW < 70.0f) textW = 70.0f;

    // ---------------- 中：标题 / 体积 / 发布·时长 / 简介 / 状态 / 进度
    {
        auto* tf = g.fmt(kFont, 15.0f, 600, 0, 1);
        const std::wstring title = u82ws(t.title.empty() ? t.outName : t.title);
        textFit(g, title, R(textX, r.y + 9.0f, textW, 24.0f), tf, theme::c(pal.text));

        auto* sf = g.fmt(kFont, 11.5f, 400, 0, 1);

        std::wstring sizeLine;
        if (t.audioBytes > 0) sizeLine += L"audio: " + u82ws(humanSize(t.audioBytes));
        if (t.videoBytes > 0) {
            if (!sizeLine.empty()) sizeLine += L"    ";
            sizeLine += L"video: " + u82ws(humanSize(t.videoBytes));
        }
        if (sizeLine.empty()) {
            sizeLine = t.bvid.empty() ? std::wstring(L"—") : u82ws(t.bvid);
            if (t.pageCount > 1) sizeLine += L" · 第 " + std::to_wstring(t.page) + L" P";
        }
        textFit(g, sizeLine, R(textX, r.y + 35.0f, textW, 18.0f), sf, theme::c(pal.textSub));

        std::wstring meta2;
        if (t.pubdate > 0) meta2 += L"发布: " + dateShort(t.pubdate);
        if (t.duration > 0) {
            if (!meta2.empty()) meta2 += L"    ";
            meta2 += L"时长: " + durationText(t.duration);
        }
        if (!meta2.empty())
            textFit(g, meta2, R(textX, r.y + 54.0f, textW, 18.0f), sf, theme::c(pal.textMuted));

        const std::wstring descLine =
            L"简介: " + u82ws(t.desc.empty() ? std::string("—") : t.desc);
        textFit(g, descLine, R(textX, r.y + 73.0f, textW, 18.0f), sf, theme::c(pal.textMuted));

        // 状态行
        double pct = t.progress.percent();
        if (t.state == TaskState::Done) pct = 100.0;
        if (pct < 0.0) pct = 0.0;
        if (pct > 100.0) pct = 100.0;

        std::wstring stat;
        Color statCol = theme::c(pal.textSub);
        switch (t.state) {
        case TaskState::Failed:
            stat = u82ws(t.error.empty() ? "下载失败" : t.error);
            statCol = theme::c(theme::DANGER);
            break;
        case TaskState::Done:
            stat = L"已完成 · " + u82ws(humanSize(t.progress.totalBytes));
            statCol = theme::c(theme::ACCENT);
            break;
        case TaskState::Merging:
            stat = L"正在混流…";
            statCol = theme::c(theme::WARN);
            break;
        case TaskState::Queued:
            stat = t.staged ? L"待下载 · 可以改画质" : L"排队中…";
            if (t.staged) statCol = theme::c(pal.textMuted);
            break;
        case TaskState::Paused:   stat = L"已暂停";   break;
        case TaskState::Canceled: stat = L"已取消";   break;
        default:
            stat = std::to_wstring(static_cast<int>(pct + 0.5)) + L"%  "
                 + u82ws(humanSize(t.progress.doneBytes)) + L" / "
                 + u82ws(humanSize(t.progress.totalBytes)) + L"  "
                 + u82ws(humanSize(t.progress.speedBps)) + L"/s";
            break;
        }
        textFit(g, stat, R(textX, r.y + 93.0f, textW, 18.0f), sf, statCol);

        if (t.state != TaskState::Done) {
            ui.progressBar(R(textX, r.y + 113.0f, textW, 4.0f), pct,
                           t.state == TaskState::Merging);
        }
    }

    // ---------------- 右：功能 chip + 关闭
    {
        const uint32_t mask = extrasOf(t.id);
        const float chH = 21.0f, gapX = 5.0f, gapY = 5.0f, xBtnW = 22.0f;
        const float limitX = r.r() - pad - xBtnW - 4.0f;

        float cx = rightX, cy = r.y + 9.0f;
        auto* f = g.fmt(kFont, 11.0f, 400, 1, 1);
        for (int i = 0; i < kExtraCount; ++i) {
            const float w = g.textWidth(kExtraChips[i], f) + 16.0f;
            if (cx + w > limitX && cx > rightX) { cx = rightX; cy += chH + gapY; }
            RectF cr = R(cx, cy, w, chH);
            const bool on = (mask & (1u << i)) != 0;
            const bool hov = interactive && ui.hovered(cr);

            g.fillRound(cr, on ? theme::c(theme::ACCENT, hov ? 0.20f : 0.10f)
                               : theme::c(pal.bgAlt, hov ? 1.0f : 0.85f), 4.0f);
            g.strokeRound(cr, on ? theme::c(theme::ACCENT, 0.75f) : theme::c(pal.border),
                          4.0f, 1.0f);
            g.text(kExtraChips[i], cr, f,
                   on ? theme::c(theme::ACCENT) : theme::c(pal.textMuted));

            if (hov && ui.in.mouseReleased && cr.has(ui.in.relMx, ui.in.relMy)) {
                // chip 是「生成/重新生成」入口：点了就干活，不做开关。
                // （之前做成翻转开关，默认掩码全开 → 第一下是"取消"，永远不下载）
                setExtras(t.id, mask | (1u << i));
                ctx.shell.invalidate();

                if (i == 6) {
                    // 「下载」不是产物：Done 就定位文件，别的状态就重试
                    if (t.state == TaskState::Done) {
                        const std::wstring f = t.outPath.empty()
                            ? t.folder
                            : t.outPath;
                        ctx.shell.openFolder(t.folder);
                        ctx.st.toast(L"已在资源管理器中定位：" + u82ws(baseNameU8(ws2u8(f))), 3.0);
                    } else if (t.state == TaskState::Failed || t.state == TaskState::Canceled) {
                        Downloader::get().retry(t.id);
                        ctx.st.toast(L"已重新加入下载队列", 2.5);
                    } else {
                        ctx.st.toast(L"这个任务正在下载中", 2.5);
                    }
                } else {
                    // 值拷贝：后台线程绝不能读 Downloader 内部会被改写的快照
                    auto snap = std::make_shared<DownloadTask>(t);
                    const std::wstring label = extrasBitName(i);
                    const uint32_t bits = 1u << i;
                    Shell* sh = &ctx.shell;
                    AppState* stp = &ctx.st;

                    ctx.shell.runAsync([snap, bits, label, sh, stp] {
                        std::string err;
                        const bool ok = bd::saveAllExtras(*snap, bits, &err);

                        // 回 UI 线程：toast 与重绘都只能在主线程做
                        sh->postUi([ok, err, label, sh, stp] {
                            stp->toast(ok ? (label + L" 已保存到任务目录")
                                          : (label + L" 失败：" + u82ws(err)),
                                       ok ? 3.0 : 4.5);
                            sh->invalidate();
                        });
                    });
                }
            }
            cx = cr.r() + gapX;
        }

        RectF xr = R(r.r() - pad - xBtnW, r.y + 8.0f, xBtnW, xBtnW);
        const bool xh = interactive && ui.hovered(xr);
        if (xh) g.fillRound(xr, theme::c(theme::DANGER, 0.12f), 4.0f);
        auto* xf = g.fmt(L"Segoe MDL2 Assets", 10.0f, 400, 1, 1);
        g.text(L"\uE711", xr, xf, theme::c(xh ? theme::DANGER : pal.textMuted));
        if (xh && ui.in.mouseReleased && xr.has(ui.in.relMx, ui.in.relMy)) {
            // X 语义（已拍板）：进行中/排队/暂停 = 取消任务（保留条目，可重试）；
            // 终态（完成/失败/已取消）= 从列表移除
            if (t.state == TaskState::Queued || t.state == TaskState::Running ||
                t.state == TaskState::Paused || t.state == TaskState::Merging) {
                Downloader::get().cancel(t.id);
                ctx.st.toast(L"已取消下载，可稍后重试", 2.5);
            } else {
                Downloader::get().remove(t.id);
                eraseExtras(t.id);
            }
            ctx.shell.invalidate();
        }
    }

    // ---------------- 右：音质 / 画质 下拉框
    {
        const float comboH = 26.0f;
        const float comboY = r.b() - pad - comboH;
        float half = (rightW - 10.0f) * 0.5f;
        if (half > 190.0f) half = 190.0f;

        auto* lf = g.fmt(kFont, 11.0f, 400, 0, 1);
        const bool editable = (t.state == TaskState::Queued || t.state == TaskState::Paused);

        {   // 音质
            const std::wstring lab = L"音质:";
            const float lw = g.textWidth(lab, lf) + 5.0f;
            g.text(lab, R(rightX, comboY, lw, comboH), lf, theme::c(pal.textSub));

            ComboSlot s;
            s.id      = "dl-aq-" + std::to_string(t.id);
            s.taskId  = t.id;
            s.kind    = 1;
            s.box     = R(rightX + lw, comboY, half - lw, comboH);
            s.enabled = editable;
            const std::string codec = t.audioCodec.empty() ? "mp4a" : t.audioCodec;
            for (int aq : kAudioQnList) {
                s.items.push_back(u82ws(audioQnLabel(aq)) + L" | " + u82ws(codec));
                s.values.push_back(aq);
                if (aq == t.audioQn) s.sel = static_cast<int>(s.items.size()) - 1;
            }
            if (s.sel < 0) s.sel = 0;
            comboBox(ui, g, s);
        }

        {   // 画质
            const std::wstring lab = L"画质:";
            const float lw = g.textWidth(lab, lf) + 5.0f;
            const float bx = rightX + half + 10.0f;
            g.text(lab, R(bx, comboY, lw, comboH), lf, theme::c(pal.textSub));

            ComboSlot s;
            s.id      = "dl-vq-" + std::to_string(t.id);
            s.taskId  = t.id;
            s.kind    = 0;
            s.box     = R(bx + lw, comboY, rightW - half - 10.0f - lw, comboH);
            s.enabled = editable;

            const bool login = ctx.st.user.isLogin;
            const bool vip   = ctx.st.user.vipStatus > 0;
            const std::string codec = t.videoCodec.empty() ? "avc1" : t.videoCodec;
            for (int qn : kQnList) {
                if (qnLocked(qn, login, vip)) continue;
                s.items.push_back(u82ws(qualityLabel(qn)) + L" | " + u82ws(codec));
                s.values.push_back(qn);
                if (qn == t.qn) s.sel = static_cast<int>(s.items.size()) - 1;
            }
            if (s.items.empty()) { s.items.push_back(L"—"); s.values.push_back(t.qn); }
            if (s.sel < 0) s.sel = 0;
            s.sel = s.sel < static_cast<int>(s.items.size()) ? s.sel : 0;
            comboBox(ui, g, s);
        }
    }
}

// 按 tab 过滤
bool inTab(const DownloadTask& t, int tab) {
    switch (tab) {
    case 0:     // 待下载
        return t.state == TaskState::Queued || t.state == TaskState::Paused ||
               t.state == TaskState::Canceled || t.state == TaskState::Failed;
    case 1:     // 下载中
        return t.state == TaskState::Running || t.state == TaskState::Merging;
    default:    // 已下载
        return t.state == TaskState::Done;
    }
}

} // namespace

// 把 bit 下标转成给用户看的名字（复用卡片上的 chip 文案）
static std::wstring extrasBitName(int bit) {
    if (bit >= 0 && bit < kExtraCount) return kExtraChips[bit];
    return L"附加产物";
}

// ============================================================================
//  下载页
// ============================================================================
void drawDownloadPage(PageContext& ctx) {
    Graphics& g = ctx.g;
    UI& ui = ctx.ui;
    AppState& st = ctx.st;
    const auto& pal = theme::get(st.dark);
    const RectF body = ctx.body;

    constexpr float kPadX = 24.0f;
    const float x0 = body.x + kPadX;
    const float cw = body.w - kPadX * 2.0f;

    const std::vector<DownloadTask> tasks = Downloader::get().snapshot();

    int cnt[3] = { 0, 0, 0 };
    for (const DownloadTask& t : tasks) {
        for (int k = 0; k < 3; ++k) if (inTab(t, k)) ++cnt[k];
    }

    // ---------------- tab 行
    {
        const float tabY = body.y + 16.0f;
        float tx = x0;
        auto* tf = g.fmt(kFont, 13.5f, 400, 1, 1);
        for (int k = 0; k < 3; ++k) {
            const std::wstring label =
                (k == 0 ? L"待下载(" : (k == 1 ? L"下载中(" : L"已下载(")) +
                std::to_wstring(cnt[k]) + L")";
            const float w = g.textWidth(label, tf) + 26.0f;
            RectF tr = R(tx, tabY, w, 30.0f);
            const bool act = (st.dlTab == k);
            const bool hov = ui.hovered(tr);

            if (act) {
                auto* af = g.fmt(kFont, 13.5f, 600, 1, 1);
                g.text(label, tr, af, theme::c(theme::ACCENT));
                g.fillRect(R(tr.x + 10.0f, tr.b() - 2.0f, tr.w - 20.0f, 2.0f),
                           theme::c(theme::ACCENT));
            } else {
                g.text(label, tr, tf, theme::c(hov ? pal.text : pal.textMuted));
            }
            if (hov && ui.in.mouseReleased && tr.has(ui.in.relMx, ui.in.relMy)) {
                st.dlTab = k;
                comboClose();
                ctx.shell.invalidate();
            }
            tx = tr.r() + 6.0f;
        }
    }

    // ---------------- 工具条：存储胶囊 + 全选 / 批量 / 推送 / 下载 / 清空
    RectF bar = R(x0, body.y + 56.0f, cw, 30.0f);
    {
        const float bw = 78.0f, bgap = 10.0f;
        const bool selTabPre = (st.dlTab == 0);
        const float bxLast = bar.r() - bw;              // 清空
        const float bxDown = bxLast - bgap - bw;        // 下载
        const float bxPull = bxDown - bgap - bw;        // 推送
        const float bxBatch = bxPull - bgap - bw;       // 批量（仅待下载）
        const float bxAll = bxBatch - bgap - bw;        // 全选（仅待下载）

        RectF clearR = R(bxLast, bar.y, bw, bar.h);
        RectF downR  = R(bxDown, bar.y, bw, bar.h);
        RectF pullR  = R(bxPull, bar.y, bw, bar.h);
        RectF batchR = selTabPre ? R(bxBatch, bar.y, bw, bar.h) : RectF{};
        RectF allR   = selTabPre ? R(bxAll, bar.y, bw, bar.h) : RectF{};
        const bool selTab = (st.dlTab == 0);

        // 存储胶囊：整块可点，点了打开下载目录
        {
            const std::wstring dir = Settings::get().downDirectory;
            const std::wstring label = L"存储: " + dir;
            auto* pf = g.fmt(kFont, 11.5f, 400, 0, 1);
            float pillW = g.textWidth(label, pf) + 24.0f;
            const float pillMax = (selTab ? allR.x : pullR.x) - bar.x - 14.0f;
            if (pillW > pillMax) pillW = pillMax;
            if (pillW < 90.0f) pillW = 90.0f;
            RectF pr = R(bar.x, bar.y, pillW, bar.h);
            const bool hov = ui.hovered(pr);
            g.fillRound(pr, theme::c(theme::ACCENT, hov ? 0.16f : 0.10f), 15.0f);
            g.strokeRound(pr, theme::c(theme::ACCENT, 0.55f), 15.0f, 1.0f);
            textFit(g, label, R(pr.x + 12.0f, pr.y, pr.w - 24.0f, pr.h), pf,
                    theme::c(theme::ACCENT));
            if (hov && ui.in.mouseReleased && pr.has(ui.in.relMx, ui.in.relMy)) {
                ctx.shell.openFolder(dir);
            }
        }

        int waiting = 0, unfinished = 0;
        for (const DownloadTask& t : tasks) {
            if (t.state == TaskState::Queued && t.staged) ++waiting;
            if (t.state != TaskState::Done) ++unfinished;
        }

        // 待下载 tab 才有「全选 / 批量」：先把本 tab 里可批量操作的 id 收起来
        std::vector<int> tabIds;
        if (selTab) {
            for (const DownloadTask& t : tasks) if (inTab(t, 0)) tabIds.push_back(t.id);
        }
        // 勾选表里已经被删掉的任务顺手清掉，免得批量面板操作幽灵 id
        if (selTab) {
            std::vector<int> keep;
            for (int id : st.dlSel) {
                for (int v : tabIds) if (v == id) { keep.push_back(id); break; }
            }
            if (keep.size() != st.dlSel.size()) st.dlSel = std::move(keep);
        }

        if (selTab) {
            const bool allOn = !tabIds.empty() && st.dlSel.size() == tabIds.size();
            if (solidBtn(ui, g, allR, allOn ? L"取消全选" : L"全选",
                         theme::ACCENT, !tabIds.empty())) {
                if (allOn) st.dlSelClear();
                else st.dlSel = tabIds;
                ctx.shell.invalidate();
            }
            if (solidBtn(ui, g, batchR, L"批量",
                         theme::ACCENT, !st.dlSel.empty())) {
                st.batchOpen = true;
                // 这一帧的「松开鼠标」已经被这个按钮用掉了：不标一下，
                // 面板里「点空白关闭」会立刻命中，看起来就是一闪而过。
                st.batchJustOpened = true;
                ctx.shell.invalidate();
            }
        }

        // 开始下载：把勾选的（没勾就是全部）待下载任务放行
        if (solidBtn(ui, g, pullR, L"开始下载", 0x0071e3, waiting > 0)) {
            std::vector<int> go = st.dlSel;
            ctx.shell.startStagedTasks(go);     // 空 = 全部待下载
            st.dlSelClear();
            ctx.shell.invalidate();
        }
        // 全部开始：待下载的全放行，顺手把失败/取消的也重试一遍
        if (solidBtn(ui, g, downR, L"全部开始", theme::ACCENT, unfinished > 0)) {
            ctx.shell.startStagedTasks({});
            for (const DownloadTask& t : tasks) {
                if (t.state == TaskState::Failed || t.state == TaskState::Canceled) {
                    Downloader::get().retry(t.id);
                }
            }
            st.dlSelClear();
            ctx.shell.invalidate();
        }
        // 清空：清掉已完成的
        if (solidBtn(ui, g, clearR, L"清空", theme::DANGER, cnt[2] > 0)) {
            Downloader::get().removeFinished();
            ctx.shell.invalidate();
        }
    }

    // ---------------- 列表
    RectF list = R(x0, bar.b() + 12.0f, cw, body.b() - bar.b() - 12.0f - 16.0f);
    if (list.h < 60.0f) list.h = 60.0f;

    std::vector<DownloadTask> shown;
    shown.reserve(tasks.size());
    for (const DownloadTask& t : tasks) if (inTab(t, st.dlTab)) shown.push_back(t);

    if (shown.empty()) {
        const float cy = list.y + list.h * 0.34f;
        auto* ef = g.fmt(kFont, 14.0f, 400, 1, 1);
        const wchar_t* tip = st.dlTab == 0 ? L"没有待下载的任务"
                           : (st.dlTab == 1 ? L"当前没有下载中的任务" : L"还没有已下载的视频");
        g.text(tip, R(list.x, cy, list.w, 24.0f), ef, theme::c(pal.textMuted));

        if (st.dlTab == 2) {
            RectF go = R(list.x + list.w * 0.5f - 80.0f, cy + 40.0f, 160.0f, 34.0f);
            const bool hv = ui.hovered(go);
            g.fillRound(go, theme::c(theme::ACCENT, hv ? 0.92f : 0.85f), 8.0f);
            auto* gf2 = g.fmt(kFont, 13.0f, 500, 1, 1);
            g.text(L"去解析一个链接 →", go, gf2, theme::c(0xffffff));
            if (hv && ui.in.mouseReleased && go.has(ui.in.relMx, ui.in.relMy)) {
                ctx.shell.setPage(PageId::Search);
            }
        }
        comboPopups(ctx);
        return;
    }

    const float rowH = 118.0f;
    const float gap = 10.0f;
    const float contentH = static_cast<float>(shown.size()) * (rowH + gap) - gap;
    const float viewH = list.h;

    static float scrollY = 0.0f;
    if (ui.hovered(list) && ui.in.wheel != 0.0f) scrollY -= ui.in.wheel * 56.0f;

    float maxS = contentH - viewH;
    if (maxS < 0.0f) maxS = 0.0f;
    if (scrollY < 0.0f) scrollY = 0.0f;
    if (scrollY > maxS) scrollY = maxS;

    RectF track = R(list.r() - 6.0f, list.y, 6.0f, list.h);
    scrollY = ui.scrollbar("p200-dl-list", track, contentH, viewH, scrollY);
    if (scrollY < 0.0f) scrollY = 0.0f;
    if (scrollY > maxS) scrollY = maxS;

    g.pushClip(list);
    for (size_t i = 0; i < shown.size(); ++i) {
        const float ry = list.y - scrollY + static_cast<float>(i) * (rowH + gap);
        if (ry + rowH < list.y - 4.0f || ry > list.b() + 4.0f) continue;
        drawTaskCard(ctx, shown[i], R(list.x, ry, list.w - 12.0f, rowH), true, st.dlTab == 0);
    }
    g.popClip();

    comboPopups(ctx);
}

} // namespace bd
