// qr.cpp —— 登录二维码：qrcodegen 生成模块矩阵，这里只负责画成 PNG。
//
// 为什么换掉自实现：原来那版自己写了 RS 纠错、掩码惩罚、格式/版本信息，
// 是登录链路里最容易出错又最难验的一段（掩码选错、格式位错位都只会表现为
// 「扫不出来」，且要拿手机试才知道）。Project Nayuki 的 qrcodegen 是 MIT、
// 单头单源、无依赖，把这部分整体交出去，本地只剩 PNG 打包。
//
// 仍然保留的：PNG 编码器。灰度 8bit + stored zlib 块，不需要 libpng/zlib，
// 输出对扫码器完全够用，按需再换。
#include "core/qr.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "qrcodegen/qrcodegen.hpp"

namespace bd {
namespace {

// ---------------------------------------------------------------- PNG 打包

uint32_t crcTable[256];
bool crcReady = false;

void crcInit() {
    if (crcReady) return;
    for (uint32_t i = 0; i < 256; ++i) {
        uint32_t c = i;
        for (int k = 0; k < 8; ++k) c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
        crcTable[i] = c;
    }
    crcReady = true;
}

uint32_t crc32Of(const uint8_t* p, size_t n) {
    crcInit();
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < n; ++i) crc = crcTable[(crc ^ p[i]) & 0xFF] ^ (crc >> 8);
    return crc;
}

void putBE32(std::vector<uint8_t>& v, uint32_t x) {
    v.push_back((uint8_t)(x >> 24));
    v.push_back((uint8_t)(x >> 16));
    v.push_back((uint8_t)(x >> 8));
    v.push_back((uint8_t)x);
}

void putChunk(std::vector<uint8_t>& out, const char* type, const std::vector<uint8_t>& data) {
    putBE32(out, (uint32_t)data.size());
    const size_t start = out.size();
    out.insert(out.end(), type, type + 4);
    out.insert(out.end(), data.begin(), data.end());
    const uint32_t crc = crc32Of(out.data() + start, out.size() - start) ^ 0xFFFFFFFFu;
    putBE32(out, crc);
}

// 8bit 灰度单通道 PNG。zlib 用 stored 块（不压缩）：二维码图小且全是纯黑白，
// 压不压都是几十 KB，省掉 zlib 依赖比省这几 KB 值。
bool writePngGray(const std::wstring& path, int w, int h, const std::vector<uint8_t>& px) {
    std::vector<uint8_t> raw;
    raw.reserve((size_t)h * ((size_t)w + 1));
    for (int y = 0; y < h; ++y) {
        raw.push_back(0);  // filter: none
        raw.insert(raw.end(), px.begin() + (size_t)y * w, px.begin() + (size_t)(y + 1) * w);
    }

    std::vector<uint8_t> z;
    z.push_back(0x78);
    z.push_back(0x01);
    size_t off = 0;
    while (off < raw.size()) {
        const size_t n = std::min<size_t>(65535, raw.size() - off);
        const bool last = (off + n == raw.size());
        z.push_back((uint8_t)(last ? 1 : 0));
        z.push_back((uint8_t)(n & 0xFF));
        z.push_back((uint8_t)((n >> 8) & 0xFF));
        z.push_back((uint8_t)(~n & 0xFF));
        z.push_back((uint8_t)((~n >> 8) & 0xFF));
        z.insert(z.end(), raw.begin() + off, raw.begin() + off + n);
        off += n;
    }
    uint32_t a = 1, b = 0;
    for (const uint8_t v : raw) {
        a = (a + v) % 65521;
        b = (b + a) % 65521;
    }
    putBE32(z, (b << 16) | a);

    std::vector<uint8_t> out;
    static constexpr uint8_t kSig[8] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n'};
    out.insert(out.end(), kSig, kSig + 8);
    {
        std::vector<uint8_t> ihdr;
        putBE32(ihdr, (uint32_t)w);
        putBE32(ihdr, (uint32_t)h);
        ihdr.push_back(8);  // bit depth
        ihdr.push_back(0);  // color type: grayscale
        ihdr.push_back(0);  // compression
        ihdr.push_back(0);  // filter
        ihdr.push_back(0);  // interlace
        putChunk(out, "IHDR", ihdr);
    }
    putChunk(out, "IDAT", z);
    putChunk(out, "IEND", {});

    FILE* f = _wfopen(path.c_str(), L"wb");
    if (f == nullptr) return false;
    const size_t wrote = fwrite(out.data(), 1, out.size(), f);
    fclose(f);
    return wrote == out.size();
}

// B 站登录码最长也就 100 出头字节，10 版足够；给到 40 反而会让
// 「内容超长」变成一张扫起来很费劲的大码。
constexpr int kMaxVersion = 10;

}  // namespace

bool qrMatrix(const std::string& text, int& sizeOut, std::vector<uint8_t>& modules,
              int& versionOut) {
    if (text.empty()) return false;

    try {
        // byte mode 编码的是 UTF-8 原始字节，和登录 URL 的语义一致。
        const std::vector<uint8_t> data(text.begin(), text.end());
        const std::vector<qrcodegen::QrSegment> segs{qrcodegen::QrSegment::makeBytes(data)};
        // boostEcl=false：二维码印在小窗口里，纠错等级固定 M 比自动抬高更可预期。
        const qrcodegen::QrCode qr =
            qrcodegen::QrCode::encodeSegments(segs, qrcodegen::QrCode::Ecc::MEDIUM, 1,
                                              kMaxVersion, -1, false);

        const int n = qr.getSize();
        modules.assign((size_t)n * (size_t)n, 0);
        for (int y = 0; y < n; ++y) {
            for (int x = 0; x < n; ++x) {
                modules[(size_t)y * n + x] = qr.getModule(x, y) ? 1 : 0;
            }
        }
        sizeOut = n;
        versionOut = qr.getVersion();
        return true;
    } catch (const std::exception&) {
        // 内容超出 10 版容量时 qrcodegen 抛异常，对调用方就是「生成失败」。
        return false;
    }
}

void qrRenderGray(const std::vector<uint8_t>& modules, int size, int scale, int quiet,
                  int& w, int& h, std::vector<uint8_t>& px) {
    if (size <= 0 || scale <= 0 || quiet < 0) {
        w = h = 0;
        px.clear();
        return;
    }
    if (modules.size() < (size_t)size * (size_t)size) {
        w = h = 0;
        px.clear();
        return;
    }

    const int full = (size + quiet * 2) * scale;
    w = h = full;
    px.assign((size_t)full * (size_t)full, 255);
    for (int r = 0; r < size; ++r) {
        for (int c = 0; c < size; ++c) {
            if (!modules[(size_t)r * size + c]) continue;
            const int x0 = (c + quiet) * scale;
            const int y0 = (r + quiet) * scale;
            for (int dy = 0; dy < scale; ++dy) {
                std::memset(px.data() + (size_t)(y0 + dy) * full + x0, 0, (size_t)scale);
            }
        }
    }
}

bool qrSavePng(const std::string& text, const std::wstring& pngPath) {
    int size = 0, ver = 0;
    std::vector<uint8_t> mod;
    if (!qrMatrix(text, size, mod, ver)) return false;

    // 静区取 4 模块：规范要求，少了扫码器可能找不到定位图形。
    // scale 取 6：模块在 246px 见方的图里够清晰，文件也不会太大。
    int w = 0, h = 0;
    std::vector<uint8_t> px;
    qrRenderGray(mod, size, /*scale=*/6, /*quiet=*/4, w, h, px);
    if (w <= 0 || h <= 0) return false;
    return writePngGray(pngPath, w, h, px);
}

}  // namespace bd
