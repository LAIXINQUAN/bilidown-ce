// core/http.cpp — libcurl 客户端实现
//   * HTTPS（insecureTls 可关掉证书校验，走 Schannel 后端）
//   * 手写 URL 解析（支持 [::1] 字面量 / 非 ASCII 路径 percent 编码）
//   * 手动重定向（最多 8 跳，跨域自动丢 Cookie，307/308 保留 method+body）
//   * 全局 Cookie（std::mutex 保护）
//   * gzip/deflate 交给 libcurl 自己解压（CURLOPT_ACCEPT_ENCODING，已静态链 zlib）
//   * 全程 RAII，不抛异常，失败写 resp.error
#include "core/http.h"

#include <curl/curl.h>

#include <algorithm>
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
constexpr int kMaxRedirects = 8;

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

std::string urlString(const Url& u) { return u.scheme + "://" + u.authority + u.path; }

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

// ------------------------------------------------------------------ curl 基础设施

void ensureCurl() {
    static std::once_flag once;
    std::call_once(once, [] { ::curl_global_init(CURL_GLOBAL_DEFAULT); });
}

// CURLcode → 人话。未列出的走 curl_easy_strerror。
std::string curlErr(CURLcode c) {
    switch (c) {
        case CURLE_OPERATION_TIMEDOUT:        return "timeout";
        case CURLE_COULDNT_RESOLVE_HOST:      return "dns resolve failed";
        case CURLE_COULDNT_RESOLVE_PROXY:     return "proxy resolve failed";
        case CURLE_COULDNT_CONNECT:           return "cannot connect";
        case CURLE_SSL_CONNECT_ERROR:         return "tls handshake failed";
        case CURLE_PEER_FAILED_VERIFICATION:  return "tls/cert failure";
        case CURLE_URL_MALFORMAT:             return "invalid url";
        case CURLE_UNSUPPORTED_PROTOCOL:      return "unrecognized scheme";
        case CURLE_GOT_NOTHING:               return "empty server response";
        case CURLE_RECV_ERROR:                return "connection error";
        case CURLE_SEND_ERROR:                return "send failed";
        case CURLE_PARTIAL_FILE:              return "incomplete body";
        case CURLE_WRITE_ERROR:               return "write body failed";
        case CURLE_OUT_OF_MEMORY:             return "out of memory";
        case CURLE_ABORTED_BY_CALLBACK:       return "operation cancelled";
        case CURLE_TOO_MANY_REDIRECTS:        return "too many redirects";
        default: break;
    }
    return std::string(::curl_easy_strerror(c)) + " (curl " + std::to_string(static_cast<int>(c)) + ")";
}

// CURL* 的 RAII。每个请求跳一次，用完即毁。
struct CurlHandle {
    CURL* h = nullptr;
    CurlHandle() : h(::curl_easy_init()) {}
    CurlHandle(const CurlHandle&) = delete;
    CurlHandle& operator=(const CurlHandle&) = delete;
    ~CurlHandle() { if (h) ::curl_easy_cleanup(h); }
    explicit operator bool() const { return h != nullptr; }
};

// curl_slist 的 RAII：头表必须活到 perform 结束。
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

// 响应头收集。curl 会把状态行和空行也喂进来，这里只留 "name: value"。
struct HeaderSink {
    int status = 0;
    bool sawStatus = false;
    std::vector<std::pair<std::string, std::string>> headers;
};

size_t headerCb(char* buffer, size_t size, size_t nitems, void* userdata) {
    auto* sink = static_cast<HeaderSink*>(userdata);
    const size_t n = size * nitems;
    std::string line(buffer, n);
    while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) line.pop_back();
    if (line.empty()) return n;

    if (line.rfind("HTTP/", 0) == 0) {           // 状态行：HTTP/1.1 200 OK
        const size_t sp = line.find(' ');
        if (sp != std::string::npos) {
            int code = 0;
            for (size_t i = sp + 1; i < line.size() && line[i] >= '0' && line[i] <= '9'; ++i)
                code = code * 10 + (line[i] - '0');
            if (code >= 100) { sink->status = code; sink->sawStatus = true; }
        }
        return n;
    }

    const size_t c = line.find(':');
    if (c == std::string::npos) return n;        // HTTP/2 伪头之类的残留
    std::string name = asciiLower(trimAscii(std::string_view(line).substr(0, c)));
    std::string value = trimAscii(std::string_view(line).substr(c + 1));
    if (name.empty() || name[0] == ':') return n;
    sink->headers.emplace_back(std::move(name), std::move(value));
    return n;
}

size_t writeCb(char* ptr, size_t size, size_t nmemb, void* userdata) {
    auto* out = static_cast<std::string*>(userdata);
    const size_t n = size * nmemb;
    out->append(ptr, n);
    return n;
}

} // namespace

// ------------------------------------------------------------------ 全局 Cookie

std::mutex  g_cookieMutex;
std::string g_cookie;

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
    bool haveContentType = false;
    // accept-encoding 不自己加进 header 列表（见下面的 add 循环里那条 continue），
    // 统一走 CURLOPT_ACCEPT_ENCODING：那条既发头又让 curl 自己解压，
    // 两边都加会出现重复头，而且解压就成了我们自己的活。
    std::string acceptEnc = "gzip, deflate";
    for (const auto& kv : req.headers) {
        if (iequals(kv.first, "cookie")) haveCookieHeader = true;
        else if (iequals(kv.first, "accept-encoding")) acceptEnc = trimAscii(kv.second);
        else if (iequals(kv.first, "content-type")) haveContentType = true;
    }
    std::string autoCookie = haveCookieHeader ? std::string() : httpGlobalCookieSnapshot();

    ensureCurl();

    // curl 的超时语义与 WinHTTP 不同：CONNECTTIMEOUT 管建连，LOW_SPEED 管「建连后多久没有
    // 新数据」。两者合起来正好是原来那套「timeoutMs 是上界、但有进展就继续」的行为，
    // 不需要再自己起看门狗线程。
    const long lowSpeedSec = std::max(1, timeout / 1000);

    for (int hop = 0; hop <= kMaxRedirects; ++hop) {
        resp.finalUrl = curUrl;

        CurlHandle curl;
        if (!curl) {
            resp.error = "curl_easy_init failed";
            return resp;
        }
        CURL* h = curl.h;

        HeaderList hdrs;
        bool uaSent = false;
        for (const auto& kv : req.headers) {
            const std::string n = trimAscii(kv.first);
            if (n.empty()) continue;
            if (iequals(n, "accept-encoding")) continue;   // 交给 CURLOPT_ACCEPT_ENCODING
            if (!hdrs.add(n + ": " + trimAscii(kv.second))) {
                resp.error = "add header '" + kv.first + "' failed";
                return resp;
            }
            if (iequals(n, "user-agent")) uaSent = true;
        }
        if (!uaSent && !hdrs.add(std::string("User-Agent: ") + kDefaultUA)) {
            resp.error = "add header 'user-agent' failed";
            return resp;
        }
        if (!haveCookieHeader && !autoCookie.empty() && !hdrs.add("Cookie: " + autoCookie)) {
            resp.error = "add header 'cookie' failed";
            return resp;
        }
        if (!req.contentType.empty() && !haveContentType &&
            !hdrs.add("Content-Type: " + trimAscii(req.contentType))) {
            resp.error = "add header 'content-type' failed";
            return resp;
        }
        if (!body.empty()) hdrs.add("Expect:");   // 别让 curl 发 100-continue

        HeaderSink sink;
        std::string out;

        ::curl_easy_setopt(h, CURLOPT_URL, urlString(u).c_str());
        ::curl_easy_setopt(h, CURLOPT_HTTPHEADER, hdrs.get());
        ::curl_easy_setopt(h, CURLOPT_HEADERFUNCTION, headerCb);
        ::curl_easy_setopt(h, CURLOPT_HEADERDATA, &sink);
        ::curl_easy_setopt(h, CURLOPT_WRITEFUNCTION, writeCb);
        ::curl_easy_setopt(h, CURLOPT_WRITEDATA, &out);
        ::curl_easy_setopt(h, CURLOPT_NOSIGNAL, 1L);
        ::curl_easy_setopt(h, CURLOPT_CONNECTTIMEOUT_MS, static_cast<long>(timeout));
        ::curl_easy_setopt(h, CURLOPT_LOW_SPEED_LIMIT, 1L);
        ::curl_easy_setopt(h, CURLOPT_LOW_SPEED_TIME, lowSpeedSec);
        ::curl_easy_setopt(h, CURLOPT_ACCEPT_ENCODING, acceptEnc.c_str());
        // 重定向自己跟：只有自己跟才能按跨域丢 Cookie、307/308 保留 body
        ::curl_easy_setopt(h, CURLOPT_FOLLOWLOCATION, 0L);
        if (req.insecureTls) {
            ::curl_easy_setopt(h, CURLOPT_SSL_VERIFYPEER, 0L);
            ::curl_easy_setopt(h, CURLOPT_SSL_VERIFYHOST, 0L);
#ifdef CURLSSLOPT_NO_REVOKE
            ::curl_easy_setopt(h, CURLOPT_SSL_OPTIONS, (long)CURLSSLOPT_NO_REVOKE);
#endif
        }
        if (req.noProxy) {
            ::curl_easy_setopt(h, CURLOPT_PROXY, "");     // 空串 = 直连
            ::curl_easy_setopt(h, CURLOPT_NOPROXY, "*");
        }

        if (!body.empty()) {
            ::curl_easy_setopt(h, CURLOPT_POSTFIELDS, body.data());
            ::curl_easy_setopt(h, CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(body.size()));
            ::curl_easy_setopt(h, CURLOPT_CUSTOMREQUEST, method.c_str());
        } else if (!iequals(method, "GET")) {
            ::curl_easy_setopt(h, CURLOPT_CUSTOMREQUEST, method.c_str());
            ::curl_easy_setopt(h, CURLOPT_POSTFIELDS, "");          // 让 curl 不自己塞 Content-Length
            ::curl_easy_setopt(h, CURLOPT_POSTFIELDSIZE, 0L);
            if (iequals(method, "HEAD")) ::curl_easy_setopt(h, CURLOPT_NOBODY, 1L);
        }

        const CURLcode rc = ::curl_easy_perform(h);

        if (rc != CURLE_OK) {
            if (rc == CURLE_OPERATION_TIMEDOUT)
                resp.error = "request timed out within " + std::to_string(timeout) + "ms";
            else
                resp.error = std::string("request failed: ") + curlErr(rc);
            return resp;
        }

        long status = 0;
        ::curl_easy_getinfo(h, CURLINFO_RESPONSE_CODE, &status);
        if (status <= 0) status = sink.status;

        // ---- 手动重定向 ----
        if (req.followRedirect && status >= 300 && status < 400 && hop < kMaxRedirects) {
            std::string loc;
            for (const auto& kv : sink.headers)
                if (iequals(kv.first, "location")) { loc = kv.second; break; }

            if (!loc.empty()) {
                const std::string next = resolveUrl(u, loc);
                const Url nu = parseUrl(next);
                if (!nu.valid) {
                    resp.status = static_cast<int>(status);
                    resp.headers = std::move(sink.headers);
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
        resp.headers = std::move(sink.headers);
        resp.body = std::move(out);
        resp.ok = status >= 200 && status < 300;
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
