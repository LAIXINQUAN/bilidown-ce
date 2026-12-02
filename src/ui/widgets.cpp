// widgets.cpp —— 立即模式控件库实现
//
// 约定：
//  * 每帧由 Shell 填好 InputState，控件只读；返回值表达"这一帧发生了什么"。
//  * 动画/焦点/拖拽状态用函数内 static 容器按 id 存放（UI 单线程）。
//  * 不修改任何 .h。
//  * 头里没有 popTranslate / popOpacity，所以这里**完全不用**这两个 API：
//    需要局部平移时用 pushClip + 手工偏移坐标；需要变淡时用 alpha() 预混色。
#include "ui/widgets.h"
#include "core/log.h"
#include "ui/theme.h"
#include "core/base.h"

#include <windows.h>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <string>
#include <unordered_map>

namespace bd {

// 剪贴板自由函数（对外，bd 命名空间；widgets.h 有声明）
bool clipGet(std::wstring& out) {
    out.clear();
    if (!OpenClipboard(nullptr)) return false;
    bool ok = false;
    if (HANDLE h = GetClipboardData(CF_UNICODETEXT)) {
        if (const wchar_t* p = static_cast<const wchar_t*>(GlobalLock(h))) {
            out.assign(p);
            GlobalUnlock(h);
            ok = true;
        }
    }
    CloseClipboard();
    return ok;
}

bool clipSet(const std::wstring& s) {
    if (!OpenClipboard(nullptr)) return false;
    EmptyClipboard();
    const size_t bytes = (s.size() + 1) * sizeof(wchar_t);
    HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (!h) { CloseClipboard(); return false; }
    if (void* p = GlobalLock(h)) {
        std::memcpy(p, s.c_str(), bytes);
        GlobalUnlock(h);
        SetClipboardData(CF_UNICODETEXT, h);
    }
    CloseClipboard();
    return true;
}

namespace {

const theme::Palette& pal() { return theme::get(theme::isDark()); }

constexpr const wchar_t* kUiFont   = L"Microsoft YaHei UI";
constexpr const wchar_t* kIconFont = L"Segoe MDL2 Assets";

// ---------------------------------------------------------------- 内部状态

struct EditState {
    size_t caret  = 0;
    size_t anchor = SIZE_MAX;   // 选区锚点；SIZE_MAX 或 ==caret 表示无选区
    float  offset = 0.0f;       // 水平滚动偏移
};

struct ToggleState {
    float  pos  = 0.0f;   // 0=关 1=开
    float  from = 0.0f;   // 本次动画起点
    float  tgt  = 0.0f;   // 上次看到的目标；目标变化才重锚，否则每帧重锚会把动画卡死
    double t0   = 0.0;    // 本次动画起点时刻
    bool   init = false;
};

std::unordered_map<std::string, EditState>&   edits()   { static std::unordered_map<std::string, EditState> m;   return m; }
std::unordered_map<std::string, ToggleState>& toggles() { static std::unordered_map<std::string, ToggleState> m; return m; }
std::unordered_map<std::string, float>&       drags()   { static std::unordered_map<std::string, float> m;       return m; }
// 记录每个 textInput 上一帧是否处于焦点：用于"点外部失焦"和 caret 闪烁复位
std::unordered_map<std::string, bool>&        lastFocus() { static std::unordered_map<std::string, bool> m;     return m; }

std::string keyOf(const char* id) { return id ? std::string(id) : std::string(); }

// label 可能重复，用位置做动画 key
std::string posKey(const RectF& r) {
    return std::to_string((long long)std::lround(r.x * 10000.0f)) + "," +
           std::to_string((long long)std::lround(r.y * 10000.0f));
}

// 图标字体：Unicode 符号区走 MDL2，其余走正文字体
const wchar_t* fontForGlyph(const std::wstring& glyph) {
    if (glyph.empty()) return kUiFont;
    const wchar_t c = glyph[0];
    if (c >= 0x2000 && c < 0xF900) return kIconFont;
    return kUiFont;
}

// ---------------------------------------------------------------- 剪贴板状态

// ---------------------------------------------------------------- 选区辅助

std::wstring sanitize(const std::wstring& raw) {
    std::wstring out;
    out.reserve(raw.size());
    for (wchar_t c : raw) {
        if (c < 0x20 || c == 0x7F) continue;   // 丢掉 CR/LF/TAB 与其它控制字符
        out.push_back(c);
    }
    return out;
}

size_t selBegin(const EditState& e) {
    if (e.anchor == SIZE_MAX || e.anchor == e.caret) return e.caret;
    return e.anchor < e.caret ? e.anchor : e.caret;
}
size_t selEnd(const EditState& e) {
    if (e.anchor == SIZE_MAX || e.anchor == e.caret) return e.caret;
    return e.anchor < e.caret ? e.caret : e.anchor;
}
bool hasSel(const EditState& e) { return e.anchor != SIZE_MAX && e.anchor != e.caret; }

void dropSelection(std::wstring& v, EditState& e) {
    if (!hasSel(e)) return;
    size_t a = selBegin(e), b = selEnd(e);
    if (a > v.size()) a = v.size();
    if (b > v.size()) b = v.size();
    v.erase(a, b - a);
    e.caret = a;
    e.anchor = SIZE_MAX;
}

void insertAt(std::wstring& v, EditState& e, const std::wstring& ins) {
    dropSelection(v, e);
    if (e.caret > v.size()) e.caret = v.size();
    v.insert(e.caret, ins);
    e.caret += ins.size();
}

} // namespace

// ------------------------------------------------------------------ 计时 / 焦点

double UI::nowSeconds() {
    using clock = std::chrono::steady_clock;
    static const clock::time_point t0 = clock::now();
    return std::chrono::duration<double>(clock::now() - t0).count();
}

// 焦点跨帧存活的进程级静态：UI 每帧重建，成员变量会丢焦点
static std::string& focusStore() { static std::string s; return s; }

void UI::setFocus(const char* id) { focusStore() = id ? id : ""; }
const char* UI::focusId() { return focusStore().empty() ? nullptr : focusStore().c_str(); }
void UI::clearFocus() { focusStore().clear(); }
bool UI::isFocus(const char* id) {
    if (!id || focusStore().empty()) return false;
    return focusStore() == id;
}

// ------------------------------------------------------------------ 按钮

bool UI::button(const RectF& r, const std::wstring& label, bool primary, bool enabled) {
    if (r.w <= 0 || r.h <= 0) return false;

    const bool hot     = enabled && hovered(r);
    const bool pressed = hot && in.mouseDown;
    const bool clicked = hot && in.mouseReleased && r.has(in.relMx, in.relMy);

    IDWriteTextFormat* f = g.fmt(kUiFont, 14.0f, 400, 1, 1);

    if (primary) {
        float a = pressed ? 0.75f : (hot ? 0.95f : 0.85f);
        g.fillRound(r, C(theme::ACCENT, enabled ? a : a * 0.4f), 6.0f);
        g.text(label, r, f, alpha(C(0xffffff), enabled ? 1.0f : 0.4f));
    } else {
        g.fillRound(r, enabled ? (hot ? C(0xf5f5f5) : C(pal().cardBg))
                              : alpha(C(pal().cardBg), 0.4f), 6.0f);
        g.strokeRound(r.shrink(0.5f),
                      enabled ? theme::border() : alpha(theme::border(), 0.4f), 6.0f, 1.0f);
        g.text(label, r, f, enabled ? theme::textSub() : alpha(theme::textSub(), 0.4f));
    }
    return clicked;
}

// ------------------------------------------------------------------ 图标按钮

bool UI::iconButton(const RectF& r, const std::wstring& glyph, bool active, float size) {
    if (r.w <= 0 || r.h <= 0) return false;
    const bool hot = hovered(r);

    if (active)   g.fillRound(r, C(theme::ACCENT, 0.12f), 6.0f);
    else if (hot) g.fillRound(r, C(0x000000, 0.06f), 6.0f);

    const Color tc = active ? theme::accent() : (hot ? theme::text() : theme::textSub());
    IDWriteTextFormat* f = g.fmt(fontForGlyph(glyph), size, 400, 1, 1);
    g.text(glyph, r, f, tc, false);

    return hot && in.mouseReleased && r.has(in.relMx, in.relMy);
}

// ------------------------------------------------------------------ 标签页

bool UI::tab(const RectF& r, const std::wstring& label, bool active) {
    if (r.w <= 0 || r.h <= 0) return false;
    const bool hot = hovered(r);

    if (hot && !active) g.fillRound(r, C(0x000000, 0.03f), 6.0f);

    IDWriteTextFormat* f = g.fmt(kUiFont, 14.0f, active ? 600 : 400, 1, 1);
    g.text(label, r, f, active ? theme::accent() : (hot ? theme::text() : theme::textSub()), false);

    if (active || hot) {
        float lw = std::max(8.0f, std::min(g.textWidth(label, f), r.w - 8.0f));
        float x  = r.x + (r.w - lw) * 0.5f;
        g.fillRect(R(x, r.b() - 2.0f, lw, 2.0f),
                   active ? theme::accent() : C(theme::ACCENT, 0.25f), 1.0f);
    }
    return hot && in.mouseReleased && r.has(in.relMx, in.relMy);
}

// ------------------------------------------------------------------ 链接

bool UI::link(const RectF& r, const std::wstring& label, int align) {
    if (r.w <= 0 || r.h <= 0) return false;
    const bool hot = hovered(r);

    IDWriteTextFormat* f = g.fmt(kUiFont, 14.0f, 400, align, 1);
    g.text(label, r, f, theme::accent(), false);

    if (hot) {
        const float tw = g.textWidth(label, f);
        float lx = r.x;
        if (align == 1)      lx = r.x + (r.w - tw) * 0.5f;
        else if (align == 2) lx = r.x + r.w - tw;
        const float ly = r.y + r.h * 0.5f + 8.0f;
        g.drawLine(lx, ly, lx + tw, ly, theme::accent(), 1.0f);
    }
    return hot && in.mouseReleased && r.has(in.relMx, in.relMy);
}

// ------------------------------------------------------------------ 复选 / 单选

bool UI::checkbox(const RectF& r, const std::wstring& label, bool& value) {
    if (r.w <= 0 || r.h <= 0) return false;
    const bool hot = hovered(r);

    const float box = 18.0f;
    RectF br(r.x, r.y + (r.h - box) * 0.5f, box, box);

    if (value) {
        g.fillRound(br, theme::accent(), 3.0f);
        // 白色对勾：两段折线
        g.drawLine(br.x + 4.0f,  br.y + 9.2f,  br.x + 7.4f,  br.y + 12.8f, C(0xffffff), 1.8f);
        g.drawLine(br.x + 7.4f,  br.y + 12.8f, br.x + 13.9f, br.y + 5.4f,  C(0xffffff), 1.8f);
    } else {
        g.fillRound(br, hot ? C(theme::ACCENT, 0.05f) : C(pal().inputBg), 3.0f);
        g.strokeRound(br.shrink(0.75f),
                      hot ? C(theme::ACCENT, 0.55f) : C(pal().inputBorder), 3.0f, 1.5f);
    }

    if (!label.empty()) {
        IDWriteTextFormat* f = g.fmt(kUiFont, 14.0f, 400, 0, 1);
        g.text(label, R(br.x + box + 8.0f, r.y, std::max(0.0f, r.w - box - 8.0f), r.h),
               f, hot ? theme::text() : theme::textSub(), true);
    }

    // 用松开点判定：按下点可能已在上一帧被 clearFrameInput 清掉
    if (hot && in.mouseReleased && r.has(in.relMx, in.relMy)) {
        value = !value;
        return true;
    }
    return false;
}

bool UI::radio(const RectF& r, const std::wstring& label, bool selected) {
    if (r.w <= 0 || r.h <= 0) return false;
    const bool hot = hovered(r);

    const float d = 16.0f;
    RectF cr(r.x, r.y + (r.h - d) * 0.5f, d, d);
    const float cx = cr.x + d * 0.5f, cy = cr.y + d * 0.5f;

    if (selected) {
        // 外圈 accent 环 + 内圈 accent 实心点（中间留白圈）
        g.strokeRound(cr.shrink(0.75f), theme::accent(), 8.0f, 1.5f);
        g.fillCircle(cx, cy, 3.2f, theme::accent());
    } else {
        g.fillCircle(cx, cy, 8.0f, hot ? C(theme::ACCENT, 0.05f) : C(pal().inputBg));
        g.strokeRound(cr.shrink(0.75f),
                      hot ? C(theme::ACCENT, 0.55f) : C(pal().inputBorder), 8.0f, 1.5f);
    }

    if (!label.empty()) {
        IDWriteTextFormat* f = g.fmt(kUiFont, 14.0f, 400, 0, 1);
        g.text(label, R(cr.x + d + 8.0f, r.y, std::max(0.0f, r.w - d - 8.0f), r.h),
               f, hot ? theme::text() : theme::textSub(), true);
    }

    return hot && in.mouseReleased && !selected && r.has(in.relMx, in.relMy);
}

// ------------------------------------------------------------------ 开关

bool UI::toggle(const RectF& r, bool& value) {
    if (r.w <= 0 || r.h <= 0) return false;
    const bool hot = hovered(r);
    const double now = nowSeconds();

    ToggleState& st = toggles()[posKey(r)];
    const float target = value ? 1.0f : 0.0f;

    if (!st.init) { st.init = true; st.pos = target; st.from = target; st.tgt = target; st.t0 = now; }

    // 目标变了 → 从现在的位置重新起动画（只在目标改变那一帧重锚）
    if (st.tgt != target) {
        st.from = st.pos;
        st.t0 = now;
        st.tgt = target;
    }
    if (std::fabs(st.pos - target) > 0.0005f) {
        constexpr double kDur = 0.15;
        float k = (float)((now - st.t0) / kDur);
        k = std::clamp(k, 0.0f, 1.0f);
        st.pos = st.from + (target - st.from) * k;
        if (k >= 1.0f) { st.pos = target; st.from = target; }
    } else {
        st.pos = target;
        st.from = target;
    }

    const float h = 22.0f, w = 44.0f;
    RectF rr(r.x, r.y + (r.h - h) * 0.5f, w, h);

    Color track = mix(C(0xc8c8c8), theme::accent(), st.pos);
    if (hot) track = mix(track, C(0x000000), 0.06f);
    g.fillRound(rr, track, h * 0.5f);

    const float knobD = h - 4.0f;
    const float knobX = rr.x + 2.0f + st.pos * (w - h) + knobD * 0.5f;
    g.fillCircle(knobX, rr.y + h * 0.5f, knobD * 0.5f, C(0xffffff));

    if (hot && in.mouseReleased && r.has(in.relMx, in.relMy)) {
        value = !value;
        st.from = st.pos;
        st.t0 = now;
        return true;
    }
    return false;
}

// ------------------------------------------------------------------ 输入框

bool UI::textInput(const char* id, const RectF& r, std::wstring& value,
                   const std::wstring& placeholder, float fontSize, bool password) {
    if (r.w <= 0 || r.h <= 0) return false;

    const std::string key = keyOf(id);
    EditState& e = edits()[key];
    const bool hot = hovered(r);
    const double now = nowSeconds();
    focusTime_ = now;      // 本帧时刻：caret 闪烁与其它时间相关判断共用

    if (e.caret > value.size()) e.caret = value.size();

    // ---- 焦点切换 ----
    // 用「按下点」判定：hot 是当前鼠标位置，按下后一次 WM_MOUSEMOVE 就能把它抖出框
    const bool pressIn  = in.mousePressed && r.has(in.pressMx, in.pressMy);
    if (pressIn) {
        setFocus(id); e.anchor = SIZE_MAX; e.offset = 0.0f;
    } else if (in.mousePressed && isFocus(id)) {
        clearFocus();
    }
    if (in.keyEsc && isFocus(id)) clearFocus();

    const bool focused = isFocus(id);
    focusId_ = focused ? id : nullptr;   // 头里的私有字段：记本实例最后一个聚焦控件
    bool changed = false;

    // ---- 键盘 ----
    if (focused) {
        if (in.keyCtrlA) { e.anchor = 0; e.caret = value.size(); }

        if (in.keyCtrlC && hasSel(e)) clipSet(value.substr(selBegin(e), selEnd(e) - selBegin(e)));
        if (in.keyCtrlX) {
            if (hasSel(e)) { clipSet(value.substr(selBegin(e), selEnd(e) - selBegin(e))); dropSelection(value, e); }
            else if (!value.empty()) { clipSet(value); value.clear(); e.caret = 0; }
            changed = true;
        }
        if (in.keyCtrlV) {
            std::wstring p;
            if (clipGet(p)) { p = sanitize(p); if (!p.empty()) { insertAt(value, e, p); changed = true; } }
        }

        if (in.keyBackspace) {
            if (hasSel(e)) { dropSelection(value, e); changed = true; }
            else if (e.caret > 0 && !value.empty()) { value.erase(e.caret - 1, 1); --e.caret; changed = true; }
        }
        if (in.keyDelete) {
            if (hasSel(e)) { dropSelection(value, e); changed = true; }
            else if (e.caret < value.size()) { value.erase(e.caret, 1); changed = true; }
        }

        if (in.keyLeft) {
            if (in.shift) {
                if (e.anchor == SIZE_MAX) e.anchor = e.caret;
                if (e.caret > 0) --e.caret;
            } else {
                if (hasSel(e)) e.caret = selBegin(e);
                else if (e.caret > 0) --e.caret;
                e.anchor = SIZE_MAX;
            }
        }
        if (in.keyRight) {
            if (in.shift) {
                if (e.anchor == SIZE_MAX) e.anchor = e.caret;
                if (e.caret < value.size()) ++e.caret;
            } else {
                if (hasSel(e)) e.caret = selEnd(e);
                else if (e.caret < value.size()) ++e.caret;
                e.anchor = SIZE_MAX;
            }
        }
        if (in.keyHome) { e.caret = 0; e.anchor = SIZE_MAX; }
        if (in.keyEnd)  { e.caret = value.size(); e.anchor = SIZE_MAX; }

        if (!in.chars.empty()) {
            std::wstring s = sanitize(in.chars);
            if (!s.empty()) { insertAt(value, e, s); changed = true; }
        }
    }
    if (e.caret > value.size()) e.caret = value.size();
    lastFocus()[key] = focused;

    // ---- 外框（对齐原版 .search input：2px 边框、圆角 8px、聚焦外发光）----
    if (focused) {
        g.strokeRound(R(r.x - 1.5f, r.y - 1.5f, r.w + 3.0f, r.h + 3.0f),
                      C(theme::ACCENT, 0.28f), 10.0f, 2.5f);
    }
    g.fillRound(r, C(pal().inputBg), 8.0f);
    g.strokeRound(r.shrink(1.0f),
                  focused ? C(theme::ACCENT, 0.6f) : C(pal().inputBorder), 8.0f, 2.0f);

    // ---- 文本区 ----
    const float padL = 12.0f, padR = 12.0f;
    RectF inner(r.x + padL, r.y + 2.0f, std::max(4.0f, r.w - padL - padR), r.h - 4.0f);

    IDWriteTextFormat* f = g.fmt(kUiFont, fontSize, 400, 0, 1);
    const std::wstring shown = password ? std::wstring(value.size(), L'\u2022') : value;

    auto xOf = [&](size_t idx) -> float {
        if (idx == 0) return 0.0f;
        if (idx >= shown.size()) return g.textWidth(shown, f);
        return g.textWidth(shown.substr(0, idx), f);
    };

    const float caretX = xOf(e.caret);

    // 水平滚动：保证 caret 在可视区内
    if (focused) {
        if (caretX - e.offset > inner.w - 1.0f) e.offset = caretX - inner.w + 1.0f;
        if (caretX - e.offset < 0.0f)           e.offset = caretX;
    } else {
        e.offset = 0.0f;
    }
    if (e.offset < 0.0f) e.offset = 0.0f;

    g.pushClip(inner);

    if (shown.empty() && !placeholder.empty()) {
        g.text(placeholder, inner, f, C(pal().textMuted), false);
    } else {
        if (focused && hasSel(e)) {
            const float sx = xOf(selBegin(e)), ex = xOf(selEnd(e));
            g.fillRect(R(inner.x - e.offset + sx, inner.y + 3.0f, ex - sx, inner.h - 6.0f),
                       C(theme::ACCENT, 0.18f), 2.0f);
        }
        // 宽度给足，靠 pushClip 截断（fmt 已设 NO_WRAP）
        g.text(shown, R(inner.x - e.offset, inner.y, 1e6f, inner.h), f, theme::text(), false);
    }

    // ---- 光标：1.06s 周期，前 0.53s 亮 ----
    if (focused && std::fmod(now, 1.06) < 0.53) {
        const float cx = std::clamp(inner.x - e.offset + caretX, inner.x, inner.x + inner.w - 0.75f);
        float lh = std::min(inner.h - 6.0f, fontSize * 1.3f);
        if (lh < 8.0f) lh = 8.0f;
        const float top = inner.y + (inner.h - lh) * 0.5f;
        g.drawLine(cx, top, cx, top + lh, theme::accent(), 1.5f);
    }

    g.popClip();
    return changed;
}

// ------------------------------------------------------------------ 进度条

void UI::progressBar(const RectF& r, double pct, bool indeterminate) {
    if (r.w <= 0 || r.h <= 0) return;

    const float h = std::min(r.h, 6.0f);
    RectF track(r.x, r.y + (r.h - h) * 0.5f, r.w, h);
    if (track.w <= 0.0f) return;

    g.fillRound(track, C(pal().scrollTrack), h * 0.5f);

    if (indeterminate) {
        constexpr double period = 1.6;
        const double ph = std::fmod(nowSeconds(), period) / period;    // 0..1
        const float bw = track.w * 0.30f;
        const float x0 = track.x - bw + (float)ph * (track.w + bw);
        const float x1 = x0 + bw;
        const float a = std::max(x0, track.x);
        const float b = std::min(x1, track.x + track.w);
        if (b > a) {
            g.pushClip(track);
            g.fillRound(R(a, track.y, b - a, h), theme::accent(), h * 0.5f);
            g.popClip();
        }
        return;
    }

    double p = pct;
    if (p > 1.0 && p <= 100.0) p /= 100.0;
    p = std::clamp(p, 0.0, 1.0);
    float fw = track.w * (float)p;
    if (fw <= 0.5f) return;
    if (fw < h) fw = std::min(h, track.w);      // 极小值保留一个圆头
    g.fillRound(R(track.x, track.y, fw, h), theme::accent(), h * 0.5f);
}

// ------------------------------------------------------------------ 标签 / 分隔 / hover 底

void UI::pill(const RectF& r, const std::wstring& text, uint32_t bgRgb, uint32_t fgRgb) {
    if (r.w <= 0 || r.h <= 0) return;
    g.fillRound(r, C(bgRgb), r.h * 0.5f);
    IDWriteTextFormat* f = g.fmt(kUiFont, 11.0f, 400, 1, 1);
    g.text(text, r, f, C(fgRgb), true);
}

void UI::separator(const RectF& r) {
    if (r.w <= 0 || r.h <= 0) return;
    const float y = r.y + r.h * 0.5f;
    g.fillRect(R(r.x, y - 0.5f, r.w, 1.0f), C(pal().borderLight));
}

void UI::hoverBg(const RectF& r, bool hoveredFlag, float radius, uint32_t rgb, float a) {
    if (!hoveredFlag || r.w <= 0 || r.h <= 0) return;
    g.fillRound(r, C(rgb ? rgb : 0, a), radius);
}

// ------------------------------------------------------------------ 滚动条

float UI::scrollbar(const char* id, const RectF& track, float contentH, float viewH, float scrollY) {
    if (track.w <= 0 || track.h <= 0) return scrollY;

    const std::string key = keyOf(id);

    if (contentH <= viewH + 0.5f) {              // 不需要滚动：顺手清掉拖拽态
        drags().erase(key);
        return 0.0f;
    }

    const float range  = contentH - viewH;
    const float barW   = 8.0f;
    const float thumbH = std::min(track.h, std::max(30.0f, track.h * (viewH / contentH)));
    const float travel = track.h - thumbH;

    // 先按当前 scrollY 算出 thumb 位置，用于命中测试
    auto thumbRectFor = [&](float sy) {
        const float p = range > 0.0f ? std::clamp(sy / range, 0.0f, 1.0f) : 0.0f;
        return RectF(track.x + track.w - barW, track.y + travel * p, barW, thumbH);
    };

    float next = scrollY;

    auto it = drags().find(key);
    if (it != drags().end()) {
        if (!in.mouseDown) {
            drags().erase(it);                   // 松开：结束拖拽
        } else {
            const float rel = (in.my - track.y) - it->second;   // 减去抓取偏移
            const float p   = travel > 0.0f ? std::clamp(rel / travel, 0.0f, 1.0f) : 0.0f;
            next = p * range;
        }
    } else if (in.mousePressed && track.has(in.pressMx, in.pressMy)) {
        const RectF th = thumbRectFor(scrollY);
        if (th.has(in.mx, in.my)) {
            drags()[key] = in.my - th.y;         // 抓住 thumb
        } else if (travel > 0.0f) {              // 点轨道空白：居中跳到该处
            const float rel = (in.my - track.y) - thumbH * 0.5f;
            next = std::clamp(rel / travel, 0.0f, 1.0f) * range;
        }
    }

    // 滚轮：只在鼠标位于 track 上（或正在拖）时消费，其余交给调用方
    const bool draggingNow = drags().count(key) > 0;
    if (in.wheel != 0.0f && (draggingNow || track.has(in.mx, in.my))) {
        next -= in.wheel * 40.0f;
    }

    next = std::clamp(next, 0.0f, range);

    // ---- 绘制（用这一帧的新位置，跟手）----
    const RectF th = thumbRectFor(next);
    const bool hot = track.has(in.mx, in.my) || draggingNow;

    const theme::Palette& pal = theme::get(theme::isDark());
    Color thumbC = C(pal.scrollThumb);
    if (hot) thumbC = mix(thumbC, C(0x000000), 0.14f);   // #dcdcdc → ≈#d2d2d2，对齐原版 hover

    g.fillRound(R(track.x + track.w - barW, track.y, barW, track.h), C(pal.scrollTrack), 3.0f);
    g.fillRound(th, thumbC, 3.0f);

    return next;
}

} // namespace bd
