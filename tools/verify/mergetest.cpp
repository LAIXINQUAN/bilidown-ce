// 混流验证：走 runFFmpegMerge，验证「自家精简包能不能真的把音视频合在一起」。
//
// 为什么单独一个程序：remuxtest 测的是 m4s 直拼（容器缝合，不调 ffmpeg），
// 和 runFFmpegMerge 是两条完全不同的代码路径。1.0.3 的精简包缺 pipe 协议，
// runFFmpegMerge 因为 -progress pipe:1 解析失败直接退出，混流全军覆没——
// 而回归套件里根本没有一条用例碰过这个函数，所以一直没人发现。
#include "dl/ffmpeg.h"
#include "core/log.h"

#include <cstdio>
#include <string>

namespace {

// 文件是否存在且非空
bool nonEmptyFile(const std::wstring& p) {
    FILE* f = _wfopen(p.c_str(), L"rb");
    if (!f) return false;
    fseek(f, 0, SEEK_END);
    const long n = ftell(f);
    fclose(f);
    return n > 1024;
}

// 在文件前 64KB 里找一个 mp4 box 类型（ftyp / mdat 这些一般在前部）。
bool hasBoxHead(const std::wstring& p, const char* type) {
    FILE* f = _wfopen(p.c_str(), L"rb");
    if (!f) return false;
    unsigned char buf[65536] = {};
    const size_t n = fread(buf, 1, sizeof(buf), f);
    fclose(f);
    for (size_t i = 0; i + 4 <= n; ++i) {
        if (std::memcmp(buf + i, type, 4) == 0) return true;
    }
    return false;
}

// moov 在没做 faststart 的 mp4 里是排在文件末尾的，只扫前部会误判成
// "不是能播的 mp4"。所以整个文件顺序扫一遍（7MB 的样本扫起来也就几十毫秒）。
bool hasBoxAnywhere(const std::wstring& p, const char* type) {
    FILE* f = _wfopen(p.c_str(), L"rb");
    if (!f) return false;
    unsigned char buf[65536];
    size_t carry = 3;  // 上一块末尾 3 字节要留着，防止 box 类型被块边界劈开
    std::memcpy(buf, "\0\0\0", 3);
    bool found = false;
    while (!found) {
        const size_t n = fread(buf + carry, 1, sizeof(buf) - carry, f);
        if (n == 0) break;
        const size_t total = carry + n;
        for (size_t i = 0; i + 4 <= total; ++i) {
            if (std::memcmp(buf + i, type, 4) == 0) {
                found = true;
                break;
            }
        }
        // 保留末尾 3 字节，其余已扫过
        carry = total >= 3 ? 3 : total;
        std::memmove(buf, buf + total - carry, carry);
    }
    fclose(f);
    return found;
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc < 4) {
        std::printf("usage: mergetest <video> <audio|-> <out.mp4> [ffmpeg.exe]\n");
        return 2;
    }
    const std::wstring v = argv[1];
    const std::wstring a = (std::wstring(argv[2]) == L"-") ? std::wstring() : std::wstring(argv[2]);
    const std::wstring o = argv[3];

    bd::FFmpegInfo info;
    if (argc >= 5) {
        info.found = true;
        info.path = argv[4];
    } else {
        info = bd::locateFFmpeg();
    }
    if (!info.found) {
        std::printf("FAIL 找不到 ffmpeg\n");
        return 1;
    }
    std::printf("ffmpeg: %ls\n", info.path.c_str());

    // 同名旧产物先删掉：不然上一次的残留会让下面的检查假通过。
    _wremove(o.c_str());

    double lastPct = -1.0;
    bool sawProgress = false;
    std::string log;
    const int rc = bd::runFFmpegMerge(
        info.path, v, a, o,
        [&](double p) {
            // 只认 0<p<100 的中间进度：runFFmpegMerge 开跑前先 emit(0.0)、
            // 成功后补一个 emit(100.0)，这两端不管有没有 pipe 协议都会发。
            // 真正能区分"有没有实时进度"的，是中间那些值（踩过两次）。
            if (p > 0.0 && p < 100.0) sawProgress = true;
            if (p - lastPct >= 25.0 || p >= 100.0) {
                lastPct = p;
                std::printf("  %3.0f%%\n", p);
            }
        },
        &log, nullptr);

    if (rc != 0) {
        std::printf("FAIL rc=%d\n--- log ---\n%s\n", rc, log.c_str());
        return 1;
    }
    if (!nonEmptyFile(o)) {
        std::printf("FAIL 产物不存在或太小\n");
        return 1;
    }
    if (!hasBoxHead(o, "ftyp") || !hasBoxHead(o, "mdat")) {
        std::printf("FAIL 产物缺 ftyp/mdat box\n");
        return 1;
    }
    if (!hasBoxAnywhere(o, "moov")) {
        std::printf("FAIL 产物缺 moov box（没写索引，播放器打不开）\n");
        return 1;
    }

    // 能不能拿到实时进度，取决于这份 ffmpeg 有没有编 pipe 协议。
    // 没编时必须能自动降级跑通（这就是本次修的东西），降级了要报出来。
    const bool noProgress = log.find("retried without -progress") != std::string::npos;
    if (noProgress && sawProgress) {
        std::printf("FAIL 日志说降级了，却还收到进度回调，状态不一致\n");
        return 1;
    }
    std::printf("PASS 混流成功，moov/mdat 齐，%s\n",
                noProgress ? "无实时进度（ffmpeg 缺 pipe 协议，已降级）"
                           : "有实时进度");

    // 有音轨时再验一遍产物里真的带了声音：查 moov 里有没有 mp4a 采样描述。
    if (!a.empty()) {
        FILE* f = _wfopen(o.c_str(), L"rb");
        if (f) {
            fseek(f, 0, SEEK_END);
            const long sz = ftell(f);
            fseek(f, 0, SEEK_SET);
            std::string whole;
            whole.resize(static_cast<size_t>(sz));
            const size_t got = fread(whole.data(), 1, whole.size(), f);
            fclose(f);
            whole.resize(got);
            if (whole.find("mp4a") == std::string::npos) {
                std::printf("FAIL 产物里没有 mp4a 音轨描述，声音丢了\n");
                return 1;
            }
            std::printf("     音轨 mp4a 在\n");
        }
    }
    return 0;
}
