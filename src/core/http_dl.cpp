// core/http_dl.cpp — 单文件断点续传下载（aria2 的极简替代，libcurl 版）
//   * 全程流式：绝不把整包读进内存
//   * 断点续传：优先续 <dest>.part；没有 .part 但 dest 已存在时，直接在 dest 尾部续写
//   * 进度：每 200ms 一次 onTick(done, total, speed)，speed 用最近 1 秒滑动窗口
//   * 取消：cancelFlag 置位后 curl 立刻中断，保留 .part
//   * 完整性：total 已知且 done != total → "incomplete"，仍保留 .part
//   * 不请求压缩（Accept-Encoding: identity），否则 Content-Length 和落盘字节数对不上
//
// 设计要点：只发一次请求。状态码和 Content-Range 在头部回调里拿到（curl 保证
// 头先于首个 body 字节），落盘动作推迟到第一次写回调里完成——那时才确切知道
// 是 206 续传还是 200 整包重下，不需要额外的探测请求。
#include "dl/downloader.h"

#include <curl/curl.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <mutex>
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
constexpr int64_t  kTickMs      = 200;         // 进度节流
constexpr int64_t  kWindowMs    = 1000;        // 测速窗口
constexpr long     kConnectMs   = 15000;
constexpr long     kLowSpeedSec = 30;          // 30s 没有任何新数据才算断

// ------------------------------------------------------------------ RAII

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

struct CurlHandle {
    CURL* h = nullptr;
    CurlHandle() : h(::curl_easy_init()) {}
    CurlHandle(const CurlHandle&) = delete;
    CurlHandle& operator=(const CurlHandle&) = delete;
    ~CurlHandle() { if (h) ::curl_easy_cleanup(h); }
    explicit operator bool() const { return h != nullptr; }
};

struct HeaderList {
    curl_slist* l = nullptr;
    HeaderList() = default;
    HeaderList(const HeaderList&) = delete;
    HeaderList& operator=(const HeaderList&) = delete;
    ~HeaderList() { if (l) ::curl_slist_free_all(l); }
    bool add(const std::string& line) {
        curl_slist* n = ::curl_slist_append(l, line.c_str());
        if (!n) return false;
        l = n;
        return true;
    }
    curl_slist* get() const { return l; }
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

std::string errText(DWORD code) {
    const char* m = "unknown error";
    switch (code) {
        case ERROR_INVALID_PARAMETER:   m = "invalid parameter"; break;
        case ERROR_NOT_ENOUGH_MEMORY:   m = "out of memory"; break;
        case ERROR_DISK_FULL:           m = "disk full"; break;
        case ERROR_ACCESS_DENIED:       m = "access denied"; break;
        case ERROR_FILE_NOT_FOUND:      m = "file not found"; break;
        case ERROR_HANDLE_EOF:          m = "unexpected eof"; break;
        default: break;
    }
    return std::string(m) + " (win32 " + std::to_string(static_cast<unsigned long>(code)) + ")";
}

std::string curlErr(CURLcode c) {
    switch (c) {
        case CURLE_OPERATION_TIMEDOUT:       return "timeout";
        case CURLE_COULDNT_RESOLVE_HOST:     return "dns resolve failed";
        case CURLE_COULDNT_CONNECT:          return "cannot connect";
        case CURLE_SSL_CONNECT_ERROR:        return "tls handshake failed";
        case CURLE_PEER_FAILED_VERIFICATION: return "tls/cert failure";
        case CURLE_URL_MALFORMAT:            return "invalid url";
        case CURLE_UNSUPPORTED_PROTOCOL:     return "unrecognized scheme";
        case CURLE_GOT_NOTHING:              return "empty server response";
        case CURLE_RECV_ERROR:               return "connection error";
        case CURLE_PARTIAL_FILE:             return "incomplete body";
        case CURLE_WRITE_ERROR:              return "write body failed";
        case CURLE_ABORTED_BY_CALLBACK:      return "canceled";
        default: break;
    }
    return std::string(::curl_easy_strerror(c)) + " (curl " + std::to_string(static_cast<int>(c)) + ")";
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
        if (i >= n - 1) i = n - 2;   // 全部样本都在窗口外，退化成“最新两条”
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

// ------------------------------------------------------------------ 下载状态机
//
// 生命周期：头部回调（拿状态码 / Content-Range）→ 首个写回调（此刻才打开文件、
// 定位到续传偏移）→ 后续写回调（写盘 + 报进度）→ perform 返回后收尾。

struct DlState {
    // 调用方给的目标路径
    std::wstring partPath;
    std::wstring destPath;
    bool         useDest = false;     // 直接续写在 dest 上（没有 .part 时）
    int64_t      localSize = 0;

    // 运行期
    HANDLE           file = INVALID_HANDLE_VALUE;
    bool             opened = false;
    std::atomic<bool>* cancelFlag = nullptr;
    std::function<void(int64_t, int64_t, int64_t)> onTick;
    int64_t          done = 0;
    int64_t          total = -1;
    int64_t          startOffset = 0;
    SpeedMeter       meter;
    unsigned long long lastTick = 0;
    bool             canceled = false;
    bool             skipBody = false;    // 本地已完整：把 body 丢掉
    bool             dropBody = false;    // 非 2xx：错误页读掉但不落盘
    DWORD            writeErr = 0;
    std::string      fatal;               // 非 0 时放弃本次下载
    std::string      contentRange;
    long long        contentLen = -1;
    int              status = 0;

    void emit(bool force = false) {
        const unsigned long long now = ::GetTickCount64();
        if (!force && now - lastTick < static_cast<unsigned long long>(kTickMs)) return;
        meter.add(now, done);
        lastTick = now;
        if (onTick) onTick(done, total, meter.bps(now));
    }

    // 根据已经看到的响应头，决定续传偏移和目标总长；顺带判断「本地已完整」。
    void decideLayout() {
        if (status == 206) {
            int64_t crStart = 0, crEnd = 0, crTotal = -1;
            if (!contentRange.empty() && parseContentRange(contentRange, crStart, crEnd, crTotal) && crTotal >= 0) {
                total = crTotal;
                startOffset = crStart;
            } else {
                startOffset = localSize;
                if (contentLen > 0) total = startOffset + contentLen;
            }
        } else {
            startOffset = 0;
            if (contentLen > 0) total = contentLen;
        }
        if (total > 0 && startOffset >= total) skipBody = true;
        done = startOffset;
    }

    // 首字节到达前打开文件。失败就把 fatal 填上，写回调返回 0 让 curl 收手。
    bool openFile() {
        if (opened) return true;
        opened = true;
        decideLayout();
        if (!fatal.empty()) return false;

        // 非 2xx / 416 的响应体是错误页，绝不能落到磁盘上：否则下一轮会把那个
        // 错误页的字节数当成续传偏移发出去，得到一个 416 自我复现的死循环
        // （实测踩过：403 页 893 字节被当成分片留在 .part 里）。
        if (status < 200 || status >= 300) {
            dropBody = true;
            return true;
        }

        if (skipBody) return true;

        const std::wstring writePath = useDest ? destPath : partPath;
        file = ::CreateFileW(writePath.c_str(), GENERIC_WRITE | GENERIC_READ, FILE_SHARE_READ, nullptr,
                             OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
        if (file == INVALID_HANDLE_VALUE) {
            fatal = "open file failed: " + errText(::GetLastError());
            return false;
        }

        LARGE_INTEGER li{};
        li.QuadPart = startOffset;
        if (!::SetFilePointerEx(file, li, nullptr, FILE_BEGIN)) {
            fatal = "seek failed: " + errText(::GetLastError());
            return false;
        }
        if (!::SetEndOfFile(file)) {
            fatal = "truncate failed: " + errText(::GetLastError());
            return false;
        }

        if (onTick) onTick(done, total, 0);
        meter.add(::GetTickCount64(), done);
        lastTick = ::GetTickCount64();
        return true;
    }

    void closeFile() {
        if (file != INVALID_HANDLE_VALUE) {
            ::FlushFileBuffers(file);
            ::CloseHandle(file);
            file = INVALID_HANDLE_VALUE;
        }
    }
};

size_t dlHeaderCb(char* buffer, size_t size, size_t nitems, void* userdata) {
    auto* st = static_cast<DlState*>(userdata);
    const size_t n = size * nitems;
    std::string line(buffer, n);
    while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) line.pop_back();
    if (line.empty()) return n;

    if (line.rfind("HTTP/", 0) == 0) {
        const size_t sp = line.find(' ');
        if (sp != std::string::npos) {
            int code = 0;
            for (size_t i = sp + 1; i < line.size() && line[i] >= '0' && line[i] <= '9'; ++i)
                code = code * 10 + (line[i] - '0');
            if (code >= 100) {
                st->status = code;
                st->contentRange.clear();
                st->contentLen = -1;
            }
        }
        return n;
    }

    const size_t c = line.find(':');
    if (c == std::string::npos) return n;
    std::string name = trimAscii(std::string_view(line).substr(0, c));
    std::string value = trimAscii(std::string_view(line).substr(c + 1));
    if (iequals(name, "content-range")) {
        st->contentRange = value;
    } else if (iequals(name, "content-length")) {
        long long v = 0;
        bool ok = !value.empty();
        for (char ch : value) {
            if (ch < '0' || ch > '9') { ok = false; break; }
            v = v * 10 + (ch - '0');
        }
        if (ok) st->contentLen = v;
    }
    return n;
}

size_t dlWriteCb(char* ptr, size_t size, size_t nmemb, void* userdata) {
    auto* st = static_cast<DlState*>(userdata);
    const size_t n = size * nmemb;

    if (st->status >= 300 && st->status < 400) return n;   // 重定向响应体：读掉丢弃
    if (!st->opened) {
        if (!st->openFile()) return 0;   // fatal 已填，curl 会报 write error
    }
    if (st->skipBody) return n;          // 本地已经完整，body 直接丢弃
    if (st->dropBody) return n;          // 错误响应体：读掉但不落盘

    DWORD written = 0;
    if (!::WriteFile(st->file, ptr, static_cast<DWORD>(n), &written, nullptr) || written != n) {
        st->writeErr = ::GetLastError();
        return 0;
    }
    st->done += static_cast<int64_t>(n);
    st->emit();
    return n;
}

int dlXferInfoCb(void* userdata, curl_off_t, curl_off_t, curl_off_t, curl_off_t) {
    auto* st = static_cast<DlState*>(userdata);
    if (st->cancelFlag && st->cancelFlag->load(std::memory_order_relaxed)) {
        st->canceled = true;
        return 1;   // 非 0 → curl 立刻中断，返回 CURLE_ABORTED_BY_CALLBACK
    }
    return 0;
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
    if (url.empty()) return fail(error, "empty url");
    if (destPath.empty()) return fail(error, "empty dest path");

    static std::once_flag g_once;
    std::call_once(g_once, [] { ::curl_global_init(CURL_GLOBAL_DEFAULT); });

    // ---- 选定落盘目标：.part 优先；没有 .part 但 dest 已在，就在 dest 尾巴上续 ----
    DlState st;
    st.partPath = destPath + L".part";
    st.destPath = destPath;
    st.cancelFlag = cancelFlag;
    st.onTick = onTick;
    st.lastTick = ::GetTickCount64();
    {
        FileHandle probe(::CreateFileW(st.partPath.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                       OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
        if (probe.valid()) {
            if (!fileSizeOf(probe.get(), st.localSize)) st.localSize = 0;
        } else {
            FileHandle dprobe(::CreateFileW(st.destPath.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                            nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
            if (dprobe.valid() && fileSizeOf(dprobe.get(), st.localSize) && st.localSize > 0) st.useDest = true;
        }
    }

    CurlHandle curl;
    if (!curl) return fail(error, "curl_easy_init failed");
    CURL* h = curl.h;

    // ---- 请求头 ----
    HeaderList hdrs;
    bool haveUa = false, haveReferer = false, haveRange = false, haveAcceptEnc = false;
    for (const auto& kv : headers) {
        const std::string n = trimAscii(kv.first);
        if (n.empty()) continue;
        if (iequals(n, "accept-encoding")) { haveAcceptEnc = true; continue; }
        if (!hdrs.add(n + ": " + trimAscii(kv.second))) return fail(error, "add header failed: " + kv.first);
        if (iequals(n, "user-agent")) haveUa = true;
        else if (iequals(n, "referer")) haveReferer = true;
        else if (iequals(n, "range")) haveRange = true;
    }
    if (!haveUa) hdrs.add(std::string("User-Agent: ") + kDefaultUA);
    if (!haveReferer) hdrs.add(std::string("Referer: ") + kDefaultReferer);
    if (!haveAcceptEnc) hdrs.add("Accept-Encoding: identity");
    if (st.localSize > 0 && !haveRange)
        hdrs.add("Range: bytes=" + std::to_string(st.localSize) + "-");

    ::curl_easy_setopt(h, CURLOPT_URL, url.c_str());
    ::curl_easy_setopt(h, CURLOPT_HTTPHEADER, hdrs.get());
    ::curl_easy_setopt(h, CURLOPT_HEADERFUNCTION, dlHeaderCb);
    ::curl_easy_setopt(h, CURLOPT_HEADERDATA, &st);
    ::curl_easy_setopt(h, CURLOPT_WRITEFUNCTION, dlWriteCb);
    ::curl_easy_setopt(h, CURLOPT_WRITEDATA, &st);
    ::curl_easy_setopt(h, CURLOPT_XFERINFOFUNCTION, dlXferInfoCb);
    ::curl_easy_setopt(h, CURLOPT_XFERINFODATA, &st);
    ::curl_easy_setopt(h, CURLOPT_NOPROGRESS, 0L);
    ::curl_easy_setopt(h, CURLOPT_NOSIGNAL, 1L);
    ::curl_easy_setopt(h, CURLOPT_CONNECTTIMEOUT_MS, kConnectMs);
    ::curl_easy_setopt(h, CURLOPT_LOW_SPEED_LIMIT, 1L);
    ::curl_easy_setopt(h, CURLOPT_LOW_SPEED_TIME, kLowSpeedSec);
    ::curl_easy_setopt(h, CURLOPT_FOLLOWLOCATION, 1L);
    ::curl_easy_setopt(h, CURLOPT_MAXREDIRS, 8L);
    ::curl_easy_setopt(h, CURLOPT_SSL_VERIFYPEER, 0L);
    ::curl_easy_setopt(h, CURLOPT_SSL_VERIFYHOST, 0L);
#ifdef CURLSSLOPT_NO_REVOKE
    ::curl_easy_setopt(h, CURLOPT_SSL_OPTIONS, (long)CURLSSLOPT_NO_REVOKE);
#endif
    ::curl_easy_setopt(h, CURLOPT_PROXY, "");
    ::curl_easy_setopt(h, CURLOPT_NOPROXY, "*");
    ::curl_easy_setopt(h, CURLOPT_BUFFERSIZE, 256L * 1024L);

    const unsigned long long t0 = ::GetTickCount64();
    const CURLcode rc = ::curl_easy_perform(h);
    st.closeFile();

    // 头部阶段就判死的（空 body 的 200/206 也可能走到这里）
    if (!st.fatal.empty()) return fail(error, st.fatal);

    if (st.canceled || rc == CURLE_ABORTED_BY_CALLBACK) {
        if (onTick) onTick(st.done, st.total, 0);
        return fail(error, "canceled");
    }
    if (st.writeErr) return fail(error, "write failed: " + errText(st.writeErr));
    // 非 2xx 一律按状态码定性：dropBody 分支读完了 body，rc 会是 CURLE_OK，
    // 但它既不完整也不可续传，不能当成功返回。
    if (!st.opened) {
        st.decideLayout();
        if (st.status == 416) return fail(error, "range not satisfiable (local file may be complete or stale)");
        if (st.status < 200 || st.status >= 300) return fail(error, "http status " + std::to_string(st.status));
    }
    if (st.dropBody) {
        if (st.status == 416) return fail(error, "range not satisfiable (local file may be complete or stale)");
        return fail(error, "http status " + std::to_string(st.status));
    }
    if (rc != CURLE_OK) return fail(error, "read body failed: " + curlErr(rc));
    if (st.status == 416) return fail(error, "range not satisfiable (local file may be complete or stale)");
    if (st.status >= 400) return fail(error, "http status " + std::to_string(st.status));

    // ---- 本地已完整：直接 part -> dest ----
    if (st.skipBody) {
        if (onTick) onTick(st.total, st.total, 0);
        if (!st.useDest) {
            if (!::MoveFileExW(st.partPath.c_str(), st.destPath.c_str(),
                               MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
                return fail(error, "rename failed: " + errText(::GetLastError()));
        }
        return true;
    }

    const unsigned long long elapsed = ::GetTickCount64() - t0;
    if (onTick)
        onTick(st.done, st.total,
               elapsed > 0 ? (st.done - st.startOffset) * 1000 / static_cast<int64_t>(elapsed) : 0);

    if (st.total > 0 && st.done != st.total)
        return fail(error, "incomplete: got " + std::to_string(st.done) + " / " + std::to_string(st.total));

    // ---- part -> dest ----
    if (!st.useDest) {
        if (!::MoveFileExW(st.partPath.c_str(), st.destPath.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
            return fail(error, "rename failed: " + errText(::GetLastError()));
    }
    return true;
}

} // namespace bd
