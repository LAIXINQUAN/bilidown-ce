#include "core/update.h"
#include "core/http.h"
#include "core/json.h"
#include "core/str.h"
#include "core/log.h"
#include "core/version.h"

#include <cstdlib>

namespace bd {

namespace {

// ---------------------------------------------------------------------------
// 更新源。前两个是我们自己维护的，后两个是 GitHub 的公开接口。
// ---------------------------------------------------------------------------

// 飞书云文档（公开分享链接，互联网获得链接的人可阅读）。
// 文档正文里按下面的格式写三行，程序会从页面 HTML 里把值抠出来：
//
//     bd-version: 1.1.0
//     bd-url: https://github.com/LAIXINQUAN/bilidown-ce/releases
//     bd-notes: 修了什么什么
//
// 为什么抓 HTML 而不是调 API：飞书开放接口不带 token 一律 99991661，
// 公开分享的文档也一样没有匿名读取通道，只能读网页本身。
constexpr const char* kFeishuFeed = "https://laixinqb.feishu.cn/docx/JrIbdMLrsoTbIyxE5VscbBPDnVg";

// GitHub Pages 上的兜底源，发版时顺手改一个文件即可。
constexpr const char* kVersionJson =
    "https://laixinquan.github.io/bilidown-ce/version.json";

constexpr const char* kReleaseFeed =
    "https://api.github.com/repos/LAIXINQUAN/bilidown-ce/releases/latest";

// 还没有正式发布时 /releases/latest 会 404，退一步读 tag 列表
constexpr const char* kTagsFeed = "https://api.github.com/repos/LAIXINQUAN/bilidown-ce/tags";

// 去掉版本号可能带的前缀：v1.0.0 / V1.0.0 → 1.0.0
std::string stripVersionPrefix(std::string v) {
    size_t a = 0;
    while (a < v.size() && (v[a] == ' ' || v[a] == '\t' || v[a] == '\r' || v[a] == '\n')) ++a;
    while (a < v.size() && (v[a] == 'v' || v[a] == 'V')) ++a;
    size_t b = v.size();
    while (b > a && (v[b - 1] == ' ' || v[b - 1] == '\t' || v[b - 1] == '\r' || v[b - 1] == '\n'))
        --b;
    return v.substr(a, b - a);
}

// 把 GitHub release 的 body（markdown）压成一行提示，太长就截断
std::string oneLine(std::string s, size_t maxLen = 160) {
    // release 正文是 Markdown：先把手感最差的一批记号去掉，界面上只留文字。
    // （不做完整的 Markdown 渲染，够用就行。）
    {
        std::string t;
        t.reserve(s.size());
        for (size_t i = 0; i < s.size();) {
            // **加粗** / __加粗__
            if (i + 1 < s.size() && s[i] == '*' && s[i + 1] == '*') { i += 2; continue; }
            if (i + 1 < s.size() && s[i] == '_' && s[i + 1] == '_') { i += 2; continue; }
            // `行内代码`
            if (s[i] == '`') { ++i; continue; }
            // [文字](链接) → 文字
            if (s[i] == '[') {
                const size_t rb = s.find(']', i);
                if (rb != std::string::npos && rb + 1 < s.size() && s[rb + 1] == '(') {
                    const size_t rp = s.find(')', rb + 2);
                    if (rp != std::string::npos) {
                        t.append(s, i + 1, rb - i - 1);
                        i = rp + 1;
                        continue;
                    }
                }
            }
            // 行首的列表符 / 引用符
            if ((s[i] == '-' || s[i] == '*' || s[i] == '+') && (t.empty() || t.back() == ' ')) {
                size_t j = i + 1;
                while (j < s.size() && s[j] == ' ') ++j;
                if (j > i + 1 || j >= s.size()) { i = j; continue; }
            }
            if (s[i] == '>' && (t.empty() || t.back() == ' ')) { ++i; continue; }
            t.push_back(s[i]);
            ++i;
        }
        s.swap(t);
    }

    std::string out;
    out.reserve(s.size());
    bool prevSpace = false;
    for (char c : s) {
        if (c == '\r') continue;
        if (c == '\n' || c == '\t' || c == ' ' || c == '#') {
            if (!prevSpace && !out.empty()) out.push_back(' ');
            prevSpace = true;
        } else {
            out.push_back(c);
            prevSpace = false;
        }
    }
    while (!out.empty() && out.back() == ' ') out.pop_back();
    if (out.size() > maxLen) {
        out.resize(maxLen);
        // 别把 UTF-8 多字节字符切一半
        while (!out.empty() && ((unsigned char)out.back() & 0xC0) == 0x80) out.pop_back();
        if (!out.empty() && (unsigned char)out.back() >= 0xC0) out.pop_back();
        out += "…";
    }
    return out;
}

// 取 "key: value" 形式的行，返回去掉前后空白的 value；没有这个 key 返回空串。
// 兼容旧的 latest.yml 与纯文本 key:value 两种写法。
std::string yamlValue(const std::string& text, const std::string& key) {
    const std::string needle = key + ":";
    size_t pos = 0;
    while (pos < text.size()) {
        size_t eol = text.find('\n', pos);
        if (eol == std::string::npos) eol = text.size();
        std::string line = text.substr(pos, eol - pos);
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ' || line.back() == '\t'))
            line.pop_back();
        size_t s = 0;
        while (s < line.size() && (line[s] == ' ' || line[s] == '\t')) ++s;
        if (line.compare(s, needle.size(), needle) == 0) {
            std::string v = line.substr(s + needle.size());
            size_t a = 0;
            while (a < v.size() && (v[a] == ' ' || v[a] == '\t')) ++a;
            size_t b = v.size();
            while (b > a && (v[b - 1] == ' ' || v[b - 1] == '\t')) --b;
            v = v.substr(a, b - a);
            if (v.size() >= 2 && ((v.front() == '"' && v.back() == '"') ||
                                  (v.front() == '\'' && v.back() == '\''))) {
                v = v.substr(1, v.size() - 2);
            }
            return v;
        }
        pos = eol + 1;
        if (pos >= text.size()) break;
    }
    return {};
}

// 飞书页面把正文塞在 JS 的 JSON 字面量里，中文和冒号常被转义成 \uXXXX。
// 先把常见转义还原成真实字符，后面的匹配就不用管两种写法了。
std::string unescapeJsonish(const std::string& in) {
    // 页面上这段正文可能被转义一层（\u4fee）也可能两层（\\u4fee，
    // 因为它先被 JSON 字符串包了一次）。统一还原到底。
    auto decodeHex = [](const std::string& s, size_t at, unsigned& cp) {
        if (at + 4 >= s.size()) return false;
        cp = 0;
        for (size_t k = 0; k < 4; ++k) {
            const char h = s[at + k];
            cp <<= 4;
            if (h >= '0' && h <= '9') cp |= (unsigned)(h - '0');
            else if (h >= 'a' && h <= 'f') cp |= (unsigned)(h - 'a' + 10);
            else if (h >= 'A' && h <= 'F') cp |= (unsigned)(h - 'A' + 10);
            else return false;
        }
        return true;
    };
    auto putUtf8 = [](std::string& o, unsigned cp) {
        if (cp < 0x80) {
            o.push_back((char)cp);
        } else if (cp < 0x800) {
            o.push_back((char)(0xC0 | (cp >> 6)));
            o.push_back((char)(0x80 | (cp & 0x3F)));
        } else {
            o.push_back((char)(0xE0 | (cp >> 12)));
            o.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
            o.push_back((char)(0x80 | (cp & 0x3F)));
        }
    };

    std::string out;
    out.reserve(in.size());
    for (size_t i = 0; i < in.size(); ++i) {
        if (in[i] != '\\' || i + 1 >= in.size()) {
            out.push_back(in[i]);
            continue;
        }
        const char n = in[i + 1];
        // \uXXXX
        if (n == 'u') {
            unsigned cp = 0;
            if (decodeHex(in, i + 2, cp)) {
                putUtf8(out, cp);
                i += 5;
                continue;
            }
        }
        // \\uXXXX（两层转义）
        if (n == '\\' && i + 2 < in.size() && in[i + 2] == 'u') {
            unsigned cp = 0;
            if (decodeHex(in, i + 3, cp)) {
                putUtf8(out, cp);
                i += 6;
                continue;
            }
        }
        if (n == '/' || n == '"' || n == '\\') {
            out.push_back(n);
            i += 1;
            continue;
        }
        out.push_back(in[i]);
    }
    return out;
}

// 从 i 开始跳过冒号/空白等分隔符，抠出键值。
std::string valueAt(const std::string& text, size_t i, bool untilEol);

// 在 text 里找 key（不区分大小写），返回它后面那段值。
// 冒号可能是 : 也可能是 ：（中文文档里手打容易混）。
std::string valueAfterKey(const std::string& text, const std::string& key, bool untilEol) {
    const std::string hay = lowerAscii(text);
    const std::string needle = lowerAscii(key);
    // 同一页里这个 key 可能出现好几次：有的位置只有键名没有值（飞书的富文本
    // 把 "bd-version:" 和 "1.0.0" 拆成两个 attributed text），有的位置是完整的
    // 一整段。这里从前往后试，返回第一个抠出非空值的结果。
    size_t pos = 0;
    while ((pos = hay.find(needle, pos)) != std::string::npos) {
        std::string v = valueAt(text, pos + needle.size(), untilEol);
        if (!v.empty()) return v;
        pos += needle.size();
    }
    return {};
}

std::string valueAt(const std::string& text, size_t i, bool untilEol) {
    auto skipPunct = [&](size_t& p) {
        while (p < text.size()) {
            if (text[p] == ' ' || text[p] == '\t' || text[p] == ':' || text[p] == '"' ||
                text[p] == '\'' || text[p] == '=' || text[p] == '*') {
                ++p;
            } else if (p + 2 < text.size() && (unsigned char)text[p] == 0xEF &&
                       (unsigned char)text[p + 1] == 0xBC && (unsigned char)text[p + 2] == 0x9A) {
                p += 3;  // 中文冒号
            } else {
                break;
            }
        }
    };
    skipPunct(i);
    const size_t begin = i;
    while (i < text.size()) {
        const char c = text[i];
        if (untilEol) {
            // 值后面跟着什么就停在哪：真换行、标签、引号，以及 JSON 里的 } , 和
            // 字面量换行 "\\n"（飞书把正文塞进 JSON 字符串时换行是转义过的）。
            if (c == '\n' || c == '\r' || c == '<' || c == '"' || c == '\'' || c == '}' ||
                c == ',' || c == '\\')
                break;
        } else {
            if (c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '"' || c == '\'' ||
                c == '<' || c == '>' || c == ',' || c == '}')
                break;
        }
        ++i;
    }
    std::string v = text.substr(begin, i - begin);
    while (!v.empty() && (v.back() == ' ' || v.back() == '\t')) v.pop_back();
    return v;
}

// 只保留版本号形状的字符，避免把 "1.1.0（2026-12-05）" 整段吃进去
std::string numericVersion(const std::string& s) {
    std::string v;
    for (char c : s) {
        if ((c >= '0' && c <= '9') || c == '.') v.push_back(c);
        else break;
    }
    while (!v.empty() && v.back() == '.') v.pop_back();
    return v;
}

// ---- 各源 -----------------------------------------------------------------

// 飞书文档公开页：正文在 HTML 里（可能被 JS 转义过），用约定标记抠值
//
// 页头有几个 <meta> 标签会把整段正文压成一行塞进属性里（og:description /
// description）。在那里 bd-notes 一直到属性结束都没有换行或尖括号，抠出来会是
// 一大段。所以先把这些 meta 标签整段删掉，只在真正的正文里找标记。
std::string stripMetaTags(const std::string& html) {
    std::string out;
    out.reserve(html.size());
    size_t i = 0;
    while (i < html.size()) {
        if (html.compare(i, 5, "<meta") == 0) {
            size_t end = html.find('>', i);
            if (end == std::string::npos) break;
            i = end + 1;
            continue;
        }
        out.push_back(html[i]);
        ++i;
    }
    return out;
}

bool fromFeishuPage(const std::string& rawBody, UpdateInfo& out) {
    const std::string text = unescapeJsonish(stripMetaTags(rawBody));
    const std::string ver = numericVersion(valueAfterKey(text, "bd-version", false));
    if (ver.empty()) {
        logf("[update] feishu page has no bd-version marker (bytes=%zu)", rawBody.size());
        return false;
    }
    out.serverVersion = ver;
    out.url = valueAfterKey(text, "bd-url", false);
    out.notes = oneLine(valueAfterKey(text, "bd-notes", true));
    if (out.notes.empty()) out.notes = "飞书公告：有新版本";
    out.source = "feishu";
    out.ok = true;
    return true;
}

// version.json：{"version":"1.1.0","url":"...","notes":"..."}
bool fromVersionJson(const std::string& rawBody, UpdateInfo& out) {
    // 用记事本 / PowerShell 改过这个文件的都容易带上 UTF-8 BOM，JSON 解析器不认
    std::string body = rawBody;
    if (body.size() >= 3 && (unsigned char)body[0] == 0xEF && (unsigned char)body[1] == 0xBB &&
        (unsigned char)body[2] == 0xBF) {
        body.erase(0, 3);
    }
    JsonPtr j = JsonValue::parse(body);
    if (!j || !j->isObject()) return false;
    const std::string ver = stripVersionPrefix(j->strPath("version"));
    if (ver.empty()) return false;
    out.serverVersion = ver;
    out.url = j->strPath("url");
    out.notes = oneLine(j->strPath("notes"));
    if (out.notes.empty()) out.notes = "有新版本可用";
    out.source = "version.json";
    out.ok = true;
    return true;
}

// GitHub releases/latest 的 JSON（自定义源也可能直接填这个 API）
bool fromGithubRelease(const JsonPtr& j, UpdateInfo& out) {
    out.serverVersion = stripVersionPrefix(j->strPath("tag_name"));
    if (out.serverVersion.empty()) {
        out.error = "未从更新源读到版本号";
        logf("[update] empty tag_name");
        return false;
    }
    std::string notes = j->strPath("body");
    if (notes.empty()) notes = j->strPath("name");
    out.notes = oneLine(notes);
    out.url = j->strPath("html_url");
    out.source = "github";
    out.ok = true;
    return true;
}

// ---- 请求 -----------------------------------------------------------------

HttpResponse getText(const std::string& url, bool acceptJson, bool crawler = false) {
    HttpRequest req;
    req.url = url;
    req.timeoutMs = 12000;
    req.followRedirect = true;
    req.headers.emplace_back("Accept", acceptJson ? "application/json" : "text/html,application/xhtml+xml,*/*");
    // 飞书对没有 UA 的请求不友好；GitHub 更是直接 403，这里统一带上。
    //
    // crawler=true 时换用 Googlebot 的 UA —— 飞书文档站对普通浏览器 UA 只返回
    // 90KB 的 SPA 空壳（正文靠 JS 现渲染），而爬虫 UA 会拿到 900KB 的服务端渲染
    // 页面，正文和我们的 bd-* 标记都在里面。实测 Baiduspider 也吃这一套。
    req.headers.emplace_back("User-Agent", crawler ? "Mozilla/5.0 (compatible; Googlebot/2.1; +http://www.google.com/bot.html)"
                                                   : "bilidown-ce/" BD_VERSION);
    return httpPerform(req);
}

} // namespace

const char* defaultVersionJsonUrl() { return kVersionJson; }
const char* defaultReleaseUrl() {
    return "https://github.com/LAIXINQUAN/bilidown-ce/releases/latest";
}

int compareVersion(const std::string& a, const std::string& b) {
    auto partAt = [](const std::string& s, size_t index) {
        size_t pos = 0, cur = 0;
        while (cur <= index) {
            size_t dot = s.find('.', pos);
            std::string seg = (dot == std::string::npos) ? s.substr(pos) : s.substr(pos, dot - pos);
            size_t dash = seg.find_first_of("-+");
            if (dash != std::string::npos) seg = seg.substr(0, dash);
            int v = 0;
            bool any = false;
            for (char c : seg) {
                if (c >= '0' && c <= '9') { v = v * 10 + (c - '0'); any = true; }
                else break;
            }
            if (cur == index) return any ? v : 0;
            if (dot == std::string::npos) return 0;
            pos = dot + 1;
            ++cur;
        }
        return 0;
    };
    for (size_t i = 0; i < 4; ++i) {
        const int x = partAt(a, i);
        const int y = partAt(b, i);
        if (x != y) return x > y ? 1 : -1;
    }
    return 0;
}

bool UpdateInfo::newerThan(const char* current) const {
    if (!ok || serverVersion.empty() || !current) return false;
    return compareVersion(serverVersion, current) > 0;
}

UpdateInfo checkUpdate(const std::string& feedUrl) {
    UpdateInfo out;

    // 用户/宿主指定了源：只信这一个，不兜底（便于自测）
    if (!feedUrl.empty()) {
        // 飞书文档站要爬虫 UA 才吐服务端渲染的正文，自测时也照此办理
        const bool isFeishu = feedUrl.find("feishu.cn") != std::string::npos ||
                              feedUrl.find("feishu.net") != std::string::npos;
        HttpResponse r = getText(feedUrl, false, isFeishu);
        if (!r.ok) {
            out.error = r.error.empty() ? ("http " + std::to_string(r.status)) : r.error;
            logf("[update] custom feed failed: %s", out.error.c_str());
            return out;
        }
        if (fromVersionJson(r.body, out)) {
            logf("[update] custom json server=%s", out.serverVersion.c_str());
            return out;
        }
        // GitHub releases API 的 JSON：自定义源可以直接填 .../releases/latest
        if (JsonPtr j = JsonValue::parse(r.body); j && j->isObject() && j->has("tag_name")) {
            if (fromGithubRelease(j, out)) {
                logf("[update] custom github server=%s", out.serverVersion.c_str());
                return out;
            }
            return out;
        }
        if (fromFeishuPage(r.body, out)) {
            logf("[update] custom page server=%s", out.serverVersion.c_str());
            return out;
        }
        out.error = "更新源里没找到版本号";
        return out;
    }

    // 1) 飞书云文档
    {
        HttpResponse r = getText(kFeishuFeed, false, /*crawler=*/true);
        if (r.ok && fromFeishuPage(r.body, out)) {
            logf("[update] source=feishu server=%s newer=%d", out.serverVersion.c_str(),
                 out.newerThan(BD_VERSION) ? 1 : 0);
            return out;
        }
        if (!r.ok)
            logf("[update] feishu failed: %s",
                 (r.error.empty() ? ("http " + std::to_string(r.status)) : r.error).c_str());
    }

    // 2) GitHub Pages 的 version.json
    {
        HttpResponse r = getText(kVersionJson, true);
        if (r.ok && fromVersionJson(r.body, out)) {
            logf("[update] source=version.json server=%s newer=%d", out.serverVersion.c_str(),
                 out.newerThan(BD_VERSION) ? 1 : 0);
            return out;
        }
        if (!r.ok)
            logf("[update] version.json failed: %s",
                 (r.error.empty() ? ("http " + std::to_string(r.status)) : r.error).c_str());
    }

    // 3) GitHub releases/latest
    HttpResponse r = getText(kReleaseFeed, true);
    if (r.status == 404) {
        // 4) 还没有 release：退到 tags
        logf("[update] no release yet, falling back to tags");
        r = getText(kTagsFeed, true);
        if (!r.ok) {
            out.error = r.error.empty() ? ("http " + std::to_string(r.status)) : r.error;
            logf("[update] tags failed: %s", out.error.c_str());
            return out;
        }
        JsonPtr arr = JsonValue::parse(r.body);
        std::string tag;
        if (arr && arr->isArray()) {
            for (const auto& it : arr->items()) {
                std::string name = it->get("name") ? it->get("name")->asString() : std::string();
                if (!name.empty()) { tag = name; break; }
            }
        }
        if (tag.empty()) {
            out.ok = true;  // 连 tag 都没有：就是还没发布过
            out.serverVersion = BD_VERSION;
            out.notes = "暂无发布版本";
            out.source = "github";
            return out;
        }
        out.serverVersion = stripVersionPrefix(tag);
        out.notes = "最新发布：" + tag;
        out.url = defaultReleaseUrl();
        out.source = "github";
        out.ok = true;
        logf("[update] tag fallback server=%s", out.serverVersion.c_str());
        return out;
    }

    if (!r.ok) {
        out.error = r.error.empty() ? ("http " + std::to_string(r.status)) : r.error;
        logf("[update] check failed: %s", out.error.c_str());
        return out;
    }

    if (JsonPtr j = JsonValue::parse(r.body); j && j->isObject() && j->has("tag_name")) {
        if (fromGithubRelease(j, out)) {
            logf("[update] source=github server=%s newer=%d", out.serverVersion.c_str(),
                 out.newerThan(BD_VERSION) ? 1 : 0);
            return out;
        }
        return out;
    }

    out.error = "所有更新源都没读到版本号";
    logf("[update] all sources exhausted");
    return out;
}

} // namespace bd
