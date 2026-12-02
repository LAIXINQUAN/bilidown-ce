// core/http.cpp — WinHTTP 客户端实现
//   * HTTPS（insecureTls 可关掉证书校验）
//   * 手写 URL 解析（支持 [::1] 字面量 / 非 ASCII 路径 percent 编码）
//   * 手动重定向（最多 8 跳，跨域自动丢 Cookie，307/308 保留 method+body）
//   * 全局 Cookie（std::mutex 保护）
//   * gzip/deflate 交给 WinHTTP 自己解压（WINHTTP_OPTION_DECOMPRESSION）
//   * 全程 RAII，不抛异常，失败写 resp.error
#include "core/http.h"

#include <winhttp.h>

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace bd {
namespace {

constexpr const char* kDefaultUA =
    "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) "
    "Chrome/120.0.0.0 Safari/537.36";
constexpr const char* kDefaultReferer = "https://www.bilibili.com";
constexpr int kMaxRedirects = 8;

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
    // 句柄已经被别处（超时看门狗）关掉了，这里只放手，别再关一次
    HINTERNET detach() {
        HINTERNET t = h;
        h = nullptr;
        return t;
    }
};

// ------------------------------------------------------------------ 文本工具

inline char lowerCh(char c) { return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c; }

std::string asciiLower(std::string_view s) {
    std::string o(s.size(), '\0');
    for (size_t i = 0; i < s.size(); ++i) o[i] = lowerCh(s[i]);
    return o;
}

bool iequals(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i)
        if (lowerCh(a[i]) != lowerCh(b[i])) return false;
    return true;
}

inline bool isSpaceCh(char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; }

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

// ------------------------------------------------------------------ URL

struct Url {
    bool          valid = false;
    bool          secure = true;
    std::uint16_t port = 0;
    std::string   scheme;
    std::string   host;       // 不含方括号
    std::string   authority;  // host[:port]，IPv6 带方括号
    std::string   path;       // 已 percent 编码，含 query
    std::string   originKey;  // scheme://host:port（跨域判断用）
};

bool pathSafeCh(unsigned char c) {
    if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) return true;
    switch (c) {
        case '-': case '.': case '_': case '~': case '!': case '$': case '&': case '\'':
        case '(': case ')': case '*': case '+': case ',': case ';': case '=': case ':':
        case '@': case '/': case '?': case '%': case '[': case ']':
            return true;
        default:
            return false;
    }
}

std::string percentEncodePath(std::string_view path) {
    static const char* hex = "0123456789ABCDEF";
    std::string o;
    o.reserve(path.size() + 8);
    for (size_t i = 0; i < path.size(); ++i) {
        unsigned char c = static_cast<unsigned char>(path[i]);
        if (pathSafeCh(c)) {
            o.push_back(static_cast<char>(c));
        } else {
            o.push_back('%');
            o.push_back(hex[(c >> 4) & 0x0F]);
            o.push_back(hex[c & 0x0F]);
        }
    }
    return o;
}

bool parsePortStr(std::string_view s, std::uint16_t& out) {
    if (s.empty() || s.size() > 5) return false;
    unsigned v = 0;
    for (char c : s) {
        if (c < '0' || c > '9') return false;
        v = v * 10 + static_cast<unsigned>(c - '0');
    }
    if (v == 0 || v > 65535) return false;
    out = static_cast<std::uint16_t>(v);
    return true;
}

Url parseUrl(std::string_view raw) {
    Url u;
    const std::string s = trimAscii(raw);
    if (s.empty()) return u;
    std::string_view v(s);

    const size_t hash = v.find('#');
    if (hash != std::string_view::npos) v = v.substr(0, hash);

    const size_t sp = v.find("://");
    if (sp != std::string_view::npos) {
        u.scheme = asciiLower(v.substr(0, sp));
        v = v.substr(sp + 3);
    } else if (v.size() >= 2 && v[0] == '/' && v[1] == '/') {
        u.scheme = "https";
        v = v.substr(2);
    } else {
        u.scheme = "https";
    }
    if (u.scheme != "http" && u.scheme != "https") return u;
    u.secure = (u.scheme == "https");
    u.port = u.secure ? 443 : 80;

    const size_t slash = v.find('/');
    std::string_view auth = (slash == std::string_view::npos) ? v : v.substr(0, slash);
    std::string_view rest = (slash == std::string_view::npos) ? std::string_view() : v.substr(slash);

    const size_t at = auth.rfind('@');
    if (at != std::string_view::npos) auth = auth.substr(at + 1);
    if (auth.empty()) return u;

    std::string host;
    bool        ipv6 = false;
    std::uint16_t port = u.port;

    if (auth.front() == '[') {
        const size_t rb = auth.find(']');
        if (rb == std::string_view::npos) return u;
        host.assign(auth.substr(1, rb - 1));
        ipv6 = true;
        if (rb + 1 < auth.size() && auth[rb + 1] == ':') {
            if (!parsePortStr(auth.substr(rb + 2), port)) return u;
        }
    } else {
        const size_t colon = auth.find(':');
        if (colon != std::string_view::npos && auth.find(':', colon + 1) == std::string_view::npos) {
            host.assign(auth.substr(0, colon));
            if (!parsePortStr(auth.substr(colon + 1), port)) return u;
        } else {
            host.assign(auth); // 无端口（或未加括号的裸 IPv6，交给系统解析）
        }
    }
    if (host.empty()) return u;

    u.host = host;
    u.port = port;
    u.authority = ipv6 ? ("[" + host + "]") : host;
    if (port != (u.secure ? 443 : 80)) u.authority += ":" + std::to_string(static_cast<unsigned>(port));
    u.originKey = u.scheme + "://" + asciiLower(host) + ":" + std::to_string(static_cast<unsigned>(port));
    u.path = percentEncodePath(rest.empty() ? std::string_view("/") : rest);
    u.valid = true;
    return u;
}

std::string resolveUrl(const Url& base, std::string_view loc) {
    const std::string l = trimAscii(loc);
    if (l.empty()) return std::string();
    if (l.rfind("http://", 0) == 0 || l.rfind("https://", 0) == 0) return l;
    if (l.rfind("//", 0) == 0) return base.scheme + ":" + l;
    if (l[0] == '/') return base.scheme + "://" + base.authority + l;

    std::string dir = base.path;
    const size_t q = dir.find('?');
    if (q != std::string::npos) dir.resize(q);
    const size_t sl = dir.rfind('/');
    dir = (sl == std::string::npos) ? std::string("/") : dir.substr(0, sl + 1);
    if (dir.empty()) dir = "/";
    return base.scheme + "://" + base.authority + dir + l;
}

// ------------------------------------------------------------------ 错误文本

std::string errText(DWORD code) {
    const char* m = "unknown error";
    switch (code) {
        case ERROR_WINHTTP_TIMEOUT:                  m = "timeout"; break;
        case ERROR_WINHTTP_NAME_NOT_RESOLVED:        m = "dns resolve failed"; break;
        case ERROR_WINHTTP_CANNOT_CONNECT:           m = "cannot connect"; break;
        case ERROR_WINHTTP_CONNECTION_ERROR:         m = "connection error"; break;
        case ERROR_WINHTTP_INVALID_URL:              m = "invalid url"; break;
        case ERROR_WINHTTP_UNRECOGNIZED_SCHEME:      m = "unrecognized scheme"; break;
        case ERROR_WINHTTP_SECURE_FAILURE:           m = "tls/cert failure"; break;
        case ERROR_WINHTTP_INVALID_SERVER_RESPONSE:  m = "invalid server response"; break;
        case ERROR_WINHTTP_OPERATION_CANCELLED:      m = "operation cancelled"; break;
        case ERROR_WINHTTP_RESEND_REQUEST:           m = "resend request"; break;
        case ERROR_WINHTTP_INCORRECT_HANDLE_TYPE:    m = "incorrect handle type"; break;
        case ERROR_INVALID_PARAMETER:                m = "invalid parameter"; break;
        case ERROR_NOT_ENOUGH_MEMORY:                m = "out of memory"; break;
        default: break;
    }
    return std::string(m) + " (winhttp " + std::to_string(static_cast<unsigned long>(code)) + ")";
}

// ------------------------------------------------------------------ 全局 Cookie

std::mutex  g_cookieMutex;
std::string g_cookie;

// ------------------------------------------------------------------ 响应头

void readRawHeaders(HINTERNET req, std::vector<std::pair<std::string, std::string>>& out) {
    DWORD bytes = 0;
    ::WinHttpQueryHeaders(req, WINHTTP_QUERY_RAW_HEADERS_CRLF, WINHTTP_HEADER_NAME_BY_INDEX,
                          WINHTTP_NO_OUTPUT_BUFFER, &bytes, WINHTTP_NO_HEADER_INDEX);
    if (bytes == 0) return;

    std::wstring buf(static_cast<size_t>(bytes) / sizeof(wchar_t) + 2, L'\0');
    DWORD got = static_cast<DWORD>(buf.size() * sizeof(wchar_t));
    if (!::WinHttpQueryHeaders(req, WINHTTP_QUERY_RAW_HEADERS_CRLF, WINHTTP_HEADER_NAME_BY_INDEX,
                               buf.data(), &got, WINHTTP_NO_HEADER_INDEX))
        return;
    buf.resize(static_cast<size_t>(got) / sizeof(wchar_t));

    const std::string raw = wideToUtf8(buf);
    size_t pos = 0;
    bool   firstLine = true;
    while (pos < raw.size()) {
        size_t nl = raw.find('\n', pos);
        std::string line = raw.substr(pos, (nl == std::string::npos) ? std::string::npos : nl - pos);
        pos = (nl == std::string::npos) ? raw.size() : nl + 1;
        while (!line.empty() && (line.back() == '\r' || line.back() == '\n' || line.back() == '\0')) line.pop_back();
        if (line.empty()) continue;
        if (firstLine) {
            firstLine = false;
            if (line.rfind("HTTP/", 0) == 0) continue; // 状态行
        }
        const size_t c = line.find(':');
        if (c == std::string::npos) continue;
        std::string name = asciiLower(trimAscii(std::string_view(line).substr(0, c)));
        std::string value = trimAscii(std::string_view(line).substr(c + 1));
        if (name.empty()) continue;
        out.emplace_back(std::move(name), std::move(value));
    }
}

} // namespace

// ------------------------------------------------------------------ 超时看门狗
//
// 实测：这台机器上的 WinHTTP 会忽略 WinHttpSetTimeouts 的 connect 超时，
// 对不可达地址固定等满约 4000ms 才回 ERROR_WINHTTP_TIMEOUT —— 也就是说
// 光靠 SetTimeouts 无法保证 req.timeoutMs 是上限。
// 已验证跨线程 WinHttpCloseHandle 能立刻打断阻塞中的调用（返回 12017
// ERROR_WINHTTP_OPERATION_CANCELLED），所以这里用一个小看门狗兜底。
namespace {

class CallWatchdog {
public:
    CallWatchdog() = default;
    CallWatchdog(const CallWatchdog&) = delete;
    CallWatchdog& operator=(const CallWatchdog&) = delete;
    ~CallWatchdog() { stop(); }

    // 对 h 起一个 deadline 看门狗；超时后从看门狗线程关掉 h。
    void arm(HINTERNET h, unsigned long long deadline) {
        stop();
        target_.store(h, std::memory_order_release);
        deadline_.store(deadline, std::memory_order_release);
        fireTime_.store(0, std::memory_order_release);
        armed_.store(true, std::memory_order_release);
        worker_ = std::thread([this] { loop(); });
    }

    // 取消看门狗；返回它是否真的掐过句柄（调用方据此判断本次失败是不是超时）。
    bool stop() {
        bool fired = fireTime_.load(std::memory_order_acquire) != 0;
        if (worker_.joinable()) {
            armed_.store(false, std::memory_order_release);
            worker_.join();
        }
        return fired;
    }

    bool fired() const { return fireTime_.load(std::memory_order_acquire) != 0; }

    // 传输有进展时把 deadline 往后推（慢但活着的下载不算超时）
    void extend(unsigned long long deadline) {
        if (worker_.joinable() && !fired())
            deadline_.store(deadline, std::memory_order_release);
    }

private:
    void loop() {
        while (armed_.load(std::memory_order_acquire)) {
            const unsigned long long now = ::GetTickCount64();
            const unsigned long long dl = deadline_.load(std::memory_order_acquire);
            if (now >= dl) {
                HINTERNET h = target_.load(std::memory_order_acquire);
                if (h) ::WinHttpCloseHandle(h);
                fireTime_.store(now ? now : 1, std::memory_order_release);
                return;
            }
            ::Sleep(static_cast<DWORD>(dl - now > 20 ? 20 : (dl - now > 0 ? dl - now : 1)));
        }
    }

    std::thread               worker_;
    std::atomic<HINTERNET>    target_{ nullptr };
    std::atomic<unsigned long long> deadline_{ 0 };
    std::atomic<unsigned long long> fireTime_{ 0 };
    std::atomic<bool>         armed_{ false };
};

} // namespace

// ------------------------------------------------------------------ headerValue

std::string HttpResponse::headerValue(std::string_view name) const {
    for (const auto& kv : headers)
        if (iequals(kv.first, name)) return kv.second;
    return std::string();
}

// ------------------------------------------------------------------ httpPerform

HttpResponse httpPerform(const HttpRequest& req) {
    HttpResponse resp;

    std::string curUrl = trimAscii(req.url);
    Url         u = parseUrl(curUrl);
    if (!u.valid) {
        resp.error = "invalid url: " + req.url;
        return resp;
    }
    resp.finalUrl = curUrl;

    std::string method = req.method.empty() ? std::string("GET") : req.method;
    std::string body = req.body;

    int timeout = req.timeoutMs > 0 ? req.timeoutMs : 20000;
    if (timeout < 500) timeout = 500;

    bool haveCookieHeader = false;
    bool haveAcceptEnc = false;
    bool haveContentType = false;
    for (const auto& kv : req.headers) {
        if (iequals(kv.first, "cookie")) haveCookieHeader = true;
        else if (iequals(kv.first, "accept-encoding")) haveAcceptEnc = true;
        else if (iequals(kv.first, "content-type")) haveContentType = true;
    }
    std::string autoCookie = haveCookieHeader ? std::string() : httpGlobalCookieSnapshot();

    const std::wstring ua = utf8ToWide(kDefaultUA);
    Handle session(::WinHttpOpen(ua.c_str(),
                                 req.noProxy ? WINHTTP_ACCESS_TYPE_NO_PROXY : WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                                 WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0));
    if (!session) {
        resp.error = "WinHttpOpen failed: " + errText(::GetLastError());
        return resp;
    }

    const int tResolve = (timeout / 4) > 0 ? timeout / 4 : 1;    const int tConnect = (timeout / 2) > 0 ? timeout / 2 : 1;
    ::WinHttpSetTimeouts(session.get(), tResolve, tConnect, timeout, timeout);
    {
        // WinHTTP 默认连接重试 3 次，会把 connect 超时放大成 4 倍；
        // 这里不重试，保证 timeoutMs 是真的上限。
        DWORD retries = 0;
        ::WinHttpSetOption(session.get(), WINHTTP_OPTION_CONNECT_RETRIES, &retries, sizeof(retries));
    }
    const unsigned long long deadline = ::GetTickCount64() + static_cast<unsigned long long>(timeout);

    // 每跳按剩余预算重设 send/receive：resolve+connect 用掉的时间不再另外白给。
    // 四个相位都给「剩余预算」而不是分摊值 —— WinHTTP 的四个超时是每个相位
    // 独立计时的，分摊会让总耗时变成几倍；给剩余量则任一相位卡住就吃掉整个
    // 预算，整体耗时 ≈ timeoutMs。
    auto applyRemainingBudget = [&](HINTERNET s) {
        const unsigned long long now = ::GetTickCount64();
        int remain = (now < deadline) ? static_cast<int>(deadline - now) : 0;
        if (remain < 200) remain = 200;
        ::WinHttpSetTimeouts(s, remain, remain, remain, remain);
    };

    bool decompOk = false;

    for (int hop = 0; hop <= kMaxRedirects; ++hop) {
        resp.finalUrl = curUrl;

        const std::wstring hostW = utf8ToWide(u.host);
        const std::wstring pathW = utf8ToWide(u.path.empty() ? std::string("/") : u.path);
        const std::wstring methodW = utf8ToWide(method);

        Handle conn(::WinHttpConnect(session.get(), hostW.c_str(), u.port, 0));
        if (!conn) {
            resp.error = "connect " + u.host + ":" + std::to_string(static_cast<unsigned>(u.port)) +
                         " failed: " + errText(::GetLastError());
            return resp;
        }

        Handle request(::WinHttpOpenRequest(conn.get(), methodW.c_str(), pathW.c_str(), nullptr,
                                            WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                            u.secure ? WINHTTP_FLAG_SECURE : 0));
        if (!request) {
            resp.error = "WinHttpOpenRequest failed: " + errText(::GetLastError());
            return resp;
        }

        if (u.secure && req.insecureTls) {
            DWORD flags = SECURITY_FLAG_IGNORE_UNKNOWN_CA | SECURITY_FLAG_IGNORE_CERT_DATE_INVALID |
                          SECURITY_FLAG_IGNORE_CERT_CN_INVALID | SECURITY_FLAG_IGNORE_CERT_WRONG_USAGE;
            if (!::WinHttpSetOption(request.get(), WINHTTP_OPTION_SECURITY_FLAGS, &flags, sizeof(flags))) {
                // 老系统上只允许在 session 层设置，退一步再试
                ::WinHttpSetOption(session.get(), WINHTTP_OPTION_SECURITY_FLAGS, &flags, sizeof(flags));
            }
        }

        {
            // 重定向自己跟，才能改写 Cookie / method
            DWORD never = WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
            if (!::WinHttpSetOption(request.get(), WINHTTP_OPTION_REDIRECT_POLICY, &never, sizeof(never)))
                ::WinHttpSetOption(session.get(), WINHTTP_OPTION_REDIRECT_POLICY, &never, sizeof(never));
        }

        {
            // 关掉 WinHTTP 自带的 cookie 容器：Cookie 由我们自己统一管，
            // 不需要它把 Set-Cookie 吞进会话里。
            DWORD f = WINHTTP_DISABLE_COOKIES;
            ::WinHttpSetOption(session.get(), WINHTTP_OPTION_DISABLE_FEATURE, &f, sizeof(f));
        }

        {
            // 每个请求句柄都要重设：重定向会新建 handle，选项不继承
            DWORD dz = WINHTTP_DECOMPRESSION_FLAG_ALL;
            decompOk = ::WinHttpSetOption(request.get(), WINHTTP_OPTION_DECOMPRESSION, &dz, sizeof(dz)) != FALSE;
        }

        auto addHeader = [&](std::string_view name, std::string_view value) -> bool {
            std::string n = trimAscii(name);
            std::string v = trimAscii(value);
            if (n.empty()) return true;
            std::wstring line = utf8ToWide(n) + L": " + utf8ToWide(v);
            return ::WinHttpAddRequestHeaders(request.get(), line.c_str(),
                                              static_cast<DWORD>(line.size()), WINHTTP_ADDREQ_FLAG_ADD) != FALSE;
        };

        bool uaSent = false;
        for (const auto& kv : req.headers) {
            if (!addHeader(kv.first, kv.second)) {
                resp.error = "add header '" + kv.first + "' failed: " + errText(::GetLastError());
                return resp;
            }
            if (!uaSent && iequals(kv.first, "user-agent")) uaSent = true;
        }
        if (!uaSent) addHeader("User-Agent", kDefaultUA);
        if (!haveCookieHeader && !autoCookie.empty()) addHeader("Cookie", autoCookie);
        if (decompOk && !haveAcceptEnc) addHeader("Accept-Encoding", "gzip, deflate");
        if (!req.contentType.empty() && !haveContentType) addHeader("Content-Type", req.contentType);

        void* bodyPtr = body.empty() ? static_cast<void*>(nullptr) : static_cast<void*>(body.data());
        const DWORD bodyLen = static_cast<DWORD>(body.size());

        applyRemainingBudget(session.get());
        CallWatchdog wd;
        wd.arm(request.get(), deadline);
        const BOOL sent = ::WinHttpSendRequest(request.get(), WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                                               bodyPtr, bodyLen, bodyLen, 0);
        const DWORD sendErr = sent ? 0 : ::GetLastError();
        const bool wdFiredSend = wd.stop();
        if (wdFiredSend) request.detach(); // 句柄已被看门狗关掉，避免二次 CloseHandle
        if (!sent) {
            if (wdFiredSend || sendErr == ERROR_WINHTTP_TIMEOUT || sendErr == ERROR_WINHTTP_OPERATION_CANCELLED)
                resp.error = "send request timed out within " + std::to_string(timeout) + "ms";
            else
                resp.error = "send request failed: " + errText(sendErr);
            return resp;
        }

        applyRemainingBudget(session.get());
        wd.arm(request.get(), deadline);
        const BOOL recvd = ::WinHttpReceiveResponse(request.get(), nullptr);
        const DWORD recvErr = recvd ? 0 : ::GetLastError();
        const bool wdFiredRecv = wd.stop();
        if (wdFiredRecv) request.detach();
        if (!recvd) {
            if (wdFiredRecv || recvErr == ERROR_WINHTTP_TIMEOUT || recvErr == ERROR_WINHTTP_OPERATION_CANCELLED)
                resp.error = "receive response timed out within " + std::to_string(timeout) + "ms";
            else
                resp.error = "receive response failed: " + errText(recvErr);
            return resp;
        }

        DWORD status = 0;
        DWORD sz = sizeof(status);
        if (!::WinHttpQueryHeaders(request.get(), WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                   WINHTTP_HEADER_NAME_BY_INDEX, &status, &sz, WINHTTP_NO_HEADER_INDEX)) {
            resp.error = "query status code failed: " + errText(::GetLastError());
            return resp;
        }

        std::vector<std::pair<std::string, std::string>> hdrs;
        readRawHeaders(request.get(), hdrs);

        // ---- 手动重定向 ----
        if (req.followRedirect && status >= 300 && status < 400 && hop < kMaxRedirects) {
            std::string loc;
            for (const auto& kv : hdrs)
                if (iequals(kv.first, "location")) { loc = kv.second; break; }

            if (!loc.empty()) {
                const std::string next = resolveUrl(u, loc);
                const Url nu = parseUrl(next);
                if (!nu.valid) {
                    resp.status = static_cast<int>(status);
                    resp.headers = std::move(hdrs);
                    resp.error = "bad redirect target: " + loc;
                    return resp;
                }
                if (status != 307 && status != 308) {
                    if (!iequals(method, "HEAD")) method = "GET";
                    body.clear();
                }
                if (nu.originKey != u.originKey) autoCookie.clear(); // 跨域不带 Cookie
                u = nu;
                curUrl = next;
                continue;
            }
        }

        resp.status = static_cast<int>(status);
        resp.headers = std::move(hdrs);

        std::string out;
        std::vector<char> chunk(64 * 1024);
        // 读响应体阶段重新按 timeoutMs 给满预算：这里可能是个大文件，
        // 不能拿“剩余预算”去卡它（前面的重定向已经花掉多少与此无关）。
        ::WinHttpSetTimeouts(session.get(), tResolve, tConnect, timeout, timeout);
        wd.arm(request.get(), ::GetTickCount64() + static_cast<unsigned long long>(timeout));
        for (;;) {
            DWORD got = 0;
            if (!::WinHttpReadData(request.get(), chunk.data(), static_cast<DWORD>(chunk.size()), &got)) {
                const DWORD rdErr = ::GetLastError();
                if (wd.stop()) {
                    request.detach();
                    resp.error = "read body timed out within " + std::to_string(timeout) + "ms";
                } else if (rdErr == ERROR_WINHTTP_TIMEOUT || rdErr == ERROR_WINHTTP_OPERATION_CANCELLED) {
                    resp.error = "read body timed out within " + std::to_string(timeout) + "ms";
                } else {
                    resp.error = "read body failed: " + errText(rdErr);
                }
                break;
            }
            if (got == 0) break;
            out.append(chunk.data(), static_cast<size_t>(got));
            // 有进展就把看门狗往后推：慢但一直有数据的传输不算超时
            wd.extend(::GetTickCount64() + static_cast<unsigned long long>(timeout));
        }
        if (wd.stop()) request.detach();
        resp.body = std::move(out);
        resp.ok = resp.error.empty() && status >= 200 && status < 300;
        return resp;
    }

    resp.error = "too many redirects (> " + std::to_string(kMaxRedirects) + ")";
    return resp;
}

// ------------------------------------------------------------------ 便捷封装

namespace {

HttpRequest makeGetRequest(const std::string& url, const std::string& cookie, bool json) {
    HttpRequest r;
    r.url = url;
    r.method = "GET";
    r.timeoutMs = 20000;
    r.followRedirect = true;
    r.insecureTls = true;
    r.noProxy = true;
    r.headers.emplace_back("Referer", kDefaultReferer);
    r.headers.emplace_back("User-Agent", kDefaultUA);
    if (json) r.headers.emplace_back("Accept", "application/json, text/plain, */*");
    if (!cookie.empty()) r.headers.emplace_back("Cookie", cookie);
    return r;
}

} // namespace

HttpResponse httpGet(const std::string& url, const std::string& cookie) {
    return httpPerform(makeGetRequest(url, cookie, false));
}

HttpResponse httpGetJson(const std::string& url, const std::string& cookie) {
    return httpPerform(makeGetRequest(url, cookie, true));
}

void httpGlobalCookie(std::string cookie) {
    std::lock_guard<std::mutex> lk(g_cookieMutex);
    g_cookie = std::move(cookie);
}

std::string httpGlobalCookieSnapshot() {
    std::lock_guard<std::mutex> lk(g_cookieMutex);
    return g_cookie;
}

} // namespace bd
