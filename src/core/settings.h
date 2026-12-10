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

    // 自定义更新源。留空则用内置的飞书文档 + GitHub Pages 两个源。
    // 填了这里就只认这一个地址（便于自己测），支持 JSON 或带 bd-version 标记的网页。
    std::wstring updateFeed;

    // ffmpeg.exe 的显式路径。空 = 自动查找（exe 旁、resources\bin、PATH 等）。
    // 「设置 → 附加项」里导入 ffmpeg 后自动写到这里。
    std::wstring ffmpegPath;

    // 日志文件上限（MB）。写到这么大就重命名成 .1 再开新文件；0 = 不轮转。
    int maxLogMb = 8;
    bool telemetry         = false;  // 默认关闭（原版会静默上报）

    // 首次运行的许可同意。eulaVersion 与 kEulaVersion 不等就重新征求，
    // 这样将来改了隐私条款能让老用户再看一遍。
    bool eulaAccepted      = false;
    int  eulaVersion       = 0;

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
// 如果 exe 同目录下有 portable.txt（或该目录里已有我们写的 bilidown.log），
// 就用 exe 同目录下的 data 文件夹，做成真正的绿色版。
std::wstring appDataDir();

// 当前许可条款版本。改了隐私政策就 +1，老用户会被再问一次。
constexpr int kEulaVersion = 1;

} // namespace bd