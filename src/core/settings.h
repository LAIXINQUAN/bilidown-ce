#pragma once
#include "core/base.h"

namespace bd {

struct Settings {
    std::wstring downDirectory;      // 下载根目录
    int  maxDownCount      = 1;
    int  connections       = 16;     // 单文件分片连接数（1..32）
    int  videoQn           = 16;     // 默认 360P
    int  audioQn           = 64;
    std::wstring videoEncoding = L"avc1";
    bool darkTheme         = false;
    std::wstring theme     = L"light";
    int  windowW           = 1180;
    int  windowH           = 760;
    int  windowX           = -1;
    int  windowY           = -1;
    std::wstring cookie;             // SESSDATA=...; 原文保存
    std::wstring buid;               // B站 UID
    bool telemetry         = false;  // 默认关闭（原版会静默上报）

    static Settings& get();
    bool load(const std::wstring& profileDir);
    bool save() const;
    std::wstring profilePath() const { return path_; }
    void setProfileDir(const std::wstring& d) { path_ = d; }

    // 首次运行给默认下载目录（桌面）
    static std::wstring defaultDownDirectory();

private:
    std::wstring path_;
};

// 取用户数据目录 %APPDATA%\bilidown-native
std::wstring appDataDir();

} // namespace bd