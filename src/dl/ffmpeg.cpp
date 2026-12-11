// dl/ffmpeg.cpp —— ffmpeg 定位 / 子进程执行 / 混流（进度回调）
//
// 设计约束（见 docs/CONTRACT.md）：
//   * 不修改任何 .h；所有辅助函数在本文件内 static / 匿名命名空间实现。
//   * 不依赖 core/str.cpp（避免跨智能体链接顺序问题），本文件自带 UTF-8 <-> UTF-16 转换。
//   * 不引第三方库，只用 Win32。
#include "dl/ffmpeg.h"
#include "core/log.h"
#include "core/settings.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string_view>
#include <vector>

namespace bd {
namespace {

constexpr DWORD kPathMax = 4096;

// ---------------------------------------------------------------- 基础工具

std::wstring exeDir() {
    std::vector<wchar_t> buf((size_t)kPathMax, L'\0');
    DWORD n = GetModuleFileNameW(nullptr, buf.data(), kPathMax);
    if (n == 0 || n >= kPathMax) return {};
    std::wstring p(buf.data(), (size_t)n);
    size_t pos = p.find_last_of(L"\\/");
    if (pos == std::wstring::npos) return {};
    return p.substr(0, pos);
}

bool fileExists(const std::wstring& p) {
    if (p.empty()) return false;
    DWORD a = GetFileAttributesW(p.c_str());
    if (a == INVALID_FILE_ATTRIBUTES) return false;
    return (a & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

std::wstring joinPath(const std::wstring& dir, const wchar_t* rel) {
    if (dir.empty()) return rel;
    wchar_t last = dir.back();
    if (last == L'\\' || last == L'/') return dir + rel;
    return dir + L"\\" + rel;
}

// 参数一律加双引号（路径可能含中文/空格）。CreateProcessW 不走 cmd，因此不需要 shell 转义，
// 但必须把参数里可能出现的引号去掉，避免提前闭合。
std::wstring quote(const std::wstring& s) {
    std::wstring out;
    out.reserve(s.size() + 2);
    out.push_back(L'"');
    for (wchar_t c : s) {
        if (c != L'"') out.push_back(c);
    }
    out.push_back(L'"');
    return out;
}

std::wstring u82w(std::string_view s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    if (n <= 0) return {};
    std::wstring w((size_t)n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), w.data(), n);
    return w;
}

std::string w2u8(std::wstring_view w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string s((size_t)n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), s.data(), n, nullptr, nullptr);
    return s;
}

// 从 ffmpeg 的 "Duration: hh:mm:ss.ff" 里取微秒；取不到返回 0。
int64_t parseDurationUs(std::string_view text) {
    size_t p = text.find("Duration: ");
    if (p == std::string_view::npos) return 0;
    size_t i = p + 10;
    const size_t n = text.size();

    auto readInt = [&](int& out) -> bool {
        int v = 0;
        bool any = false;
        while (i < n && text[i] >= '0' && text[i] <= '9') {
            v = v * 10 + (text[i] - '0');
            ++i;
            any = true;
        }
        out = v;
        return any;
    };

    int h = 0, m = 0, sec = 0;
    if (!readInt(h)) return 0;
    if (i >= n || text[i] != ':') return 0;
    ++i;
    if (!readInt(m)) return 0;
    if (i >= n || text[i] != ':') return 0;
    ++i;
    if (!readInt(sec)) return 0;

    double frac = 0.0;
    if (i < n && text[i] == '.') {
        ++i;
        double d = 0.1;
        while (i < n && text[i] >= '0' && text[i] <= '9') {
            frac += (double)(text[i] - '0') * d;
            d *= 0.1;
            ++i;
        }
    }
    double total = (double)h * 3600.0 + (double)m * 60.0 + (double)sec + frac;
    return (int64_t)(total * 1000000.0);
}

int64_t parseI64(std::string_view s) {
    size_t i = 0;
    while (i < s.size() && (s[i] == ' ' || s[i] == '\t')) ++i;
    bool neg = false;
    if (i < s.size() && (s[i] == '-' || s[i] == '+')) {
        neg = (s[i] == '-');
        ++i;
    }
    int64_t v = 0;
    bool any = false;
    while (i < s.size() && s[i] >= '0' && s[i] <= '9') {
        v = v * 10 + (s[i] - '0');
        ++i;
        any = true;
    }
    if (!any) return 0;
    return neg ? -v : v;
}

// ---------------------------------------------------------------- 子进程执行

// runProcessImpl 在取消时返回的退出码，和 ffmpeg 自己的失败码区分开。
constexpr int kExitCanceled = -2;

// 统一实现：stdout + stderr 同一匿名管道；边上边读（PeekNamedPipe 轮询避免死锁）。
// onLine 收到按 '\n' 切好的完整行（不含 '\r'），供 -progress 解析用。
int runProcessImpl(const std::wstring& cmdLine,
                   std::string* out,
                   int timeoutMs,
                   const std::function<void(std::string_view)>& onLine,
                   const CancelCheck& cancel = nullptr) {
    if (cmdLine.empty()) return -1;

    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.lpSecurityDescriptor = nullptr;
    sa.bInheritHandle = TRUE;

    HANDLE rd = nullptr;
    HANDLE wr = nullptr;
    if (!CreatePipe(&rd, &wr, &sa, 1u << 16)) return -1;
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);

    // STARTF_USESTDHANDLES 要求三个句柄都有效：stdin 指向 NUL。
    HANDLE nul = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                             OPEN_EXISTING, 0, nullptr);

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = nul;
    si.hStdOutput = wr;
    si.hStdError = wr;

    PROCESS_INFORMATION pi{};
    std::wstring cmd = cmdLine;  // CreateProcessW 需要可写缓冲
    DWORD flags = CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT;
    BOOL ok = CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE, flags,
                             nullptr, nullptr, &si, &pi);
    CloseHandle(wr);
    wr = nullptr;
    if (nul != INVALID_HANDLE_VALUE && nul != nullptr) CloseHandle(nul);
    if (!ok) {
        CloseHandle(rd);
        return -1;
    }

    std::string pend;
    auto feed = [&](const char* p, size_t n) {
        if (out) out->append(p, n);
        if (!onLine) return;
        pend.append(p, n);
        size_t pos = 0;
        while ((pos = pend.find('\n')) != std::string::npos) {
            std::string_view line(pend.data(), pos);
            if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
            onLine(line);
            pend.erase(0, pos + 1);
        }
        // 防御：极端情况下产出超长单行（二进制垃圾），别把内存吃光。
        if (pend.size() > (size_t)(1u << 20)) pend.clear();
    };

    const DWORD started = GetTickCount();
    char buf[8192];
    bool timedOut = false;
    bool aborted = false;
    DWORD lastCancelCheck = GetTickCount();

    for (;;) {
        DWORD avail = 0;
        if (PeekNamedPipe(rd, nullptr, 0, nullptr, &avail, nullptr) && avail > 0) {
            DWORD want = avail > (DWORD)sizeof(buf) ? (DWORD)sizeof(buf) : avail;
            DWORD got = 0;
            if (!ReadFile(rd, buf, want, &got, nullptr) || got == 0) break;
            feed(buf, (size_t)got);
            continue;
        }
        DWORD w = WaitForSingleObject(pi.hProcess, 10);
        if (w == WAIT_OBJECT_0) {
            // 进程已退出：把管道里剩下的读完再走。
            for (;;) {
                DWORD got = 0;
                if (!ReadFile(rd, buf, (DWORD)sizeof(buf), &got, nullptr) || got == 0) break;
                feed(buf, (size_t)got);
            }
            break;
        }
        if (timeoutMs > 0 && (DWORD)(GetTickCount() - started) > (DWORD)timeoutMs) {
            TerminateProcess(pi.hProcess, 1);
            WaitForSingleObject(pi.hProcess, 2000);
            timedOut = true;
            break;
        }
        // 取消：10ms 节流一次（这个循环本来就是 10ms 轮），置位就杀子进程。
        // 混流/转码都是子进程在干活，杀掉它才是真的「停下来」。
        if (cancel) {
            const DWORD now = GetTickCount();
            if ((DWORD)(now - lastCancelCheck) >= 10) {
                lastCancelCheck = now;
                if (cancel()) {
                    TerminateProcess(pi.hProcess, 1);
                    WaitForSingleObject(pi.hProcess, 2000);
                    aborted = true;
                    break;
                }
            }
        }
    }

    if (!pend.empty() && onLine) onLine(pend);

    DWORD exitCode = 0;
    GetExitCodeProcess(pi.hProcess, &exitCode);
    if (timedOut && exitCode == 0) exitCode = 1;
    if (aborted) exitCode = kExitCanceled;

    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    CloseHandle(rd);
    return (int)exitCode;
}

}  // namespace

// ---------------------------------------------------------------- 公开接口

FFmpegInfo locateFFmpeg() {
    FFmpegInfo info;

    std::vector<std::wstring> cands;

    // 「设置 → 附加项」里导入的显式路径最优先；失效了就继续往下找自动候选。
    const std::wstring fromSetting = Settings::get().ffmpegPath;
    if (!fromSetting.empty())
        cands.push_back(fromSetting);

    const std::wstring dir = exeDir();
    if (!dir.empty()) {
        cands.push_back(joinPath(dir, L"bin\\ffmpeg.exe"));
        cands.push_back(joinPath(dir, L"ffmpeg.exe"));
        cands.push_back(joinPath(dir, L"resources\\bin\\ffmpeg.exe"));
    }

    wchar_t found[kPathMax];
    found[0] = L'\0';
    if (SearchPathW(nullptr, L"ffmpeg.exe", nullptr, kPathMax, found, nullptr) > 0 && found[0])
        cands.emplace_back(found);

    // 原版 Electron 安装目录兜底（仅当存在）：按当前用户的 LOCALAPPDATA 展开，
    // 不写死任何人的用户名，换台机器也能命中。
    {
        wchar_t lad[kPathMax];
        lad[0] = L'\0';
        const DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", lad, kPathMax);
        if (n > 0 && n < kPathMax) {
            cands.emplace_back(joinPath(lad, L"Programs\\bilidown\\resources\\bin\\ffmpeg.exe"));
        }
    }

    // 光看文件存在不够：PATH 上可能躺着一个同名壳（比如 python 装出来的
    // ffmpeg.exe），存在但跑不了 -version；也可能跑得动、退出码 0，却根本
    // 不是 ffmpeg。所以既要退出码，也要输出里真有 "ffmpeg version" 这一行。
    for (const auto& c : cands) {
        if (!fileExists(c)) continue;

        std::string ver;
        const int rc = runProcess(quote(c) + L" -version", &ver, 15000);
        if (rc != 0 || ver.find("ffmpeg version") == std::string::npos) {
            logf("ffmpeg: 跳过 %s（不是可用的 ffmpeg，rc=%d）", w2u8(c).c_str(), rc);
            continue;
        }

        size_t nl = ver.find('\n');
        std::string line = (nl == std::string::npos) ? ver : ver.substr(0, nl);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        info.found = true;
        info.path = c;
        info.version = line;
        logf("ffmpeg: 使用 %s（%s）", w2u8(c).c_str(), line.c_str());
        break;
    }
    if (!info.found)
        logf("ffmpeg: 未找到可用 ffmpeg（候选 %d 个，全部跳过）", (int)cands.size());
    return info;
}

int runProcess(const std::wstring& cmdLine, std::string* out, int timeoutMs,
               const CancelCheck& cancel) {
    return runProcessImpl(cmdLine, out, timeoutMs, nullptr, cancel);
}

int runFFmpegMerge(const std::wstring& ffmpeg,
                   const std::wstring& video,
                   const std::wstring& audio,
                   const std::wstring& out,
                   std::function<void(double)> onPercent,
                   std::string* logOut,
                   const CancelCheck& cancel) {
    if (logOut) logOut->clear();
    if (ffmpeg.empty() || video.empty() || out.empty()) {
        if (logOut) *logOut = "runFFmpegMerge: empty ffmpeg/video/out argument";
        return -1;
    }
    if (!fileExists(ffmpeg)) {
        if (logOut) *logOut = "runFFmpegMerge: ffmpeg not found: " + w2u8(ffmpeg);
        return -1;
    }
    if (!fileExists(video)) {
        if (logOut) *logOut = "runFFmpegMerge: video not found: " + w2u8(video);
        return -1;
    }
    const bool hasAudio = !audio.empty() && fileExists(audio);

    // 时长从输入探测：`ffmpeg -i file` 即便失败也会打印 "Duration: hh:mm:ss.ff"。
    int64_t durUs = 0;
    {
        std::string probe;
        runProcess(quote(ffmpeg) + L" -hide_banner -nostdin -i " + quote(video), &probe, 20000);
        durUs = parseDurationUs(probe);
        if (durUs <= 0) {
            // 老版本 ffmpeg 不认 -hide_banner，去掉再探一次。
            std::string probe2;
            runProcess(quote(ffmpeg) + L" -nostdin -i " + quote(video), &probe2, 20000);
            durUs = parseDurationUs(probe2);
        }
    }

    // 拼接 -i / -c 部分：两档命令行只差前面那几个开关。
    std::wstring body;
    body += L" -i " + quote(video);
    if (hasAudio) body += L" -i " + quote(audio);
    body += L" -c:v copy";
    if (hasAudio) body += L" -c:a copy -strict -2";
    body += L" " + quote(out);

    double last = -1.0;
    auto emit = [&](double p) {
        if (!onPercent) return;
        if (p < 0.0) p = 0.0;
        if (p > 100.0) p = 100.0;
        // 限流：变化 < 0.5% 不回调，避免刷爆 UI。
        // 100% 只放行一次（last >= 100 就不再发）：-progress 收尾时会连着喷
        // 好几行 out_time，不去重的话界面上会看到 100% 闪好几次。
        if (last >= 100.0) return;
        if (last < 0.0 || p - last >= 0.5 || p >= 100.0) {
            last = p;
            onPercent(p);
        }
    };

    auto onLine = [&](std::string_view line) {
        int64_t us = -1;
        if (line.starts_with("out_time_us=")) {
            us = parseI64(line.substr(12));
        } else if (line.starts_with("out_time_ms=")) {
            // 老版本 ffmpeg 的 out_time_ms 实际是"微秒"单位，两个都按微秒认。
            us = parseI64(line.substr(12));
        } else if (line.starts_with("out_time=")) {
            // 兜底：out_time=00:00:01.234567
            int64_t v = parseDurationUs("Duration: " + std::string(line.substr(9)));
            if (v > 0) us = v;
        }
        if (us > 0 && durUs > 0) emit((double)us * 100.0 / (double)durUs);
    };

    auto looksUnsupported = [](std::string_view log) {
        return log.find("Unrecognized option") != std::string_view::npos ||
               log.find("Option not found") != std::string_view::npos ||
               log.find("Invalid option") != std::string_view::npos ||
               // 自家精简包是 --disable-everything 编的，只开了 file 协议，
               // -progress pipe:1 会报 "Failed to open progress URL" +
               // "Protocol not found"。这不是老版本问题，是新版本"太精简"问题，
               // 但处理办法一样：去掉 -progress 重跑。漏掉这条会让所有混流
               // 直接失败（实测踩过）。
               log.find("Protocol not found") != std::string_view::npos;
    };

    emit(0.0);

    // 主路径：标准命令行（-hide_banner + -progress pipe:1 才有实时进度）。
    // 精简包缺 pipe 协议时会走下面的兜底重试。
    std::wstring cmd =
        quote(ffmpeg) + L" -y -hide_banner -nostdin -loglevel warning -progress pipe:1" + body;
    std::string log;
    int rc = runProcessImpl(cmd, &log, 0, onLine, cancel);

    // 兜底：两种 ffmpeg 会走到这里，处理办法一样——去掉 -hide_banner/-progress 重跑：
    //   1) PATH 里躺着 2013 年的老版本，不认这两个开关；
    //   2) 自家精简包 --disable-everything 只开了 file 协议，没有 pipe，
    //      -progress pipe:1 会报 "Protocol not found" 直接退出（这是 1.0.3 的
    //      bug 根源：所有混流全挂，见 looksUnsupported 里的注释）。
    // 重跑后没有实时进度，只能 0 -> 100。
    if (rc != 0 && rc != kExitCanceled && looksUnsupported(log)) {
        std::string log2;
        std::wstring cmd2 = quote(ffmpeg) + L" -y -nostdin -loglevel warning" + body;
        rc = runProcessImpl(cmd2, &log2, 0, nullptr, cancel);
        // 标记统一写成 "retried without -progress"：外面（mergetest/mp3test）
        // 就是按这个串判断降级的，文案里多塞 -hide_banner 会让子串匹配失效。
        log += "\n[retried without -progress]\n";
        log += log2;
    }

    if (logOut) {
        constexpr size_t kTail = 4096;
        if (log.size() > kTail)
            *logOut = log.substr(log.size() - kTail);
        else
            *logOut = log;
    }
    if (rc == 0) emit(100.0);
    return rc;
}

int runFFmpegToMp3(const std::wstring& ffmpeg,
                   const std::wstring& audioIn,
                   const std::wstring& outMp3,
                   std::function<void(double)> onPercent,
                   std::string* logOut,
                   const CancelCheck& cancel) {
    if (logOut) logOut->clear();
    if (ffmpeg.empty() || audioIn.empty() || outMp3.empty()) {
        if (logOut) *logOut = "runFFmpegToMp3: empty ffmpeg/audio/out argument";
        return -1;
    }
    if (!fileExists(ffmpeg)) {
        if (logOut) *logOut = "runFFmpegToMp3: ffmpeg not found: " + w2u8(ffmpeg);
        return -1;
    }
    if (!fileExists(audioIn)) {
        if (logOut) *logOut = "runFFmpegToMp3: audio not found: " + w2u8(audioIn);
        return -1;
    }

    int64_t durUs = 0;
    {
        std::string probe;
        runProcess(quote(ffmpeg) + L" -hide_banner -nostdin -i " + quote(audioIn), &probe, 20000);
        durUs = parseDurationUs(probe);
        if (durUs <= 0) {
            std::string probe2;
            runProcess(quote(ffmpeg) + L" -nostdin -i " + quote(audioIn), &probe2, 20000);
            durUs = parseDurationUs(probe2);
        }
    }

    double last = -1.0;
    auto emit = [&](double p) {
        if (!onPercent) return;
        if (p < 0.0) p = 0.0;
        if (p > 100.0) p = 100.0;
        // 同 merge 那边：100% 只放行一次。
        if (last >= 100.0) return;
        if (last < 0.0 || p - last >= 0.5 || p >= 100.0) {
            last = p;
            onPercent(p);
        }
    };

    auto onLine = [&](std::string_view line) {
        int64_t us = -1;
        if (line.starts_with("out_time_us=")) {
            us = parseI64(line.substr(12));
        } else if (line.starts_with("out_time_ms=")) {
            us = parseI64(line.substr(12));
        } else if (line.starts_with("out_time=")) {
            int64_t v = parseDurationUs("Duration: " + std::string(line.substr(9)));
            if (v > 0) us = v;
        }
        if (us > 0 && durUs > 0) emit((double)us * 100.0 / (double)durUs);
    };

    auto looksUnsupported = [](std::string_view log) {
        return log.find("Unrecognized option") != std::string_view::npos ||
               log.find("Option not found") != std::string_view::npos ||
               log.find("Invalid option") != std::string_view::npos ||
               // 同 merge 那边：精简包没编 pipe 协议。
               log.find("Protocol not found") != std::string_view::npos;
    };

    emit(0.0);

    // 编码器两档：libmp3lame（VBR -q:a 0，质量最好，但自家精简包没编进去），
    // mp3_mf（走 MediaFoundation，精简包只带这个）。先试好的，报 Unknown encoder
    // 再降档——比开机探测一次更难出错：用户换 ffmpeg 不用让缓存失效。
    const std::wstring argsLame =
        L" -vn -i " + quote(audioIn) + L" -c:a libmp3lame -q:a 0 -f mp3 " + quote(outMp3);
    const std::wstring argsMf =
        L" -vn -i " + quote(audioIn) + L" -c:a mp3_mf -b:a 192k -f mp3 " + quote(outMp3);

    std::string log;
    // 三元里不能把 lambda 和 nullptr 混着写（类型推不出来），用空 function 当"不要进度"。
    const std::function<void(std::string_view)> noLine{};
    // log 只追加不清空：清掉的话前面几轮写进去的 "[retried ...]"、"[falling back ...]"
    // 标记会被最后一次尝试洗掉，外面就再也分不清到底用了哪档编码器（踩过：
    // 实际走的是 mp3_mf，却因为标记被抹掉而报成 libmp3lame）。
    auto tryWith = [&](const std::wstring& body, bool withProgress) {
        std::wstring cmd = quote(ffmpeg) + L" -y " + (withProgress ? L"-hide_banner -nostdin -loglevel warning -progress pipe:1"
                                                                   : L"-loglevel warning")
                                             + body;
        std::string attempt;
        const int rc = runProcessImpl(cmd, &attempt, 0, withProgress ? onLine : noLine, cancel);
        log += attempt;
        return rc;
    };

    // 缺编码器时 ffmpeg 的原文是 "Unknown encoder 'libmp3lame'" 和
    // "Encoder not found"；两条都认，别只判断一种说法。
    auto missingEncoder = [](std::string_view l) {
        return l.find("Unknown encoder") != std::string_view::npos ||
               l.find("Encoder not found") != std::string_view::npos;
    };

    // 两件事分开处理，别揉在一起：
    //   1) 缺 pipe 协议 → 去掉 -progress 重跑（编码器不变，不能趁机降档）
    //   2) 缺 libmp3lame → 换 mp3_mf
    // 顺序上先修进度再降编码器：降档是有损的，能保住 libmp3lame 就保住。
    bool withProgress = true;
    int rc = tryWith(argsLame, withProgress);

    if (rc != 0 && rc != kExitCanceled && looksUnsupported(log)) {
        withProgress = false;
        rc = tryWith(argsLame, withProgress);
        log += "\n[retried without -progress]\n";
    }

    if (rc != 0 && rc != kExitCanceled && missingEncoder(log)) {
        log += "\n[libmp3lame missing, falling back to mp3_mf]\n";
        emit(0.0);
        rc = tryWith(argsMf, withProgress);
        if (rc != 0 && rc != kExitCanceled && looksUnsupported(log)) {
            rc = tryWith(argsMf, false);
            log += "\n[retried without -progress]\n";
        }
    }

    if (logOut) {
        constexpr size_t kTail = 4096;
        if (log.size() > kTail)
            *logOut = log.substr(log.size() - kTail);
        else
            *logOut = log;
    }
    if (rc == 0) emit(100.0);
    return rc;
}

}  // namespace bd
