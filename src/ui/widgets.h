#pragma once
#include "core/base.h"
#include "ui/d2d.h"
#include "ui/theme.h"

namespace bd {

struct InputState {
    // 全局鼠标/键盘状态（每帧由 Shell 填）
    float mx = 0, my = 0;
    bool  mouseDown = false;       // 左键按下中
    bool  mousePressed = false;    // 本帧刚按下
    bool  mouseReleased = false;   // 本帧刚松开
    // 本帧 mousePressed 发生时的逻辑坐标：mx/my 会被 WM_MOUSEMOVE 覆盖，
    // 帧内的命中判定必须用按下点，否则按下后手一抖就点空。
    float pressMx = -1.0f;
    float pressMy = -1.0f;
    // 松开点：checkbox/radio 这种"按下+松开同一处"才生效的控件要用它。
    // 不能复用 pressMx —— 消息到达与 render 帧不保证对齐，按下点可能已被清掉。
    float relMx = -1.0f;
    float relMy = -1.0f;
    bool  rightClicked = false;
    float wheel = 0;               // 本帧滚轮增量（正=上）
    bool  ctrl = false, shift = false;

    std::wstring chars;            // 本帧输入的字符
    bool keyBackspace = false, keyDelete = false, keyEnter = false, keyEsc = false;
    bool keyLeft = false, keyRight = false, keyHome = false, keyEnd = false;
    bool keyUp = false, keyDown = false, keyTab = false;
    bool keyCtrlA = false, keyCtrlC = false, keyCtrlV = false, keyCtrlX = false;
};

class UI {
public:
    Graphics& g;
    const InputState& in;
    UI(Graphics& gg, const InputState& ii) : g(gg), in(ii) {}

    // 立即模式：返回 true 表示点击
    bool button(const RectF& r, const std::wstring& label, bool primary = false, bool enabled = true);
    bool iconButton(const RectF& r, const std::wstring& glyph, bool active = false, float size = 18);
    bool tab(const RectF& r, const std::wstring& label, bool active);
    bool link(const RectF& r, const std::wstring& label, int align = 0);
    bool checkbox(const RectF& r, const std::wstring& label, bool& value);
    bool radio(const RectF& r, const std::wstring& label, bool selected);
    bool toggle(const RectF& r, bool& value);

    // 输入框：需要稳定 id 来做焦点；返回 true 表示内容变化
    bool textInput(const char* id, const RectF& r, std::wstring& value,
                   const std::wstring& placeholder = L"", float fontSize = 14.0f,
                   bool password = false);

    // 进度条 / 标签
    void progressBar(const RectF& r, double pct, bool indeterminate = false);
    void pill(const RectF& r, const std::wstring& text, uint32_t bgRgb, uint32_t fgRgb);
    void separator(const RectF& r);
    void hoverBg(const RectF& r, bool hovered, float radius = 6.0f, uint32_t rgb = 0, float a = 0.06f);
    bool hovered(const RectF& r) const { return r.has(in.mx, in.my); }

    // 滚动条（返回新的 scrollY）
    float scrollbar(const char* id, const RectF& track, float contentH, float viewH, float scrollY);
    // 焦点必须跨帧存活：UI 每帧重建，焦点存在进程级静态里
    static void  setFocus(const char* id);
    static const char* focusId();
    static bool  isFocus(const char* id);
    static void  clearFocus();

    // 光标闪烁计时
    static double nowSeconds();

private:
    const char* focusId_ = nullptr;
    std::wstring clip_;
    double focusTime_ = 0;
};

// 剪贴板自由函数（widgets.cpp 实现，bd 命名空间内，UI 层通用）
bool clipGet(std::wstring& out);
bool clipSet(const std::wstring& s);

} // namespace bd