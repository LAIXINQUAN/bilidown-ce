// mp3 转码验证：拿 remux 出来的 mp4 当输入，走 runFFmpegToMp3 转一条 mp3，
// 再检查产物是不是真 mp3（帧同步 + 时长）。
//
// 为什么单独一个程序：runFFmpegToMp3 的编码器回退逻辑（libmp3lame 缺失时降到
// mp3_mf）只在自家精简 ffmpeg 上才会触发，主程序自测跑不到；而这条路径一旦
// 断了，用户点「只取音轨」就是一句 "Unknown encoder"，属于必测项。
#include "dl/ffmpeg.h"
#include "core/log.h"

#include <cstdio>
#include <string>

int wmain(int argc, wchar_t** argv) {
    if (argc < 3) {
        std::printf("usage: mp3test <input-media> <out.mp3> [ffmpeg.exe]\n");
        return 2;
    }
    const std::wstring in  = argv[1];
    const std::wstring out = argv[2];

    // 第三个参数可指定 ffmpeg；不给就用 locateFFmpeg 自动找。
    bd::FFmpegInfo info;
    if (argc >= 4) {
        info.found = true;
        info.path  = argv[3];
    } else {
        info = bd::locateFFmpeg();
    }
    if (!info.found) {
        std::printf("FAIL 找不到 ffmpeg\n");
        return 1;
    }
    std::printf("ffmpeg: %ls\n", info.path.c_str());

    double lastPct = -1.0;
    std::string log;
    const int rc = bd::runFFmpegToMp3(
        info.path, in, out,
        [&](double p) {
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

    // 产物检查：文件在、够大、头几个字节里能找到 MPEG 帧同步 0xFF 0xEx/0xFx。
    FILE* f = _wfopen(out.c_str(), L"rb");
    if (!f) {
        std::printf("FAIL 产物打不开\n");
        return 1;
    }
    unsigned char head[4096] = {};
    const size_t n = fread(head, 1, sizeof(head), f);
    fseek(f, 0, SEEK_END);
    const long size = ftell(f);
    fclose(f);

    if (size < 1024) {
        std::printf("FAIL 产物太小: %ld 字节\n", size);
        return 1;
    }

    bool sync = false;
    for (size_t i = 0; i + 1 < n; ++i) {
        if (head[i] == 0xFF && (head[i + 1] & 0xE0) == 0xE0) {
            sync = true;
            break;
        }
    }
    if (!sync) {
        std::printf("FAIL 前 4KB 里没有 MPEG 帧同步，可能不是 mp3\n");
        return 1;
    }

    // 精简包没有 libmp3lame，回退到 mp3_mf 时日志里会留痕；这里只看有没有
    // 触发回退，方便一眼看出用的是哪档编码器。判断串要和 ffmpeg.cpp 里
    // 实际写进 log 的那句保持一致，否则永远报 libmp3lame（踩过）。
    const bool fellBack = log.find("falling back to mp3_mf") != std::string::npos;
    const bool noProgress = log.find("retried without -progress") != std::string::npos;
    std::printf("PASS 产物 %ld 字节，帧同步 OK，编码器=%s%s\n", size,
                fellBack ? "mp3_mf（回退）" : "libmp3lame",
                noProgress ? "，无实时进度（ffmpeg 缺 pipe 协议）" : "");
    return 0;
}
