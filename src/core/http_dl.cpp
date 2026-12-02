// core/http_dl.cpp — 单文件断点续传下载（aria2 的极简替代）
//   * 全程流式：256KB 一块，绝不把整包读进内存
//   * 断点续传：优先续 <dest>.part；没有 .part 但 dest 已存在时，直接在 dest 尾部续写
//   * 进度：每 200ms 一次 onTick(done, total, speed)，speed 用最近 1 秒滑动窗口
//   * 取消：cancelFlag 置位后立刻停，保留 .part
//   * 完整性：total 已知且 done != total → "incomplete"，仍保留 .part
//   * 不请求压缩（Accept-Encoding 不发），否则 Content-Length 和落盘字节数对不上
#include "dl/downloader.h"

#include <winhttp.h>

#include <array>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace bd {
namespace {

constexpr const char* kDefaultUA =
    "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) "
    "Chrome/120.0.0.0 Safari/537.36";
constexpr const char* kDefaultReferer = "https://www.bilibili.com";
constexpr int     kChunkBytes = 256 * 1024;   // 读块
constexpr int64_t kTickMs     = 200;          // 进度节流
constexpr int64_t kWindowMs   = 1000;         // 测速窗口

// ------------------------------------------------------------------ RAII

struct Handle {
    HINTERNET h = nullptr;
    Handle() = default;
    explicit Handle(HINTERNET x) : h(x) {}
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    ~Handle() { reset(); }
    HINTERNET get() const { return h; }
    explicit operator bool() const { return h != nullptr; }
    void reset(HINTERNET x = nullptr) {
        if (h && h != x) ::WinHttpCloseHandle(h);
        h = x;
    }
};

struct FileHandle {
    HANDLE h = INVALID_HANDLE_VALUE;
    FileHandle() = default;
    explicit FileHandle(HANDLE x) : h(x) {}
    FileHandle(const FileHandle&) = delete;
    FileHandle& operator=(const FileHandle&) = delete;
    ~FileHandle() { close(); }
    bool valid() const { return h != INVALID_HANDLE_VALUE && h != nullptr; }
    HANDLE get() const { return h; }
    void close() {
        if (h != INVALID_HANDLE_VALUE && h != nullptr) {
            ::CloseHandle(h);
            h = INVALID_HANDLE_VALUE;
        }
    }
};

// ------------------------------------------------------------------ 文本工具

inline char lowerCh(char c) { return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c; }
inline bool isSpaceCh(char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; }

bool iequals(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i)
        if (lowerCh(a[i]) != lowerCh(b[i])) return false;
    return true;
}

std::string trimAscii(std::string_view s) {
    size_t b = 0, e = s.size();
    while (b < e && isSpaceCh(s[b])) ++b;
    while (e > b && isSpaceCh(s[e - 1])) --e;
    return std::string(s.substr(b, e - b));
}

std::wstring utf8ToWide(std::string_view s) {
    if (s.empty()) return std::wstring();
    int n = ::MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return std::wstring();
    std::wstring w(static_cast<size_t>(n), L'\0');
    ::MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}

std::string wideToUtf8(std::wstring_view w) {
    if (w.empty()) return std::string();
    int n = ::WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return std::string();
    std::string s(static_cast<size_t>(n), '\0');
    ::WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), s.data(), n, nullptr, nullptr);
    return s;
}

std::string errText(DWORD code) {
    const char* m = "unknown error";
    switch (code) {
        case ERROR_WINHTTP_TIMEOUT:                 m = "timeout"; break;
        case ERROR_WINHTTP_NAME_NOT_RESOLVED:       m = "dns resolve failed"; break;
        case ERROR_WINHTTP_CANNOT_CONNECT:          m = "cannot connect"; break;
        case ERROR_WINHTTP_CONNECTION_ERROR:        m = "connection error"; break;
        case ERROR_WINHTTP_INVALID_URL:             m = "invalid url"; break;
        case ERROR_WINHTTP_UNRECOGNIZED_SCHEME:     m = "unrecognized scheme"; break;
        case ERROR_WINHTTP_SECURE_FAILURE:          m = "tls/cert failure"; break;
        case ERROR_WINHTTP_INVALID_SERVER_RESPONSE: m = "invalid server response"; break;
        case ERROR_WINHTTP_OPERATION_CANCELLED:     m = "operation cancelled"; break;
        case ERROR_INVALID_PARAMETER:               m = "invalid parameter"; break;
        default: break;
    }
    return std::string(m) + " (winhttp " + std::to_string(static_cast<unsigned long>(code)) + ")";
}

// ------------------------------------------------------------------ 极简 URL 拆分
// 下载链接都来自 B站 API（已是 ASCII percent-encoded），这里只需要 scheme/host/port/path，
// 不做再编码，免得把 %2F 变成 %252F。

struct DlUrl {
    bool          valid = false;
    bool          secure = true;
    std::uint16_t port = 0;
    std::string   host;
    std::string   path;
};

bool parseDlUrl(std::string_view raw, DlUrl& u) {
    std::string s = trimAscii(raw);
    const size_t hash = s.find('#');
    if (hash != std::string::npos) s.resize(hash);

    std::string_view v(s);
    std::string scheme;
    const size_t sp = v.find("://");
    if (sp != std::string_view::npos) {
        scheme.reserve(sp);
        for (size_t i = 0; i < sp; ++i) scheme.push_back(lowerCh(v[i]));
        v = v.substr(sp + 3);
    } else {
        scheme = "https";
    }
    if (scheme != "http" && scheme != "https") return false;
    u.secure = (scheme == "https");
    u.port = u.secure ? 443 : 80;

    const size_t slash = v.find('/');
    std::string_view auth = (slash == std::string_view::npos) ? v : v.substr(0, slash);
    std::string_view rest = (slash == std::string_view::npos) ? std::string_view("/") : v.substr(slash);

    const size_t at = auth.rfind('@');
    if (at != std::string_view::npos) auth = auth.substr(at + 1);
    if (auth.empty()) return false;

    if (auth.front() == '[') {
        const size_t rb = auth.find(']');
        if (rb == std::string_view::npos) return false;
        u.host.assign(auth.substr(1, rb - 1));
        if (rb + 1 < auth.size() && auth[rb + 1] == ':') {
            std::string_view p = auth.substr(rb + 2);
            if (p.empty() || p.size() > 5) return false;
            unsigned val = 0;
            for (char c : p) {
                if (c < '0' || c > '9') return false;
                val = val * 10 + static_cast<unsigned>(c - '0');
            }
            if (val == 0 || val > 65535) return false;
            u.port = static_cast<std::uint16_t>(val);
        }
    } else {
        const size_t colon = auth.find(':');
        if (colon != std::string_view::npos) {
            u.host.assign(auth.substr(0, colon));
            std::string_view p = auth.substr(colon + 1);
            if (p.empty() || p.size() > 5) return false;
            unsigned val = 0;
            for (char c : p) {
                if (c < '0' || c > '9') return false;
                val = val * 10 + static_cast<unsigned>(c - '0');
            }
            if (val == 0 || val > 65535) return false;
            u.port = static_cast<std::uint16_t>(val);
        } else {
            u.host.assign(auth);
        }
    }
    if (u.host.empty()) return false;
    u.path = rest.empty() ? std::string("/") : std::string(rest);
    u.valid = true;
    return true;
}

// ------------------------------------------------------------------ 测速

struct Sample {
    unsigned long long t = 0;
    long long          bytes = 0;
};

struct SpeedMeter {
    std::array<Sample, 8> ring{};
    int n = 0;

    void add(unsigned long long t, long long bytes) {
        if (n == static_cast<int>(ring.size())) {
            for (int i = 1; i < n; ++i) ring[static_cast<size_t>(i - 1)] = ring[static_cast<size_t>(i)];
            --n;
        }
        ring[static_cast<size_t>(n++)] = Sample{ t, bytes };
    }

    long long bps(unsigned long long now) const {
        if (n < 2) return 0;
        int i = n - 1;
        while (i > 0 && now - ring[static_cast<size_t>(i - 1)].t <= static_cast<unsigned long long>(kWindowMs)) --i;
        if (i >= n - 1) {
            // 全部样本都在窗口外，退化成“最新两条”
            i = n - 2;
        }
        const Sample& a = ring[static_cast<size_t>(i)];
        const Sample& b = ring[static_cast<size_t>(n - 1)];
        if (b.t <= a.t) return 0;
        const long long db = b.bytes - a.bytes;
        if (db <= 0) return 0;
        return db * 1000 / static_cast<long long>(b.t - a.t);
    }
};

// ------------------------------------------------------------------ 小工具

bool fileSizeOf(HANDLE h, int64_t& out) {
    LARGE_INTEGER li{};
    if (!::GetFileSizeEx(h, &li)) return false;
    out = static_cast<int64_t>(li.QuadPart);
    return true;
}

bool queryHeaderDword(HINTERNET req, DWORD info, DWORD& out) {
    DWORD sz = sizeof(out);
    out = 0;
    return ::WinHttpQueryHeaders(req, info | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX,
                                 &out, &sz, WINHTTP_NO_HEADER_INDEX) != FALSE;
}

std::string queryHeaderString(HINTERNET req, DWORD info) {
    DWORD bytes = 0;
    ::WinHttpQueryHeaders(req, info, WINHTTP_HEADER_NAME_BY_INDEX, WINHTTP_NO_OUTPUT_BUFFER, &bytes,
                          WINHTTP_NO_HEADER_INDEX);
    if (bytes == 0) return std::string();
    std::wstring buf(static_cast<size_t>(bytes) / sizeof(wchar_t) + 2, L'\0');
    DWORD got = static_cast<DWORD>(buf.size() * sizeof(wchar_t));
    if (!::WinHttpQueryHeaders(req, info, WINHTTP_HEADER_NAME_BY_INDEX, buf.data(), &got, WINHTTP_NO_HEADER_INDEX))
        return std::string();
    buf.resize(static_cast<size_t>(got) / sizeof(wchar_t));
    return wideToUtf8(buf);
}

// "bytes 100-999/1000" 或 "bytes 0-99/*"
bool parseContentRange(std::string_view v, int64_t& start, int64_t& end, int64_t& total) {
    const size_t sp = v.find(' ');
    if (sp == std::string_view::npos) return false;
    std::string_view body = v.substr(sp + 1);
    const size_t dash = body.find('-');
    const size_t slash = body.find('/');
    if (dash == std::string_view::npos || slash == std::string_view::npos || dash > slash) return false;

    auto toI64 = [](std::string_view s, int64_t& out) -> bool {
        if (s.empty()) return false;
        int64_t v = 0;
        for (char c : s) {
            if (c < '0' || c > '9') return false;
            v = v * 10 + (c - '0');
        }
        out = v;
        return true;
    };
    if (!toI64(trimAscii(body.substr(0, dash)), start)) return false;
    if (!toI64(trimAscii(body.substr(dash + 1, slash - dash - 1)), end)) return false;
    if (!toI64(trimAscii(body.substr(slash + 1)), total)) total = -1;
    return true;
}

bool fail(std::string* error, std::string msg) {
    if (error) *error = std::move(msg);
    return false;
}

} // namespace

// ------------------------------------------------------------------ 主函数

bool httpDownloadToFile(const std::string& url,
                        const std::wstring& destPath,
                        const std::vector<std::pair<std::string, std::string>>& headers,
                        std::atomic<bool>* cancelFlag,
                        std::function<void(int64_t done, int64_t total, int64_t speed)> onTick,
                        std::string* error) {
    if (error) error->clear();
    if (cancelFlag && cancelFlag->load()) return fail(error, "canceled");

    DlUrl u;
    if (!parseDlUrl(url, u)) return fail(error, "invalid url: " + url);
    if (destPath.empty()) return fail(error, "empty dest path");

    const std::wstring partPath = destPath + L".part";

    // ---- 选定落盘目标：.part 优先；没有 .part 但 dest 已在，就在 dest 尾巴上续 ----
    bool    useDest = false;
    int64_t localSize = 0;
    {
        FileHandle probe(::CreateFileW(partPath.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                       OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
        if (probe.valid()) {
            if (!fileSizeOf(probe.get(), localSize)) localSize = 0;
        } else {
            FileHandle dprobe(::CreateFileW(destPath.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                            nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
            if (dprobe.valid() && fileSizeOf(dprobe.get(), localSize) && localSize > 0) useDest = true;
        }
    }

    const std::wstring writePath = useDest ? destPath : partPath;

    // ---- 会话 ----
    const std::wstring ua = utf8ToWide(kDefaultUA);
    Handle session(::WinHttpOpen(ua.c_str(), WINHTTP_ACCESS_TYPE_NO_PROXY, WINHTTP_NO_PROXY_NAME,
                                 WINHTTP_NO_PROXY_BYPASS, 0));
    if (!session) return fail(error, "WinHttpOpen failed: " + errText(::GetLastError()));
    ::WinHttpSetTimeouts(session.get(), 15000, 15000, 20000, 30000);

    const std::wstring hostW = utf8ToWide(u.host);
    const std::wstring pathW = utf8ToWide(u.path);

    Handle conn(::WinHttpConnect(session.get(), hostW.c_str(), u.port, 0));
    if (!conn) return fail(error, "connect failed: " + errText(::GetLastError()));

    Handle request(::WinHttpOpenRequest(conn.get(), L"GET", pathW.c_str(), nullptr, WINHTTP_NO_REFERER,
                                        WINHTTP_DEFAULT_ACCEPT_TYPES, u.secure ? WINHTTP_FLAG_SECURE : 0));
    if (!request) return fail(error, "WinHttpOpenRequest failed: " + errText(::GetLastError()));

    {
        DWORD flags = SECURITY_FLAG_IGNORE_UNKNOWN_CA | SECURITY_FLAG_IGNORE_CERT_DATE_INVALID |
                      SECURITY_FLAG_IGNORE_CERT_CN_INVALID | SECURITY_FLAG_IGNORE_CERT_WRONG_USAGE;
        if (!::WinHttpSetOption(request.get(), WINHTTP_OPTION_SECURITY_FLAGS, &flags, sizeof(flags)))
            ::WinHttpSetOption(session.get(), WINHTTP_OPTION_SECURITY_FLAGS, &flags, sizeof(flags));
    }

    // ---- 请求头（先发默认，Range 放最后） ----
    auto addHeader = [&](std::string_view name, std::string_view value) -> bool {
        std::wstring line = utf8ToWide(trimAscii(name)) + L": " + utf8ToWide(trimAscii(value));
        return ::WinHttpAddRequestHeaders(request.get(), line.c_str(), static_cast<DWORD>(line.size()),
                                          WINHTTP_ADDREQ_FLAG_ADD) != FALSE;
    };

    bool haveUa = false;
    bool haveReferer = false;
    bool haveRange = false;
    for (const auto& kv : headers) {
        if (!addHeader(kv.first, kv.second)) return fail(error, "add header failed: " + kv.first);
        if (iequals(kv.first, "user-agent")) haveUa = true;
        else if (iequals(kv.first, "referer")) haveReferer = true;
        else if (iequals(kv.first, "range")) haveRange = true;
    }
    if (!haveUa) addHeader("User-Agent", kDefaultUA);
    if (!haveReferer) addHeader("Referer", kDefaultReferer);

    if (localSize > 0 && !haveRange)
        addHeader("Range", "bytes=" + std::to_string(localSize) + "-");

    void* bodyPtr = static_cast<void*>(nullptr);
    if (!::WinHttpSendRequest(request.get(), WINHTTP_NO_ADDITIONAL_HEADERS, 0, bodyPtr, 0, 0, 0))
        return fail(error, "send failed: " + errText(::GetLastError()));
    if (!::WinHttpReceiveResponse(request.get(), nullptr))
        return fail(error, "receive failed: " + errText(::GetLastError()));

    DWORD status = 0;
    if (!queryHeaderDword(request.get(), WINHTTP_QUERY_STATUS_CODE, status))
        return fail(error, "query status failed: " + errText(::GetLastError()));

    if (status == 416) return fail(error, "range not satisfiable (local file may be complete or stale)");
    if (status < 200 || status >= 300) return fail(error, "http status " + std::to_string(status));

    // ---- 判断续传还是重下 ----
    int64_t total = -1;
    DWORD   clen = 0;
    const bool hasClen = queryHeaderDword(request.get(), WINHTTP_QUERY_CONTENT_LENGTH, clen);

    int64_t startOffset = 0;
    if (status == 206) {
        int64_t crStart = 0, crEnd = 0, crTotal = -1;
        const std::string cr = queryHeaderString(request.get(), WINHTTP_QUERY_CONTENT_RANGE);
        if (!cr.empty() && parseContentRange(cr, crStart, crEnd, crTotal) && crTotal >= 0) {
            total = crTotal;
            startOffset = crStart;
        } else {
            startOffset = localSize;
            if (hasClen) total = startOffset + static_cast<int64_t>(clen);
        }
    } else { // 200：服务器不认 Range，整包重下
        startOffset = 0;
        if (hasClen) total = static_cast<int64_t>(clen);
    }

    if (total > 0 && startOffset >= total) {
        // 本地已经是完整的（.part 或 dest 本身），不需要再拉
        if (onTick) onTick(total, total, 0);
        if (!useDest) {
            if (!::MoveFileExW(partPath.c_str(), destPath.c_str(),
                               MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
                return fail(error, "rename failed: " + errText(::GetLastError()));
        }
        return true;
    }

    // ---- 打开文件 ----
    FileHandle out(::CreateFileW(writePath.c_str(), GENERIC_WRITE | GENERIC_READ, FILE_SHARE_READ, nullptr,
                                 OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr));
    if (!out.valid())
        return fail(error, "open file failed: " + errText(::GetLastError()));

    LARGE_INTEGER li{};
    li.QuadPart = startOffset;
    if (!::SetFilePointerEx(out.get(), li, nullptr, FILE_BEGIN))
        return fail(error, "seek failed: " + errText(::GetLastError()));
    if (!::SetEndOfFile(out.get()))
        return fail(error, "truncate failed: " + errText(::GetLastError()));

    int64_t done = startOffset;
    if (onTick) onTick(done, total, 0);

    // ---- 流式读取 ----
    SpeedMeter meter;
    meter.add(::GetTickCount64(), done);
    unsigned long long lastTick = ::GetTickCount64();
    const unsigned long long t0 = lastTick;

    std::vector<char> buf(static_cast<size_t>(kChunkBytes));
    bool canceled = false;
    bool ioError = false;

    for (;;) {
        if (cancelFlag && cancelFlag->load()) { canceled = true; break; }

        DWORD got = 0;
        if (!::WinHttpReadData(request.get(), buf.data(), static_cast<DWORD>(buf.size()), &got)) {
            if (cancelFlag && cancelFlag->load()) { canceled = true; break; }
            ioError = true;
            break;
        }
        if (got == 0) break;

        DWORD written = 0;
        if (!::WriteFile(out.get(), buf.data(), got, &written, nullptr) || written != got) {
            return fail(error, "write failed: " + errText(::GetLastError()));
        }
        done += got;

        const unsigned long long now = ::GetTickCount64();
        if (now - lastTick >= static_cast<unsigned long long>(kTickMs)) {
            meter.add(now, done);
            if (onTick) onTick(done, total, meter.bps(now));
            lastTick = now;
        }
    }

    // 收尾：flush + 关句柄（MoveFileExW 前必须关）
    ::FlushFileBuffers(out.get());
    out.close();

    if (canceled) {
        if (onTick) onTick(done, total, 0);
        return fail(error, "canceled");
    }
    if (ioError) {
        return fail(error, "read body failed: " + errText(::GetLastError()));
    }

    const unsigned long long elapsed = ::GetTickCount64() - t0;
    if (onTick) onTick(done, total, elapsed > 0 ? (done - startOffset) * 1000 / static_cast<int64_t>(elapsed) : 0);

    if (total > 0 && done != total)
        return fail(error, "incomplete: got " + std::to_string(done) + " / " + std::to_string(total));

    // ---- part -> dest ----
    if (!useDest) {
        if (!::MoveFileExW(partPath.c_str(), destPath.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
            return fail(error, "rename failed: " + errText(::GetLastError()));
    }
    return true;
}

} // namespace bd
