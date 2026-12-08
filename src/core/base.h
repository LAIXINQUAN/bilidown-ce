#pragma once
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d2d1.h>
#include <d2d1helper.h>
#include <dwrite.h>
#include <string>
#include <string_view>
#include <vector>
#include <memory>
#include <cstdint>
#include <functional>
#include <algorithm>
#include <cmath>
#include <atomic>
#include <mutex>

namespace bd {

// 下载取消旗标：worker 线程持裸引用轮询，UI 侧持 shared_ptr 置位。
// 各条长耗时路径（多线程分片、remux、ffmpeg 子进程、MF 转码）都接受它，
// 这样点叉之后能把正在做的事真正停下来，而不是等它自己跑完。
using CancelFlag = std::atomic<bool>;

// 取消回调签名：返回 true 表示「已经取消，立刻收手」。
// 用 std::function 是为了能给 nullptr（不需要取消能力的调用方）。
using CancelCheck = std::function<bool()>;

inline bool isSet(const std::atomic<bool>* f) {
    return f && f->load(std::memory_order_relaxed);
}


using Color = D2D1_COLOR_F;

inline Color C(uint32_t rgb, float a = 1.0f) {
    return Color{ ((rgb >> 16) & 0xFF) / 255.0f, ((rgb >> 8) & 0xFF) / 255.0f, (rgb & 0xFF) / 255.0f, a };
}
inline Color Argb(uint32_t argb) { return C(argb & 0xFFFFFFu, ((argb >> 24) & 0xFF) / 255.0f); }
inline Color alpha(Color c, float a) { c.a = a; return c; }
inline Color mix(Color a, Color b, float t) {
    return Color{ a.r + (b.r - a.r) * t, a.g + (b.g - a.g) * t, a.b + (b.b - a.b) * t, a.a + (b.a - a.a) * t };
}

struct RectF {
    float x = 0, y = 0, w = 0, h = 0;
    bool has(float px, float py) const { return px >= x && py >= y && px < x + w && py < y + h; }
    bool empty() const { return w <= 0 || h <= 0; }
    float r() const { return x + w; }
    float b() const { return y + h; }
    D2D1_RECT_F d2d() const { return D2D1::RectF(x, y, x + w, y + h); }
    RectF shrink(float d) const { return RectF{ x + d, y + d, w - 2 * d, h - 2 * d }; }
    RectF inset(float l, float t, float rr, float bb) const { return RectF{ x + l, y + t, w - l - rr, h - t - bb }; }
};
inline RectF R(float x, float y, float w, float h) { return RectF{ x, y, w, h }; }
inline RectF intersect(const RectF& a, const RectF& b) {
    float x0 = (std::max)(a.x, b.x), y0 = (std::max)(a.y, b.y);
    float x1 = (std::min)(a.r(), b.r()), y1 = (std::min)(a.b(), b.b());
    return RectF{ x0, y0, (std::max)(0.0f, x1 - x0), (std::max)(0.0f, y1 - y0) };
}

enum class Align { Left, Center, Right };

} // namespace bd