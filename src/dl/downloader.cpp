// dl/downloader.cpp —— 线程池下载器（替代原版 aria2c）
//
// 结构：
//   Downloader::Impl
//     - tasks       任务表（shared_ptr<DownloadTask>，工作线程持一份拷贝，removeFinished 不会悬空）
//     - cancel      每个任务一个 std::atomic<bool>（DownloadTask 结构体里没有该字段，头文件不可改）
//     - mu / cv     调度锁 + 工作线程唤醒
//     - workers     工作线程集合，数量跟随 maxConcurrent 动态收回/补充
//
// 单任务流程：
//   Queued -> Running -> (Merging) -> Done
//   任一步失败 -> Failed（error 写明原因）；cancel -> Canceled
//
// 单文件多连接：multiPartDownload()，Range 分片写 destPath + ".part<i>"，全部完成后按序拼接。
#include "dl/downloader.h"
#include "core/log.h"

#include "dl/ffmpeg.h"
#include "dl/mp4remux.h"
#include "dl/mfaudio.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

#include <curl/curl.h>

namespace bd {
namespace {

using CancelFlag = std::atomic<bool>;

// ---------------------------------------------------------------- 小工具

int64_t nowMs() {
    using namespace std::chrono;
    return (int64_t)duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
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

std::string trimAscii(std::string_view s) {
    size_t b = 0, e = s.size();
    while (b < e && (s[b] == ' ' || s[b] == '\t' || s[b] == '\r' || s[b] == '\n')) ++b;
    while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t' || s[e - 1] == '\r' || s[e - 1] == '\n')) --e;
    return std::string(s.substr(b, e - b));
}

std::string lowerAscii(std::string_view s) {
    std::string o(s);
    for (auto& c : o)
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
    return o;
}

// 从 URL 的 path 段推断扩展名，取不到用 dflt。忽略 query/fragment。
std::wstring extFromUrl(const std::string& url, const wchar_t* dflt = L".m4s") {
    size_t q = url.find_first_of("?#");
    std::string_view path(url.data(), q == std::string::npos ? url.size() : q);
    size_t slash = path.find_last_of('/');
    std::string_view name = (slash == std::string_view::npos) ? path : path.substr(slash + 1);
    size_t dot = name.find_last_of('.');
    if (dot == std::string_view::npos || dot + 1 >= name.size()) return dflt;
    std::string_view ext = name.substr(dot);
    if (ext.size() > 6) return dflt;
    for (char c : ext) {
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.'))
            return dflt;
    }
    return u82w(std::string(ext));
}

std::wstring joinPathW(const std::wstring& dir, const std::wstring& rel) {
    if (dir.empty()) return rel;
    wchar_t last = dir.back();
    if (last == L'\\' || last == L'/') return dir + rel;
    return dir + L"\\" + rel;
}

bool ensureFolder(const std::wstring& dir) {
    if (dir.empty()) return false;
    DWORD a = GetFileAttributesW(dir.c_str());
    if (a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY)) return true;
    std::wstring cur;
    cur.reserve(dir.size());
    for (size_t i = 0; i < dir.size(); ++i) {
        wchar_t c = dir[i];
        cur.push_back(c);
        bool sep = (c == L'\\' || c == L'/');
        if (!sep && i + 1 != dir.size()) continue;
        std::wstring p = cur;
        while (!p.empty() && (p.back() == L'\\' || p.back() == L'/')) p.pop_back();
        if (p.empty() || (p.size() == 2 && p[1] == L':')) continue;
        if (!CreateDirectoryW(p.c_str(), nullptr)) {
            DWORD e = GetLastError();
            if (e != ERROR_ALREADY_EXISTS) {
                logf("ensureFolder: CreateDirectory(%s) failed err=%lu", w2u8(p).c_str(), e);
            }
        }
    }
    a = GetFileAttributesW(dir.c_str());
    bool ok = a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY) != 0;
    if (!ok) logf("ensureFolder: final check failed for %s", w2u8(dir).c_str());
    return ok;
}

int64_t fileSize(const std::wstring& p) {
    WIN32_FILE_ATTRIBUTE_DATA d{};
    if (!GetFileAttributesExW(p.c_str(), GetFileExInfoStandard, &d)) return 0;
    return ((int64_t)d.nFileSizeHigh << 32) | (int64_t)d.nFileSizeLow;
}

// ---------------------------------------------------------------- URL

struct ParsedUrl {
    bool https = false;
    std::wstring host;
    std::wstring path;  // 含 query
    uint16_t port = 0;
};

bool parseUrl(const std::string& url, ParsedUrl& out) {
    std::string_view s(url);
    size_t pos = s.find("://");
    if (pos == std::string_view::npos) return false;
    std::string_view scheme = s.substr(0, pos);
    out.https = (lowerAscii(scheme) == "https");
    std::string_view rest = s.substr(pos + 3);

    size_t slash = rest.find_first_of("/?#");
    std::string_view auth = (slash == std::string_view::npos) ? rest : rest.substr(0, slash);
    std::string_view tail = (slash == std::string_view::npos) ? std::string_view() : rest.substr(slash);

    size_t at = auth.find('@');
    if (at != std::string_view::npos) auth = auth.substr(at + 1);

    std::string_view hostPart = auth;
    std::string_view portPart;
    if (!auth.empty() && auth[0] == '[') {
        size_t rb = auth.find(']');
        if (rb != std::string_view::npos) {
            hostPart = auth.substr(0, rb + 1);
            if (rb + 1 < auth.size() && auth[rb + 1] == ':') portPart = auth.substr(rb + 2);
        }
    } else {
        size_t colon = auth.find_last_of(':');
        if (colon != std::string_view::npos) {
            hostPart = auth.substr(0, colon);
            portPart = auth.substr(colon + 1);
        }
    }
    out.host = u82w(std::string(hostPart));
    if (!portPart.empty()) out.port = (uint16_t)atoi(std::string(portPart).c_str());
    if (out.port == 0) out.port = out.https ? 443 : 80;
    if (out.host.empty()) return false;

    if (tail.empty()) {
        out.path = L"/";
    } else if (tail[0] == '/') {
        out.path = u82w(std::string(tail));
    } else {
        out.path = L"/" + u82w(std::string(tail));
    }
    return true;
}

bool isHttpUrl(const std::string& url) {
    ParsedUrl u;
    return parseUrl(url, u);
}

constexpr int kMaxRedirects = 8;

// 解析重定向 Location（相对路径也支持），与 core/http.cpp 的 resolveUrl 同一口径。
std::string resolveRedirect(const std::string& baseUrl, const std::string& locRaw) {
    const std::string loc = trimAscii(locRaw);
    if (loc.empty()) return std::string();
    if (loc.rfind("http://", 0) == 0 || loc.rfind("https://", 0) == 0) return loc;
    ParsedUrl u;
    if (!parseUrl(baseUrl, u)) return std::string();
    const std::string scheme = u.https ? "https" : "http";
    std::string authority = w2u8(u.host);
    const uint16_t defPort = u.https ? 443 : 80;
    if (u.port != 0 && u.port != defPort) authority += ":" + std::to_string((unsigned)u.port);
    if (loc.rfind("//", 0) == 0) return scheme + ":" + loc;
    if (loc[0] == '/') return scheme + "://" + authority + loc;

    std::string path = w2u8(u.path);
    const size_t q = path.find_first_of("?#");
    if (q != std::string::npos) path.resize(q);
    const size_t sl = path.rfind('/');
    const std::string dir = (sl == std::string::npos) ? std::string("/") : path.substr(0, sl + 1);
    return scheme + "://" + authority + dir + loc;
}

// ---------------------------------------------------------------- curl 流式连接
//
// 老实现用 WinHTTP 的「请求句柄 + WinHttpReadData 拉取」模型；libcurl 是推送式的
// （数据通过 write 回调送进来）。这里用 curl_multi 把它包成同一个拉取接口：
//   open()      → 建立连接、发请求，一直推进到响应头到齐（状态码可读）
//   readSome()  → 从缓冲里取一块；缓冲空了就 unpause + 继续推进，直到有新数据或 EOF
// 缓冲到上限时 write 回调返回 CURL_WRITEFUNC_PAUSE 让传输自己停下，所以整个下载
// 过程只占固定的一点内存，不会把分片读进堆里。
struct HttpConn {
    CURL*    easy  = nullptr;
    CURLM*   multi = nullptr;
    CURL*    added = nullptr;
    curl_slist* hdrs = nullptr;

    std::string buf;          // 已收到、还没被 readSome 取走的字节
    size_t      pos = 0;
    bool        headerDone = false;
    bool        eof = false;
    bool        failed = false;
    bool        paused = false;
    std::string error;
    int         status = 0;
    CURLcode    result = CURLE_OK;

    std::vector<std::pair<std::string, std::string>> respHeaders;
    std::atomic<bool>* cancelFlag = nullptr;

    HttpConn() = default;
    HttpConn(const HttpConn&) = delete;
    HttpConn& operator=(const HttpConn&) = delete;
    ~HttpConn() { close(); }

    void close() {
        if (multi && added) curl_multi_remove_handle(multi, added);
        added = nullptr;
        if (multi) { curl_multi_cleanup(multi); multi = nullptr; }
        if (easy)  { curl_easy_cleanup(easy); easy = nullptr; }
        if (hdrs)  { curl_slist_free_all(hdrs); hdrs = nullptr; }
    }

    size_t pending() const { return buf.size() - pos; }

    static size_t writeCb(char* ptr, size_t size, size_t nmemb, void* ud) {
        auto* c = static_cast<HttpConn*>(ud);
        const size_t n = size * nmemb;
        constexpr size_t kCap = 1024 * 1024;   // 1MB 上限，到顶就暂停传输
        if (c->pending() + n > kCap) {
            c->paused = true;
            return CURL_WRITEFUNC_PAUSE;
        }
        if (c->pos > 0 && c->pos >= c->buf.size() / 2) {   // 顺手回收已消费的前缀
            c->buf.erase(0, c->pos);
            c->pos = 0;
        }
        c->buf.append(ptr, n);
        return n;
    }

    static size_t headerCb(char* ptr, size_t size, size_t nmemb, void* ud) {
        auto* c = static_cast<HttpConn*>(ud);
        const size_t n = size * nmemb;
        std::string line(ptr, n);
        while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) line.pop_back();
        if (line.empty()) return n;

        if (line.rfind("HTTP/", 0) == 0) {
            size_t sp = line.find(' ');
            if (sp != std::string::npos) {
                int code = 0;
                for (size_t i = sp + 1; i < line.size() && line[i] >= '0' && line[i] <= '9'; ++i)
                    code = code * 10 + (line[i] - '0');
                if (code >= 100) {
                    c->status = code;
                    c->headerDone = true;
                    // 每段响应（含 3xx）从头解析头：旧字段不能残留到跳转后的目标响应
                    c->respHeaders.clear();
                }
            }
            return n;
        }
        size_t col = line.find(':');
        if (col == std::string::npos) return n;
        std::string name = lowerAscii(trimAscii(std::string_view(line).substr(0, col)));
        std::string value = trimAscii(std::string_view(line).substr(col + 1));
        if (!name.empty() && name[0] != ':') c->respHeaders.emplace_back(std::move(name), std::move(value));
        return n;
    }

    // 推进 multi；stopOnBody 为真时一直跑到缓冲里有数据（或 EOF）。
    void pump(bool stopOnBody) {
        if (failed || eof) return;
        for (;;) {
            // 两种退出条件不能混：open() 只等响应头，readSome() 要等到真有 body
            // 字节。早先这里多了一行「stopOnBody 且 headerDone 就返回」，结果
            // 头一解析完就当成了结束 —— 分片只拿到第一批 16KB，另一半凭空消失。
            if (stopOnBody ? pending() > 0 : (headerDone || eof || failed)) return;

            int running = 0;
            curl_multi_perform(multi, &running);

            int q = 0;
            while (CURLMsg* m = curl_multi_info_read(multi, &q)) {
                if (m->msg == CURLMSG_DONE) {
                    result = m->data.result;
                    eof = true;
                    // PARTIAL_FILE 只是「比预期少」，交给调用方按 expect 判定
                    if (result != CURLE_OK && result != CURLE_PARTIAL_FILE) {
                        failed = true;
                        error = curlResultText(result);
                    }
                }
            }
            if (eof || failed) return;
            if (running == 0) { eof = true; return; }
            if (!stopOnBody && headerDone) return;

            if (cancelFlag && cancelFlag->load(std::memory_order_relaxed)) {
                failed = true;
                error = "canceled";
                return;
            }
            curl_multi_poll(multi, nullptr, 0, 100, nullptr);
        }
    }

    static std::string curlResultText(CURLcode c) {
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
        return std::string(curl_easy_strerror(c)) + " (curl " + std::to_string((int)c) + ")";
    }

    // rangeStart >= 0 时带 Range 头；成功返回 HTTP status，失败返回 -1。
    // 3xx 手工跟随：libcurl 自带 FOLLOWLOCATION 与拉取式 pump 不合拍（第一段响应头
    // 到齐就返回），而 B 站 CDN 对部分音频地址会 302 跳到另一个主机。
    int open(const std::string& rawUrl,
             const std::vector<std::pair<std::string, std::string>>& headers,
             int64_t rangeStart,
             int64_t rangeEnd,
             std::atomic<bool>* cancel = nullptr) {
        static std::once_flag once;
        std::call_once(once, [] { curl_global_init(CURL_GLOBAL_DEFAULT); });

        cancelFlag = cancel;
        std::string curUrl = rawUrl;

        for (int hop = 0; hop <= kMaxRedirects; ++hop) {
            easy = curl_easy_init();
            multi = curl_multi_init();
            if (!easy || !multi) { error = "curl init failed"; return -1; }

            for (const auto& kv : headers) {
                if (kv.first.empty()) continue;
                curl_slist* n = curl_slist_append(hdrs, (kv.first + ": " + kv.second).c_str());
                if (!n) { error = "add header failed"; return -1; }
                hdrs = n;
            }
            if (rangeStart >= 0) {
                std::string r = "Range: bytes=" + std::to_string(rangeStart);
                if (rangeEnd >= rangeStart) r += "-" + std::to_string(rangeEnd);
                curl_slist* n = curl_slist_append(hdrs, r.c_str());
                if (!n) { error = "add range failed"; return -1; }
                hdrs = n;
            }
            {   // 不请求压缩：分片下载要按 Content-Length 对字节数
                curl_slist* n = curl_slist_append(hdrs, "Accept-Encoding: identity");
                if (!n) { error = "add accept-encoding failed"; return -1; }
                hdrs = n;
            }

            curl_easy_setopt(easy, CURLOPT_URL, curUrl.c_str());
            curl_easy_setopt(easy, CURLOPT_HTTPHEADER, hdrs);
            curl_easy_setopt(easy, CURLOPT_HEADERFUNCTION, headerCb);
            curl_easy_setopt(easy, CURLOPT_HEADERDATA, this);
            curl_easy_setopt(easy, CURLOPT_WRITEFUNCTION, writeCb);
            curl_easy_setopt(easy, CURLOPT_WRITEDATA, this);
            curl_easy_setopt(easy, CURLOPT_NOSIGNAL, 1L);
            curl_easy_setopt(easy, CURLOPT_FOLLOWLOCATION, 0L);
            curl_easy_setopt(easy, CURLOPT_CONNECTTIMEOUT_MS, 30000L);
            curl_easy_setopt(easy, CURLOPT_LOW_SPEED_LIMIT, 1L);
            curl_easy_setopt(easy, CURLOPT_LOW_SPEED_TIME, 30L);
            curl_easy_setopt(easy, CURLOPT_SSL_VERIFYPEER, 0L);   // 原版不校验证书
            curl_easy_setopt(easy, CURLOPT_SSL_VERIFYHOST, 0L);
#ifdef CURLSSLOPT_NO_REVOKE
            // 离线/受限环境里 Schannel 吊销检查会直接失败（CRYPT_E_REVOCATION_OFFLINE）
            curl_easy_setopt(easy, CURLOPT_SSL_OPTIONS, (long)CURLSSLOPT_NO_REVOKE);
#endif
            curl_easy_setopt(easy, CURLOPT_PROXY, "");
            curl_easy_setopt(easy, CURLOPT_NOPROXY, "*");
            curl_easy_setopt(easy, CURLOPT_ACCEPT_ENCODING, nullptr);   // 关掉自动解压

            curl_multi_add_handle(multi, easy);
            added = easy;

            pump(false);                       // 跑到响应头到齐
            if (failed) return -1;

            if ((status == 301 || status == 302 || status == 303 ||
                 status == 307 || status == 308) && hop < kMaxRedirects) {
                const std::string loc = getHeader("location");
                const std::string next = resolveRedirect(curUrl, loc);
                if (!next.empty()) {
                    close();
                    buf.clear();
                    pos = 0;
                    headerDone = false;
                    eof = false;
                    paused = false;
                    failed = false;
                    error.clear();
                    result = CURLE_OK;
                    status = 0;
                    respHeaders.clear();
                    curUrl = next;
                    continue;
                }
            }
            return status > 0 ? status : -1;
        }
        error = "too many redirects";
        return -1;
    }

    std::string getHeader(const char* name) {
        const std::string want = lowerAscii(name);
        for (const auto& kv : respHeaders)
            if (kv.first == want) return kv.second;
        return {};
    }

    // 返回读到的字节数；0 = EOF；-1 = 错误。
    int readSome(std::vector<char>& out) {
        if (failed) return -1;

        if (pending() == 0 && !eof) {
            if (paused) {
                curl_easy_pause(easy, CURLPAUSE_CONT);
                paused = false;
            }
            pump(true);
        }
        if (failed) return -1;
        if (pending() == 0) return 0;

        size_t n = pending();
        if (n > out.size()) n = out.size();
        memcpy(out.data(), buf.data() + pos, n);
        pos += n;
        if (pos == buf.size()) { buf.clear(); pos = 0; }

        if (paused && pending() < 256 * 1024) {
            curl_easy_pause(easy, CURLPAUSE_CONT);
            paused = false;
        }
        return (int)n;
    }
};

struct Probe {
    int64_t total = 0;
    bool rangeOk = false;
};

// GET + Range: bytes=0-0 探测：大小 + 服务端是否真的支持 Range。
Probe probeRemote(const std::string& url,
                  const std::vector<std::pair<std::string, std::string>>& headers) {
    Probe p;
    HttpConn c;
    int st = c.open(url, headers, 0, 0);
    if (st == 206) {
        p.rangeOk = true;
        std::string cr = c.getHeader("Content-Range");  // "bytes 0-0/12345"
        size_t slash = cr.find('/');
        if (slash != std::string::npos) {
            std::string tail = trimAscii(std::string_view(cr).substr(slash + 1));
            if (!tail.empty() && tail != "*") p.total = atoll(tail.c_str());
        }
    } else if (st == 200) {
        // 明确回了 200 而不是 206 —— 服务端忽略 Range，只能单连接。
        p.rangeOk = false;
        std::string cl = c.getHeader("Content-Length");
        if (!cl.empty()) p.total = atoll(cl.c_str());
    }
    return p;
}

// ---------------------------------------------------------------- 分片 / 单连接

struct PartResult {
    bool ok = false;
    std::string error;
};

PartResult downloadRange(const std::string& url,
                         const std::vector<std::pair<std::string, std::string>>& headers,
                         int64_t start,
                         int64_t end,
                         const std::wstring& file,
                         CancelFlag* cancel,
                         std::atomic<int64_t>* sharedDone) {
    PartResult r;
    HttpConn c;
    int status = c.open(url, headers, start, end, cancel);
    if (status != 206 && status != 200) {
        r.error = "range " + std::to_string(start) + "-" + std::to_string(end) + " status " +
                  std::to_string(status);
        return r;
    }
    (void)status;

    HANDLE f = CreateFileW(file.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) {
        r.error = "create file failed: " + w2u8(file);
        return r;
    }

    std::vector<char> buf(256 * 1024);
    const int64_t expect = end - start + 1;
    int64_t written = 0;
    bool bad = false;
    for (;;) {
        if (cancel && cancel->load(std::memory_order_relaxed)) {
            r.error = "canceled";
            bad = true;
            break;
        }
        int got = c.readSome(buf);
        if (got < 0) { r.error = c.error.empty() ? std::string("read failed") : c.error; bad = true; break; }
        if (got == 0) break;
        int64_t w = got;
        if (written + w > expect) w = expect - written;
        if (w <= 0) break;
        DWORD put = 0;
        if (!WriteFile(f, buf.data(), (DWORD)w, &put, nullptr) || put != (DWORD)w) {
            r.error = "write failed: " + w2u8(file);
            bad = true;
            break;
        }
        written += w;
        if (sharedDone) sharedDone->fetch_add(w, std::memory_order_relaxed);
        if (written >= expect) break;
    }
    CloseHandle(f);

    if (bad) { DeleteFileW(file.c_str()); return r; }
    if (written != expect) {
        DeleteFileW(file.c_str());
        r.error = "short read: got " + std::to_string(written) + " expect " + std::to_string(expect);
        return r;
    }
    r.ok = true;
    return r;
}

bool downloadSingle(const std::string& url,
                    const std::vector<std::pair<std::string, std::string>>& headers,
                    const std::wstring& dest,
                    CancelFlag* cancel,
                    const std::function<void(int64_t)>& onChunk,
                    std::string& err) {
    HttpConn c;
    int status = c.open(url, headers, -1, -1, cancel);
    if (status != 200 && status != 206) {
        err = "http status " + std::to_string(status);
        return false;
    }
    HANDLE f = CreateFileW(dest.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) {
        err = "create file failed: " + w2u8(dest);
        return false;
    }
    std::vector<char> buf(256 * 1024);
    bool bad = false;
    for (;;) {
        if (cancel && cancel->load(std::memory_order_relaxed)) {
            err = "canceled";
            bad = true;
            break;
        }
        int got = c.readSome(buf);
        if (got < 0) { err = c.error.empty() ? std::string("read failed") : c.error; bad = true; break; }
        if (got == 0) break;
        DWORD put = 0;
        if (!WriteFile(f, buf.data(), (DWORD)got, &put, nullptr) || put != (DWORD)got) {
            err = "write failed: " + w2u8(dest);
            bad = true;
            break;
        }
        if (onChunk) onChunk((int64_t)got);
    }
    CloseHandle(f);
    if (bad) { DeleteFileW(dest.c_str()); return false; }
    return true;
}

bool concatParts(const std::wstring& dest,
                 const std::vector<std::wstring>& parts,
                 std::string& err) {
    HANDLE out = CreateFileW(dest.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                             FILE_ATTRIBUTE_NORMAL, nullptr);
    if (out == INVALID_HANDLE_VALUE) {
        err = "create output failed: " + w2u8(dest);
        return false;
    }
    std::vector<char> buf(1024 * 1024);
    for (const auto& p : parts) {
        HANDLE in = CreateFileW(p.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                FILE_ATTRIBUTE_NORMAL, nullptr);
        if (in == INVALID_HANDLE_VALUE) {
            err = "open part failed: " + w2u8(p);
            CloseHandle(out);
            return false;
        }
        for (;;) {
            DWORD got = 0;
            if (!ReadFile(in, buf.data(), (DWORD)buf.size(), &got, nullptr)) {
                err = "read part failed: " + w2u8(p);
                CloseHandle(in);
                CloseHandle(out);
                return false;
            }
            if (got == 0) break;
            DWORD put = 0;
            if (!WriteFile(out, buf.data(), got, &put, nullptr) || put != got) {
                err = "write output failed: " + w2u8(dest);
                CloseHandle(in);
                CloseHandle(out);
                return false;
            }
        }
        CloseHandle(in);
    }
    CloseHandle(out);
    for (const auto& p : parts) DeleteFileW(p.c_str());
    return true;
}

// 多连接分块下载。文件 < 4MB 或服务端不支持 Range 时退回单连接。
// onTick(done, total, speed) 每 ~200ms 一次。
bool multiPartDownload(const std::string& url,
                       const std::wstring& destPath,
                       const std::vector<std::pair<std::string, std::string>>& headers,
                       int parts,
                       CancelFlag* cancel,
                       std::function<void(int64_t, int64_t, int64_t)> onTick,
                       std::string* error) {
    if (!isHttpUrl(url)) {
        if (error) *error = "bad url: " + url;
        return false;
    }
    if (parts < 1) parts = 1;

    Probe pr = probeRemote(url, headers);
    const int64_t total = pr.total;

    constexpr int64_t kMinPartBytes = 4 * 1024 * 1024;
    if (!pr.rangeOk || total <= 0 || total < kMinPartBytes) {
        if (onTick) onTick(0, total, 0);
        int64_t done = 0, lastT = nowMs(), lastB = 0;
        std::string err;
        bool ok = downloadSingle(
            url, headers, destPath, cancel,
            [&](int64_t chunk) {
                done += chunk;
                int64_t t = nowMs();
                if (t - lastT >= 200) {
                    int64_t sp = (done - lastB) * 1000 / (t - lastT);
                    lastB = done;
                    lastT = t;
                    if (onTick) onTick(done, total, sp);
                }
            },
            err);
        if (!ok) {
            if (error) *error = err;
            return false;
        }
        if (onTick) onTick(done, total > 0 ? total : done, 0);
        return true;
    }

    if (parts > (int)(total / (256 * 1024)))
        parts = (int)(std::max<int64_t>)(1, total / (256 * 1024));
    if (parts > 64) parts = 64;
    const int64_t chunk = (total + parts - 1) / parts;

    std::vector<std::wstring> partFiles;
    partFiles.reserve((size_t)parts);
    for (int i = 0; i < parts; ++i) partFiles.push_back(destPath + L".part" + std::to_wstring(i));

    auto cleanup = [&]() {
        for (const auto& p : partFiles) DeleteFileW(p.c_str());
        DeleteFileW(destPath.c_str());
    };

    std::atomic<int64_t> done{0};
    std::atomic<int> finished{0};
    std::vector<PartResult> results((size_t)parts);
    std::vector<std::thread> ths;
    ths.reserve((size_t)parts);

    if (onTick) onTick(0, total, 0);

    int spawned = 0;
    for (int i = 0; i < parts; ++i) {
        int64_t s = (int64_t)i * chunk;
        if (s > total - 1) break;
        int64_t e = (std::min)(s + chunk - 1, total - 1);
        ths.emplace_back([&, i, s, e]() {
            results[(size_t)i] = downloadRange(url, headers, s, e, partFiles[(size_t)i], cancel, &done);
            finished.fetch_add(1, std::memory_order_release);
        });
        ++spawned;
    }

    // 进度：不阻塞在某个分片上 —— 主线程每 50ms 轮询共享计数器，每 200ms 回调一次。
    // 这样即便 0 号分片最慢，进度条也不会长时间不动。
    int64_t lastT = nowMs();
    int64_t lastB = 0;
    while (finished.load(std::memory_order_acquire) < spawned) {
        if (cancel && cancel->load(std::memory_order_relaxed)) break;  // 取消：立刻收手
        int64_t t = nowMs();
        if (t - lastT >= 200) {
            int64_t d = done.load(std::memory_order_relaxed);
            int64_t sp = (d - lastB) * 1000 / (t - lastT);
            lastB = d;
            lastT = t;
            if (onTick) onTick(d, total, sp);
        }
        Sleep(50);
    }
    for (auto& th : ths)
        if (th.joinable()) th.join();

    if (cancel && cancel->load(std::memory_order_relaxed)) {
        cleanup();
        if (error) *error = "canceled";
        return false;
    }

    for (int i = 0; i < spawned; ++i) {
        if (!results[(size_t)i].ok) {
            cleanup();
            if (error) *error = results[(size_t)i].error;
            return false;
        }
    }

    std::string err;
    if (!concatParts(destPath, partFiles, err)) {
        cleanup();
        if (error) *error = err;
        return false;
    }
    if (onTick) onTick(total, total, 0);
    return true;
}

}  // namespace

// ---------------------------------------------------------------- 状态名

const char* taskStateName(TaskState s) {
    switch (s) {
        case TaskState::Queued:   return "Waiting";
        case TaskState::Running:  return "Downloading";
        case TaskState::Paused:   return "Paused";
        case TaskState::Merging:  return "Merging";
        case TaskState::Done:     return "Finished";
        case TaskState::Failed:   return "Failed";
        case TaskState::Canceled: return "Canceled";
    }
    return "Unknown";
}

// ---------------------------------------------------------------- impl

struct Downloader::Impl {
    mutable std::mutex mu;
    std::condition_variable cv;

    std::vector<std::shared_ptr<DownloadTask>> tasks;
    std::unordered_map<int, std::shared_ptr<CancelFlag>> cancel;
    std::vector<std::thread> workers;

    bool started = false;
    bool stopping = false;
    int  maxConc = 1;
    int  conns = 16;
    int  nextId = 1;

    struct SpeedWin {
        int64_t lastB = 0;
        int64_t lastT = 0;
    };
    std::unordered_map<int, SpeedWin> speed;

    Downloader* owner = nullptr;

    void notifyState(int id) {
        if (owner && owner->onStateChanged) owner->onStateChanged(id);
    }
    void notifyProgress(int id) {
        if (owner && owner->onProgressChanged) owner->onProgressChanged(id);
    }

    std::shared_ptr<DownloadTask> findLocked(int id) {
        for (auto& t : tasks)
            if (t->id == id) return t;
        return nullptr;
    }

    int runningLocked() const {
        int n = 0;
        for (auto& t : tasks)
            if (t->state == TaskState::Running || t->state == TaskState::Merging) ++n;
        return n;
    }

    // 有活可干，且并发没打满。staged 的任务停在「待下载」，等用户点开始。
    bool hasClaimableLocked() const {
        if (runningLocked() >= maxConc) return false;
        for (auto& t : tasks)
            if (t->state == TaskState::Queued && !t->staged) return true;
        return false;
    }

    // 线程池只增不减：最多 maxConc 个。空闲线程挂在 cv 上不占 CPU；
    // 真正的并发上限由 hasClaimableLocked() 里的 runningLocked() < maxConc 保证。
    void topUpWorkersLocked() {
        size_t want = (size_t)(maxConc < 1 ? 1 : maxConc);
        while (workers.size() < want) {
            workers.emplace_back([this] { workerLoop(); });
        }
    }

    void workerLoop() {
        for (;;) {
            std::shared_ptr<DownloadTask> task;
            std::shared_ptr<CancelFlag> flag;
            {
                std::unique_lock<std::mutex> lk(mu);
                cv.wait(lk, [this] { return stopping || hasClaimableLocked(); });
                if (stopping) return;
                for (auto& t : tasks) {
                    if (t->state != TaskState::Queued || t->staged) continue;
                    t->state = TaskState::Running;
                    t->error.clear();
                    task = t;
                    auto it = cancel.find(t->id);
                    flag = (it != cancel.end()) ? it->second : std::make_shared<CancelFlag>(false);
                    speed[t->id] = SpeedWin{0, nowMs()};
                    break;
                }
            }
            if (!task) continue;

            notifyState(task->id);
            runTask(task, *flag);
            {
                std::lock_guard<std::mutex> lk(mu);
                speed.erase(task->id);
            }
            notifyState(task->id);
            cv.notify_all();  // 让等待的兄弟线程重新判断并发名额
        }
    }

    // 进度落库 + 5Hz 限流回调。baseDone = 本任务前面文件已完成的字节数。
    void updateProgress(const std::shared_ptr<DownloadTask>& t,
                        int64_t baseDone,
                        int64_t done,
                        int64_t speedBps,
                        int64_t& lastTickMs) {
        int64_t now = nowMs();
        bool fire = false;
        {
            std::lock_guard<std::mutex> lk(mu);
            t->progress.doneBytes = baseDone + done;
            auto it = speed.find(t->id);
            if (speedBps > 0) {
                t->progress.speedBps = speedBps;
                if (it != speed.end()) {
                    it->second.lastB = done;
                    it->second.lastT = now;
                }
            } else if (it != speed.end()) {
                int64_t dt = now - it->second.lastT;
                if (dt >= 400) {
                    t->progress.speedBps = (done - it->second.lastB) * 1000 / dt;
                    it->second.lastB = done;
                    it->second.lastT = now;
                }
            }
            if (now - lastTickMs >= 200) {
                lastTickMs = now;
                fire = true;
            }
        }
        if (fire) notifyProgress(t->id);
    }

    void setTerminal(const std::shared_ptr<DownloadTask>& t, TaskState st, std::string err) {
        std::lock_guard<std::mutex> lk(mu);
        t->state = st;
        t->error = std::move(err);
    }

    void runTask(const std::shared_ptr<DownloadTask>& t, CancelFlag& cancelFlag) {
        const std::wstring folder = t->folder;
        if (!ensureFolder(folder)) {
            setTerminal(t, TaskState::Failed, "cannot create folder: " + w2u8(folder));
            return;
        }

        // 落盘同名保护（第二层）：列表里可能已经清空过、或者是上次会话留下的文件。
        // 只有在「成品已存在且没有半成品分片」时才改名 —— 有分片说明是断点续传，不能换名。
        std::wstring base = joinPathW(folder, u82w(t->outName));
        {
            const bool onlyA0 = t->audioOnly;
            const std::wstring oP0 = base + (onlyA0 ? L".mp3" : L".mp4");
            const std::wstring vP0 = base + extFromUrl(t->videoUrl);
            const std::wstring aP0 = base + (onlyA0 ? L".src.m4s" : L".audio.m4s");
            const bool occupied =
                GetFileAttributesExW(oP0.c_str(), GetFileExInfoStandard, nullptr) != 0 ? true : false;
            const bool partial =
                (GetFileAttributesExW(aP0.c_str(), GetFileExInfoStandard, nullptr) != 0) ||
                (!onlyA0 && GetFileAttributesExW(vP0.c_str(), GetFileExInfoStandard, nullptr) != 0);
            if (occupied && !partial) {
                const std::wstring stem = base;
                for (int n = 2; n < 1000; ++n) {
                    const std::wstring cand = stem + L"_" + std::to_wstring(n);
                    const std::wstring oPn = cand + (onlyA0 ? L".mp3" : L".mp4");
                    if (GetFileAttributesExW(oPn.c_str(), GetFileExInfoStandard, nullptr) == 0) {
                        base = cand;
                        logf("[dl] 目标文件已存在，改名 %ls", cand.c_str());
                        break;
                    }
                }
            }
        }
        const bool onlyAudio = t->audioOnly;
        // 只下音频：没有视频流，主文件直接是 .mp3，中间产物是音频 .m4s
        std::wstring vPath = onlyAudio ? std::wstring() : base + extFromUrl(t->videoUrl);
        const std::wstring aPath = onlyAudio ? base + L".src.m4s" : base + L".audio.m4s";
        const std::wstring oPath = base + (onlyAudio ? L".mp3" : L".mp4");
        // URL 自带 .mp4（非 B站 的 m4s）时 vPath 会和成品 oPath 撞名：那样混流写的就是输入文件，
        // 最后的 deleteParts 会把成品删掉。撞名时给临时文件加 .video 前缀。
        if (!onlyAudio && _wcsicmp(vPath.c_str(), oPath.c_str()) == 0) vPath = base + L".video" + extFromUrl(t->videoUrl);
        {
            std::lock_guard<std::mutex> lk(mu);
            t->videoPath = vPath;
            t->audioPath = aPath;
            t->outPath = oPath;
        }

        std::vector<std::pair<std::string, std::string>> headers;
        headers.emplace_back("Referer", t->referer.empty() ? "https://www.bilibili.com" : t->referer);
        headers.emplace_back("User-Agent",
                             "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 "
                             "(KHTML, like Gecko) Chrome/120.0.0.0 Safari/537.36");
        if (!t->cookie.empty()) headers.emplace_back("Cookie", t->cookie);

        const bool hasAudio = !t->audioUrl.empty();
        int connsSnap = 16;
        {
            std::lock_guard<std::mutex> lk(mu);
            connsSnap = conns;
        }

        // 预探总大小（进度条基准）
        int64_t total = 0;
        if (!onlyAudio && isHttpUrl(t->videoUrl)) total += probeRemote(t->videoUrl, headers).total;
        if (hasAudio && isHttpUrl(t->audioUrl)) total += probeRemote(t->audioUrl, headers).total;
        {
            std::lock_guard<std::mutex> lk(mu);
            t->progress = TaskProgress{};
            t->progress.totalBytes = total;
            t->progress.connections = connsSnap;
        }
        notifyProgress(t->id);

        // 进度回调：视频段 baseDone=0，音频段 baseDone=videoBytes。5Hz 限流。
        int64_t lastTickMs = 0;
        auto vidTick = [this, t, &lastTickMs](int64_t done, int64_t total, int64_t sp) {
            (void)total;
            updateProgress(t, 0, done, sp, lastTickMs);
        };

        // --- 视频（只下音频时整段跳过）
        int64_t videoBytes = 0;
        if (!onlyAudio) {
            std::string err;
            if (!multiPartDownload(t->videoUrl, vPath, headers, connsSnap, &cancelFlag, vidTick, &err)) {
                if (cancelFlag.load()) {
                    setTerminal(t, TaskState::Canceled, "canceled");
                    if (t->deleteParts) DeleteFileW(vPath.c_str());
                } else {
                    setTerminal(t, TaskState::Failed, "video: " + err);
                }
                return;
            }

            videoBytes = fileSize(vPath);
            if (cancelFlag.load()) {
                setTerminal(t, TaskState::Canceled, "canceled");
                if (t->deleteParts) DeleteFileW(vPath.c_str());
                return;
            }
        }

        // --- 音频
        if (hasAudio) {
            auto audTick = [this, t, videoBytes, &lastTickMs](int64_t done, int64_t total,
                                                              int64_t sp) {
                (void)total;
                updateProgress(t, videoBytes, done, sp, lastTickMs);
            };
            std::string aerr;
            if (!multiPartDownload(t->audioUrl, aPath, headers, connsSnap, &cancelFlag, audTick,
                                   &aerr)) {
                if (cancelFlag.load()) {
                    setTerminal(t, TaskState::Canceled, "canceled");
                } else {
                    setTerminal(t, TaskState::Failed, "audio: " + aerr);
                }
                if (t->deleteParts) {
                    DeleteFileW(vPath.c_str());
                    DeleteFileW(aPath.c_str());
                }
                return;
            }
            if (cancelFlag.load()) {
                setTerminal(t, TaskState::Canceled, "canceled");
                if (t->deleteParts) {
                    DeleteFileW(vPath.c_str());
                    DeleteFileW(aPath.c_str());
                }
                return;
            }
        }

        // --- 混流
        {
            std::lock_guard<std::mutex> lk(mu);
            t->state = TaskState::Merging;
            if (t->progress.totalBytes <= 0) t->progress.totalBytes = videoBytes;
            t->progress.doneBytes = t->progress.totalBytes;
            t->progress.speedBps = 0;
        }
        notifyState(t->id);

        // 混流是整条链路上最耗时的纯本地阶段。析构时删掉半成品、把任务收成
        // Canceled —— 不能让它跑完后又被标成 Done，那正是「点叉不停」的病根。
        auto isCanceled = [&cancelFlag]() { return cancelFlag.load(std::memory_order_relaxed); };
        auto dropPartial = [&]() {
            DeleteFileW(oPath.c_str());
            if (t->deleteParts) {
                if (!vPath.empty()) DeleteFileW(vPath.c_str());
                DeleteFileW(aPath.c_str());
            }
        };
        auto endCanceled = [&]() {
            dropPartial();
            setTerminal(t, TaskState::Canceled, "canceled");
        };

        // ffmpeg 现在只在 mp3 转码和 remux 回退时才需要，用到再找
        FFmpegInfo ff;
        bool ffLocated = false;
        auto ensureFFmpeg = [&]() -> const FFmpegInfo& {
            if (!ffLocated) {
                ff = locateFFmpeg();
                ffLocated = true;
            }
            return ff;
        };

        if (onlyAudio) {
            // 只下音频：m4s(aac) -> mp3
            if (!hasAudio) {
                setTerminal(t, TaskState::Failed, "audio: no audio stream");
                return;
            }
            // 先走系统自带的 Media Foundation 编码器：解码 AAC + 编码 MP3 都是
            // Windows 组件，正常路径下一行 ffmpeg 都不用调。它只在源格式 MF
            // 解不了的时候才让位。
            std::string mferr;
            if (!encodeMp3WithMF(aPath, oPath, nullptr, &mferr, isCanceled)) {
                if (isCanceled()) { endCanceled(); return; }
                logf("[mp3] MF 失败（%s），回退 ffmpeg", mferr.c_str());
                if (!ensureFFmpeg().found) {
                    setTerminal(t, TaskState::Failed, "mp3: " + mferr + "; ffmpeg not found");
                    return;
                }
                std::string alog;
                int arc = runFFmpegToMp3(ff.path, aPath, oPath, nullptr, &alog, isCanceled);
                if (isCanceled()) { endCanceled(); return; }
                if (arc != 0) {
                    std::string msg = "ffmpeg(mp3) exit " + std::to_string(arc);
                    if (!alog.empty()) {
                        constexpr size_t kTail = 512;
                        msg += ": ";
                        msg += (alog.size() > kTail) ? alog.substr(alog.size() - kTail) : alog;
                    }
                    setTerminal(t, TaskState::Failed, std::move(msg));
                    if (t->deleteParts) DeleteFileW(aPath.c_str());
                    return;
                }
            }
        } else if (!hasAudio) {
            // 单流：直接改名，省一次转封装
            if (isCanceled()) { endCanceled(); return; }
            if (!MoveFileExW(vPath.c_str(), oPath.c_str(), MOVEFILE_REPLACE_EXISTING)) {
                setTerminal(t, TaskState::Failed, "rename failed: " + w2u8(oPath));
                return;
            }
        } else {
            // 双流：自己做 remux（不走 ffmpeg -c copy），失败才回退
            RemuxReport rr = remuxFragmentedMp4(vPath, aPath, oPath, nullptr, isCanceled);
            if (!rr.ok) {
                if (isCanceled()) { endCanceled(); return; }
                logf("[remux] 自写 remux 失败，回退 ffmpeg：%s", rr.error.c_str());
                DeleteFileW(oPath.c_str());
                if (!ensureFFmpeg().found) {
                    setTerminal(t, TaskState::Failed, "ffmpeg not found");
                    return;
                }
                std::string log;
                int rc = runFFmpegMerge(ff.path, vPath, aPath, oPath, nullptr, &log, isCanceled);
                if (isCanceled()) { endCanceled(); return; }
                if (rc != 0) {
                    std::string msg = "ffmpeg exit " + std::to_string(rc);
                    if (!log.empty()) {
                        constexpr size_t kTail = 512;
                        msg += ": ";
                        msg += (log.size() > kTail) ? log.substr(log.size() - kTail) : log;
                    }
                    setTerminal(t, TaskState::Failed, std::move(msg));
                    return;
                }
            }
        }

        // 成品已经写出来了，最后再确认一次取消：叉号可能刚好落在最后这几毫秒里
        if (isCanceled()) { endCanceled(); return; }

        if (t->deleteParts) {
            if (!vPath.empty()) DeleteFileW(vPath.c_str());
            DeleteFileW(aPath.c_str());
        }
        {   // Done 之后 UI 显示的是成品体积，用磁盘上的真实大小覆盖下载字节数
            WIN32_FILE_ATTRIBUTE_DATA fad{};
            if (GetFileAttributesExW(oPath.c_str(), GetFileExInfoStandard, &fad)) {
                const int64_t sz = ((int64_t)fad.nFileSizeHigh << 32) | (int64_t)fad.nFileSizeLow;
                std::lock_guard<std::mutex> lk(mu);
                t->progress.totalBytes = sz;
                t->progress.doneBytes = sz;
            }
        }
        setTerminal(t, TaskState::Done, std::string());
    }
};

// ---------------------------------------------------------------- 公开 API

Downloader& Downloader::get() {
    static Downloader inst;
    return inst;
}

Downloader::Downloader() : impl_(std::make_unique<Impl>()) {
    impl_->owner = this;
    impl_->maxConc = 1;
    impl_->conns = 16;
}

Downloader::~Downloader() { stop(); }

void Downloader::setMaxConcurrent(int n) {
    if (n < 1) n = 1;
    if (n > 32) n = 32;
    std::lock_guard<std::mutex> lk(impl_->mu);
    impl_->maxConc = n;
    if (impl_->started) impl_->topUpWorkersLocked();
    impl_->cv.notify_all();
}

int Downloader::maxConcurrent() const {
    std::lock_guard<std::mutex> lk(impl_->mu);
    return impl_->maxConc;
}

void Downloader::setConnections(int n) {
    if (n < 1) n = 1;
    if (n > 64) n = 64;
    std::lock_guard<std::mutex> lk(impl_->mu);
    impl_->conns = n;
}

int Downloader::connections() const {
    std::lock_guard<std::mutex> lk(impl_->mu);
    return impl_->conns;
}

void Downloader::start() {
    std::lock_guard<std::mutex> lk(impl_->mu);
    if (impl_->started) return;
    impl_->started = true;
    impl_->stopping = false;
    impl_->topUpWorkersLocked();
}

void Downloader::stop() {
    std::vector<std::thread> ths;
    {
        std::lock_guard<std::mutex> lk(impl_->mu);
        if (!impl_->started) return;
        impl_->stopping = true;
        for (auto& t : impl_->tasks) {
            if (t->state == TaskState::Queued) {
                t->state = TaskState::Canceled;
                t->error = "canceled";
                continue;
            }
            if (t->state == TaskState::Running || t->state == TaskState::Merging) {
                auto it = impl_->cancel.find(t->id);
                if (it != impl_->cancel.end()) it->second->store(true);
            }
        }
        ths.swap(impl_->workers);
        impl_->started = false;
    }
    impl_->cv.notify_all();
    for (auto& t : ths)
        if (t.joinable()) t.join();
}

int Downloader::enqueue(DownloadTask task) {
    int id;
    {
        std::lock_guard<std::mutex> lk(impl_->mu);

        // 同目录同名保护：同一个视频同时加「视频」和「仅音频」两个任务时 outName 一模一样，
        // 成品一个 .mp4 一个 .mp3 本来不撞，但 extras 的 mp3、续传分片、以及重名任务的
        // 中间文件会互相踩。这里在入队那一刻就保证 (folder,outName) 在列表里唯一。
        auto taken = [this](const std::wstring& folder, const std::string& name) {
            for (const auto& t : impl_->tasks) {
                if (t->folder == folder && _stricmp(t->outName.c_str(), name.c_str()) == 0)
                    return true;
            }
            return false;
        };
        if (!task.outName.empty() && taken(task.folder, task.outName)) {
            const std::string stem = task.outName;
            for (int n = 2; n < 1000; ++n) {
                std::string cand = stem + "_" + std::to_string(n);
                if (!taken(task.folder, cand)) {
                    logf("[dl] 同名任务改名为 %s（原 %s，目录 %s）",
                         cand.c_str(), stem.c_str(), w2u8(task.folder).c_str());
                    task.outName = std::move(cand);
                    break;
                }
            }
        }

        id = impl_->nextId++;
        task.id = id;
        task.state = TaskState::Queued;
        task.progress = TaskProgress{};
        task.error.clear();
        impl_->cancel[id] = std::make_shared<CancelFlag>(false);
        impl_->tasks.push_back(std::make_shared<DownloadTask>(std::move(task)));
    }
    impl_->cv.notify_all();
    impl_->notifyState(id);
    return id;
}

int Downloader::stage(DownloadTask task) {
    task.staged = true;                 // 先标好，enqueue 原样收下
    return enqueue(std::move(task));
}

void Downloader::startStaged(int taskId) {
    bool changed = false;
    {
        std::lock_guard<std::mutex> lk(impl_->mu);
        for (auto& t : impl_->tasks) {
            if (taskId >= 0 && t->id != taskId) continue;
            if (t->state != TaskState::Queued || !t->staged) continue;
            t->staged = false;
            changed = true;
        }
    }
    if (!changed) return;
    impl_->cv.notify_all();
    impl_->notifyState(taskId >= 0 ? taskId : -1);
}

// 把历史记录塞进列表：状态保持 Done/Failed/Canceled，不入队、不下载、不触发回调。
void Downloader::seedHistory(const DownloadTask& task) {
    std::lock_guard<std::mutex> lk(impl_->mu);

    DownloadTask t = task;

    // 只接受终态和「待下载」（staged Queued）；其它状态说明写盘时就有问题，按 Done 处理
    const bool stagedQueued = (t.state == TaskState::Queued && t.staged);
    if (!stagedQueued && t.state != TaskState::Done && t.state != TaskState::Failed &&
        t.state != TaskState::Canceled) {
        t.state = TaskState::Done;
        t.staged = false;
    }

    // id 冲撞就重新分配，避免和本次会话新建的任务撞号
    bool clash = (t.id <= 0) || (impl_->findLocked(t.id) != nullptr);
    if (clash) {
        t.id = impl_->nextId++;
    } else if (t.id >= impl_->nextId) {
        impl_->nextId = t.id + 1;
    }

    // 地址会过期，不留在内存里
    t.videoUrl.clear();
    t.audioUrl.clear();
    t.progress.speedBps = 0;

    // 历史记录不该有取消旗标（有也不会被 worker 看到，因为它不是 Queued）
    impl_->tasks.push_back(std::make_shared<DownloadTask>(std::move(t)));

    logf("[store] seedHistory id=%d state=%s title=%s",
         impl_->tasks.back()->id, taskStateName(impl_->tasks.back()->state),
         impl_->tasks.back()->title.c_str());
}

void Downloader::cancel(int taskId) {
    bool fire = false;
    {
        std::lock_guard<std::mutex> lk(impl_->mu);
        auto t = impl_->findLocked(taskId);
        if (!t) return;
        if (t->state == TaskState::Done || t->state == TaskState::Failed ||
            t->state == TaskState::Canceled)
            return;
        auto it = impl_->cancel.find(taskId);
        if (it != impl_->cancel.end()) it->second->store(true);
        if (t->state == TaskState::Queued) {
            t->state = TaskState::Canceled;
            t->error = "canceled";
            fire = true;
        }
    }
    if (fire) impl_->notifyState(taskId);
    impl_->cv.notify_all();
}

void Downloader::cancelAll() {
    std::vector<int> changed;
    {
        std::lock_guard<std::mutex> lk(impl_->mu);
        for (auto& t : impl_->tasks) {
            if (t->state == TaskState::Done || t->state == TaskState::Failed ||
                t->state == TaskState::Canceled)
                continue;
            auto it = impl_->cancel.find(t->id);
            if (it != impl_->cancel.end()) it->second->store(true);
            if (t->state == TaskState::Queued) {
                t->state = TaskState::Canceled;
                t->error = "canceled";
                changed.push_back(t->id);
            }
        }
    }
    for (int id : changed) impl_->notifyState(id);
    impl_->cv.notify_all();
}

void Downloader::retry(int taskId) {
    {
        std::lock_guard<std::mutex> lk(impl_->mu);
        auto t = impl_->findLocked(taskId);
        if (!t) return;
        if (t->state != TaskState::Failed && t->state != TaskState::Canceled) return;
        impl_->cancel[taskId] = std::make_shared<CancelFlag>(false);
        t->state = TaskState::Queued;
        t->error.clear();
        t->progress = TaskProgress{};
    }
    impl_->cv.notify_all();
    impl_->notifyState(taskId);
}

std::vector<DownloadTask> Downloader::snapshot() const {
    std::lock_guard<std::mutex> lk(impl_->mu);
    std::vector<DownloadTask> out;
    out.reserve(impl_->tasks.size());
    for (const auto& t : impl_->tasks) out.push_back(*t);
    return out;
}

bool Downloader::snapshotOf(int taskId, DownloadTask& out) const {
    std::lock_guard<std::mutex> lk(impl_->mu);
    for (const auto& t : impl_->tasks) {
        if (t->id == taskId) {
            out = *t;
            return true;
        }
    }
    return false;
}

int Downloader::runningCount() const {
    std::lock_guard<std::mutex> lk(impl_->mu);
    int n = 0;
    for (const auto& t : impl_->tasks)
        if (t->state == TaskState::Running || t->state == TaskState::Merging) ++n;
    return n;
}

void Downloader::setQuality(int taskId, int qn, int audioQn) {
    std::lock_guard<std::mutex> lk(impl_->mu);
    auto t = impl_->findLocked(taskId);
    if (!t) return;
    // 已开始/已结束的任务不改（改了也来不及，中途换流会断点对不上）
    if (t->state != TaskState::Queued && t->state != TaskState::Paused) return;
    if (qn > 0) t->qn = qn;
    if (audioQn > 0) t->audioQn = audioQn;
    t->videoUrl.clear();          // 地址作废，等宿主重新解析后 updateResolved
    t->audioUrl.clear();
}

void Downloader::setAudioOnly(int taskId, bool onlyAudio) {
    std::lock_guard<std::mutex> lk(impl_->mu);
    auto t = impl_->findLocked(taskId);
    if (!t) return;
    if (t->state != TaskState::Queued && t->state != TaskState::Paused) return;
    if (t->audioOnly == onlyAudio) return;
    t->audioOnly = onlyAudio;
    t->videoUrl.clear();          // 模式变了，地址形态也变，等宿主重新解析
    t->audioUrl.clear();
    t->videoPath.clear();
    t->audioPath.clear();
    t->outPath.clear();
    // 旧进度对不上新产物
    t->progress = TaskProgress{};
}

void Downloader::updateResolved(int taskId, const std::string& videoUrl, const std::string& audioUrl,
                                const std::string& videoCodec, const std::string& audioCodec,
                                int qn, int audioQn, int64_t videoBytes, int64_t audioBytes) {
    std::lock_guard<std::mutex> lk(impl_->mu);
    auto t = impl_->findLocked(taskId);
    if (!t) return;
    t->videoUrl   = videoUrl;
    t->audioUrl   = audioUrl;
    t->videoCodec = videoCodec;
    t->audioCodec = audioCodec;
    if (qn > 0) t->qn = qn;
    if (audioQn > 0) t->audioQn = audioQn;
    t->videoBytes = videoBytes;
    t->audioBytes = audioBytes;
}

void Downloader::remove(int taskId) {
    {
        std::lock_guard<std::mutex> lk(impl_->mu);
        auto it = impl_->cancel.find(taskId);
        if (it != impl_->cancel.end()) it->second->store(true);
    }
    cancel(taskId);
    std::lock_guard<std::mutex> lk(impl_->mu);
    auto& v = impl_->tasks;
    for (size_t i = 0; i < v.size(); ++i) {
        if (v[i]->id == taskId) {
            v.erase(v.begin() + static_cast<std::ptrdiff_t>(i));
            break;
        }
    }
    impl_->cancel.erase(taskId);
    impl_->speed.erase(taskId);
}

void Downloader::removeFinished() {
    std::lock_guard<std::mutex> lk(impl_->mu);
    std::vector<std::shared_ptr<DownloadTask>> keep;
    std::vector<int> drop;
    keep.reserve(impl_->tasks.size());
    for (auto& t : impl_->tasks) {
        if (t->state == TaskState::Done || t->state == TaskState::Canceled) {
            drop.push_back(t->id);
            continue;
        }
        keep.push_back(std::move(t));
    }
    impl_->tasks.swap(keep);
    for (int id : drop) {
        impl_->cancel.erase(id);
        impl_->speed.erase(id);
    }
}

void Downloader::notifyProgress(int taskId) {
    if (onProgressChanged) onProgressChanged(taskId);
}

bool Downloader::mergeWithFFmpeg(const std::wstring& ffmpegPath,
                                 const std::wstring& video,
                                 const std::wstring& audio,
                                 const std::wstring& out,
                                 std::string* log) {
    return runFFmpegMerge(ffmpegPath, video, audio, out, nullptr, log) == 0;
}

}  // namespace bd
