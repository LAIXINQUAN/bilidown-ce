#include "core/update.h"
#include "core/http.h"
#include "core/str.h"
#include "core/log.h"
#include "core/version.h"

#include <cstdlib>

namespace bd {

namespace {

constexpr const char* kDefaultFeed = "https://zhouql.vip/bdupdate/win32/latest.yml";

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
    std::string url = feedUrl.empty() ? std::string(kDefaultFeed) : feedUrl;

    HttpRequest req;
    req.url = url;
    req.timeoutMs = 12000;
    req.followRedirect = true;

    HttpResponse r = httpPerform(req);
    if (!r.ok) {
        out.error = r.error.empty() ? ("http " + std::to_string(r.status)) : r.error;
        logf("[update] check failed: %s", out.error.c_str());
        return out;
    }

    const std::string ver = yamlValue(r.body, "version");
    if (ver.empty()) {
        out.error = "未从更新源读到版本号";
        logf("[update] no version in feed (status=%d bytes=%zu)", r.status, r.body.size());
        return out;
    }

    out.serverVersion = ver;
    out.notes = yamlValue(r.body, "updateDesc");
    if (out.notes.empty()) out.notes = yamlValue(r.body, "releaseNotes");
    out.ok = true;
    logf("[update] server=%s current=%s newer=%d", out.serverVersion.c_str(), BD_VERSION,
         out.newerThan(BD_VERSION) ? 1 : 0);
    return out;
}

} // namespace bd
