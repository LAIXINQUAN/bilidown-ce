#pragma once
#include "core/base.h"

namespace bd {

// 参照 iuroc/bilidown 的 server/bilibili/wbi.go 实现
extern const int MIXIN_KEY_ENC_TAB[64];

std::string getMixinKey(std::string_view wbiKey);                 // 取前 32
std::string extractWbiKey(std::string_view imgUrl, std::string_view subUrl);
// params: 已按业务给出；返回完整 query（含 wts & w_rid）
std::string wbiSign(std::vector<std::pair<std::string, std::string>> params,
                    std::string_view mixinKey,
                    int64_t wts = 0);

// 拉 https://api.bilibili.com/x/web-interface/nav 取 mixinKey（24h 内存缓存）
std::string fetchMixinKey(const std::string& cookie = {});
void        invalidateMixinKey();

} // namespace bd