// d2d.cpp —— Direct2D / DirectWrite 绘制层实现
//
// DPI 策略：render target 用 SetDpi(96*dpi)，于是 1 DIP == 1 逻辑像素，
// 所有绘制坐标 / RectF 都是逻辑像素（96dpi 基准），不需要额外的 scale 变换；
// pushTranslate 在这个基础上做平移。begin() 里把变换重置为 identity。
#include "ui/d2d.h"
#include "ui/theme.h"
#include "core/log.h"

#include <wincodec.h>
#include <unordered_map>
#include <cmath>

namespace bd {

struct Graphics::Cache {
    std::unordered_map<std::wstring, IDWriteTextFormat*> fmts;
    std::unordered_map<std::wstring, ID2D1Bitmap*>       imgs;
    IWICImagingFactory* wic = nullptr;
    std::vector<D2D1_MATRIX_3X2_F> trans;   // pushTranslate 的变换栈
    std::vector<int> stack;                 // 1=clip, 2=layer，用于 end() 兜底清栈
    int clipDepth = 0;

    ~Cache() {
        for (auto& kv : fmts) if (kv.second) kv.second->Release();
        for (auto& kv : imgs) if (kv.second) kv.second->Release();
        if (wic) { wic->Release(); wic = nullptr; }
    }
};
Graphics::Graphics() = default;
Graphics::~Graphics() { shutdown(); }


namespace {

constexpr int kStackClip  = 1;
constexpr int kStackLayer = 2;

float colorEq(const D2D1_COLOR_F& a, const D2D1_COLOR_F& b) {
    return std::fabs(a.r - b.r) + std::fabs(a.g - b.g) + std::fabs(a.b - b.b) + std::fabs(a.a - b.a);
}

} // namespace

// ------------------------------------------------------------------ 生命周期

bool Graphics::init(HWND hwnd) {
    shutdown();
    hwnd_ = hwnd;
    if (!cache_) cache_ = std::make_unique<Cache>();

    if (!factory_) {
        HRESULT hr = D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, &factory_);
        if (FAILED(hr) || !factory_) { factory_ = nullptr; return false; }
    }
    if (!dwrite_) {
        HRESULT hr = DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                         reinterpret_cast<IUnknown**>(&dwrite_));
        if (FAILED(hr) || !dwrite_) { dwrite_ = nullptr; return false; }
    }

    // WIC 工厂（失败不致命，只是加载不了图）
    if (!cache_->wic) {
        CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                         IID_PPV_ARGS(&cache_->wic));
    }

    UINT d = 96;
    if (hwnd) {
        d = GetDpiForWindow(hwnd);
        if (d == 0) d = 96;
    }
    dpi_ = (float)d / 96.0f;

    RECT rc{};
    if (hwnd) GetClientRect(hwnd, &rc);
    UINT pw = (UINT)(rc.right - rc.left);
    UINT ph = (UINT)(rc.bottom - rc.top);
    if (pw == 0) pw = 1;
    if (ph == 0) ph = 1;

    D2D1_RENDER_TARGET_PROPERTIES rtp = D2D1::RenderTargetProperties(
        D2D1_RENDER_TARGET_TYPE_DEFAULT,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE),
        96.0f * dpi_, 96.0f * dpi_);

    HRESULT hr = factory_->CreateHwndRenderTarget(
        rtp, D2D1::HwndRenderTargetProperties(hwnd, D2D1::SizeU(pw, ph)), &rt_);
    if (FAILED(hr) || !rt_) { rt_ = nullptr; return false; }

    rt_->SetDpi(96.0f * dpi_, 96.0f * dpi_);
    w_ = (UINT)std::lround((float)pw / dpi_);
    h_ = (UINT)std::lround((float)ph / dpi_);
    return true;
}

void Graphics::shutdown() {
    if (brush_) { brush_->Release(); brush_ = nullptr; }
    brushSet_ = false;
    if (rt_) { rt_->Release(); rt_ = nullptr; }
    if (cache_) {
        cache_->trans.clear();
        cache_->stack.clear();
        cache_->clipDepth = 0;
    }
    if (dwrite_) { dwrite_->Release(); dwrite_ = nullptr; }
    if (factory_) { factory_->Release(); factory_ = nullptr; }
    cache_.reset();
    hwnd_ = nullptr;
    w_ = h_ = 0;
    dpi_ = 1.0f;
}

void Graphics::SetDpi(float scale) {
    if (!(scale > 0.1f)) return;
    if (std::fabs(scale - dpi_) <= 0.001f) return;
    dpi_ = scale;
    if (rt_) rt_->SetDpi(96.0f * dpi_, 96.0f * dpi_);
}

bool Graphics::resize(UINT w, UINT h) {
    if (w == 0 || h == 0) return false;
    if (!rt_) {
        // RT 掉过（D2DERR_RECREATE_TARGET 重建失败）：w_/h_ 会永久停在 0，
        // 布局塌成负宽后整窗点不中。这里直接重建一次。
        logf("Graphics::resize: rt_ is null, re-init (%ux%u)", w, h);
        if (!init(hwnd_)) return false;
    }

    if (hwnd_) {
        UINT d = GetDpiForWindow(hwnd_);
        if (d != 0) {
            float nd = (float)d / 96.0f;
            if (std::fabs(nd - dpi_) > 0.001f) {
                dpi_ = nd;
                rt_->SetDpi(96.0f * dpi_, 96.0f * dpi_);
            }
        }
    }
    HRESULT hr = rt_->Resize(D2D1::SizeU(w, h));
    if (FAILED(hr)) {
        // 尺寸被拒绝：尝试整体重建一次
        HWND hw = hwnd_;
        shutdown();
        return init(hw);
    }
    w_ = (UINT)std::lround((float)w / dpi_);
    h_ = (UINT)std::lround((float)h / dpi_);
    return true;
}

void Graphics::begin() {
    if (!rt_) return;
    if (cache_) {
        cache_->trans.clear();
        cache_->stack.clear();
        cache_->clipDepth = 0;
    }
    rt_->BeginDraw();
    rt_->SetTransform(D2D1::Matrix3x2F::Identity());
    rt_->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    rt_->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_CLEARTYPE);
    rt_->Clear(theme::bg());
}

void Graphics::end() {
    if (!rt_) return;
    if (cache_) {
        while (!cache_->stack.empty()) {
            int k = cache_->stack.back();
            cache_->stack.pop_back();
            if (k == kStackClip) { rt_->PopAxisAlignedClip(); if (cache_->clipDepth > 0) --cache_->clipDepth; }
            else                 { rt_->PopLayer(); }
        }
        cache_->trans.clear();
        cache_->clipDepth = 0;
    }
    rt_->SetTransform(D2D1::Matrix3x2F::Identity());
    HRESULT hr = rt_->EndDraw();
    if (hr == D2DERR_RECREATE_TARGET) {
        if (brush_) { brush_->Release(); brush_ = nullptr; brushSet_ = false; }
        if (rt_) { rt_->Release(); rt_ = nullptr; }
        HWND hw = hwnd_;
        if (hw) init(hw);
    }
}

// ------------------------------------------------------------------ 笔 / 字体

ID2D1SolidColorBrush* Graphics::brush(Color c) {
    if (!rt_) return nullptr;
    if (!brush_) {
        HRESULT hr = rt_->CreateSolidColorBrush(c, &brush_);
        if (FAILED(hr) || !brush_) { brush_ = nullptr; return nullptr; }
        brushColor_ = c;
        brushSet_ = true;
        return brush_;
    }
    if (!brushSet_ || colorEq(brushColor_, c) > 0.0005f) {
        brush_->SetColor(c);
        brushColor_ = c;
        brushSet_ = true;
    }
    return brush_;
}

void Graphics::ensureTextFormats() {
    if (!cache_) cache_ = std::make_unique<Cache>();
    if (cache_->fmts.empty()) {
        cache_->fmts.reserve(32);
        cache_->imgs.reserve(16);
    }
}

IDWriteTextFormat* Graphics::fmt(const wchar_t* family, float size, int weight,
                                 int align, int vAlign) {
    if (!dwrite_) return nullptr;
    if (!cache_) cache_ = std::make_unique<Cache>();

    const wchar_t* fam = (family && *family) ? family : L"Microsoft YaHei UI";
    int size100 = (int)std::lround(size * 100.0f);

    std::wstring key(fam);
    key += L'\x01';
    key += std::to_wstring(size100);
    key += L'\x01'; key += std::to_wstring(weight);
    key += L'\x01'; key += std::to_wstring(align);
    key += L'\x01'; key += std::to_wstring(vAlign);

    auto it = cache_->fmts.find(key);
    if (it != cache_->fmts.end()) return it->second;

    IDWriteTextFormat* f = nullptr;
    HRESULT hr = dwrite_->CreateTextFormat(
        fam, nullptr,
        (DWRITE_FONT_WEIGHT)(weight < 1 ? 400 : weight),
        DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
        size, L"zh-CN", &f);
    if (FAILED(hr) || !f) {
        // family 不存在时退回系统默认（保证不崩）
        if (f) { f->Release(); f = nullptr; }
        hr = dwrite_->CreateTextFormat(L"Microsoft YaHei UI", nullptr,
                                       (DWRITE_FONT_WEIGHT)(weight < 1 ? 400 : weight),
                                       DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                       size, L"zh-CN", &f);
        if (FAILED(hr) || !f) return nullptr;
    }
    f->SetTextAlignment(align == 1 ? DWRITE_TEXT_ALIGNMENT_CENTER
                      : align == 2 ? DWRITE_TEXT_ALIGNMENT_TRAILING
                                   : DWRITE_TEXT_ALIGNMENT_LEADING);
    f->SetParagraphAlignment(vAlign == 1 ? DWRITE_PARAGRAPH_ALIGNMENT_CENTER
                            : vAlign == 2 ? DWRITE_PARAGRAPH_ALIGNMENT_FAR
                                          : DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
    f->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    cache_->fmts.emplace(std::move(key), f);
    return f;
}

// ------------------------------------------------------------------ 形状

void Graphics::fillRect(const RectF& r, Color c, float radius) {
    if (!rt_ || r.w <= 0 || r.h <= 0) return;
    ID2D1SolidColorBrush* b = brush(c);
    if (!b) return;
    if (radius > 0.0f) rt_->FillRoundedRectangle(D2D1::RoundedRect(r.d2d(), radius, radius), b);
    else               rt_->FillRectangle(r.d2d(), b);
}

void Graphics::strokeRect(const RectF& r, Color c, float strokeWidth, float radius) {
    if (!rt_) return;
    ID2D1SolidColorBrush* b = brush(c);
    if (!b) return;
    if (radius > 0.0f) rt_->DrawRoundedRectangle(D2D1::RoundedRect(r.d2d(), radius, radius), b, strokeWidth);
    else               rt_->DrawRectangle(r.d2d(), b, strokeWidth);
}

void Graphics::fillRound(const RectF& r, Color c, float radius) { fillRect(r, c, radius); }

void Graphics::strokeRound(const RectF& r, Color c, float radius, float strokeWidth) {
    strokeRect(r, c, strokeWidth, radius);
}

void Graphics::fillCircle(float cx, float cy, float rad, Color c) {
    if (!rt_ || rad <= 0) return;
    ID2D1SolidColorBrush* b = brush(c);
    if (!b) return;
    rt_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), rad, rad), b);
}

void Graphics::drawLine(float x0, float y0, float x1, float y1, Color c, float w) {
    if (!rt_) return;
    ID2D1SolidColorBrush* b = brush(c);
    if (!b) return;
    rt_->DrawLine(D2D1::Point2F(x0, y0), D2D1::Point2F(x1, y1), b, w);
}

// ------------------------------------------------------------------ 文本

void Graphics::text(const std::wstring& s, const RectF& r, IDWriteTextFormat* f, Color c, bool clip) {
    if (!rt_ || !f || s.empty() || r.w <= 0 || r.h <= 0) return;
    ID2D1SolidColorBrush* b = brush(c);
    if (!b) return;
    if (!cache_) cache_ = std::make_unique<Cache>();

    if (clip) {
        rt_->PushAxisAlignedClip(r.d2d(), D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        cache_->stack.push_back(kStackClip);
        ++cache_->clipDepth;
    }
    rt_->DrawText(s.c_str(), (UINT32)s.size(), f, r.d2d(), b,
                  D2D1_DRAW_TEXT_OPTIONS_CLIP, DWRITE_MEASURING_MODE_NATURAL);
    if (clip) {
        rt_->PopAxisAlignedClip();
        if (!cache_->stack.empty()) cache_->stack.pop_back();
        if (cache_->clipDepth > 0) --cache_->clipDepth;
    }
}

void Graphics::textRaw(const std::wstring& s, const RectF& r, IDWriteTextFormat* f, Color c) {
    if (!rt_ || !f || s.empty() || r.w <= 0 || r.h <= 0) return;
    ID2D1SolidColorBrush* b = brush(c);
    if (!b) return;
    rt_->DrawText(s.c_str(), (UINT32)s.size(), f, r.d2d(), b,
                  D2D1_DRAW_TEXT_OPTIONS_NONE, DWRITE_MEASURING_MODE_NATURAL);
}

namespace {

// 建一个 layout 做测量；失败返回 nullptr
IDWriteTextLayout* makeLayout(IDWriteFactory* dw, const std::wstring& s, IDWriteTextFormat* f,
                              float maxW, float maxH) {
    if (!dw || !f) return nullptr;
    IDWriteTextLayout* lay = nullptr;
    HRESULT hr = dw->CreateTextLayout(s.c_str(), (UINT32)s.size(), f,
                                      maxW > 0 ? maxW : 1e6f, maxH > 0 ? maxH : 1e6f, &lay);
    if (FAILED(hr) || !lay) return nullptr;
    return lay;
}

} // namespace

float Graphics::textWidth(const std::wstring& s, IDWriteTextFormat* f) {
    if (s.empty() || !f || !dwrite_) return 0.0f;
    IDWriteTextLayout* lay = makeLayout(dwrite_, s, f, 0, 0);
    if (!lay) return 0.0f;
    DWRITE_TEXT_METRICS m{};
    float w = 0.0f;
    if (SUCCEEDED(lay->GetMetrics(&m))) w = m.widthIncludingTrailingWhitespace;
    lay->Release();
    return w;
}

float Graphics::lineHeight(const std::wstring& s, IDWriteTextFormat* f) {
    if (!f) return 0.0f;
    const std::wstring probe = s.empty() ? std::wstring(L"Ag国") : s;
    if (!dwrite_) return 0.0f;
    IDWriteTextLayout* lay = makeLayout(dwrite_, probe, f, 0, 0);
    if (!lay) return 0.0f;
    DWRITE_TEXT_METRICS m{};
    float h = 0.0f;
    if (SUCCEEDED(lay->GetMetrics(&m))) h = m.height;
    lay->Release();
    return h;
}

std::vector<std::wstring> Graphics::wrapText(const std::wstring& s, IDWriteTextFormat* f, float maxW) {
    std::vector<std::wstring> out;
    if (s.empty() || !f || !dwrite_) return out;
    // 宽度退化（还没布局完的那一帧 / 卡片被压扁）时不要硬排：
    // 把 maxW 夹到 1.0f 只会让 DWrite「一字一行」，几百字就是几百次分配。
    if (maxW <= 8.0f) { out.push_back(s); return out; }

    IDWriteTextLayout* lay = makeLayout(dwrite_, s, f, maxW, 0);
    if (!lay) { out.push_back(s); return out; }

    lay->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);

    // 先取行数：传 nullptr 时按设计返回 E_NOT_SUFFICIENT_BUFFER(0x8007007A)，
    // 那不是失败，行数已经写进 n 了 —— 所以这里只看 n，不看 HRESULT。
    UINT32 n = 0;
    lay->GetLineMetrics(nullptr, 0, &n);
    if (n == 0) { lay->Release(); out.push_back(s); return out; }

    // 防御一：行数不可能超过字符数（每行至少一个字符，末尾可能多一个空行）。
    // DWrite 若因为布局对象处于异常状态给出一个荒谬的 n，下面 lines(n) 会按
    // 那个值去分配一块天量内存 —— 宁可退回单行，也不要拿这个数字去分配。
    const size_t maxLines = s.size() + 1;
    if (static_cast<size_t>(n) > maxLines) n = static_cast<UINT32>(maxLines);

    // 防御二：宽度退化时（maxW 被夹到 1.0f，见上面的 <= 1.0f 分支）DWrite 会
    // 「一字符一行」，n 直接等于字符数。标题动辄几百字、每行又都是一个独立
    // std::wstring，那就是几百次堆分配；再叠上调用方每帧重建，帧率一掉就雪崩。
    // 界面上没有任何地方需要超过 kMaxLines 行，超出的部分直接截断。
    constexpr UINT32 kMaxLines = 512;
    if (n > kMaxLines) n = kMaxLines;

    std::vector<DWRITE_LINE_METRICS> lines(n);
    if (FAILED(lay->GetLineMetrics(lines.data(), n, &n)) || n == 0) {
        lay->Release();
        out.push_back(s);
        return out;
    }
    if (static_cast<size_t>(n) > lines.size()) n = static_cast<UINT32>(lines.size());

    // 行数已知，一次分配到位：避免 out 在 push_back 过程中反复扩容。
    out.reserve(n);

    UINT32 pos = 0;
    for (UINT32 i = 0; i < n; ++i) {
        UINT32 len = lines[i].length;
        if (pos + len > s.size()) len = (UINT32)(s.size() - pos);
        std::wstring line = s.substr(pos, len);
        pos += lines[i].length;
        // 去掉行尾的 \r / \n，调用方不需要
        while (!line.empty() && (line.back() == L'\r' || line.back() == L'\n')) line.pop_back();
        out.push_back(std::move(line));
        if (pos >= s.size()) break;
    }
    lay->Release();
    return out;
}

// ------------------------------------------------------------------ 图片

ID2D1Bitmap* Graphics::loadImage(const std::wstring& path) {
    if (!rt_ || path.empty()) return nullptr;
    if (!cache_) cache_ = std::make_unique<Cache>();

    auto it = cache_->imgs.find(path);
    if (it != cache_->imgs.end()) return it->second;   // nullptr 也会被缓存（失败不重试）

    cache_->imgs.emplace(path, nullptr);               // 占位，避免失败反复解码

    if (!cache_->wic) {
        CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                         IID_PPV_ARGS(&cache_->wic));
        if (!cache_->wic) return nullptr;
    }

    ID2D1Bitmap* bmp = nullptr;
    IWICBitmapDecoder*      dec = nullptr;
    IWICBitmapFrameDecode*  frame = nullptr;
    IWICFormatConverter*    conv = nullptr;

    HRESULT hr = cache_->wic->CreateDecoderFromFilename(
        path.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &dec);
    if (SUCCEEDED(hr) && dec) hr = dec->GetFrame(0, &frame);
    if (SUCCEEDED(hr) && frame) hr = cache_->wic->CreateFormatConverter(&conv);
    if (SUCCEEDED(hr) && conv) {
        hr = conv->Initialize(frame, GUID_WICPixelFormat32bppPBGRA,
                              WICBitmapDitherTypeNone, nullptr, 0.0f,
                              WICBitmapPaletteTypeMedianCut);
    }
    if (SUCCEEDED(hr) && conv) {
        hr = rt_->CreateBitmapFromWicBitmap(conv, nullptr, &bmp);
    }

    if (conv)  conv->Release();
    if (frame) frame->Release();
    if (dec)   dec->Release();

    if (FAILED(hr)) bmp = nullptr;
    cache_->imgs[path] = bmp;
    return bmp;
}

// 从 exe 内嵌 ICON 资源取一张 HICON，转成 D2D 位图。窗口图标和标题栏共用。
ID2D1Bitmap* Graphics::loadImageFromResource(const wchar_t* name) {
    if (!rt_ || !name || !*name) return nullptr;
    if (!cache_) cache_ = std::make_unique<Cache>();

    // 缓存键加前缀，免得和同名文件路径撞上
    std::wstring key = L"::res::";
    key += name;
    auto it = cache_->imgs.find(key);
    if (it != cache_->imgs.end()) return it->second;

    cache_->imgs.emplace(key, nullptr);          // 占位，失败不反复试

    HICON icon = (HICON)LoadImageW(GetModuleHandleW(nullptr), name, IMAGE_ICON,
                                   0, 0, LR_DEFAULTSIZE);
    if (!icon) {
        logf("[d2d] loadImageFromResource: LoadImageW(%ls) failed err=%lu", name, GetLastError());
        return nullptr;
    }

    if (!cache_->wic) {
        CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                         IID_PPV_ARGS(&cache_->wic));
        if (!cache_->wic) { DestroyIcon(icon); return nullptr; }
    }

    ID2D1Bitmap* bmp = nullptr;
    IWICBitmap* wicBmp = nullptr;
    IWICFormatConverter* conv = nullptr;
    HRESULT hr = cache_->wic->CreateBitmapFromHICON(icon, &wicBmp);
    if (SUCCEEDED(hr) && wicBmp) {
        // D2D 只吃预乘 alpha；HICON 转出来是直通 alpha，直接建位图会 0x88982f80
        hr = cache_->wic->CreateFormatConverter(&conv);
        if (SUCCEEDED(hr) && conv) {
            hr = conv->Initialize(wicBmp, GUID_WICPixelFormat32bppPBGRA,
                                  WICBitmapDitherTypeNone, nullptr, 0.0f,
                                  WICBitmapPaletteTypeMedianCut);
        }
        if (SUCCEEDED(hr) && conv) hr = rt_->CreateBitmapFromWicBitmap(conv, nullptr, &bmp);
    }
    if (conv)   conv->Release();
    if (wicBmp) wicBmp->Release();
    DestroyIcon(icon);

    if (FAILED(hr)) {
        logf("[d2d] loadImageFromResource: convert failed hr=0x%08lx", (unsigned long)hr);
        bmp = nullptr;
    }
    cache_->imgs[key] = bmp;
    return bmp;
}

void Graphics::drawImage(ID2D1Bitmap* bmp, const RectF& r, float radius, float opacity) {
    if (!rt_ || !bmp || r.w <= 0 || r.h <= 0) return;
    if (opacity <= 0.001f) return;
    if (opacity > 1.0f) opacity = 1.0f;

    D2D1_RECT_F dst = r.d2d();
    ID2D1Bitmap* src = bmp;

    if (radius <= 0.0f && opacity >= 0.999f) {
        rt_->DrawBitmap(src, &dst, 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
        return;
    }

    ID2D1RoundedRectangleGeometry* geo = nullptr;
    if (radius > 0.0f && factory_) {
        factory_->CreateRoundedRectangleGeometry(D2D1::RoundedRect(dst, radius, radius), &geo);
    }

    D2D1_LAYER_PARAMETERS lp = D2D1::LayerParameters(
        D2D1::InfiniteRect(),
        geo,
        D2D1_ANTIALIAS_MODE_PER_PRIMITIVE,
        D2D1::IdentityMatrix(),
        opacity,
        nullptr,
        D2D1_LAYER_OPTIONS_NONE);

    rt_->PushLayer(lp, nullptr);
    rt_->DrawBitmap(src, &dst, 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
    rt_->PopLayer();

    if (geo) geo->Release();
}

// ------------------------------------------------------------------ 裁剪 / 变换

void Graphics::pushClip(const RectF& r) {
    if (!rt_) return;
    if (!cache_) cache_ = std::make_unique<Cache>();
    rt_->PushAxisAlignedClip(r.d2d(), D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    cache_->stack.push_back(kStackClip);
    ++cache_->clipDepth;
}

void Graphics::popClip() {
    if (!rt_) return;
    if (!cache_) return;
    // 只在确实有 clip 时 pop，防止不配对导致 D2D 崩溃
    if (cache_->clipDepth <= 0) return;
    if (!cache_->stack.empty() && cache_->stack.back() == kStackClip) {
        rt_->PopAxisAlignedClip();
        cache_->stack.pop_back();
        --cache_->clipDepth;
        return;
    }
    // 栈顶不是 clip（中间插了 layer）：只在栈里找到 clip 才动，否则放弃
    for (size_t i = cache_->stack.size(); i > 0; --i) {
        if (cache_->stack[i - 1] == kStackClip) {
            rt_->PopAxisAlignedClip();
            cache_->stack.erase(cache_->stack.begin() + (ptrdiff_t)(i - 1));
            --cache_->clipDepth;
            return;
        }
    }
}

void Graphics::pushTranslate(float dx, float dy) {
    if (!rt_) return;
    if (!cache_) cache_ = std::make_unique<Cache>();
    D2D1_MATRIX_3X2_F cur{};
    rt_->GetTransform(&cur);
    cache_->trans.push_back(cur);
    D2D1::Matrix3x2F base(cur._11, cur._12, cur._21, cur._22, cur._31, cur._32);
    D2D1::Matrix3x2F m = D2D1::Matrix3x2F::Translation(dx, dy) * base;
    rt_->SetTransform(m);
}

void Graphics::pushOpacity(float o) {
    if (!rt_) return;
    if (!cache_) cache_ = std::make_unique<Cache>();
    if (o < 0.0f) o = 0.0f;
    if (o > 1.0f) o = 1.0f;
    D2D1_LAYER_PARAMETERS lp = D2D1::LayerParameters();
    lp.opacity = o;
    rt_->PushLayer(lp, nullptr);
    cache_->stack.push_back(kStackLayer);
}

} // namespace bd
