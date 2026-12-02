// bili/api.cpp —— B站 Web API 客户端（对齐 iuroc/bilidown 的 server/bilibili/*.go）
//
// 设计约定：
//   * 所有请求显式带 Referer / Origin / UA / Accept / Cookie（不依赖 http.cpp 的默认头），
//     这样 core/http 无论谁实现，行为都是确定的。
//   * 一律走 httpPerform()，自己组 header；这样 resolveShortLink 能精确控制是否跟随重定向。
//   * apiCall() 按契约只读 JSON 的 `data` 字段。B站的 PGC 接口（season）返回的是 `result`
//     而非 `data`，属于契约缺口：本文件内部用 apiCallResult() 这个 static 辅助函数补上，
//     不修改任何 .h。
//   * 扫码登录的两个接口在 passport.bilibili.com，不在 api.bilibili.com；同样用内部辅助
//     函数（httpJsonGet）直连完整 URL，绕开 apiCall 的固定 base。

#include "bili/api.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <regex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "bili/wbi.h"
#include "core/http.h"
#include "core/json.h"
#include "core/log.h"
#include "core/str.h"

namespace bd {
namespace {

constexpr std::string_view kApiBase  = "https://api.bilibili.com";
constexpr std::string_view kPassport = "https://passport.bilibili.com";
constexpr std::string_view kReferer  = "https://www.bilibili.com";
constexpr std::string_view kUserAgent =
    "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) "
    "Chrome/131.0.0.0 Safari/537.36";

// ---------------------------------------------------------------- 基础小工具

std::string cookieOf(const std::string& cookie) {
    return cookie.empty() ? httpGlobalCookieSnapshot() : cookie;
}

std::string headerOf(const std::vector<std::pair<std::string, std::string>>& hs, std::string_view name) {
    const std::string want(name);
    for (const auto& kv : hs) {
        if (lowerAscii(kv.first) == want) return kv.second;
    }
    return {};
}

// 发一个 GET，带全 B站需要的头。
HttpResponse getWith(const std::string& url, const std::string& cookie, bool followRedirect = true,
                     std::string_view accept = "application/json, text/plain, */*") {
    HttpRequest req;
    req.method         = "GET";
    req.url            = url;
    req.followRedirect = followRedirect;
    req.timeoutMs      = 20000;
    req.headers.emplace_back("Referer", std::string(kReferer));
    req.headers.emplace_back("Origin", std::string(kReferer));
    req.headers.emplace_back("User-Agent", std::string(kUserAgent));
    req.headers.emplace_back("Accept", std::string(accept));
    req.headers.emplace_back("Accept-Language", "zh-CN,zh;q=0.9,en;q=0.8");
    if (!cookie.empty()) req.headers.emplace_back("Cookie", cookie);
    return httpPerform(req);
}

// ---------------------------------------------------------------- JSON 取值

int64_t intFromJson(const JsonPtr& v, int64_t def) {
    if (!v) return def;
    if (v->isNumber()) return v->asInt(def);
    if (v->isString()) {
        const std::string s = v->asString();
        if (s.empty()) return def;
        return (int64_t)::strtoll(s.c_str(), nullptr, 10);
    }
    if (v->isBool()) return v->asBool() ? 1 : 0;
    return def;
}

std::string strFromJson(const JsonPtr& v, std::string_view def = "") {
    if (!v) return std::string(def);
    if (v->isString()) return v->asString(def);
    return std::string(def);
}

JsonPtr subOf(const JsonPtr& j, const char* key) {
    if (!j || !j->isObject()) return nullptr;
    return j->get(key);
}

int64_t intAt(const JsonPtr& j, const char* key, int64_t def = 0) {
    return intFromJson(subOf(j, key), def);
}

std::string strAt(const JsonPtr& j, const char* key, std::string_view def = "") {
    return strFromJson(subOf(j, key), def);
}

// ---------------------------------------------------------------- 原始 JSON 请求

struct RawResp {
    bool        transportOk = false;   // HTTP 2xx 且 body 非空且能解析成 JSON 对象
    int         code        = -1;
    std::string message;
    JsonPtr     root;
    // 响应头原样保留。扫码登录的凭据除了可能出现在 data.url 里，也一定会以
    // Set-Cookie 的形式下发；data.url 为空时就只能从这里取。
    std::vector<std::pair<std::string, std::string>> headers;
};

RawResp httpJsonGet(const std::string& fullUrl, const std::string& cookie) {
    RawResp rr;
    HttpResponse res = getWith(fullUrl, cookie);
    rr.headers = res.headers;
    if (res.body.empty()) {
        rr.message = res.error.empty() ? "空响应" : res.error;
        return rr;
    }
    JsonPtr root = JsonValue::parse(res.body);
    if (!root || !root->isObject()) {
        rr.message = res.ok ? "响应不是 JSON 对象" : (res.error.empty() ? "响应解析失败" : res.error);
        return rr;
    }
    rr.root        = root;
    rr.transportOk = res.ok;
    rr.code        = (int)intFromJson(root->get("code"), -1);
    rr.message     = strAt(root, "message");
    if (rr.message.empty() && !res.ok && !res.error.empty()) rr.message = res.error;
    return rr;
}

// api.bilibili.com + path，可选 wbi 签名
RawResp requestApi(const std::string& path, std::vector<std::pair<std::string, std::string>> params,
                   bool sign, const std::string& cookie) {
    std::string url = std::string(kApiBase) + path;

    std::string query;
    if (sign) {
        const std::string mixin = fetchMixinKey(cookie);
        if (!mixin.empty()) {
            query = wbiSign(std::move(params), mixin, 0);
        } else if (!params.empty()) {
            // 拿不到 mixinKey 时降级成普通 query，至少还能试一次（不签名的接口通常也收）
            query = queryEncode(params);
        }
    } else if (!params.empty()) {
        query = queryEncode(params);
    }
    if (!query.empty()) url += "?" + query;

    return httpJsonGet(url, cookie);
}

// apiCall 只认 `data`；PGC 接口返回 `result`，这里补一个读 `result` 的入口。
ApiResult apiCallResult(const std::string& path, const std::vector<std::pair<std::string, std::string>>& params,
                        bool sign) {
    ApiResult r;
    const std::string cookie = cookieOf({});
    RawResp raw = requestApi(path, params, sign, cookie);
    if (!raw.root) {
        r.message = raw.message.empty() ? "请求失败" : raw.message;
        return r;
    }
    r.code    = raw.code;
    r.message = raw.message;
    r.data    = subOf(raw.root, "result");
    if (!r.data) r.data = subOf(raw.root, "data");
    r.ok = raw.transportOk && r.code == 0;
    return r;
}

// ---------------------------------------------------------------- URL 扫描

bool isUrlByte(unsigned char c) {
    if (c <= 0x20 || c >= 0x7F) return false;   // 控制符/空格/CJK 全角字符
    switch (c) {
        case '"': case '\'': case '<': case '>': case '`': return false;
        default: return true;
    }
}

bool isTrailingPunct(char c) {
    switch (c) {
        case '.': case ',': case ';': case ':': case '!': case '?':
        case ')': case ']': case '}': case '\'': case '"': case '*':
            return true;
        default: return false;
    }
}

// 从一坨分享文案里把所有 http(s) 链接抠出来（CJK 直接当终止符）
std::vector<std::string> extractUrls(const std::string& text) {
    std::vector<std::string> out;
    size_t i = 0;
    while (i < text.size()) {
        size_t at = std::string::npos;
        if (text.compare(i, 7, "http://") == 0) {
            at = i;
        } else if (text.compare(i, 8, "https://") == 0) {
            at = i;
        }
        if (at == std::string::npos) {
            ++i;
            continue;
        }
        size_t end = at;
        while (end < text.size() && isUrlByte((unsigned char)text[end])) ++end;
        while (end > at && isTrailingPunct(text[end - 1])) --end;
        if (end > at) out.push_back(text.substr(at, end - at));
        i = (end > at) ? end : at + 1;
    }
    return out;
}

std::string hostOf(const std::string& url) {
    size_t p     = url.find("://");
    size_t start = (p == std::string::npos) ? 0 : p + 3;
    size_t end   = url.find_first_of("/?#", start);
    std::string host = url.substr(start, (end == std::string::npos ? url.size() : end) - start);
    size_t atSign = host.rfind('@');
    if (atSign != std::string::npos) host = host.substr(atSign + 1);
    size_t colon = host.find(':');
    if (colon != std::string::npos) host = host.substr(0, colon);
    return lowerAscii(host);
}

bool isShortHost(const std::string& host) {
    return host == "b23.tv" || host == "www.b23.tv" || host == "bili2233.cn" || host == "www.bili2233.cn";
}

const std::regex& reBv() {
    static const std::regex r("BV[0-9A-Za-z]{10}");
    return r;
}
const std::regex& reAv() {
    static const std::regex r("(?:^|[^0-9A-Za-z])[aA][vV]([0-9]{1,12})");
    return r;
}
const std::regex& rePage() {
    static const std::regex r("[?&]p=([0-9]{1,4})");
    return r;
}
const std::regex& reEp() {
    static const std::regex r("ep([0-9]{1,12})");
    return r;
}
const std::regex& reSs() {
    static const std::regex r("ss([0-9]{1,12})");
    return r;
}

// 从任意文本里找 bvid（优先）或 aid
bool scanId(const std::string& text, std::string& bvid, int64_t& aid) {
    std::smatch m;
    if (std::regex_search(text, m, reBv())) {
        bvid = m.str(0);
        return true;
    }
    if (std::regex_search(text, m, reAv())) {
        aid = (int64_t)::strtoll(m.str(1).c_str(), nullptr, 10);
        return aid > 0;
    }
    return false;
}

int scanPage(const std::string& text) {
    std::smatch m;
    if (std::regex_search(text, m, rePage())) {
        int v = (int)::strtol(m.str(1).c_str(), nullptr, 10);
        if (v > 0) return v;
    }
    return -1;
}

// ---------------------------------------------------------------- 模型填充

StreamTrack trackOf(const JsonPtr& item) {
    StreamTrack t;
    if (!item || !item->isObject()) return t;
    t.id        = intAt(item, "id");
    t.codecs    = strAt(item, "codecs");
    t.bandwidth = (int)intAt(item, "bandwidth");
    t.baseUrl   = strAt(item, "baseUrl");
    if (t.baseUrl.empty()) t.baseUrl = strAt(item, "base_url");

    JsonPtr backup = subOf(item, "backupUrl");
    if (!backup) backup = subOf(item, "backup_url");
    if (backup && backup->isArray()) {
        for (const auto& b : backup->items()) {
            const std::string s = strFromJson(b);
            if (!s.empty()) t.backupUrls.push_back(s);
        }
    }
    t.width     = (int)intAt(item, "width");
    t.height    = (int)intAt(item, "height");
    t.frameRate = (int)intAt(item, "frameRate");
    if (t.frameRate == 0) t.frameRate = (int)intAt(item, "frame_rate");

    const std::string lc = lowerAscii(t.codecs);
    t.isAv1  = startsWith(lc, "av01");
    t.isHevc = startsWith(lc, "hev1") || startsWith(lc, "hvc1");
    t.isDolby = t.id >= 126;
    t.is8k    = t.id >= 127;
    // 流体积：playurl 的 dash 条目带 size（缺省 0）。卡片上要显示「audio: 2.46 MB」。
    t.size = intAt(item, "size");
    return t;
}

void fillPages(VideoInfo& vi, const JsonPtr& pages) {
    if (!pages || !pages->isArray()) return;
    for (const auto& p : pages->items()) {
        VideoPage vp;
        vp.page     = (int)intAt(p, "page", 1);
        vp.cid      = intAt(p, "cid");
        vp.title    = strAt(p, "part");
        if (vp.title.empty()) vp.title = strAt(p, "title");
        vp.duration = (int)intAt(p, "duration");
        vi.pages.push_back(std::move(vp));
    }
}

void fillVideoInfo(VideoInfo& vi, const JsonPtr& data) {
    if (!data || !data->isObject()) return;
    vi.bvid        = strAt(data, "bvid");
    vi.aid         = intAt(data, "aid");
    vi.cid         = intAt(data, "cid");
    vi.title       = strAt(data, "title");
    vi.cover       = strAt(data, "pic");
    vi.desc        = strAt(data, "desc");
    vi.pubdate     = intAt(data, "pubdate");
    vi.duration    = (int)intAt(data, "duration");

    JsonPtr owner  = subOf(data, "owner");
    vi.uploader    = strAt(owner, "name");
    vi.uploaderMid = intAt(owner, "mid");
    const std::string face = strAt(owner, "face");
    if (!face.empty()) vi.uploaderAvatar = u82ws(face);

    fillPages(vi, subOf(data, "pages"));

    // 无分P信息时至少给出一个可用 cid
    if (vi.pages.empty() && vi.cid > 0) {
        VideoPage vp;
        vp.page     = 1;
        vp.cid      = vi.cid;
        vp.title    = vi.title;
        vp.duration = vi.duration;
        vi.pages.push_back(std::move(vp));
    }
    if (vi.cid == 0 && !vi.pages.empty()) vi.cid = vi.pages.front().cid;

    // 合集（ugc_season）：摊平成 sections，每集一个 VideoInfo，section 名放 seasonTitle
    JsonPtr season = subOf(data, "ugc_season");
    if (season && season->isObject()) {
        vi.isSeason    = true;
        vi.seasonTitle = strAt(season, "title");
        JsonPtr secs   = subOf(season, "sections");
        if (secs && secs->isArray()) {
            for (const auto& sec : secs->items()) {
                const std::string secTitle = strAt(sec, "title");
                JsonPtr eps = subOf(sec, "episodes");
                if (!eps || !eps->isArray()) continue;
                for (const auto& ep : eps->items()) {
                    VideoInfo e;
                    e.bvid        = strAt(ep, "bvid");
                    e.aid         = intAt(ep, "aid");
                    e.cid         = intAt(ep, "cid");
                    e.title       = strAt(ep, "title");
                    // ugc_season 里 arc 是个对象（{aid,pic,title,...}），不是字符串。
                    // 直接 strAt(ep,"arc") 永远是空的，会让每一集都退回合集总封面。
                    JsonPtr arc   = subOf(ep, "arc");
                    e.cover       = strAt(arc, "pic");
                    if (e.cover.empty()) e.cover = strAt(ep, "cover");
                    if (e.cover.empty()) e.cover = strAt(ep, "pic");
                    e.duration    = (int)intAt(ep, "duration");
                    if (e.duration <= 0) e.duration = (int)intAt(arc, "duration");
                    e.pubdate     = intAt(arc, "pubdate");
                    if (e.pubdate == 0) e.pubdate = intAt(ep, "pubdate");
                    e.desc        = strAt(arc, "desc");
                    e.uploader    = strAt(arc, "author");
                    if (e.uploader.empty()) e.uploader = vi.uploader;
                    e.seasonTitle = secTitle;
                    fillPages(e, subOf(ep, "pages"));
                    if (e.cid == 0 && !e.pages.empty()) e.cid = e.pages.front().cid;
                    if (!e.bvid.empty()) vi.sections.push_back(std::move(e));
                }
            }
        }
        if (vi.seasonCount == 0) vi.seasonCount = (int)vi.sections.size();
    }
}

// 从登录成功回跳 URL 的 query 里拆出 cookie 串。
// B站返回形如 https://passport.biligame.com/crossDomain?SESSDATA=..&bili_jct=..&DedeUserID=..
// 需要取 5 个键：SESSDATA / bili_jct / DedeUserID / DedeUserID__ckMd5 / sid
std::string cookieFromLoginUrl(const std::string& url) {
    static const char* kKeys[] = {"SESSDATA", "bili_jct", "DedeUserID", "DedeUserID__ckMd5", "sid"};

    std::string query;
    const size_t q = url.find('?');
    if (q != std::string::npos) query = url.substr(q + 1);
    const size_t hash = query.find('#');
    if (hash != std::string::npos) query.resize(hash);

    std::string cookie;
    for (const char* key : kKeys) {
        std::string value;
        // 按 "key=" 精确匹配，避免 DedeUserID 命中 DedeUserID__ckMd5
        size_t pos = 0;
        while (pos < query.size()) {
            size_t segEnd = query.find('&', pos);
            if (segEnd == std::string::npos) segEnd = query.size();
            const std::string seg = query.substr(pos, segEnd - pos);
            const size_t eq = seg.find('=');
            if (eq != std::string::npos && seg.substr(0, eq) == key) {
                value = urlDecode(seg.substr(eq + 1));
                break;
            }
            pos = segEnd + 1;
        }
        if (value.empty()) continue;
        if (!cookie.empty()) cookie += "; ";
        cookie += key;
        cookie += "=";
        cookie += value;
    }
    return cookie;
}

// 从一组 Set-Cookie 响应头里拼出 cookie 串。
// poll 接口下发的 SESSDATA / bili_jct / DedeUserID 等都在这里，data.url 为空时用它兜底。
// 每个 Set-Cookie 形如 "SESSDATA=xxx; Path=/; Domain=.bilibili.com; HttpOnly"，取第一段。
std::string cookieFromSetCookie(const std::vector<std::pair<std::string, std::string>>& headers) {
    static const char* kKeys[] = {"SESSDATA", "bili_jct", "DedeUserID", "DedeUserID__ckMd5", "sid"};
    std::vector<std::pair<std::string, std::string>> got;   // key -> value

    for (const auto& kv : headers) {
        if (lowerAscii(kv.first) != "set-cookie") continue;
        const std::string& line = kv.second;
        const size_t semi = line.find(';');
        const std::string pair = trim(std::string_view(line).substr(0, semi));
        const size_t eq = pair.find('=');
        if (eq == std::string::npos) continue;
        const std::string name  = pair.substr(0, eq);
        const std::string value = pair.substr(eq + 1);
        if (name.empty() || value.empty()) continue;
        for (const char* key : kKeys) {
            if (name == key) { got.emplace_back(name, value); break; }
        }
    }

    // 按 kKeys 的顺序输出，和 cookieFromLoginUrl 保持一致
    std::string cookie;
    for (const char* key : kKeys) {
        for (const auto& kv : got) {
            if (kv.first != key) continue;
            if (!cookie.empty()) cookie += "; ";
            cookie += kv.first;
            cookie += "=";
            cookie += kv.second;
            break;
        }
    }
    return cookie;
}

// 访问 crossDomain 中转地址，从它返回的 3xx 响应头里取 Set-Cookie。
//
// B站现在的扫码登录是两步：poll 返回 code=0 时，data.url 指向的是一个
// passport.biligame.com/x/passport-login/web/crossDomain?ticket=...&gourl=... 的
// 中转地址，**真正的 SESSDATA / bili_jct / DedeUserID 只出现在访问该地址时第一跳
// 响应的 Set-Cookie 里**。所以必须：
//   1) 显式带 Referer: https://www.bilibili.com（缺失时服务器返回空 302，无 Cookie）
//   2) 禁止自动跟随重定向（跟随到末尾时第一跳的头已经丢了）
std::string cookieFromCrossDomain(const std::string& crossUrl) {
    if (crossUrl.empty()) return {};

    HttpRequest req;
    req.method         = "GET";
    req.url            = crossUrl;
    req.followRedirect = false;          // 关键：第一跳才有 Cookie
    req.timeoutMs      = 20000;
    req.headers.emplace_back("Referer", std::string(kReferer));
    req.headers.emplace_back("Origin", std::string(kReferer));
    req.headers.emplace_back("User-Agent", std::string(kUserAgent));
    req.headers.emplace_back("Accept", "application/json, text/plain, */*");

    HttpResponse res = httpPerform(req);
    std::string cookie = cookieFromSetCookie(res.headers);
    logf("[login] crossDomain status=%d headers=%zu cookieLen=%zu err=%s", res.status,
         res.headers.size(), cookie.size(), res.error.c_str());
    return cookie;
}

VideoInfo loadVideoInfo(const std::string& bvid, int64_t aid) {    VideoInfo vi;
    std::vector<std::pair<std::string, std::string>> params;
    if (!bvid.empty()) params.emplace_back("bvid", bvid);
    else               params.emplace_back("aid", std::to_string(aid));

    // Go 版走 /x/web-interface/wbi/view；这里先用不需要签名的 /view，失败再退到 wbi 版
    RawResp raw = requestApi("/x/web-interface/view", params, false, cookieOf({}));
    if (!raw.root || raw.code != 0) {
        RawResp r2 = requestApi("/x/web-interface/wbi/view", params, true, cookieOf({}));
        if (r2.root && r2.code == 0) raw = r2;
    }
    if (!raw.root || raw.code != 0) return vi;

    JsonPtr data = subOf(raw.root, "data");
    fillVideoInfo(vi, data);

    // 番剧：redirect_url 含 bangumi → 补 season 分集
    const std::string redirect = strAt(data, "redirect_url");
    if (redirect.find("bangumi") != std::string::npos) {
        int64_t epId = 0, seasonId = 0;
        std::smatch m;
        if (std::regex_search(redirect, m, reEp())) epId = (int64_t)::strtoll(m.str(1).c_str(), nullptr, 10);
        else if (std::regex_search(redirect, m, reSs())) seasonId = (int64_t)::strtoll(m.str(1).c_str(), nullptr, 10);

        if (epId > 0 || seasonId > 0) {
            std::vector<std::pair<std::string, std::string>> sp;
            if (epId > 0) sp.emplace_back("ep_id", std::to_string(epId));
            else          sp.emplace_back("season_id", std::to_string(seasonId));

            ApiResult sr = apiCallResult("/pgc/view/web/season", sp, false);
            if (sr.ok && sr.data && sr.data->isObject()) {
                vi.isSeason = true;
                const std::string st = strAt(sr.data, "season_title");
                if (!st.empty()) vi.seasonTitle = st;
                else if (vi.seasonTitle.empty()) vi.seasonTitle = strAt(sr.data, "title");
                // 先抓 sections（正片/花絮/PV 分组），用于给每一集补 section 标题
                std::vector<std::pair<std::string, JsonPtr>> secEps;
                JsonPtr secs = subOf(sr.data, "section");
                if (secs && secs->isArray()) {
                    for (const auto& sec : secs->items()) {
                        const std::string secTitle = strAt(sec, "title");
                        JsonPtr list = subOf(sec, "episodes");
                        if (!list || !list->isArray()) continue;
                        for (const auto& ep : list->items()) secEps.emplace_back(secTitle, ep);
                    }
                }

                auto pushEpisode = [&](const JsonPtr& ep, const std::string& secTitle) {
                    VideoInfo e;
                    e.bvid        = strAt(ep, "bvid");
                    e.aid         = intAt(ep, "aid");
                    e.cid         = intAt(ep, "cid");
                    e.title       = strAt(ep, "title");
                    if (e.title.empty()) e.title = strAt(ep, "long_title");
                    e.cover       = strAt(ep, "cover");
                    e.duration    = (int)intAt(ep, "duration");
                    e.pubdate     = intAt(ep, "pub_time");
                    e.seasonTitle = secTitle;
                    if (e.cid > 0) {
                        VideoPage vp;
                        vp.page     = (int)vi.sections.size() + 1;
                        vp.cid      = e.cid;
                        vp.title    = e.title;
                        vp.duration = e.duration;
                        e.pages.push_back(std::move(vp));
                    }
                    if (!e.bvid.empty() || e.cid > 0) vi.sections.push_back(std::move(e));
                };

                JsonPtr eps = subOf(sr.data, "episodes");
                if (eps && eps->isArray()) {
                    for (const auto& ep : eps->items()) pushEpisode(ep, std::string());
                }
                for (const auto& se : secEps) pushEpisode(se.second, se.first);

                // total 可能是 -1（未知），此时用实际集数
                const int64_t total = intAt(sr.data, "total", 0);
                vi.seasonCount = (total > 0) ? (int)total : (int)vi.sections.size();
            }
        }
    }
    return vi;
}

} // namespace

// ================================================================ apiCall

ApiResult apiCall(const std::string& path, const std::vector<std::pair<std::string, std::string>>& params,
                  bool sign) {
    ApiResult r;
    const std::string cookie = cookieOf({});
    RawResp raw = requestApi(path, params, sign, cookie);
    if (!raw.root) {
        r.message = raw.message.empty() ? "请求失败" : raw.message;
        return r;
    }

    r.code    = raw.code;
    r.message = raw.message;
    r.data    = subOf(raw.root, "data");

    // -352 风控校验失败 / -412 请求被拦截：message 保留服务端原文，ok 置 false
    const bool riskControl = (r.code == -352 || r.code == -412);
    r.ok = raw.transportOk && r.code == 0 && !riskControl;
    return r;
}

// ================================================================ 链接解析

std::string resolveShortLink(const std::string& url) {
    const std::string host = hostOf(url);
    if (!isShortHost(host)) return url;

    std::string target = url;
    if (target.find("://") == std::string::npos) target = "https://" + host + (startsWith(url, "/") ? url : "/" + url);

    // 不跟随自动重定向，自己读 Location
    HttpResponse res = getWith(target, cookieOf({}), /*followRedirect=*/false);
    if (!res.ok && res.status == 0 && res.body.empty()) {
        // 少数实现把 3xx 当失败但仍填充了 header，继续尝试读 Location
    }
    std::string loc = headerOf(res.headers, "location");
    if (loc.empty()) return url;

    if (startsWith(loc, "//")) return "https:" + loc;
    if (startsWith(loc, "/")) return "https://" + host + loc;
    if (loc.find("://") == std::string::npos) return "https://" + host + "/" + loc;
    return loc;
}

ParsedLink parseBiliLink(const std::string& input) {
    ParsedLink out;
    out.page = -1;

    const std::string text = trim(input);
    if (text.empty()) {
        out.error = "输入为空";
        return out;
    }

    // 1) 抠链接
    std::vector<std::string> urls = extractUrls(text);

    // 2) 短链先解一次（取第一个命中的）
    std::string shortLink;
    for (const auto& u : urls) {
        if (isShortHost(hostOf(u))) {
            shortLink = u;
            break;
        }
    }
    std::string shortResolved;
    bool shortFailed = false;
    if (!shortLink.empty()) {
        shortResolved = resolveShortLink(shortLink);
        if (shortResolved == shortLink) shortFailed = true;
    }

    // 3) 番剧 ep/ss（ParsedLink 没有对应字段，明确报出来）
    if (!shortResolved.empty()) {
        std::smatch m;
        if (shortResolved.find("bangumi") != std::string::npos) {
            if (std::regex_search(shortResolved, m, reEp())) {
                out.error = "番剧 ep 链接（ParsedLink 无 epId 字段，契约缺口）: " + shortResolved;
                return out;
            }
            if (std::regex_search(shortResolved, m, reSs())) {
                out.error = "番剧 ss 链接（ParsedLink 无 seasonId 字段，契约缺口）: " + shortResolved;
                return out;
            }
        }
    }

    // 4) 按优先级在「解析后的链接 → 原始链接 → 整段文本」里找 id
    std::vector<std::string> haystack;
    if (!shortResolved.empty()) haystack.push_back(shortResolved);
    for (const auto& u : urls) haystack.push_back(u);
    haystack.push_back(text);

    for (const auto& h : haystack) {
        if (scanId(h, out.bvid, out.aid)) {
            if (out.page < 0) out.page = scanPage(h);
            break;
        }
    }

    if (out.bvid.empty() && out.aid == 0) {
        out.error = shortFailed ? ("短链解析失败（未拿到跳转地址）: " + shortLink)
                                : "未能从输入中识别出 BV 号或 av 号";
        return out;
    }

    if (out.page < 0) out.page = scanPage(text);
    out.ok = true;
    return out;
}

// ================================================================ 视频信息

VideoInfo getVideoInfo(const std::string& bvid) {
    return loadVideoInfo(bvid, 0);
}

VideoInfo getVideoInfoByAid(int64_t aid) {
    return loadVideoInfo({}, aid);
}

// ================================================================ 播放地址

PlayInfo getPlayInfo(const std::string& bvid, int64_t cid, int qn, int audioQn) {
    PlayInfo pi;
    pi.qn = qn;

    auto buildParams = [&](int useQn) {
        std::vector<std::pair<std::string, std::string>> p;
        p.emplace_back("bvid", bvid);
        p.emplace_back("cid", std::to_string(cid));
        p.emplace_back("qn", std::to_string(useQn));
        p.emplace_back("fnval", "4048");
        p.emplace_back("fnver", "0");
        p.emplace_back("fourk", "1");
        return p;
    };

    // 不强制签名（Go 版也没签），sign=false 保持简单
    RawResp raw = requestApi("/x/player/playurl", buildParams(qn), false, cookieOf({}));
    if (!raw.root) {
        pi.error = raw.message.empty() ? "playurl 请求失败" : raw.message;
        return pi;
    }
    if (raw.code != 0) {
        pi.error = raw.message.empty() ? ("playurl 返回 code=" + std::to_string(raw.code)) : raw.message;
        return pi;
    }

    JsonPtr data = subOf(raw.root, "data");
    if (!data || !data->isObject()) {
        pi.error = "playurl 响应缺少 data";
        return pi;
    }

    // ---- 可用画质判定 / 降级
    std::vector<int> accept;
    JsonPtr aq = subOf(data, "accept_quality");
    if (aq && aq->isArray()) {
        for (const auto& v : aq->items()) {
            const int64_t q = intFromJson(v, 0);
            if (q > 0) accept.push_back((int)q);
        }
    }
    if (!accept.empty()) {
        const bool requestedAvailable =
            std::find(accept.begin(), accept.end(), qn) != accept.end();
        if (!requestedAvailable) {
            pi.loginRequired = true;

            // 顺着降级链找第一个可用画质；都没有就退回 accept_quality[0]
            int best = accept.front();
            for (int f = qualityFallback(qn); f > 0; f = qualityFallback(f)) {
                if (std::find(accept.begin(), accept.end(), f) != accept.end()) {
                    best = f;
                    break;
                }
            }
            if (best != qn) {
                qn = best;
                pi.qn = qn;
                RawResp retry = requestApi("/x/player/playurl", buildParams(qn), false, cookieOf({}));
                if (retry.root && retry.code == 0) {
                    JsonPtr d2 = subOf(retry.root, "data");
                    if (d2 && d2->isObject()) data = d2;
                }
            } else {
                pi.qn = qn;
            }
        }
    }

    JsonPtr dash = subOf(data, "dash");
    if (!dash || !dash->isObject()) {
        pi.error = "该视频没有 dash 流（可能是番剧/付费内容或需要登录）";
        return pi;
    }

    // ---- 视频轨
    JsonPtr videos = subOf(dash, "video");
    if (videos && videos->isArray()) {
        for (const auto& v : videos->items()) {
            StreamTrack t = trackOf(v);
            if (t.baseUrl.empty() && t.id == 0) continue;
            t.label = qualityLabel((int)t.id);
            pi.videos.push_back(std::move(t));
        }
    }

    // ---- 音频轨（dash.audio 里 id 就是 audioQn）
    JsonPtr audios = subOf(dash, "audio");
    if (audios && audios->isArray()) {
        for (const auto& a : audios->items()) {
            StreamTrack t = trackOf(a);
            if (t.baseUrl.empty()) continue;
            if (t.codecs.empty()) t.codecs = "audio";
            t.label = (t.id == 30250) ? "Dolby"
                    : (t.id == 30251) ? "Hi-Res"
                    : (t.id == 30216) ? "64K"
                    : (t.id == 30232) ? "132K"
                    : (t.id == 30280) ? "192K"
                    : ("Audio(" + std::to_string(t.id) + ")");
            pi.audios.push_back(std::move(t));
        }
    }

    // audioQn 筛选：把 id 最接近 audioQn 的那条提到首位，其余保留
    if (!pi.audios.empty()) {
        size_t bestIdx = 0;
        int64_t bestDiff = -1;
        for (size_t i = 0; i < pi.audios.size(); ++i) {
            const int64_t diff = (int64_t)std::llabs((long long)(pi.audios[i].id - (int64_t)audioQn));
            if (bestDiff < 0 || diff < bestDiff) {
                bestDiff = diff;
                bestIdx  = i;
            }
        }
        if (bestIdx != 0) {
            std::rotate(pi.audios.begin(), pi.audios.begin() + (std::ptrdiff_t)bestIdx,
                        pi.audios.begin() + (std::ptrdiff_t)bestIdx + 1);
        }
    }

    // ---- FLAC / 杜比全景声（存在才加）
    JsonPtr flac = subOf(dash, "flac");
    if (flac && flac->isObject()) {
        JsonPtr fa = subOf(flac, "audio");
        if (fa && fa->isObject() && !strAt(fa, "baseUrl").empty()) {
            StreamTrack t = trackOf(fa);
            t.label = "FLAC";
            pi.audios.push_back(std::move(t));
        }
    }
    JsonPtr dolby = subOf(dash, "dolby");
    if (dolby && dolby->isObject()) {
        JsonPtr da = subOf(dolby, "audio");
        if (da && da->isArray()) {
            for (const auto& a : da->items()) {
                StreamTrack t = trackOf(a);
                if (t.baseUrl.empty()) continue;
                t.label = "Dolby";
                pi.audios.push_back(std::move(t));
            }
        }
    }

    if (pi.videos.empty()) pi.error = "未取到任何视频流";
    return pi;
}

// ================================================================ 字幕

std::vector<Subtitle> getSubtitles(int64_t aid, int64_t cid) {
    std::vector<Subtitle> out;
    // Go 版用 wbi 前缀，签名更保险
    ApiResult r = apiCall("/x/player/wbi/v2",
                          {{"aid", std::to_string(aid)}, {"cid", std::to_string(cid)}}, /*sign=*/true);
    if (!r.ok || !r.data) return out;

    JsonPtr subs = r.data->path("subtitle.subtitles");
    if (!subs || !subs->isArray()) return out;
    for (const auto& s : subs->items()) {
        Subtitle sub;
        sub.lan    = strAt(s, "lan");
        sub.lanDoc = strAt(s, "lan_doc");
        sub.url    = strAt(s, "subtitle_url");
        if (sub.url.empty()) sub.url = strAt(s, "url");
        if (sub.url.empty()) continue;
        if (startsWith(sub.url, "//")) sub.url = "https:" + sub.url;
        out.push_back(std::move(sub));
    }
    return out;
}

// ================================================================ 用户信息

UserNav getUserNav(const std::string& cookie) {
    UserNav nav;
    const std::string ck = cookieOf(cookie);
    RawResp raw = httpJsonGet(std::string(kApiBase) + "/x/web-interface/nav", ck);
    if (!raw.root) {
        nav.error = raw.message.empty() ? "nav 请求失败" : raw.message;
        return nav;
    }
    JsonPtr data = subOf(raw.root, "data");
    if (!data || !data->isObject()) {
        nav.error = raw.message.empty() ? "nav 响应缺少 data" : raw.message;
        return nav;
    }
    nav.isLogin   = (raw.code == 0) && subOf(data, "isLogin") && subOf(data, "isLogin")->asBool();
    nav.uname     = strAt(data, "uname");
    nav.face      = strAt(data, "face");
    nav.mid       = intAt(data, "mid");
    nav.vipStatus = (int)intAt(data, "vipStatus");
    nav.money     = intAt(data, "money");
    nav.ok        = (raw.code == 0);
    if (!nav.ok) nav.error = raw.message;
    return nav;
}

// ================================================================ 扫码登录（passport 主机）

QrLogin qrGenerate() {
    QrLogin q;
    RawResp raw = httpJsonGet(std::string(kPassport) +
                                  "/x/passport-login/web/qrcode/generate?source=main-fe-header",
                              cookieOf({}));
    if (!raw.root) {
        q.error = raw.message.empty() ? "二维码生成请求失败" : raw.message;
        return q;
    }
    JsonPtr data = subOf(raw.root, "data");
    q.url       = strAt(data, "url");
    q.qrcodeKey = strAt(data, "qrcode_key");
    if (q.url.empty() || q.qrcodeKey.empty()) {
        q.error = raw.message.empty() ? "二维码响应缺少 url / qrcode_key" : raw.message;
    }
    return q;
}

QrPollResult qrPoll(const std::string& qrcodeKey) {
    QrPollResult p;
    if (qrcodeKey.empty()) {
        p.error = "qrcode_key 为空";
        return p;
    }
    const std::string url =
        std::string(kPassport) + "/x/passport-login/web/qrcode/poll?qrcode_key=" + urlEncode(qrcodeKey);

    RawResp raw = httpJsonGet(url, cookieOf({}));
    if (!raw.root) {
        p.error = raw.message.empty() ? "扫码状态查询失败" : raw.message;
        return p;
    }
    JsonPtr data = subOf(raw.root, "data");
    if (!data || !data->isObject()) {
        p.error = raw.message.empty() ? "poll 响应缺少 data" : raw.message;
        return p;
    }

    // code 必须有：intAt 缺省 0 会和「登录成功」的 0 混为一谈，字段丢了就会被
    // 当成扫码成功、然后拿一个空 cookie 去覆盖本地登录态。缺字段按失败处理。
    if (!data->has("code")) {
        p.code  = -1;
        p.error = "poll 响应缺少 data.code";
        return p;
    }
    p.code         = (int)intAt(data, "code");
    p.message      = strAt(data, "message");
    p.refreshToken = strAt(data, "refresh_token");
    p.timestamp    = std::to_string(intAt(data, "timestamp"));

    // B站把「发 Cookie」拆成了两步：
    //   1) poll 返回 code=0，data.url 是一个 crossDomain 中转地址（可能为空）
    //   2) 访问该地址，第一跳 3xx 的 Set-Cookie 里才有 SESSDATA 等真正的凭据
    // 两条路都试，谁能拿到用谁。
    if (p.code == 0) {
        const std::string back = strAt(data, "url");
        if (!back.empty()) {
            // 少数情况下 data.url 直接带着 query 形式的凭据（老接口）
            p.cookie = cookieFromLoginUrl(back);
            if (p.cookie.empty()) p.cookie = cookieFromCrossDomain(back);
        }
        // data.url 为空时，退一步看 poll 本身的响应头
        if (p.cookie.empty()) p.cookie = cookieFromSetCookie(raw.headers);

        logf("[login] code=0 urlLen=%zu cookieLen=%zu", back.size(), p.cookie.size());

        if (p.cookie.empty()) {
            p.code  = -1;
            p.error = "登录成功但没取到 Cookie";
        }
    }
    logf("[login] poll code=%d msg=%s cookieLen=%zu", p.code, p.message.c_str(), p.cookie.size());
    return p;
}

// ================================================================ 弹幕

std::string getDanmakuXml(int64_t cid) {
    // 契约说明：httpGet 内部已处理 gzip 解压。
    // 若服务端返回 protobuf（B站新版 dm 格式），原样返回由上层按 Content-Type 判断。
    const std::string url = std::string(kApiBase) + "/x/v1/dm/list.so?oid=" + std::to_string(cid);
    HttpResponse res = httpGet(url, cookieOf({}));
    if (!res.ok && res.body.empty()) return {};
    return res.body;
}

// ================================================================ 画质表

std::string qualityLabel(int qn) {
    switch (qn) {
        case 127: return "8K 超高清";
        case 126: return "杜比视界";
        case 125: return "HDR 真彩色";
        case 120: return "4K 超清";
        case 116: return "1080P60 高帧率";
        case 112: return "1080P+ 高码率";
        case 80:  return "1080P 高清";
        case 74:  return "720P60 高帧率";
        case 64:  return "720P 高清";
        case 32:  return "480P 清晰";
        case 16:  return "360P 流畅";
        case 6:   return "240P 极速";
        default:  return "未知(" + std::to_string(qn) + ")";
    }
}

std::string audioQnLabel(int qn) {
    switch (qn) {
        case 30280: return "192K";
        case 30232: return "132K";
        case 30216: return "64K";
        case 30250: return "杜比全景声";
        case 30251: return "Hi-Res 无损";
        default:    return qn > 0 ? (std::to_string(qn) + "K") : std::string("音频");
    }
}

int qualityFallback(int qn) {
    // Go: IsValidFormatCode 允许 6,16,32,64,74,80,112,116,120,125,126,127
    static const int kLadder[] = {127, 126, 125, 120, 116, 112, 80, 74, 64, 32, 16, 6};
    constexpr int kN = (int)(sizeof(kLadder) / sizeof(kLadder[0]));

    for (int i = 0; i < kN; ++i) {
        if (kLadder[i] == qn) return (i + 1 < kN) ? kLadder[i + 1] : 0;
    }
    // 不在链上的 qn：返回链上第一个小于它的值
    for (int i = 0; i < kN; ++i) {
        if (kLadder[i] < qn) return kLadder[i];
    }
    return 0;
}

} // namespace bd
