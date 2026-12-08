// 独立回归测试：直接调用 remuxFragmentedMp4，与 ffmpeg -c copy 的产物做对比。
//
// 两种模式：
//   remuxtest <video.m4s> <audio.m4s|-> <out.mp4>
//       正常重封装，退出码 0 = 成功。
//   remuxtest <video.m4s> <audio.m4s|-> <out.mp4> --cancel <pct>
//       取消语义回归：进度过 pct% 时把取消旗标置位，要求 remux 立刻收手并
//       报 error="canceled"。这条用例守的是「点叉之后混流还在闷头写盘」那个 bug。
#include "dl/mp4remux.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <string>

int wmain(int argc, wchar_t** argv) {
    if (argc < 4) {
        std::printf("usage: remuxtest <video.m4s> <audio.m4s|-> <out.mp4> [--cancel <pct>]\n");
        return 2;
    }
    const std::wstring v = argv[1];
    const std::wstring a = (std::wstring(argv[2]) == L"-") ? std::wstring() : std::wstring(argv[2]);
    const std::wstring o = argv[3];

    const bool cancelMode = (argc >= 6 && std::wstring(argv[4]) == L"--cancel");
    const double cancelAt = cancelMode ? _wtof(argv[5]) : 0.0;

    // 旗标放在 remux 之外，模拟 UI 线程置位、worker 线程轮询的真实关系。
    std::atomic<bool> flag{false};
    bd::CancelCheck check = cancelMode ? bd::CancelCheck([&flag] { return flag.load(); })
                                       : bd::CancelCheck();
    auto onPct = cancelMode
        ? std::function<void(double)>([&](double p) { if (p >= cancelAt) flag.store(true); })
        : std::function<void(double)>();

    const ULONGLONG t0 = GetTickCount64();
    bd::RemuxReport r = bd::remuxFragmentedMp4(v, a, o, onPct, check);
    const ULONGLONG t1 = GetTickCount64();

    if (cancelMode) {
        // 取消必须「不成功」，而且要说清楚是被取消的，不能伪装成写盘错误
        if (r.ok) {
            std::printf("FAILED: cancel ignored, remux finished anyway (dur=%.3f out=%lld bytes)\n",
                        r.durationSec, (long long)r.outBytes);
            return 1;
        }
        if (r.error != "canceled") {
            std::printf("FAILED: expected error=\"canceled\", got \"%s\"\n", r.error.c_str());
            return 1;
        }
        std::printf("cancel ok at %.0f%%: %lld bytes written before stop, elapsed=%llums\n",
                    cancelAt, (long long)r.outBytes, (unsigned long long)(t1 - t0));
        return 0;
    }

    if (!r.ok) {
        std::printf("FAILED: %s\n", r.error.c_str());
        return 1;
    }
    std::printf("ok video=%lld audio=%lld dur=%.3f out=%lld bytes elapsed=%llums\n",
                (long long)r.videoSamples, (long long)r.audioSamples, r.durationSec,
                (long long)r.outBytes, (unsigned long long)(t1 - t0));
    return 0;
}
