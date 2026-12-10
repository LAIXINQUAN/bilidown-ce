#pragma once
#include "core/base.h"

namespace bd {

// 版本检查。按顺序试两个源，第一个解析成功的算数：
//
//   1. 飞书云文档（公开分享链接）—— 改文档里的三行标记，保存即生效。
//   2. GitHub Pages 上的 version.json —— 跟着仓库走，发版时顺手改。
//
// 两个源都不经过 api.github.com：那个域名国内经常连不上，还有 rate limit。
// 补一个直连的开源镜像也没用，静态文件最省事。
//
// 只做「发现新版本并提示」，不静默下载安装。
struct UpdateInfo {
    bool        ok = false;          // 请求成功且解析出 serverVersion
    std::string serverVersion;       // 远端版本号
    std::string notes;               // 发布说明（已压成一行）
    std::string url;                 // 发布页 / 下载页地址
    std::string ffmpegUrl;           // ffmpeg 精简包下载直链（空=用内置默认）
    std::string source;              // 命中的源：feishu / version.json
    std::string error;               // 失败原因（全部源都失败时才有值）
    bool newerThan(const char* current) const;
};

// feedUrl 留空则按上面 1→2 的顺序试。同步执行，调用方负责放到后台线程。
UpdateInfo checkUpdate(const std::string& feedUrl = {});

// 内置的两个源，设置页展示用。
const char* defaultVersionJsonUrl();
const char* defaultReleaseUrl();

// "1.2.3" 逐段比较；a > b 返回正数，相等 0，小于负数。忽略非数字后缀（如 -rc1）。
int compareVersion(const std::string& a, const std::string& b);

} // namespace bd
