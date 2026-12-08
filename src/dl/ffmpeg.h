#pragma once
#include "core/base.h"

namespace bd {

struct FFmpegInfo {
    bool found = false;
    std::wstring path;
    std::string version;
};

// 查找 ffmpeg：exe 同级 bin\ffmpeg.exe → exe 同级 → PATH
FFmpegInfo locateFFmpeg();

// 跑一条命令行（隐藏窗口），返回退出码；out 收 stdout+stderr（UTF-8）
// cancel 非空时每 10ms 轮询一次，置位就 TerminateProcess 并返回 -2。
int runProcess(const std::wstring& cmdLine, std::string* out, int timeoutMs = 0,
               const CancelCheck& cancel = nullptr);

// 带进度回调（解析 -progress pipe:1 的 out_time_us）
int runFFmpegMerge(const std::wstring& ffmpeg,
                   const std::wstring& video, const std::wstring& audio,
                   const std::wstring& out,
                   std::function<void(double)> onPercent,
                   std::string* logOut,
                   const CancelCheck& cancel = nullptr);

// 只转音频：把下载下来的 m4s/aac 转成 mp3（-vn -c:a libmp3lame）
int runFFmpegToMp3(const std::wstring& ffmpeg,
                   const std::wstring& audioIn, const std::wstring& outMp3,
                   std::function<void(double)> onPercent,
                   std::string* logOut,
                   const CancelCheck& cancel = nullptr);

} // namespace bd