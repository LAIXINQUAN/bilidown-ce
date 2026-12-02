#pragma once
#include "core/base.h"

namespace bd {

class Graphics {
public:
    Graphics();
    ~Graphics();                        // 定义在 d2d.cpp（Cache 完整处）
    Graphics(const Graphics&) = delete;
    Graphics& operator=(const Graphics&) = delete;

    bool init(HWND hwnd);
    void shutdown();
    bool resize(UINT w, UINT h);
    void SetDpi(float scale);      // 显式同步缩放：WM_DPICHANGED 以消息参数为准
    void begin();                       // BeginDraw + Clear
    void end();                         // EndDraw，失败则重建
    bool valid() const { return rt_ != nullptr; }

    ID2D1HwndRenderTarget* rt() const { return rt_; }
    ID2D1Factory*          factory() const { return factory_; }
    IDWriteFactory*        dwrite() const { return dwrite_; }

    ID2D1SolidColorBrush* brush(Color c);
    IDWriteTextFormat*    fmt(const wchar_t* family, float size, int weight = 400,
                              int align = 0 /*0 left,1 center,2 right*/,
                              int vAlign = 0 /*0 top,1 center,2 bottom*/);

    // 形状
    void fillRect(const RectF& r, Color c, float radius = 0);
    void strokeRect(const RectF& r, Color c, float strokeWidth = 1.0f, float radius = 0);
    void fillRound(const RectF& r, Color c, float radius);
    void strokeRound(const RectF& r, Color c, float radius, float strokeWidth = 1.0f);
    void fillCircle(float cx, float cy, float r, Color c);
    void drawLine(float x0, float y0, float x1, float y1, Color c, float w = 1.0f);

    // 文本（自动裁剪到 rect 内）
    void text(const std::wstring& s, const RectF& r, IDWriteTextFormat* f, Color c,
              bool clip = true);
    void textRaw(const std::wstring& s, const RectF& r, IDWriteTextFormat* f, Color c);
    float textWidth(const std::wstring& s, IDWriteTextFormat* f);
    float lineHeight(const std::wstring& s, IDWriteTextFormat* f);
    std::vector<std::wstring> wrapText(const std::wstring& s, IDWriteTextFormat* f, float maxW);

    // 圆角图片（本地文件）
    ID2D1Bitmap* loadImage(const std::wstring& path);
    // 从 exe 内嵌资源取图（app.rc 里的 ICON），name 是资源名，例如 L"IDI_APP"。
    // 和 loadImage 共用一份缓存，失败也缓存，不反复解码。
    ID2D1Bitmap* loadImageFromResource(const wchar_t* name);
    void drawImage(ID2D1Bitmap* bmp, const RectF& r, float radius = 0, float opacity = 1.0f);

    // 裁剪 / 变换
    void pushClip(const RectF& r);
    void popClip();
    void pushTranslate(float dx, float dy);
    void pushOpacity(float o);

    UINT width() const { return w_; }
    UINT height() const { return h_; }
    float dpiScale() const { return dpi_; }

private:
    void ensureTextFormats();
    ID2D1Factory*          factory_ = nullptr;
    IDWriteFactory*        dwrite_ = nullptr;
    ID2D1HwndRenderTarget* rt_ = nullptr;
    ID2D1SolidColorBrush*  brush_ = nullptr;
    Color                  brushColor_{};
    bool                   brushSet_ = false;
    HWND                   hwnd_ = nullptr;
    UINT w_ = 0, h_ = 0;
    float dpi_ = 1.0f;
    struct Cache;
    std::unique_ptr<Cache> cache_;
};

} // namespace bd