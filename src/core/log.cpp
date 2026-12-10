// core/log.h 的实现：UTF-8 追加写、带毫秒时间戳、线程安全。
#include "core/log.h"
#include "core/settings.h"

#include <cstdarg>
#include <cstdio>
#include <mutex>
#include <string>

namespace bd {
namespace {

std::mutex g_logMu;
HANDLE g_logFile = INVALID_HANDLE_VALUE;
std::wstring g_logPath;   // 当前日志文件路径（轮转时要重命名它）

// 逐级创建父目录；失败无所谓（后面 CreateFileW 会给出真实结果）。
void ensureParentDir(const std::wstring& filePath) {
    const size_t sep = filePath.find_last_of(L"\\/");
    if (sep == std::wstring::npos || sep == 0) return;
    const std::wstring dir = filePath.substr(0, sep);
    if (dir.empty() || dir == L".") return;
    for (size_t k = 1; k <= dir.size(); ++k) {
        if (k == dir.size() || dir[k] == L'\\' || dir[k] == L'/') {
            ::CreateDirectoryW(dir.substr(0, k).c_str(), nullptr);
        }
    }
}

// 只写 UTF-8 字节，不落 BOM（追加模式 + BOM 会把文件写脏）。
bool writeAll(const char* data, size_t len) {
    size_t off = 0;
    while (off < len) {
        const DWORD chunk = static_cast<DWORD>(len - off > 0x7FFFFFFFu ? 0x7FFFFFFFu : (len - off));
        DWORD written = 0;
        if (!::WriteFile(g_logFile, data + off, chunk, &written, nullptr) || written == 0) {
            return false;
        }
        off += written;
    }
    return true;
}

} // namespace

void logOpen(const std::wstring& filePath) {
    std::lock_guard<std::mutex> lk(g_logMu);
    if (g_logFile != INVALID_HANDLE_VALUE) {
        ::CloseHandle(g_logFile);
        g_logFile = INVALID_HANDLE_VALUE;
    }
    if (filePath.empty()) return;
    ensureParentDir(filePath);
    g_logPath = filePath;
    g_logFile = ::CreateFileW(filePath.c_str(), FILE_APPEND_DATA,
                              FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                              OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (g_logFile == INVALID_HANDLE_VALUE) {
        g_logFile = INVALID_HANDLE_VALUE;   // 保持明确的“未打开”状态
    }
}

void logClose() {
    std::lock_guard<std::mutex> lk(g_logMu);
    if (g_logFile != INVALID_HANDLE_VALUE) {
        ::CloseHandle(g_logFile);
        g_logFile = INVALID_HANDLE_VALUE;
    }
}

void logf(const char* f, ...) {
    if (f == nullptr) return;

    char stackBuf[2048];
    std::string heapBuf;
    const char* text = stackBuf;
    int n = 0;

    {
        va_list ap;
        va_start(ap, f);
        n = std::vsnprintf(stackBuf, sizeof stackBuf, f, ap);
        va_end(ap);
    }
    if (n < 0) return;
    if (static_cast<size_t>(n) >= sizeof stackBuf) {
        heapBuf.resize(static_cast<size_t>(n) + 1);
        va_list ap;
        va_start(ap, f);
        const int n2 = std::vsnprintf(heapBuf.data(), heapBuf.size(), f, ap);
        va_end(ap);
        if (n2 < 0) return;
        heapBuf.resize(static_cast<size_t>(n2));
        text = heapBuf.c_str();
        n = n2;
    }

    SYSTEMTIME st{};
    ::GetLocalTime(&st);
    char head[64];
    const int headLen = std::snprintf(head, sizeof head, "[%04d-%02d-%02d %02d:%02d:%02d.%03d] ",
                                      static_cast<int>(st.wYear), static_cast<int>(st.wMonth),
                                      static_cast<int>(st.wDay), static_cast<int>(st.wHour),
                                      static_cast<int>(st.wMinute), static_cast<int>(st.wSecond),
                                      static_cast<int>(st.wMilliseconds));
    if (headLen <= 0) return;

    // 不阻塞：若锁已被别的线程（很可能是崩溃线程）持有，这里等下去会永久卡死。
    // 拿不到锁就放弃这一行 —— 日志少一行，总好过整个进程挂在写日志上。
    // try_lock 失败时 g_logFile 可能正被改写，宁可不写。
    std::unique_lock<std::mutex> lk(g_logMu, std::try_to_lock);
    if (!lk.owns_lock()) return;
    if (g_logFile == INVALID_HANDLE_VALUE) return;   // 未 open：静默丢弃

    // 日志轮转：超上限就关掉旧文件，改名 .1，重新开新文件再写。
    const int maxMb = Settings::get().maxLogMb;
    if (maxMb > 0 && !g_logPath.empty()) {
        LARGE_INTEGER sz{};
        if (::GetFileSizeEx(g_logFile, &sz) && sz.QuadPart > (int64_t)maxMb * 1024 * 1024) {
            ::CloseHandle(g_logFile);
            g_logFile = INVALID_HANDLE_VALUE;
            (void)::MoveFileExW(g_logPath.c_str(), (g_logPath + L".1").c_str(),
                                MOVEFILE_REPLACE_EXISTING);
            g_logFile = ::CreateFileW(g_logPath.c_str(), FILE_APPEND_DATA,
                                      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                      nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        }
    }

    writeAll(head, static_cast<size_t>(headLen));
    if (n > 0) writeAll(text, static_cast<size_t>(n));
    writeAll("\r\n", 2);
}

} // namespace bd
