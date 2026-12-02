// bili/wbi.cpp —— B站 wbi 签名（严格对齐 iuroc/bilidown: server/bilibili/wbi.go）
//
// Go 版语义要点（对齐说明）：
//   GetMixinKey:  result = concat(wbiKey[i] for i in MIXIN_KEY_ENC_TAB); return result[:32]
//   WbiSign:      values.Set("wts", now); encodeStr = values.Encode() 里 "+"→"%20" + mixinKey;
//                 w_rid = md5(encodeStr); values.Set("w_rid", w_rid)
//   getWbiKeyRemote: GET /x/web-interface/nav，只取 data.wbi_img.{img_url,sub_url}，
//                 正则 /bfs/wbi/([a-z0-9]+)\. 各取一段拼成 64 字符 wbi_key。
//                 注意：未登录时 code=-101，但 data.wbi_img 仍然下发，因此**不能**因 code!=0 放弃。
//   缓存：Go 版落库 24h（wbi_key_update_at）。这里改为进程内 24h 内存缓存（mutex 保护）。

#include "bili/wbi.h"

#include <algorithm>
#include <chrono>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "core/http.h"
#include "core/json.h"
#include "core/md5.h"
#include "core/str.h"

namespace bd {
namespace {

// Go: time.Now().Unix() - updateAt > 24*60*60 视为过期
constexpr int64_t kMixinKeyTtlSec = 24 * 60 * 60;

struct MixinKeyCache {
    std::mutex  mtx;
    std::string key;        // 32 字符 mixinKey；空 = 无缓存
    int64_t     fetchedAt = 0;   // unix 秒
};

MixinKeyCache& cache() {
    static MixinKeyCache c;
    return c;
}

int64_t nowUnixSec() {
    using namespace std::chrono;
    return (int64_t)duration_cast<seconds>(system_clock::now().time_since_epoch()).count();
}

// 等价 Go 正则 `/bfs/wbi/([a-z0-9]+)\.`：定位 marker，向后吃 [a-z0-9] 直到 '.'（或非该字符集）
// 兜底：没有 marker 时按「最后一个 '/' 之后、第一个 '.' 之前」取文件名，仍按 [a-z0-9] 截断。
std::string wbiKeyFromUrl(std::string_view url) {
    static constexpr std::string_view kMarker = "/bfs/wbi/";
    size_t start = std::string_view::npos;
    size_t pos = url.rfind(kMarker);
    if (pos != std::string_view::npos) {
        start = pos + kMarker.size();
    } else {
        size_t slash = url.rfind('/');
        start = (slash == std::string_view::npos) ? 0 : slash + 1;
    }
    size_t end = start;
    while (end < url.size()) {
        unsigned char c = (unsigned char)url[end];
        bool ok = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
        if (!ok) break;      // 命中 '.' / '-' / '/'
        ++end;
    }
    return std::string(url.substr(start, end - start));
}

} // namespace

// Go: MIXIN_KEY_ENC_TAB
const int MIXIN_KEY_ENC_TAB[64] = {
    46, 47, 18, 2,  53, 8,  23, 32, 15, 50, 10, 31, 58, 3,  45, 35,
    27, 43, 5,  49, 33, 9,  42, 19, 29, 28, 14, 39, 12, 38, 41, 13,
    37, 48, 7,  16, 24, 55, 40, 61, 26, 17, 0,  1,  60, 51, 30, 4,
    22, 25, 54, 21, 56, 59, 6,  63, 57, 62, 11, 36, 20, 34, 44, 52,
};

std::string getMixinKey(std::string_view wbiKey) {
    std::string result;
    result.reserve(64);
    for (int i = 0; i < 64; ++i) {
        size_t idx = (size_t)MIXIN_KEY_ENC_TAB[i];
        if (idx >= wbiKey.size()) continue;   // Go 版此处会 panic，这里退化为跳过
        result.push_back(wbiKey[idx]);
    }
    if (result.size() > 32) result.resize(32);   // Go: result[:32]
    return result;
}

std::string extractWbiKey(std::string_view imgUrl, std::string_view subUrl) {
    std::string key = wbiKeyFromUrl(imgUrl);
    key += wbiKeyFromUrl(subUrl);
    return key;   // imgKey(32) + subKey(32) = 64
}

std::string wbiSign(std::vector<std::pair<std::string, std::string>> params,
                    std::string_view mixinKey,
                    int64_t wts) {
    if (wts == 0) wts = nowUnixSec();

    // 覆盖式写入 wts（Go: values.Set 是覆盖语义）
    const std::string wtsStr = std::to_string(wts);
    bool hasWts = false;
    for (auto& kv : params) {
        if (kv.first == "wts") {
            kv.second = wtsStr;
            hasWts = true;
        }
    }
    if (!hasWts) params.emplace_back("wts", wtsStr);

    // 丢弃调用方可能残留的 w_rid（重签时避免重复键）
    params.erase(std::remove_if(params.begin(), params.end(),
                                [](const auto& kv) { return kv.first == "w_rid"; }),
                 params.end());

    // Go: url.Values.Encode() 按 key 字典序
    std::sort(params.begin(), params.end(),
              [](const auto& a, const auto& b) { return a.first < b.first; });

    // 拼 query：Go 的 QueryEscape 把空格编成 '+'，随后被 ReplaceAll("+","%20")。
    // urlEncode 是 RFC3986 严格版（空格→%20，不产生 '+'），两者可编码集合一致，故直接等价。
    std::string query;
    for (size_t i = 0; i < params.size(); ++i) {
        if (i) query.push_back('&');
        query += urlEncode(params[i].first);
        query.push_back('=');
        query += urlEncode(params[i].second);
    }

    // Go: encodeStr = query + mixinKey; w_rid = MD5(encodeStr)
    std::string wRid = md5Hex(query + std::string(mixinKey));

    query += "&w_rid=";
    query += wRid;
    return query;
}

std::string fetchMixinKey(const std::string& cookie) {
    // 1) 命中 24h 缓存
    {
        std::lock_guard<std::mutex> lk(cache().mtx);
        if (!cache().key.empty() && nowUnixSec() - cache().fetchedAt < kMixinKeyTtlSec) {
            return cache().key;
        }
    }

    const std::string ck = cookie.empty() ? httpGlobalCookieSnapshot() : cookie;

    // 2) 拉 nav。注意未登录 code=-101 也会下发 wbi_img，所以不看 code。
    HttpResponse res = httpGet("https://api.bilibili.com/x/web-interface/nav", ck);
    if (!res.ok) return {};

    JsonPtr root = JsonValue::parse(res.body);
    if (!root || !root->isObject()) return {};

    JsonPtr wbiImg = root->path("data.wbi_img");
    if (!wbiImg || !wbiImg->isObject()) return {};

    const std::string wbiKey = extractWbiKey(wbiImg->strPath("img_url"), wbiImg->strPath("sub_url"));
    if (wbiKey.size() < 64) return {};        // 两段没凑齐 64 视为失败

    std::string mixin = getMixinKey(wbiKey);
    if (mixin.size() != 32) return {};

    // 3) 写回缓存
    {
        std::lock_guard<std::mutex> lk(cache().mtx);
        cache().key = mixin;
        cache().fetchedAt = nowUnixSec();
    }
    return mixin;
}

void invalidateMixinKey() {
    std::lock_guard<std::mutex> lk(cache().mtx);
    cache().key.clear();
    cache().fetchedAt = 0;
}

} // namespace bd
