// md5.cpp —— RFC 1321 的自实现。
//
// 为什么不用现成的：B 站 wbi 签名要在 x86_64-w64-mingw32 下静态链接，拉 OpenSSL 得
// 连带编译一整套汇编优化和 C 运行时；bcrypt 的 MD5 在部分精简 Windows 镜像上被移除
// （bcrypt 里只剩 SHA），跑起来才发现链接过了、调用失败。150 行自己写最省事，
// 而且签名路径上每次都要算，自己写还能省掉一次 DLL 边界跳转。
#include "core/md5.h"

#include <array>
#include <cstring>

namespace bd {
namespace {

// ---- 四个轮函数。抽出来是因为原先那版是 if/else-if 四段，其中三段
// ---- 代码几乎一模一样，改一处容易漏掉另外两处。
//
// 注意参数顺序：调用处统一按 (B, C, D) 传入，F/G/H/I 的表达式与
// RFC 1321 的伪码逐项对过，不要凭印象「修正」。
inline uint32_t fF(uint32_t x, uint32_t y, uint32_t z) { return (x & y) | (~x & z); }
inline uint32_t fG(uint32_t x, uint32_t y, uint32_t z) { return (z & x) | (~z & y); }
inline uint32_t fH(uint32_t x, uint32_t y, uint32_t z) { return x ^ y ^ z; }
inline uint32_t fI(uint32_t x, uint32_t y, uint32_t z) { return y ^ (x | ~z); }

using RoundFn = uint32_t (*)(uint32_t, uint32_t, uint32_t);

// 每轮的消息字下标都形如 (offset + step * j) & 15：
//   R0 → j         R1 → 5j+1      R2 → 3j+5      R3 → 7j
// 于是四轮共用同一个循环体，只换这三个数。
constexpr RoundFn kRoundFn[4]   = { fF, fG, fH, fI };
constexpr uint32_t kStepMul[4]  = { 1, 5, 3, 7 };
constexpr uint32_t kStepAdd[4]  = { 0, 1, 5, 0 };

// RFC 1321 §3.4：floor(abs(sin(i + 1)) * 2^32) 的规范值，逐字节照抄。
// 这个表不能算出来——sin 的末位在不同 libm 上不一致，算出来可能是错的。
constexpr uint32_t kK[64] = {
    0xd76aa478u, 0xe8c7b756u, 0x242070dbu, 0xc1bdceeeu,
    0xf57c0fafu, 0x4787c62au, 0xa8304613u, 0xfd469501u,
    0x698098d8u, 0x8b44f7afu, 0xffff5bb1u, 0x895cd7beu,
    0x6b901122u, 0xfd987193u, 0xa679438eu, 0x49b40821u,
    0xf61e2562u, 0xc040b340u, 0x265e5a51u, 0xe9b6c7aau,
    0xd62f105du, 0x02441453u, 0xd8a1e681u, 0xe7d3fbc8u,
    0x21e1cde6u, 0xc33707d6u, 0xf4d50d87u, 0x455a14edu,
    0xa9e3e905u, 0xfcefa3f8u, 0x676f02d9u, 0x8d2a4c8au,
    0xfffa3942u, 0x8771f681u, 0x6d9d6122u, 0xfde5380cu,
    0xa4beea44u, 0x4bdecfa9u, 0xf6bb4b60u, 0xbebfbc70u,
    0x289b7ec6u, 0xeaa127fau, 0xd4ef3085u, 0x04881d05u,
    0xd9d4d039u, 0xe6db99e5u, 0x1fa27cf8u, 0xc4ac5665u,
    0xf4292244u, 0x432aff97u, 0xab9423a7u, 0xfc93a039u,
    0x655b59c3u, 0x8f0ccc92u, 0xffeff47du, 0x85845dd1u,
    0x6fa87e4fu, 0xfe2ce6e0u, 0xa3014314u, 0x4e0811a1u,
    0xf7537e82u, 0xbd3af235u, 0x2ad7d2bbu, 0xeb86d391u,
};

constexpr uint32_t kShift[64] = {
    7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22,
    5,  9, 14, 20, 5,  9, 14, 20, 5,  9, 14, 20, 5,  9, 14, 20,
    4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23,
    6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21,
};

inline uint32_t rotl32(uint32_t x, uint32_t n) { return (x << n) | (x >> (32u - n)); }

struct Md5Ctx {
    uint32_t a = 0x67452301u;
    uint32_t b = 0xefcdab89u;
    uint32_t c = 0x98badcfeu;
    uint32_t d = 0x10325476u;
    uint64_t total = 0;
    std::array<uint8_t, 64> buf{};
    size_t bufLen = 0;

    void block(const uint8_t* p) {
        uint32_t m[16];
        for (size_t k = 0; k < 16; ++k) {
            m[k] = static_cast<uint32_t>(p[k * 4 + 0])
                 | static_cast<uint32_t>(p[k * 4 + 1]) << 8
                 | static_cast<uint32_t>(p[k * 4 + 2]) << 16
                 | static_cast<uint32_t>(p[k * 4 + 3]) << 24;
        }

        uint32_t A = a, B = b, C = c, D = d;
        for (uint32_t r = 0; r < 4; ++r) {
            const RoundFn fn = kRoundFn[r];
            for (uint32_t j = 0; j < 16; ++j) {
                const uint32_t k = (r << 4) + j;
                const uint32_t g = (kStepAdd[r] + kStepMul[r] * j) & 15u;
                const uint32_t f = fn(B, C, D);
                // 加法项必须在 A 被覆盖前算出来：这一轮的 A 是上上轮的旧值。
                const uint32_t sum = A + f + kK[k] + m[g];
                A = D;
                D = C;
                C = B;
                B = B + rotl32(sum, kShift[k]);
            }
        }

        a += A;
        b += B;
        c += C;
        d += D;
    }

    void update(const void* data, size_t len) {
        const uint8_t* p = static_cast<const uint8_t*>(data);
        total += len;

        if (bufLen != 0) {
            const size_t need = 64 - bufLen;
            const size_t take = len < need ? len : need;
            std::memcpy(buf.data() + bufLen, p, take);
            bufLen += take;
            p += take;
            len -= take;
            if (bufLen == 64) {
                block(buf.data());
                bufLen = 0;
            }
        }

        while (len >= 64) {
            block(p);
            p += 64;
            len -= 64;
        }

        if (len != 0) {
            std::memcpy(buf.data(), p, len);
            bufLen = len;
        }
    }

    void final(uint8_t out[16]) {
        const uint64_t bits = total * 8u;

        // 补齐区最多 64 字节体 + 8 字节长度；给到 72 是留余量，
        // 这样 padLen + 8 永远在数组内。
        uint8_t pad[72] = {};
        const size_t padLen = (bufLen < 56) ? (56 - bufLen) : (120 - bufLen);
        pad[0] = 0x80;
        for (size_t k = 0; k < 8; ++k) {
            pad[padLen + k] = static_cast<uint8_t>((bits >> (8 * k)) & 0xFFu);
        }
        update(pad, padLen + 8);

        storeLE(a, out + 0);
        storeLE(b, out + 4);
        storeLE(c, out + 8);
        storeLE(d, out + 12);
    }

    static void storeLE(uint32_t v, uint8_t* out) {
        out[0] = static_cast<uint8_t>(v & 0xFFu);
        out[1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
        out[2] = static_cast<uint8_t>((v >> 16) & 0xFFu);
        out[3] = static_cast<uint8_t>((v >> 24) & 0xFFu);
    }
};

} // namespace

std::string md5Hex(std::string_view data) {
    Md5Ctx ctx;
    if (!data.empty()) ctx.update(data.data(), data.size());

    uint8_t digest[16];
    ctx.final(digest);

    static constexpr char kHex[] = "0123456789abcdef";
    std::string out(32, '0');
    for (size_t i = 0; i < 16; ++i) {
        out[i * 2 + 0] = kHex[(digest[i] >> 4) & 0x0Fu];
        out[i * 2 + 1] = kHex[digest[i] & 0x0Fu];
    }
    return out;
}

} // namespace bd
