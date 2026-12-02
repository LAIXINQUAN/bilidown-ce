#pragma once
#include "core/base.h"
#include "bili/model.h"

namespace bd {

struct ApiResult {
    bool ok = false;
    int code = -1;
    std::string message;
    JsonPtr data;
};

ApiResult apiCall(const std::string& path, const std::vector<std::pair<std::string, std::string>>& params, bool sign = false);

// 解析 BV / AV / 短链 / 分享文本
struct ParsedLink {
    bool ok = false;
    std::string bvid;
    int64_t aid = 0;
    int page = 0;          // -1 表示未指定
    std::string error;
};
ParsedLink parseBiliLink(const std::string& input);   // 同步；遇到 b23.tv 会跟随一次
std::string resolveShortLink(const std::string& url); // 若命中 b23.tv 返回跳转后的 url

VideoInfo   getVideoInfo(const std::string& bvid);
VideoInfo   getVideoInfoByAid(int64_t aid);
PlayInfo    getPlayInfo(const std::string& bvid, int64_t cid, int qn, int audioQn);
std::vector<Subtitle> getSubtitles(int64_t aid, int64_t cid);

struct UserNav {
    bool ok = false;
    bool isLogin = false;
    std::string uname;
    std::string face;
    int64_t mid = 0;
    int vipStatus = 0;
    int64_t money = 0;
    std::string error;
};
UserNav getUserNav(const std::string& cookie = {});

struct QrLogin {
    std::string url;
    std::string qrcodeKey;
    std::string error;
};
QrLogin   qrGenerate();
struct QrPollResult {
    int code = 0;            // 0 成功 / 86101 未扫 / 86090 已扫未确认 / 86038 过期
    std::string message;
    std::string cookie;      // 成功时的完整 cookie 串
    std::string refreshToken;
    std::string timestamp;
    std::string error;
};
QrPollResult qrPoll(const std::string& qrcodeKey);

std::string getDanmakuXml(int64_t cid);

// 画质名表
std::string qualityLabel(int qn);
std::string audioQnLabel(int qn);   // 音频码率标签（192K / 132K / 64K）
int qualityFallback(int qn);      // 返回下一个可尝试的 qn，0 表示无

} // namespace bd