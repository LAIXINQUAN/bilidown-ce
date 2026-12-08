#pragma once
#include "core/base.h"

namespace bd {

// 用系统自带的 Media Foundation 把音频容器（.m4s / .m4a / .aac / .mp4）转成 mp3。
//
// 这条路径的意义是「不依赖外部程序」：解码走 MF 的 AAC 解码器，编码走 MF 的
// MP3 Encoder ACM Wrapper MFT，两者都是 Windows 组件。ffmpeg 只在它失败时兜底。
//
// 采样率跟随源（b 站常见 24kHz），不强行上采样到 44.1k —— 白搬样本而已。
// 码率取该采样率下的最高档：24k -> 80kbps，44.1k/48k -> 320kbps。
//
// onPercent：0~100 的进度回调，可为空。err：失败原因，可为空。
// cancel：每读一个样本轮询一次，置位就丢弃半成品 mp3 并返回 false。
// 成功返回 true，此时 outMp3 已经是一个可解码的 mp3。
bool encodeMp3WithMF(const std::wstring& audioIn,
                     const std::wstring& outMp3,
                     std::function<void(double)> onPercent,
                     std::string* err,
                     const CancelCheck& cancel = nullptr);

}  // namespace bd
