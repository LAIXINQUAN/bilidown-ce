#include "core/update.h"
#include "core/http.h"
#include "core/json.h"
#include "core/str.h"
#include "core/log.h"
#include "core/version.h"

#include <cstdlib>

namespace bd {

namespace {

constexpr const char* kDefaultFeed =
    "https://api.github.com/repos/LAIXINQUAN/bilidown-ce/releases/latest";
// 还没有正式发布时 /releases/latest 会 404，退一步读 tag 列表
constexpr const char* kTagsFeed =
    "https://api.github.com/repos/LAIXINQUAN/bilidown-ce/tags";

// 去掉版本号可能带的前缀：v1.0.0 / V1.0.0 → 1.0.0
std::string stripVersionPrefix(std::string v) {
    while (!v.empty() && (v.front() == 'v' || v.front() == 'V')) v.erase(v.begin());
    // 去掉前后空白
    size_t a = 0;
    while (a < v.size() && (v[a] == ' ' || v[a] == '\t' || v[a] == '\r' || v[a] == '\n')) ++a;
    size_t b = v.size();
    while (b > a && (v[b - 1] == ' ' || v[b - 1] == '\t' || v[b - 1] == '\r' || v[b - 1] == '\n')) --b;
    return v.substr(a, b - a);
}

// 把 GitHub release 的 body（markdown）压成一行提示，太长就截断
std::string oneLine(std::string s, size_t maxLen = 160) {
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

// 取 "key: value" 形式的行，返回去掉前后空白的 value；没有这个 key 返回空串
std::string yamlValue(const std::string& text, const std::string& key) {
    const std::string needle = key + ":";
    size_t pos = 0;
    while (pos < text.size()) {
        size_t eol = text.find('\n', pos);
        if (eol == std::string::npos) eol = text.size();
        std::string line = text.substr(pos, eol - pos);
        // 去掉 \r 与前导空白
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
            // 去掉包裹引号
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

int partAt(const std::string& s, size_t index) {
    size_t pos = 0, cur = 0;
    while (cur <= index) {
        size_t dot = s.find('.', pos);
        std::string seg = (dot == std::string::npos) ? s.substr(pos) : s.substr(pos, dot - pos);
        // 去掉 - 之后的东西（1.2.3-rc1 → 3）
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
}

} // namespace

int compareVersion(const std::string& a, const std::string& b) {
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
    const bool custom = !feedUrl.empty();
    const std::string url = custom ? feedUrl : std::string(kDefaultFeed);

    auto doGet = [](const std::string& u) {
        HttpRequest req;
        req.url = u;
        req.timeoutMs = 12000;
        req.followRedirect = true;
        req.headers.emplace_back("Accept", "application/vnd.github+json");
        // GitHub 对没有 User-Agent 的请求直接 403，http.cpp 默认会补，这里显式写清楚
        req.headers.emplace_back("User-Agent", "bilidown-ce/" BD_VERSION);
        return httpPerform(req);
    };

    HttpResponse r = doGet(url);

    // 没发过 release：退到 tags，拿最新的 tag 名当版本号
    if (!custom && r.status == 404) {
        logf("[update] no release yet, falling back to tags");
        r = doGet(kTagsFeed);
        if (!r.ok) {
            out.ok = false;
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
            out.ok = true;                    // 连 tag 都没有：就是还没发布过
            out.serverVersion = BD_VERSION;
            out.notes = "暂无发布版本";
            return out;
        }
        out.serverVersion = stripVersionPrefix(tag);
        out.notes = "最新发布：" + tag;
        out.ok = true;
        logf("[update] tag fallback server=%s current=%s", out.serverVersion.c_str(), BD_VERSION);
        return out;
    }

    if (!r.ok) {
        out.error = r.error.empty() ? ("http " + std::to_string(r.status)) : r.error;
        logf("[update] check failed: %s", out.error.c_str());
        return out;
    }

    // GitHub JSON：{"tag_name":"v1.0.7","name":"...","body":"...","html_url":"..."}
    if (JsonPtr j = JsonValue::parse(r.body); j && j->isObject() && j->has("tag_name")) {
        out.serverVersion = stripVersionPrefix(j->strPath("tag_name"));
        std::string notes = j->strPath("body");
        if (notes.empty()) notes = j->strPath("name");
        out.notes = oneLine(notes);
        out.url = j->strPath("html_url");
        if (out.serverVersion.empty()) {
            out.error = "未从更新源读到版本号";
            logf("[update] empty tag_name");
            return out;
        }
        out.ok = true;
        logf("[update] github server=%s current=%s newer=%d", out.serverVersion.c_str(), BD_VERSION,
             out.newerThan(BD_VERSION) ? 1 : 0);
        return out;
    }

    // 兼容旧的 latest.yml（用户可以在设置里填自定义源）
    const std::string ver = yamlValue(r.body, "version");
    if (ver.empty()) {
        out.error = "未从更新源读到版本号";
        logf("[update] no version in feed (status=%d bytes=%zu)", r.status, r.body.size());
        return out;
    }

    out.serverVersion = stripVersionPrefix(ver);
    out.notes = yamlValue(r.body, "updateDesc");
    if (out.notes.empty()) out.notes = yamlValue(r.body, "releaseNotes");
    out.ok = true;
    logf("[update] server=%s current=%s newer=%d", out.serverVersion.c_str(), BD_VERSION,
         out.newerThan(BD_VERSION) ? 1 : 0);
    return out;
}

} // namespace bd
