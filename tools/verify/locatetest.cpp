// locatetest.cpp —— 验证 locateFFmpeg() 的挑选逻辑。
//
// 判据不能只是「跑得起来 -version」：PATH 上可能躺着一个 2013 年的老 ffmpeg，
// 它确实是 ffmpeg（能 remux、能转 mp3），只是版本很老 —— 这种应该被采纳；
// 也可能躺着一个名字叫 ffmpeg.exe、退出码 0、输出却是别的东西的壳 —— 这种
// 必须被跳过。所以判据是「-version 输出里真的有 ffmpeg version」。
//
// 用法：locatetest.exe <期望>
//   NONE            期望一个都没找到
//   <绝对路径>      期望正好命中这个
//   NOT:<绝对路径>  期望命中任何东西都行，但不能是这个（用来断言假壳被跳过）
#include "dl/ffmpeg.h"
#include "core/settings.h"
#include "core/log.h"
#include "core/str.h"

#include <cstdio>
#include <cstring>
#include <string>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

// argv 是按进程 ACP（本机 GBK）解码出来的窄字符，一旦路径里有中文
// （比如用户名），直接跟 UTF-8 的 info.path 比就永远不等。这里先按
// ACP 转成宽字符再转 UTF-8，口径统一。
static std::string argvToUtf8(const char* s) {
    if (!s || !*s) return {};
    const int n = MultiByteToWideChar(CP_ACP, 0, s, -1, nullptr, 0);
    if (n <= 0) return s;
    std::wstring w((size_t)n, L'\0');
    MultiByteToWideChar(CP_ACP, 0, s, -1, w.data(), n);
    if (!w.empty() && w.back() == L'\0') w.pop_back();
    return bd::ws2u8(w);
}

int main(int argc, char** argv) {
    // 设置页里手填的路径优先级最高，测试时清掉，只验证自动探测链。
    bd::Settings::get().ffmpegPath.clear();

    const bd::FFmpegInfo info = bd::locateFFmpeg();
    const std::string got = info.path.empty() ? std::string("(none)" ) : bd::ws2u8(info.path);

    std::printf("found=%d\n", info.found ? 1 : 0);
    std::printf("path=%s\n", got.c_str());
    std::printf("version=%s\n", info.version.c_str());

    if (argc < 2) return 0;

    const std::string expect = argvToUtf8(argv[1]);

    if (expect == "NONE") {
        if (info.found) {
            std::printf("FAIL: 应该找不到，却命中了 %s\n", got.c_str());
            return 1;
        }
        std::printf("PASS: 正确判定为没有可用 ffmpeg\n");
        return 0;
    }

    if (expect.rfind("NOT:", 0) == 0) {
        const std::string banned = expect.substr(4);
        if (info.found && got == banned) {
            std::printf("FAIL: 假壳 %s 被当成了可用 ffmpeg\n", banned.c_str());
            return 1;
        }
        if (!info.found) {
            std::printf("NOTE: 没找到任何 ffmpeg；假壳 %s 确实没被采纳\n", banned.c_str());
        } else {
            std::printf("PASS: 假壳被跳过，用的是 %s\n", got.c_str());
        }
        return 0;
    }

    if (!info.found) {
        std::printf("FAIL: 应该命中 %s，却一个都没找到\n", expect.c_str());
        return 1;
    }
    if (got != expect) {
        std::printf("FAIL: 命中 %s，期望 %s\n", got.c_str(), expect.c_str());
        return 1;
    }
    std::printf("PASS: 命中期望路径\n");
    return 0;
}
