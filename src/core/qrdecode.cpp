// qrdecode.cpp —— 用 quirc 把二维码灰度图解回文本。
//
// 这个文件是 quirc 的唯一入口：把 C 接口包在 bd:: 里，顺便把它的
// 内存管理（quirc_new / quirc_destroy）收进 RAII，避免出错路径漏 free。
//
// quirc 的工作方式：quirc_resize 定尺寸 → quirc_begin 拿到一块可写的
// 灰度缓冲 → 填像素 → quirc_end 做识别 → 遍历 count 个码逐个 decode。
// 它对输入的要求是「每像素一个字节的亮度」，正好是我们 PNG 里的灰度值，
// 不需要任何转换。
#include "core/qrdecode.h"

#include <cstring>

#include "core/log.h"
#include "core/qr.h"

extern "C" {
#include "quirc/quirc.h"
}

namespace bd {

bool qrDecodeGray(const std::vector<uint8_t>& gray, int w, int h, std::string* text) {
    if (w <= 0 || h <= 0) return false;
    if (gray.size() < static_cast<size_t>(w) * static_cast<size_t>(h)) return false;

    quirc* q = quirc_new();
    if (q == nullptr) {
        logf("[qr] quirc_new failed");
        return false;
    }
    if (quirc_resize(q, w, h) < 0) {
        logf("[qr] quirc_resize failed (%dx%d)", w, h);
        quirc_destroy(q);
        return false;
    }

    int bw = 0, bh = 0;
    uint8_t* buf = quirc_begin(q, &bw, &bh);
    if (buf == nullptr || bw != w || bh != h) {
        logf("[qr] quirc_begin mismatch (%dx%d vs %dx%d)", bw, bh, w, h);
        quirc_end(q);
        quirc_destroy(q);
        return false;
    }
    std::memcpy(buf, gray.data(), static_cast<size_t>(w) * static_cast<size_t>(h));
    quirc_end(q);

    bool found = false;
    const int count = quirc_count(q);
    for (int i = 0; i < count && !found; ++i) {
        quirc_code code;
        quirc_extract(q, i, &code);
        quirc_data data;
        const quirc_decode_error_t err = quirc_decode(&code, &data);
        if (err != QUIRC_SUCCESS) {
            logf("[qr] decode #%d 失败: %s", i, quirc_strerror(err));
            continue;
        }
        // quirc 的 payload 是定长数组（QUIRC_MAX_PAYLOAD），真实长度在
        // data.payload_len。别用 strlen：内容里可能有 0 字节。
        const int len = static_cast<int>(data.payload_len);
        if (text != nullptr) {
            text->assign(reinterpret_cast<const char*>(data.payload),
                         static_cast<size_t>(len < 0 ? 0 : len));
        }
        found = true;
    }

    quirc_destroy(q);
    if (!found) logf("[qr] 图里没有可解的二维码 (%dx%d, count=%d)", w, h, count);
    return found;
}

bool qrRoundTrip(const std::string& text, std::string* decoded) {
    int size = 0, ver = 0;
    std::vector<uint8_t> mod;
    if (!qrMatrix(text, size, mod, ver)) {
        logf("[qr] qrRoundTrip: 生成失败");
        return false;
    }

    // 走 qrSavePng 同一套渲染（qrRenderGray），而不是在这里再抄一遍画点循环。
    // 自测的价值全在「测的是生产路径」上：绘制参数（scale/quiet）一旦分家，
    // 这里通过、真 PNG 出错，测了也等于没测。
    int w = 0, h = 0;
    std::vector<uint8_t> px;
    qrRenderGray(mod, size, /*scale=*/6, /*quiet=*/4, w, h, px);
    if (w <= 0 || h <= 0) {
        logf("[qr] qrRoundTrip: 渲染失败");
        return false;
    }

    return qrDecodeGray(px, w, h, decoded);
}

}  // namespace bd
