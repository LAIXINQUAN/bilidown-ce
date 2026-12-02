#include "core/qr.h"
#include <cstdio>
#include <cstring>
#include <algorithm>
#include <cstdlib>

namespace bd {
namespace {

// ============================================================
// GF(256) / Reed-Solomon
// ============================================================
uint8_t gfMul(uint8_t a, uint8_t b) {
    if (a == 0 || b == 0) return 0;
    int r = 0, x = a, y = b;
    while (y) {
        if (y & 1) r ^= x;
        y >>= 1;
        x <<= 1;
        if (x & 0x100) x ^= 0x11D;
    }
    return (uint8_t)r;
}

// 生成 generator 多项式（次数 degree），系数从高到低
std::vector<uint8_t> rsGenerator(int degree) {
    std::vector<uint8_t> g((size_t)degree, 0);
    g[(size_t)degree - 1] = 1;           // 目前代表 x^0 的系数位置（低位在末尾）
    uint8_t root = 1;
    for (int i = 0; i < degree; ++i) {
        // 乘 (x - root)
        for (size_t j = 0; j < g.size(); ++j) {
            g[j] = gfMul(g[j], root);
            if (j + 1 < g.size()) g[j] ^= g[j + 1];
        }
        root = gfMul(root, 2);
    }
    return g;
}

// data: 数据码字；ecLen: 纠错码字数；返回 ecLen 个纠错码字
std::vector<uint8_t> rsEncode(const std::vector<uint8_t>& data, int ecLen) {
    std::vector<uint8_t> gen = rsGenerator(ecLen);
    std::vector<uint8_t> rem((size_t)ecLen, 0);
    for (uint8_t b : data) {
        uint8_t factor = (uint8_t)(b ^ rem[0]);
        rem.erase(rem.begin());
        rem.push_back(0);
        for (int i = 0; i < ecLen; ++i) rem[(size_t)i] ^= gfMul(gen[(size_t)i], factor);
    }
    return rem;
}

// ============================================================
// 版本参数（纠错等级 M，版本 1..10）
// ============================================================
struct EcSpec { int ecPerBlock, g1Blocks, g1Data, g2Blocks, g2Data; };
const EcSpec kEc[11] = {
    {0,0,0,0,0},
    {10,1,16,0,0},
    {16,1,28,0,0},
    {26,1,44,0,0},
    {18,2,32,0,0},
    {24,2,43,0,0},
    {16,4,27,0,0},
    {18,4,31,0,0},
    {22,2,38,2,39},
    {22,3,36,2,37},
    {26,4,43,1,44},
};

// 校正图形中心坐标
const int kAlign[11][3] = {
    {0,0,0},{0,0,0},{18,0,0},{22,0,0},{26,0,0},{30,0,0},
    {34,0,0},{22,38,0},{24,42,0},{26,46,0},{28,50,0},
};

// 版本信息位（v>=7）
const int kVersionBits[11] = {0,0,0,0,0,0,0,0x07C94,0x085BC,0x09A99,0x0A4D3};

int totalDataCodewords(int ver) {
    const EcSpec& s = kEc[ver];
    return s.g1Blocks * s.g1Data + s.g2Blocks * s.g2Data;
}

int charCountBits(int ver) { return ver <= 9 ? 8 : 16; }

// 返回可用字节容量
int byteCapacity(int ver) {
    int bits = totalDataCodewords(ver) * 8;
    int overhead = 4 + charCountBits(ver);
    return (bits - overhead) / 8;
}

// ============================================================
// 数据编码：byte mode
// ============================================================
struct BitBuf {
    std::vector<uint8_t> bytes;
    int bitLen = 0;
    void push(int value, int bits) {
        for (int i = bits - 1; i >= 0; --i) {
            if ((bitLen & 7) == 0) bytes.push_back(0);
            int bit = (value >> i) & 1;
            bytes.back() |= (uint8_t)(bit ? (0x80 >> (bitLen & 7)) : 0);
            ++bitLen;
        }
    }
};

std::vector<uint8_t> encodeData(const std::string& text, int ver) {
    BitBuf bb;
    bb.push(0x4, 4);                                   // byte mode
    bb.push((int)text.size(), charCountBits(ver));     // 字符计数
    for (unsigned char c : text) bb.push(c, 8);

    int totalBits = totalDataCodewords(ver) * 8;
    int term = std::min(4, totalBits - bb.bitLen);
    if (term > 0) bb.push(0, term);
    // 补到字节边界
    while (bb.bitLen % 8 != 0) bb.push(0, 1);
    // pad
    static const uint8_t pad[2] = { 0xEC, 0x11 };
    int i = 0;
    while ((int)bb.bytes.size() < totalDataCodewords(ver)) {
        bb.bytes.push_back(pad[i & 1]);
        ++i;
    }
    return bb.bytes;
}

// 分块 + 纠错 + 交织
std::vector<uint8_t> buildCodewords(const std::vector<uint8_t>& data, int ver) {
    const EcSpec& s = kEc[ver];
    std::vector<std::vector<uint8_t>> blocks;
    std::vector<std::vector<uint8_t>> ecs;
    size_t off = 0;
    for (int i = 0; i < s.g1Blocks; ++i) {
        blocks.emplace_back(data.begin() + off, data.begin() + off + s.g1Data);
        off += s.g1Data;
        ecs.push_back(rsEncode(blocks.back(), s.ecPerBlock));
    }
    for (int i = 0; i < s.g2Blocks; ++i) {
        blocks.emplace_back(data.begin() + off, data.begin() + off + s.g2Data);
        off += s.g2Data;
        ecs.push_back(rsEncode(blocks.back(), s.ecPerBlock));
    }
    std::vector<uint8_t> out;
    int maxData = 0;
    for (auto& b : blocks) maxData = std::max(maxData, (int)b.size());
    for (int i = 0; i < maxData; ++i)
        for (auto& b : blocks)
            if (i < (int)b.size()) out.push_back(b[(size_t)i]);
    for (int i = 0; i < s.ecPerBlock; ++i)
        for (auto& e : ecs) out.push_back(e[(size_t)i]);
    return out;
}

// ============================================================
// 矩阵构建
// ============================================================
struct Matrix {
    int size = 0;
    std::vector<uint8_t> mod;    // 1 = dark
    std::vector<uint8_t> fn;     // 1 = 功能图形（不参与数据填充/掩码统计）
    Matrix(int n) : size(n), mod((size_t)n * n, 0), fn((size_t)n * n, 0) {}
    uint8_t& at(int r, int c) { return mod[(size_t)r * size + c]; }
    uint8_t  get(int r, int c) const { return mod[(size_t)r * size + c]; }
    void setFn(int r, int c, uint8_t v) {
        if (r < 0 || c < 0 || r >= size || c >= size) return;
        at(r, c) = v;
        fn[(size_t)r * size + c] = 1;
    }
};

void drawFinder(Matrix& m, int row, int col) {
    for (int r = -1; r <= 7; ++r) {
        for (int c = -1; c <= 7; ++c) {
            int rr = row + r, cc = col + c;
            if (rr < 0 || cc < 0 || rr >= m.size || cc >= m.size) continue;
            bool dark = (r >= 0 && r <= 6 && (c == 0 || c == 6)) ||
                        (c >= 0 && c <= 6 && (r == 0 || r == 6)) ||
                        (r >= 2 && r <= 4 && c >= 2 && c <= 4);
            m.setFn(rr, cc, dark ? 1 : 0);
        }
    }
}

void drawAlignment(Matrix& m, int row, int col) {
    for (int r = -2; r <= 2; ++r)
        for (int c = -2; c <= 2; ++c) {
            int d = std::max(r < 0 ? -r : r, c < 0 ? -c : c);
            m.setFn(row + r, col + c, (d != 1) ? 1 : 0);
        }
}

int formatBits(int mask) {
    int data = (0 << 3) | mask;              // 纠错等级 M = 0b00
    int rem = data;
    for (int i = 0; i < 10; ++i) rem = (rem << 1) ^ ((rem >> 9) * 0x537);
    return ((data << 10) | rem) ^ 0x5412;
}

void drawFormat(Matrix& m, int mask) {
    int bits = formatBits(mask);
    int n = m.size;
    auto bit = [&](int i) { return (uint8_t)((bits >> i) & 1); };
    // 第一份
    for (int i = 0; i <= 5; ++i) m.setFn(i, 8, bit(i));
    m.setFn(7, 8, bit(6));
    m.setFn(8, 8, bit(7));
    m.setFn(8, 7, bit(8));
    for (int i = 9; i < 15; ++i) m.setFn(8, 14 - i, bit(i));
    // 第二份
    for (int i = 0; i < 8; ++i) m.setFn(8, n - 1 - i, bit(i));
    for (int i = 8; i < 15; ++i) m.setFn(n - 7 + (i - 8), 8, bit(i));
    // 固定深色模块
    m.setFn(n - 8, 8, 1);
}

void drawVersion(Matrix& m, int ver) {
    if (ver < 7) return;
    int bits = kVersionBits[ver];
    int n = m.size;
    for (int i = 0; i < 18; ++i) {
        uint8_t b = (uint8_t)((bits >> i) & 1);
        int a = n - 11 + i % 3;
        int c = i / 3;
        m.setFn(c, a, b);
        m.setFn(a, c, b);
    }
}

void placeData(Matrix& m, const std::vector<uint8_t>& cw) {
    int n = m.size;
    size_t total = cw.size() * 8;
    size_t i = 0;
    for (int right = n - 1; right >= 1; right -= 2) {
        if (right == 6) right = 5;
        for (int vert = 0; vert < n; ++vert) {
            for (int j = 0; j < 2; ++j) {
                int x = right - j;
                bool upward = ((right + 1) & 2) == 0;
                int y = upward ? n - 1 - vert : vert;
                if (!m.fn[(size_t)y * n + x] && i < total) {
                    uint8_t b = (uint8_t)((cw[i >> 3] >> (7 - (i & 7))) & 1);
                    m.at(y, x) = b;
                    ++i;
                }
            }
        }
    }
}

bool maskBit(int mask, int r, int c) {
    switch (mask) {
    case 0: return ((r + c) & 1) == 0;
    case 1: return (r & 1) == 0;
    case 2: return c % 3 == 0;
    case 3: return (r + c) % 3 == 0;
    case 4: return ((r / 2 + c / 3) & 1) == 0;
    case 5: return (r * c) % 2 + (r * c) % 3 == 0;
    case 6: return (((r * c) % 2 + (r * c) % 3) & 1) == 0;
    case 7: return (((r + c) % 2 + (r * c) % 3) & 1) == 0;
    }
    return false;
}

void applyMask(Matrix& m, int mask) {
    for (int r = 0; r < m.size; ++r)
        for (int c = 0; c < m.size; ++c)
            if (!m.fn[(size_t)r * m.size + c] && maskBit(mask, r, c))
                m.at(r, c) ^= 1;
}

int penalty(const Matrix& m) {
    const int n = m.size;
    int score = 0;
    auto runScore = [](int len) { return len >= 5 ? 3 + (len - 5) : 0; };
    // 规则 1：连续同色 5+
    for (int r = 0; r < n; ++r) {
        int run = 1;
        for (int c = 1; c < n; ++c) {
            if (m.get(r, c) == m.get(r, c - 1)) { ++run; }
            else { score += runScore(run); run = 1; }
        }
        score += runScore(run);
    }
    for (int c = 0; c < n; ++c) {
        int run = 1;
        for (int r = 1; r < n; ++r) {
            if (m.get(r, c) == m.get(r - 1, c)) { ++run; }
            else { score += runScore(run); run = 1; }
        }
        score += runScore(run);
    }
    // 规则 2：2x2 同色
    for (int r = 0; r + 1 < n; ++r)
        for (int c = 0; c + 1 < n; ++c) {
            uint8_t v = m.get(r, c);
            if (v == m.get(r, c + 1) && v == m.get(r + 1, c) && v == m.get(r + 1, c + 1)) score += 3;
        }
    // 规则 3：1:1:3:1:1 模式
    static const int p1[11] = {1,0,1,1,1,0,1,0,0,0,0};
    static const int p2[11] = {0,0,0,0,1,0,1,1,1,0,1};
    auto match = [&](int r, int c, bool horiz, const int* pat) {
        for (int i = 0; i < 11; ++i) {
            int rr = horiz ? r : r + i;
            int cc = horiz ? c + i : c;
            if (rr >= n || cc >= n) return false;
            if ((int)m.get(rr, cc) != pat[i]) return false;
        }
        return true;
    };
    for (int r = 0; r < n; ++r)
        for (int c = 0; c + 11 <= n; ++c)
            if (match(r, c, true, p1) || match(r, c, true, p2)) score += 40;
    for (int c = 0; c < n; ++c)
        for (int r = 0; r + 11 <= n; ++r)
            if (match(r, c, false, p1) || match(r, c, false, p2)) score += 40;
    // 规则 4：黑白比例
    int dark = 0;
    for (int r = 0; r < n; ++r)
        for (int c = 0; c < n; ++c) dark += m.get(r, c) ? 1 : 0;
    int total = n * n;
    int pct = dark * 100 / total;
    score += ((pct > 50 ? pct - 50 : 50 - pct) / 5) * 10;
    (void)total;
    return score;
}

// ============================================================
// PNG（灰度 8bit，zlib stored 块，不依赖任何外部库）
// ============================================================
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

uint32_t crc32Of(const uint8_t* p, size_t n, uint32_t crc = 0xFFFFFFFFu) {
    crcInit();
    for (size_t i = 0; i < n; ++i) crc = crcTable[(crc ^ p[i]) & 0xFF] ^ (crc >> 8);
    return crc;
}

void putBE32(std::vector<uint8_t>& v, uint32_t x) {
    v.push_back((uint8_t)(x >> 24)); v.push_back((uint8_t)(x >> 16));
    v.push_back((uint8_t)(x >> 8));  v.push_back((uint8_t)x);
}

void putChunk(std::vector<uint8_t>& out, const char* type, const std::vector<uint8_t>& data) {
    putBE32(out, (uint32_t)data.size());
    size_t start = out.size();
    out.insert(out.end(), type, type + 4);
    out.insert(out.end(), data.begin(), data.end());
    uint32_t crc = crc32Of(out.data() + start, out.size() - start) ^ 0xFFFFFFFFu;
    putBE32(out, crc);
}

bool writePngGray(const std::wstring& path, int w, int h, const std::vector<uint8_t>& px) {
    std::vector<uint8_t> raw;
    raw.reserve((size_t)h * ((size_t)w + 1));
    for (int y = 0; y < h; ++y) {
        raw.push_back(0);            // filter: none
        raw.insert(raw.end(), px.begin() + (size_t)y * w, px.begin() + (size_t)(y + 1) * w);
    }
    // zlib stream，全 stored 块
    std::vector<uint8_t> z;
    z.push_back(0x78); z.push_back(0x01);
    size_t off = 0;
    while (off < raw.size()) {
        size_t n = std::min<size_t>(65535, raw.size() - off);
        bool last = (off + n == raw.size());
        z.push_back((uint8_t)(last ? 1 : 0));
        z.push_back((uint8_t)(n & 0xFF));
        z.push_back((uint8_t)((n >> 8) & 0xFF));
        z.push_back((uint8_t)(~n & 0xFF));
        z.push_back((uint8_t)((~n >> 8) & 0xFF));
        z.insert(z.end(), raw.begin() + off, raw.begin() + off + n);
        off += n;
    }
    uint32_t a = 1, b = 0;
    for (uint8_t v : raw) { a = (a + v) % 65521; b = (b + a) % 65521; }
    putBE32(z, (b << 16) | a);

    std::vector<uint8_t> out;
    static const uint8_t sig[8] = {0x89,'P','N','G','\r','\n',0x1A,'\n'};
    out.insert(out.end(), sig, sig + 8);
    {
        std::vector<uint8_t> ihdr;
        putBE32(ihdr, (uint32_t)w); putBE32(ihdr, (uint32_t)h);
        ihdr.push_back(8);   // bit depth
        ihdr.push_back(0);   // grayscale
        ihdr.push_back(0); ihdr.push_back(0); ihdr.push_back(0);
        putChunk(out, "IHDR", ihdr);
    }
    putChunk(out, "IDAT", z);
    putChunk(out, "IEND", {});

    FILE* f = _wfopen(path.c_str(), L"wb");
    if (!f) return false;
    size_t wrote = fwrite(out.data(), 1, out.size(), f);
    fclose(f);
    return wrote == out.size();
}

} // namespace

// ============================================================
// 对外接口
// ============================================================
bool qrMatrix(const std::string& text, int& sizeOut, std::vector<uint8_t>& modules, int& versionOut) {
    if (text.empty() || text.size() > 213) return false;
    int ver = 0;
    for (int v = 1; v <= 10; ++v) {
        if ((int)text.size() <= byteCapacity(v)) { ver = v; break; }
    }
    if (ver == 0) return false;

    std::vector<uint8_t> data = encodeData(text, ver);
    std::vector<uint8_t> cw = buildCodewords(data, ver);

    int n = 17 + 4 * ver;
    Matrix base(n);

    // 定位图形
    drawFinder(base, 0, 0);
    drawFinder(base, 0, n - 7);
    drawFinder(base, n - 7, 0);
    // 时序图形
    for (int i = 8; i < n - 8; ++i) {
        uint8_t v = (i % 2 == 0) ? 1 : 0;
        base.setFn(6, i, v);
        base.setFn(i, 6, v);
    }
    // 校正图形
    if (ver >= 2) {
        const int* a = kAlign[ver];
        int cnt = (ver <= 6) ? 2 : 3;
        int cx[3] = {6, 0, 0};
        if (ver >= 2) { cx[0] = 6; cx[1] = a[0]; if (cnt == 3) cx[2] = a[1]; }
        for (int i = 0; i < cnt; ++i)
            for (int j = 0; j < cnt; ++j) {
                if ((i == 0 && j == 0) || (i == 0 && j == cnt - 1) || (i == cnt - 1 && j == 0)) continue;
                drawAlignment(base, cx[i], cx[j]);
            }
    }
    // 版本信息
    drawVersion(base, ver);

    // 先画格式信息占位（mask 0），把该区域标记为功能图形，避免数据被写入
    drawFormat(base, 0);
    // 数据区
    placeData(base, cw);

    // 试 8 个掩码，取罚分最低
    int best = 0, bestScore = INT32_MAX;
    for (int mk = 0; mk < 8; ++mk) {
        Matrix m = base;
        applyMask(m, mk);
        drawFormat(m, mk);
        int sc = penalty(m);
        if (sc < bestScore) { bestScore = sc; best = mk; }
    }
    Matrix fin = base;
    applyMask(fin, best);
    drawFormat(fin, best);

    sizeOut = n;
    versionOut = ver;
    modules = fin.mod;
    return true;
}

bool qrSavePng(const std::string& text, const std::wstring& pngPath) {
    int size = 0, ver = 0;
    std::vector<uint8_t> mod;
    if (!qrMatrix(text, size, mod, ver)) return false;

    int scale = 6;
    int quiet = 4;
    int full = (size + quiet * 2) * scale;
    std::vector<uint8_t> px((size_t)full * full, 255);
    for (int r = 0; r < size; ++r) {
        for (int c = 0; c < size; ++c) {
            if (!mod[(size_t)r * size + c]) continue;
            int x0 = (c + quiet) * scale, y0 = (r + quiet) * scale;
            for (int dy = 0; dy < scale; ++dy)
                for (int dx = 0; dx < scale; ++dx)
                    px[(size_t)(y0 + dy) * full + (x0 + dx)] = 0;
        }
    }
    return writePngGray(pngPath, full, full, px);
}

} // namespace bd