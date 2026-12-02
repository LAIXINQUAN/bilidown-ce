// MD5 (RFC 1321) —— 纯 C++ 实现，不依赖 OpenSSL / bcrypt / 第三方库。
// 仅用于 B 站 wbi 签名与资源校验，输出小写 32 位 hex。
#include "core/md5.h"

#include <array>
#include <cstring>

namespace bd {
namespace {

// RFC 1321 §3.4 常量表（floor(abs(sin(i+1)) * 2^32) 的规范值）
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

constexpr uint32_t kS[64] = {
    7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22,
    5,  9, 14, 20, 5,  9, 14, 20, 5,  9, 14, 20, 5,  9, 14, 20,
    4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23,
    6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21,
};

inline uint32_t rotl32(uint32_t x, uint32_t n) { return (x << n) | (x >> (32u - n)); }

// 流式上下文：一次 update 一批字节，避免为大响应整体拷贝。
struct Md5Ctx {
    uint32_t a = 0x67452301u;
    uint32_t b = 0xefcdab89u;
    uint32_t c = 0x98badcfeu;
    uint32_t d = 0x10325476u;
    uint64_t total = 0;              // 已喂入的总字节数
    std::array<uint8_t, 64> buf{};
    size_t bufLen = 0;

    void block(const uint8_t* p) {
        uint32_t m[16];
        for (size_t k = 0; k < 16; ++k) {
            m[k] = (uint32_t)p[k * 4 + 0]
                 | ((uint32_t)p[k * 4 + 1] << 8)
                 | ((uint32_t)p[k * 4 + 2] << 16)
                 | ((uint32_t)p[k * 4 + 3] << 24);
        }
        uint32_t A = a, B = b, C = c, D = d;
        for (uint32_t k = 0; k < 64; ++k) {
            uint32_t f = 0, g = 0;
            if (k < 16) {
                f = (B & C) | (~B & D);
                g = k;
            } else if (k < 32) {
                f = (D & B) | (~D & C);
                g = (5u * k + 1u) % 16u;
            } else if (k < 48) {
                f = B ^ C ^ D;
                g = (3u * k + 5u) % 16u;
            } else {
                f = C ^ (B | ~D);
                g = (7u * k) % 16u;
            }
            const uint32_t tmp = D;
            D = C;
            C = B;
            B = B + rotl32(A + f + kK[k] + m[g], kS[k]);
            A = tmp;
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
        const uint64_t bits = total * 8u;              // 比特长度（喂 padding 之前取）
        uint8_t pad[72] = {};
        const size_t padLen = (bufLen < 56) ? (56 - bufLen) : (120 - bufLen);
        pad[0] = 0x80;
        for (size_t k = 0; k < 8; ++k) {
            pad[padLen + k] = static_cast<uint8_t>((bits >> (8 * k)) & 0xFFu);
        }
        update(pad, padLen + 8);                       // 走完后 bufLen 必为 0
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
    if (!data.empty()) {
        ctx.update(data.data(), data.size());
    }
    uint8_t digest[16];
    ctx.final(digest);

    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.resize(32);
    for (size_t i = 0; i < 16; ++i) {
        out[i * 2 + 0] = kHex[(digest[i] >> 4) & 0x0Fu];
        out[i * 2 + 1] = kHex[digest[i] & 0x0Fu];
    }
    return out;
}

} // namespace bd
