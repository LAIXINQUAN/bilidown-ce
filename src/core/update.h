#pragma once
#include "core/base.h"

namespace bd {

// 版本检查。原版走 https://zhouql.vip/bdupdate/win32/latest.yml（generic 更新源），
// 内容形如：
//     version: 1.4.0
//     path: bilidown Setup 1.4.0.exe
//     updateDesc: 修复了 xxx
// 这里只做「发现新版本并提示」，不做静默下载安装 —— 原生版没有 NSIS 安装器，
// 自己替换 exe 更安全可控。
struct UpdateInfo {
    bool        ok = false;          // 请求成功且解析出 serverVersion
    std::string serverVersion;       // 远端版本号
    std::string notes;               // updateDesc 那一行
    std::string error;               // 失败原因
    bool newerThan(const char* current) const;
};

// feedUrl 留空则用内置默认源。同步执行，调用方负责放到后台线程。
UpdateInfo checkUpdate(const std::string& feedUrl = {});

// "1.2.3" 逐段比较；a > b 返回正数，相等 0，小于负数。忽略非数字后缀（如 -rc1）。
int compareVersion(const std::string& a, const std::string& b);

} // namespace bd
