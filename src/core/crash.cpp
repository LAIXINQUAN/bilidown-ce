// 崩溃捕获：把「进程突然消失」变成一份可读的报告。
//
// 分两层：
//   1) 进程内处理器（本文件大部分代码）—— 覆盖 99% 的崩溃，能写人话报告。
//   2) 系统级 LocalDumps —— 由 Windows 自己在进程尸检时写 .dmp，栈溢出这类
//      「栈上已经无法执行任何代码」的情况只能靠它。程序启动时自己注册到 HKCU，
//      不需要管理员权限。
//
// 为什么不能复用 log.cpp：logf 走 std::mutex。若崩溃发生在持有该锁的线程
// （或锁的内部状态被破坏），崩溃处理器会自己死锁，报告写不出来，用户看到的
// 就是「日志最后一行是几秒前的一次点击，然后什么都没有」。所以这里所有写盘
// 都用独立的 WriteFile 句柄、不用 C++ 容器、不用 malloc（改用预分配的静态
// 缓冲），保证在堆和锁都可能已损坏的情况下仍能落盘。
#include "core/crash.h"
#include "core/log.h"
#include "core/version.h"

#include <cstdio>
#include <cstdlib>
#include <csignal>
#include <exception>
#include <new>
#include <psapi.h>
#include <tlhelp32.h>
// 必须用真实的 dbghelp.h，不能手写 MINIDUMP_EXCEPTION_INFORMATION。
// 手写版按自然对齐是 24 字节，而这个 SDK 里真实布局是 16 字节（packed），
// dbghelp 按 16 字节读会把 ClientPointers 所在位置当成别的字段去解引用，
// 结果是 MiniDumpWriteDump 稳定返回 ERROR_NOACCESS(998)、文件停在 0 字节。
// 静态导入（链接 -ldbghelp）也要比 LoadLibrary + GetProcAddress 稳。
#include <dbghelp.h>

namespace bd {
namespace {

// 崩溃路径专用缓冲：静态、无锁、不经过 CRT 堆。
constexpr int kBufSize = 64 * 1024;
char g_buf[kBufSize];
int g_len = 0;
volatile LONG g_entered = 0;   // 防重入：崩溃处理器自己再崩时不递归
wchar_t g_reportPath[1024];    // 分段刷盘的目标，首段之前算好

// ------------------------------------------------------------------ 缓冲写入
void putN(const char* s, int n) {
    int room = kBufSize - g_len - 1;
    if (room <= 0) return;
    if (n > room) n = room;
    for (int i = 0; i < n; ++i) g_buf[g_len++] = s[i];
    g_buf[g_len] = '\0';
}
void puts_(const char* s) { int n = 0; while (s && s[n]) ++n; putN(s, n); }
// 长度交给编译器算。手写长度太容易错：转义序列容易数错，
// 早先 4 处把寄存器名前半截吃掉，报告里出现 "r87ffffffffffffffc" 这种鬼东西。
template <unsigned N>
inline void putS(const char (&s)[N]) { putN(s, static_cast<int>(N) - 1); }

void putU64(unsigned long long v, int width = 0) {
    char tmp[24];
    int n = 0;
    if (v == 0) tmp[n++] = '0';
    while (v) { tmp[n++] = static_cast<char>('0' + (v % 10)); v /= 10; }
    for (int i = n; i < width; ++i) putS("0");
    while (n) putN(&tmp[--n], 1);
}
void putHex(unsigned long long v, int digits = 0) {
    static const char* H = "0123456789abcdef";
    char tmp[20];
    int n = 0;
    if (v == 0) tmp[n++] = '0';
    while (v) { tmp[n++] = H[v & 0xF]; v >>= 4; }
    for (int i = n; i < digits; ++i) putS("0");
    while (n) putN(&tmp[--n], 1);
}

// 手写 UTF-8：崩溃路径不能用会分配内存的转换工具。
void putsW(const wchar_t* s) {
    char u8[512];
    int k = 0;
    for (int i = 0; s && s[i] && k < static_cast<int>(sizeof u8) - 4; ++i) {
        wchar_t c = s[i];
        if (c < 128) u8[k++] = static_cast<char>(c);
        else if (c < 0x800) { u8[k++] = static_cast<char>(0xC0 | (c >> 6)); u8[k++] = static_cast<char>(0x80 | (c & 0x3F)); }
        else { u8[k++] = static_cast<char>(0xE0 | (c >> 12)); u8[k++] = static_cast<char>(0x80 | ((c >> 6) & 0x3F)); u8[k++] = static_cast<char>(0x80 | (c & 0x3F)); }
    }
    putN(u8, k);
}

// ------------------------------------------------------------------ 路径
void makeDir(const wchar_t* p) { ::CreateDirectoryW(p, nullptr); }

// 生成 %APPDATA%\bilidown-native\crashes 下的一份报告路径。
// stamp: "YYYYMMDD-HHMMSS-<pid>"；ext: L".txt" / L".dmp"
bool buildPath(const wchar_t* ext, wchar_t* out, int cap) {
    wchar_t base[MAX_PATH];
    DWORD n = ::GetEnvironmentVariableW(L"APPDATA", base, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return false;
    int k = 0;
    // 每次 append 后必须补 0：makeDir 会直接把这个缓冲区当 C 串读，
    // 少一个终止符就会读到栈上的垃圾，目录静默建不出来。
    auto append = [&](const wchar_t* s) {
        for (int i = 0; s[i] && k < cap - 1; ++i) out[k++] = s[i];
        out[k] = 0;
    };
    out[0] = 0; k = 0;
    append(base);
    append(L"\\bilidown-native");
    makeDir(out);
    append(L"\\crashes");
    makeDir(out);
    append(L"\\crash-");
    SYSTEMTIME st{};
    ::GetLocalTime(&st);
    char ts[40];
    int m = std::snprintf(ts, sizeof ts, "%04d%02d%02d-%02d%02d%02d-%lu",
                          st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond,
                          ::GetCurrentProcessId());
    for (int i = 0; i < m && k < cap - 1; ++i) out[k++] = static_cast<wchar_t>(ts[i]);
    append(ext);
    out[k] = 0;
    return k > 0;
}

// 直接追加到文件（不经过 log.cpp 的锁）。
void appendFile(const wchar_t* path, const char* data, int len) {
    if (!path || !path[0] || len <= 0) return;
    HANDLE h = ::CreateFileW(path, FILE_APPEND_DATA,
                             FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                             nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;
    DWORD w = 0;
    ::WriteFile(h, data, static_cast<DWORD>(len), &w, nullptr);
    ::CloseHandle(h);
}

// 把当前缓冲刷进报告并清空 —— 分段落盘，中途死掉不至于全丢。
void flushReport() {
    appendFile(g_reportPath, g_buf, g_len);
    g_len = 0;
    g_buf[0] = '\0';
}

// ------------------------------------------------------------------ 地址归属
// 把一个返回地址翻译成 "模块名+0x偏移"，崩溃时这是唯一可靠的定位信息。
void putAddress(unsigned long long addr) {
    putS("0x"); putHex(addr, 16);
    HMODULE mod = nullptr;
    if (::GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                             GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                             reinterpret_cast<LPCWSTR>(static_cast<ULONG_PTR>(addr)), &mod) && mod) {
        wchar_t full[MAX_PATH];
        DWORD n = ::GetModuleFileNameW(mod, full, MAX_PATH);
        if (n > 0) {
            int slash = -1;
            for (int i = 0; i < static_cast<int>(n); ++i) if (full[i] == L'\\' || full[i] == L'/') slash = i;
            const wchar_t* leaf = full + (slash + 1);
            putS("  ");
            putsW(leaf);
            unsigned long long off = addr - reinterpret_cast<unsigned long long>(mod);
            putS("+0x"); putHex(off);
        }
    }
    putS("\r\n");
}

// ------------------------------------------------------------------ 寄存器
void dumpRegisters(const CONTEXT* c) {
    if (!c) return;
#if defined(_M_X64) || defined(__x86_64__)
    putS("  rax="); putHex(c->Rax, 16);
    putS(" rbx="); putHex(c->Rbx, 16);
    putS(" rcx="); putHex(c->Rcx, 16);
    putS(" rdx="); putHex(c->Rdx, 16);
    putS("\r\n  rsi="); putHex(c->Rsi, 16);
    putS(" rdi="); putHex(c->Rdi, 16);
    putS(" rbp="); putHex(c->Rbp, 16);
    putS(" rsp="); putHex(c->Rsp, 16);
    putS("\r\n  r8 ="); putHex(c->R8, 16);
    putS(" r9 ="); putHex(c->R9, 16);
    putS(" r10="); putHex(c->R10, 16);
    putS(" r11="); putHex(c->R11, 16);
    putS("\r\n  r12="); putHex(c->R12, 16);
    putS(" r13="); putHex(c->R13, 16);
    putS(" r14="); putHex(c->R14, 16);
    putS(" r15="); putHex(c->R15, 16);
    putS("\r\n  rip="); putHex(c->Rip, 16);
    putS(" rflags="); putHex(c->EFlags, 8);
    putS("\r\n");
#elif defined(_M_ARM64) || defined(__aarch64__)
    putS("  pc ="); putHex(c->Pc, 16);
    putS(" sp ="); putHex(c->Sp, 16);
    putS(" lr ="); putHex(c->Lr, 16);
    putS(" fp ="); putHex(c->Fp, 16);
    putS("\r\n");
#else
    (void)c;
#endif
}

// ------------------------------------------------------------------ 调用栈
void dumpStack() {
    void* frames[48];
    const WORD got = ::RtlCaptureStackBackTrace(0, 48, frames, nullptr);
    puts_("调用栈（由内向外；模块内偏移可用 llvm-symbolizer 还原）:\r\n");
    for (WORD i = 0; i < got; ++i) {
        putS("  #");
        if (i < 10) putS("0");
        putU64(i);
        putS("  ");
        putAddress(reinterpret_cast<unsigned long long>(frames[i]));
    }
}

// ------------------------------------------------------------------ 模块清单
void dumpModules() {
    HMODULE mods[256];
    DWORD need = 0;
    if (!::EnumProcessModules(::GetCurrentProcess(), mods, sizeof mods, &need)) return;
    const DWORD count = need / sizeof(HMODULE);
    puts_("\r\n已加载模块（定位崩溃落在哪个库）:\r\n");
    for (DWORD i = 0; i < count && i < 256; ++i) {
        wchar_t full[MAX_PATH];
        DWORD n = ::GetModuleFileNameW(mods[i], full, MAX_PATH);
        if (n == 0) continue;
        int slash = -1;
        for (int k = 0; k < static_cast<int>(n); ++k) if (full[k] == L'\\' || full[k] == L'/') slash = k;
        putS("  0x");
        putHex(reinterpret_cast<unsigned long long>(mods[i]), 16);
        putS("  ");
        putsW(full + (slash + 1));
        putS("\r\n");
    }
}

// ------------------------------------------------------------------ minidump
// 静态导入 MiniDumpWriteDump（链接 -ldbghelp）。用 LoadLibrary + GetProcAddress
// 也行，但没有理由绕这一圈：崩溃路径上少一次字符串查找就少一分变数。
void writeDump(const wchar_t* path, EXCEPTION_POINTERS* ep) {
    HANDLE h = ::CreateFileW(path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                             FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;

    MINIDUMP_EXCEPTION_INFORMATION mei{};
    mei.ThreadId = ::GetCurrentThreadId();
    mei.ExceptionPointers = ep;
    mei.ClientPointers = FALSE;

    // 先试带数据段（局部变量可见），失败再退回最朴素的 Normal。
    // MiniDumpWithHandleData 会去复制整张句柄表，在异常上下文里经常整份失败，
    // 一旦失败文件就停在 0 字节 —— 所以不作为默认档位。
    BOOL ok = FALSE;
    if (ep) {
        ::SetLastError(0);
        ok = ::MiniDumpWriteDump(::GetCurrentProcess(), ::GetCurrentProcessId(), h,
                                 MiniDumpWithDataSegs, &mei, nullptr, nullptr);
    }
    if (!ok) {
        // 上一轮可能已经写了半截，重置后再来。
        ::SetFilePointer(h, 0, nullptr, FILE_BEGIN);
        ::SetEndOfFile(h);
        ::SetLastError(0);
        ok = ::MiniDumpWriteDump(::GetCurrentProcess(), ::GetCurrentProcessId(), h,
                                 MiniDumpNormal, ep ? &mei : nullptr, nullptr, nullptr);
    }
    ::CloseHandle(h);
    // 0 字节的 dmp 比没有更糟：会让人以为抓到了。失败就删掉。
    if (!ok) ::DeleteFileW(path);
}
// ------------------------------------------------------------------ 主处理器
// 返回 EXCEPTION_EXECUTE_HANDLER 让系统随后正常终止进程。
LONG WINAPI onFatal(EXCEPTION_POINTERS* ep) {
    if (::InterlockedCompareExchange(&g_entered, 1, 0) != 0) {
        return EXCEPTION_EXECUTE_HANDLER;   // 已经在本函数里崩过一次，别再来
    }
    g_len = 0;
    g_buf[0] = '\0';

    const EXCEPTION_RECORD* er = ep ? ep->ExceptionRecord : nullptr;
    const CONTEXT* ctx = ep ? ep->ContextRecord : nullptr;
    const DWORD code = er ? er->ExceptionCode : 0;

    // 报告路径先算好：后面每完成一段就刷一次盘，中途死掉也不至于全丢。
    const bool haveReport = buildPath(L".txt", g_reportPath, 1024);

    SYSTEMTIME st{};
    ::GetLocalTime(&st);
    char stamp[64];
    int m = std::snprintf(stamp, sizeof stamp, "[%04d-%02d-%02d %02d:%02d:%02d.%03d] ",
                          st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond,
                          st.wMilliseconds);
    putN(stamp, m);
    puts_("FATAL 未处理异常，进程即将终止\r\n");
    puts_("============================================================\r\n");

    // 异常分类：把数字翻成人话，让日志自己能读。
    puts_("异常码: 0x"); putHex(code, 8); puts_(" ");
    switch (code) {
    case STATUS_ACCESS_VIOLATION:        puts_("(访问违例 —— 空指针 / 野指针 / 越界 / 栈溢出)"); break;
    case STATUS_STACK_OVERFLOW:          puts_("(栈溢出 —— 递归过深或局部变量过大)"); break;
    case STATUS_INTEGER_DIVIDE_BY_ZERO:  puts_("(整数除零)"); break;
    case STATUS_ILLEGAL_INSTRUCTION:     puts_("(非法指令)"); break;
    case STATUS_PRIVILEGED_INSTRUCTION:  puts_("(特权指令)"); break;
    case STATUS_IN_PAGE_ERROR:           puts_("(缺页错误)"); break;
    case STATUS_HEAP_CORRUPTION:         puts_("(堆损坏 —— 越界写 / double free)"); break;
    case 0xC000041Du:
        puts_("(用户回调内的致命异常 —— 来自 WndProc / 定时器 / hook)"); break;
    case STATUS_FATAL_APP_EXIT:          puts_("(致命退出)"); break;
    case 0xE06D7363u:                    puts_("(未捕获的 C++ 异常)"); break;
    default: break;
    }
    putS("\r\n");

    if (er) {
        puts_("出错地址: 0x"); putHex(reinterpret_cast<unsigned long long>(er->ExceptionAddress), 16);
        putS("\r\n");
        if (code == STATUS_ACCESS_VIOLATION && er->NumberParameters >= 2) {
            puts_("访问类型: ");
            puts_(er->ExceptionInformation[0] == 0 ? "读取" :
                  er->ExceptionInformation[0] == 1 ? "写入" : "执行");
            puts_(" 目标地址: 0x"); putHex(er->ExceptionInformation[1], 16); putS("\r\n");
        }
        puts_("线程 ID: "); putU64(::GetCurrentThreadId()); putS("\r\n");
    }
    puts_("进程 ID: "); putU64(::GetCurrentProcessId()); putS("\r\n");

    // 构建指纹：区分「这是哪个版本崩的」，缺了它跨版本排查会彻底失去参照。
    wchar_t self[MAX_PATH];
    if (::GetModuleFileNameW(nullptr, self, MAX_PATH) > 0) {
        puts_("程序路径: "); putsW(self); putS("\r\n");
    }
    puts_("版本: " BD_VERSION "\r\n");

    // 第一段落盘：到这里至少能确定「异常码 + 出错地址」已经写进文件。
    flushReport();

    dumpRegisters(ctx);
    flushReport();

    // 栈溢出时绝对不能回溯：此刻栈指针已在 guard page 边缘，
    // RtlCaptureStackBackTrace 会在一个已经没有余量的栈上再次爆栈。
    if (code == STATUS_STACK_OVERFLOW) {
        puts_("栈已耗尽，跳过调用栈回溯（在越界栈上回溯会二次爆栈）。\r\n");
        puts_("请用同目录下的 .dmp 还原调用栈。\r\n");
    } else {
        dumpStack();
    }
    flushReport();

    // 栈顶原始字节：栈溢出无法回溯时，靠这段判断栈指针是否已经越界。
    if (ctx) {
#if defined(_M_X64) || defined(__x86_64__)
        const unsigned char* sp = reinterpret_cast<const unsigned char*>(ctx->Rsp);
        bool ok = true;
        for (int i = 0; i < 64; ++i) {
            MEMORY_BASIC_INFORMATION mbi{};
            if (::VirtualQuery(sp + i, &mbi, sizeof mbi) == 0 ||
                mbi.State != MEM_COMMIT || (mbi.Protect & PAGE_NOACCESS)) { ok = false; break; }
        }
        if (ok) {
            puts_("\r\n栈顶 64 字节（rsp 起）:\r\n  ");
            for (int i = 0; i < 64; ++i) {
                putHex(sp[i], 2); putS(" ");
                if ((i & 15) == 15 && i != 63) putS("\r\n  ");
            }
            putS("\r\n");
        } else {
            puts_("\r\n栈顶不可读 —— 极可能是栈溢出，rsp 已越过 guard page\r\n");
        }
#else
        (void)ctx;
#endif
    }
    flushReport();

    dumpModules();
    puts_("============================================================\r\n");
    flushReport();

    // 主日志里留一行指针，指向完整报告 —— 刷盘是分段的，这里已经没有全文，
    // 硬拼会把半截内容写进主日志。给路径就够定位了。
    if (haveReport) {
        logf("[CRASH] 完整报告见 crashes 目录（异常码 0x%08lX）", static_cast<unsigned long>(code));
    }

    // minidump：给 WinDbg / dumpchk 用，能拿到完整调用栈与局部变量。
    // 栈溢出时尤其重要，因为上面主动跳过了回溯。
    wchar_t dumpPath[1024];
    if (buildPath(L".dmp", dumpPath, 1024)) writeDump(dumpPath, ep);

    // 提示用户报告在哪。
    if (haveReport) {
        wchar_t msg[1600];
        int k = 0;
        auto app = [&](const wchar_t* s) { for (int i = 0; s[i] && k < 1599; ++i) msg[k++] = s[i]; };
        app(L"程序遇到错误并终止。\r\n\r\n崩溃报告已保存到：\r\n");
        for (int i = 0; g_reportPath[i] && k < 1599; ++i) msg[k++] = g_reportPath[i];
        app(L"\r\n\r\n请把该文件（以及同名的 .dmp，如果有）反馈给开发者。");
        msg[k] = 0;
        ::MessageBoxW(nullptr, msg, L"bilidown 已崩溃", MB_ICONERROR | MB_OK);
    }

    return EXCEPTION_EXECUTE_HANDLER;
}

// ------------------------------------------------------------------ 其它终止路径
void onTerminate() {
    if (::InterlockedCompareExchange(&g_entered, 1, 0) == 0) {
        g_len = 0; g_buf[0] = '\0';
        SYSTEMTIME st{}; ::GetLocalTime(&st);
        char stamp[64];
        int m = std::snprintf(stamp, sizeof stamp, "[%04d-%02d-%02d %02d:%02d:%02d.%03d] ",
                              st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
        putN(stamp, m);
        puts_("FATAL std::terminate（未捕获的 C++ 异常 / 析构期抛异常）\r\n");
        puts_("============================================================\r\n");
        if (buildPath(L".txt", g_reportPath, 1024)) {
            flushReport();
            // terminate 也可能是栈/堆受损导致的，同样留一份 dump。
            wchar_t dp[1024];
            if (buildPath(L".dmp", dp, 1024)) writeDump(dp, nullptr);
        }
        logf("[CRASH] std::terminate");
    }
    ::TerminateProcess(::GetCurrentProcess(), 3);
}

void onPureCall() {
    if (::InterlockedCompareExchange(&g_entered, 1, 0) == 0) {
        g_len = 0; g_buf[0] = '\0';
        SYSTEMTIME st{}; ::GetLocalTime(&st);
        char stamp[64];
        int m = std::snprintf(stamp, sizeof stamp, "[%04d-%02d-%02d %02d:%02d:%02d.%03d] ",
                              st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
        putN(stamp, m);
        puts_("FATAL purecall：调用了纯虚函数（对象在构造/析构期间被使用）\r\n");
        puts_("============================================================\r\n");
        if (buildPath(L".txt", g_reportPath, 1024)) flushReport();
        logf("[CRASH] purecall");
    }
    ::TerminateProcess(::GetCurrentProcess(), 3);
}

void onInvalidParam(const wchar_t*, const wchar_t*, const wchar_t*, unsigned int, uintptr_t) {
    if (::InterlockedCompareExchange(&g_entered, 1, 0) == 0) {
        g_len = 0; g_buf[0] = '\0';
        SYSTEMTIME st{}; ::GetLocalTime(&st);
        char stamp[64];
        int m = std::snprintf(stamp, sizeof stamp, "[%04d-%02d-%02d %02d:%02d:%02d.%03d] ",
                              st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
        putN(stamp, m);
        puts_("FATAL CRT 非法参数（传了无效的指针/长度给 CRT 函数）\r\n");
        puts_("============================================================\r\n");
        if (buildPath(L".txt", g_reportPath, 1024)) flushReport();
        logf("[CRASH] invalid parameter");
    }
}

void onAbort(int) {
    if (::InterlockedCompareExchange(&g_entered, 1, 0) == 0) {
        g_len = 0; g_buf[0] = '\0';
        SYSTEMTIME st{}; ::GetLocalTime(&st);
        char stamp[64];
        int m = std::snprintf(stamp, sizeof stamp, "[%04d-%02d-%02d %02d:%02d:%02d.%03d] ",
                              st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
        putN(stamp, m);
        puts_("FATAL abort() 被调用\r\n");
        puts_("============================================================\r\n");
        if (buildPath(L".txt", g_reportPath, 1024)) flushReport();
        logf("[CRASH] abort()");
    }
}

// ------------------------------------------------------------------ 系统级兜底
// 栈溢出时栈上已经无法执行任何代码，SetUnhandledExceptionFilter 的回调连
// 入口都进不去（实测：日志停在递归前最后一行，之后进程活着但永不写报告）。
// 这种只能交给 Windows 自己：WER LocalDumps 会在进程尸检时写完整 minidump。
// 写 HKCU 不需要管理员权限，且只影响本用户的这一个程序。
void registerLocalDumps() {
    HKEY k = nullptr;
    const wchar_t* sub = L"Software\\Microsoft\\Windows\\Windows Error Reporting\\LocalDumps\\bilidown.exe";
    if (::RegCreateKeyExW(HKEY_CURRENT_USER, sub, 0, nullptr, 0,
                          KEY_SET_VALUE, nullptr, &k, nullptr) != ERROR_SUCCESS) return;

    // dump 目录跟崩溃报告放一起，用户只需要看一个地方。
    wchar_t folder[MAX_PATH];
    DWORD n = ::GetEnvironmentVariableW(L"APPDATA", folder, MAX_PATH);
    if (n > 0 && n < MAX_PATH) {
        wchar_t full[1024];
        int q = 0;
        auto app = [&](const wchar_t* s) { for (int i = 0; s[i] && q < 1023; ++i) full[q++] = s[i]; full[q] = 0; };
        app(folder); app(L"\\bilidown-native\\crashes");
        makeDir(full);
        ::RegSetValueExW(k, L"DumpFolder", 0, REG_EXPAND_SZ,
                         reinterpret_cast<const BYTE*>(full),
                         static_cast<DWORD>((wcslen(full) + 1) * sizeof(wchar_t)));
    }
    const DWORD type = 2;       // MiniDumpWithFullMemory：足够还原调用栈与局部变量
    ::RegSetValueExW(k, L"DumpType", 0, REG_DWORD,
                     reinterpret_cast<const BYTE*>(&type), sizeof type);
    const DWORD count = 10;     // 只留最近 10 份，别把用户磁盘塞满
    ::RegSetValueExW(k, L"DumpCount", 0, REG_DWORD,
                     reinterpret_cast<const BYTE*>(&count), sizeof count);
    ::RegCloseKey(k);
}

} // namespace

std::wstring crashDir() {
    std::wstring out;
    wchar_t base[MAX_PATH];
    DWORD n = ::GetEnvironmentVariableW(L"APPDATA", base, MAX_PATH);
    if (n > 0 && n < MAX_PATH) out = base;
    else out = L".";
    out += L"\\bilidown-native\\crashes";
    makeDir(out.c_str());
    return out;
}

void crashInstall() {
    static LONG done = 0;
    if (::InterlockedCompareExchange(&done, 1, 0) != 0) return;

    // 给当前线程留一点栈余量：真发生栈溢出时，处理器还有地方跑。
    // 必须传真实可写的 ULONG —— 传 nullptr 会被当作地址解引用而立刻触发
    // 0xC0000005（实测，MSDN 所说「可传 NULL 查询」在实际运行时并不成立），
    // 这个函数又恰好在静态初始化器里被调用，一崩就是 main 之前崩。
    ULONG stackGuarantee = 64 * 1024;
    ::SetThreadStackGuarantee(&stackGuarantee);

    registerLocalDumps();

    ::SetUnhandledExceptionFilter(&onFatal);
    std::set_terminate(&onTerminate);
    _set_purecall_handler(&onPureCall);
    _set_invalid_parameter_handler(&onInvalidParam);
    std::signal(SIGABRT, &onAbort);
}

void crashReport(const char* why) {
    // 非致命：走正常日志即可，不要覆盖 g_buf 里可能正在用的崩溃数据。
    logf("[ANOMALY] %s", why ? why : "(null)");
}

} // namespace bd

// 进程启动的最早期就挂上：静态初始化器先于任何业务代码执行。
// 放在独立 TU 里，链接器不会因为「没人引用」把它丢掉。
namespace {
struct CrashInstaller {
    CrashInstaller() { bd::crashInstall(); }
};
CrashInstaller g_crashInstaller;
} // namespace
