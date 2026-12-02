#pragma once
#include "core/base.h"

namespace bd {

// 版本检查。默认源是 GitHub 仓库的 releases/latest：
//     https://api.github.com/repos/LAIXINQUAN/bilidown-ce/releases/latest
// 返回 {"tag_name":"v1.0.7","name":"...","body":"...","html_url":"..."}；
// 还没发过 release 时该地址 404，会自动退到 /tags 取最新 tag。
// 也兼容旧的 generic 源（latest.yml，含 version/updateDesc 行）。
// 只做「发现新版本并提示」，不做静默下载安装。
struct UpdateInfo {
    bool        ok = false;          // 请求成功且解析出 serverVersion
    std::string serverVersion;       // 远端版本号
    std::string notes;               // 发布说明（已压成一行）
    std::string url;                 // 发布页地址（GitHub release 才有）
    std::string error;               // 失败原因
    bool newerThan(const char* current) const;
};

// feedUrl 留空则用内置默认源。同步执行，调用方负责放到后台线程。
UpdateInfo checkUpdate(const std::string& feedUrl = {});

// "1.2.3" 逐段比较；a > b 返回正数，相等 0，小于负数。忽略非数字后缀（如 -rc1）。
int compareVersion(const std::string& a, const std::string& b);

} // namespace bd
