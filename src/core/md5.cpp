// md5.cpp —— 走 OpenSSL 的 libcrypto。
//
// 这个文件换过两次实现，值得留一行说明为什么最后落在这里：
//   RFC 1321 手写 -> CNG(bcrypt) -> OpenSSL(libcrypto)
// 手写那版的问题是「抄没抄对常量表」这件事一直占着 review 的注意力；
// CNG 那版是零依赖，但它把「哈希算法」锁死在 Windows 平台上，将来要在
// 别的系统上跑就得再写一份。现在统一到 libcrypto：摘要是密码学原语，
// 交给这个领域里被审得最多的实现，仓库里那 100 行常量表可以彻底忘掉。
//
// 参数是 wbi 签名的 query 串或封面 URL，最长几百字节，所以用一次性
// EVP_Digest 而不是自己管 EVP_MD_CTX 的生命周期 —— 少一处忘 free 的
// 地方。EVP_Digest 内部会建/销毁 ctx，代价对几百字节可以忽略。
//
// 失败路径返回空串：调用方（bili/api.cpp 的签名函数）把空签名当成
// 「签名不可用」，表现是一次请求 403，而不是整进程崩掉。
#include "core/md5.h"

#include <openssl/evp.h>

#include "core/log.h"

namespace bd {

std::string md5Hex(std::string_view data) {
    unsigned char digest[EVP_MAX_MD_SIZE] = {};
    unsigned int digestLen = 0;

    // EVP_md5() 是 OpenSSL 4 起的常量函数（3.x 里也是非 deprecated 的
    // EVP_MD*，4.x 里 MD5 仍可用 —— B 站 wbi 就靠它）。
    const int ok = EVP_Digest(data.data(), data.size(), digest, &digestLen, EVP_md5(), nullptr);
    if (ok != 1 || digestLen != 16) {
        // 只在真出错时记一行。EVP_Digest 对空输入是合法的（长度 0 也一样算），
        // 所以走到这里基本只能是库自身状态异常。
        logf("md5: EVP_Digest failed (len=%u)", digestLen);
        return std::string();
    }

    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.resize(32);
    for (size_t i = 0; i < 16; ++i) {
        out[i * 2]     = kHex[digest[i] >> 4];
        out[i * 2 + 1] = kHex[digest[i] & 0x0F];
    }
    return out;
}

}  // namespace bd
