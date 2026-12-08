#pragma once
#include "core/base.h"

namespace bd {

struct RemuxReport {
    bool ok = false;
    std::string error;          // 失败原因（UTF-8，面向日志）
    int64_t videoSamples = 0;
    int64_t audioSamples = 0;
    double durationSec = 0.0;
    int64_t outBytes = 0;
};

// 把 B 站分片 mp4（video.m4s [+ audio.m4s]）重封装成普通（非分片）mp4。
//
// 只搬字节、不重新编码：每个样本原样拷贝，重建 stbl 六表（stts/ctts/stss/
// stsc/stsz/stco|co64），丢掉 mvex/sidx/styp，moov 前置（faststart）。
// 音频轨缺失时（audioM4s 为空）只写视频轨。
// onPercent 收到 0..100 的写盘进度，可为 nullptr。
// cancel 置位时立刻收手：关掉写了一半的 mp4 并返回 ok=false（error="canceled"）。
RemuxReport remuxFragmentedMp4(const std::wstring& videoM4s,
                               const std::wstring& audioM4s,
                               const std::wstring& outMp4,
                               std::function<void(double)> onPercent = nullptr,
                               const CancelCheck& cancel = nullptr);

} // namespace bd
