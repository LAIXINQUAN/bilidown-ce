// ============================================================================
//  dl/extras.cpp —— 下载页「附加产物」落盘
//
//  设计要点：
//   * 每个函数只做一件事：把某个副产物写到 task.folder 下，成功 true。
//   * 全部同步阻塞（网络 + 磁盘）。UI 侧必须丢到 Shell::runAsync，别占 UI 线程。
//   * 落盘一律 UTF-8 无 BOM、二进制模式；路径走 std::filesystem::path，
//     让 libc++/libstdc++ 都按宽字符打开，中文路径不会挂。
//   * 弹幕 xml 只请求一次：saveDanmakuXml / saveDanmakuAss 共用 fetchDanmakuXml。
// ============================================================================

#include "dl/extras.h"
#include "dl/ffmpeg.h"
#include "dl/mfaudio.h"

#include "bili/api.h"
#include "bili/model.h"
#include "core/http.h"
#include "core/json.h"
#include "core/log.h"
#include "core/str.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace bd {
namespace {

namespace fs = std::filesystem;

// ---------------------------------------------------------------- 通用小工具

// 产物目录；空 folder 视为错误
bool ensureDir(const DownloadTask& t, std::string* err) {
    if (t.folder.empty()) {
        if (err) *err = "任务没有目标目录";
        return false;
    }
    std::error_code ec;
    fs::create_directories(fs::path(t.folder), ec);
    if (ec && !fs::is_directory(fs::path(t.folder))) {
        if (err) *err = "创建目录失败: " + ec.message();
        return false;
    }
    return true;
}

// 输出基名：优先 outName，退到 title，再退到 bvid
std::string baseName(const DownloadTask& t) {
    if (!t.outName.empty()) return t.outName;
    if (!t.title.empty()) return sanitizeFileName(t.title);
    if (!t.bvid.empty()) return t.bvid;
    return "bilibili";
}

fs::path outPath(const DownloadTask& t, std::string_view suffix) {
    return fs::path(t.folder) / fs::path(u82ws(baseName(t) + std::string(suffix)));
}

bool writeFile(const fs::path& path, std::string_view data, std::string* err) {
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    if (!f) {
        if (err) *err = "无法写入 " + ws2u8(path.filename().wstring());
        return false;
    }
    if (!data.empty()) f.write(data.data(), static_cast<std::streamsize>(data.size()));
    f.flush();
    if (!f) {
        if (err) *err = "写入失败 " + ws2u8(path.filename().wstring());
        return false;
    }
    return true;
}

// 取封面扩展名：Content-Type 优先，其次 URL 后缀，兜底 jpg
std::string coverExt(const HttpResponse& res, const std::string& srcUrl) {
    const std::string ct = lowerAscii(res.contentType());
    if (ct.find("image/png") != std::string::npos) return "png";
    if (ct.find("image/webp") != std::string::npos) return "webp";
    if (ct.find("image/jpeg") != std::string::npos || ct.find("image/jpg") != std::string::npos) return "jpg";

    std::string u = lowerAscii(res.finalUrl.empty() ? srcUrl : res.finalUrl);
    const size_t q = u.find('?');
    if (q != std::string::npos) u.resize(q);

    auto tail = [&](std::string_view suf) {
        return u.size() >= suf.size() && u.compare(u.size() - suf.size(), suf.size(), suf) == 0;
    };
    if (tail(".png")) return "png";
    if (tail(".webp")) return "webp";
    return "jpg";   // .jpg / .jpeg / .jfif / 其它一律 jpg
}

// ---------------------------------------------------------------- 时间

std::string dateUtc8(int64_t unixSec) {
    if (unixSec <= 0) return {};
    const std::time_t tt = static_cast<std::time_t>(unixSec + 8 * 3600);   // B站 pubdate 是 UTC 秒，展示按 UTC+8
    std::tm tmv{};
#if defined(_WIN32)
    if (gmtime_s(&tmv, &tt) != 0) return {};
#else
    if (gmtime_r(&tt, &tmv) == nullptr) return {};
#endif
    char buf[16];
    std::snprintf(buf, sizeof(buf), "%04d-%02d-%02d", tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday);
    return buf;
}

// 厘秒 -> H:MM:SS.cc（小时不补零）
std::string assTime(int64_t cs) {
    if (cs < 0) cs = 0;
    const int64_t h = cs / 360000;
    const int64_t m = (cs / 6000) % 60;
    const int64_t s = (cs / 100) % 60;
    const int64_t c = cs % 100;
    return fmt("%lld:%02lld:%02lld.%02lld",
               static_cast<long long>(h), static_cast<long long>(m),
               static_cast<long long>(s), static_cast<long long>(c));
}

// 毫秒 -> SRT 的 HH:MM:SS,mmm
std::string srtTime(int64_t ms) {
    if (ms < 0) ms = 0;
    const int64_t h = ms / 3600000;
    const int64_t m = (ms / 60000) % 60;
    const int64_t s = (ms / 1000) % 60;
    const int64_t r = ms % 1000;
    return fmt("%02lld:%02lld:%02lld,%03lld",
               static_cast<long long>(h), static_cast<long long>(m),
               static_cast<long long>(s), static_cast<long long>(r));
}

// "12.34" -> 秒（手工解析，避开 strtod 的 locale 小数点问题）
bool parseSeconds(std::string_view s, double& out) {
    size_t i = 0;
    while (i < s.size() && (s[i] == ' ' || s[i] == '\t')) ++i;
    bool neg = false;
    if (i < s.size() && (s[i] == '-' || s[i] == '+')) { neg = (s[i] == '-'); ++i; }
    double v = 0.0;
    bool any = false;
    while (i < s.size() && s[i] >= '0' && s[i] <= '9') { v = v * 10.0 + (s[i] - '0'); ++i; any = true; }
    if (i < s.size() && s[i] == '.') {
        ++i;
        double scale = 0.1;
        while (i < s.size() && s[i] >= '0' && s[i] <= '9') {
            v += (s[i] - '0') * scale;
            scale *= 0.1;
            ++i;
            any = true;
        }
    }
    if (!any) return false;
    out = neg ? -v : v;
    return true;
}

// ---------------------------------------------------------------- XML 实体

std::string xmlUnescape(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] != '&') { out.push_back(s[i]); continue; }
        const size_t semi = s.find(';', i + 1);
        if (semi == std::string_view::npos || semi - i > 12) { out.push_back('&'); continue; }
        const std::string_view ent = s.substr(i + 1, semi - i - 1);
        if (ent == "amp")       out.push_back('&');
        else if (ent == "lt")   out.push_back('<');
        else if (ent == "gt")   out.push_back('>');
        else if (ent == "quot") out.push_back('"');
        else if (ent == "apos") out.push_back('\'');
        else if (ent.size() > 1 && ent[0] == '#') {
            long cp = 0;
            const bool hex = (ent[1] == 'x' || ent[1] == 'X');
            const char* p = ent.data() + (hex ? 2 : 1);
            char* end = nullptr;
            cp = std::strtol(p, &end, hex ? 16 : 10);
            if (cp <= 0 || cp > 0x10FFFF) { out.append(s.substr(i, semi - i + 1)); i = semi; continue; }
            if (cp < 0x80) {
                out.push_back(static_cast<char>(cp));
            } else if (cp < 0x800) {
                out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
                out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
            } else if (cp < 0x10000) {
                out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
                out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
                out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
            } else {
                out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
                out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
                out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
                out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
            }
        } else {
            out.append(s.substr(i, semi - i + 1));
        }
        i = semi;
    }
    return out;
}

std::string xmlEscape(std::string_view s) {
    std::string out;
    out.reserve(s.size() + 16);
    for (char c : s) {
        switch (c) {
            case '&':  out += "&amp;";  break;
            case '<':  out += "&lt;";   break;
            case '>':  out += "&gt;";   break;
            case '"':  out += "&quot;"; break;
            case '\'': out += "&apos;"; break;
            default:
                if (c == '\r') break;             // XML 里裸 CR 不合法
                out.push_back(c);
                break;
        }
    }
    return out;
}

// ---------------------------------------------------------------- 弹幕

struct DanmakuItem {
    int64_t      startCs = 0;     // 开始时间（厘秒）
    std::string  text;
};

// 只请求一次：saveDanmakuXml / saveDanmakuAss 共用
std::string fetchDanmakuXml(const DownloadTask& t, std::string* err) {
    if (t.cid <= 0) {
        if (err) *err = "cid 为空，无法取弹幕";
        return {};
    }
    std::string xml = getDanmakuXml(t.cid);
    if (xml.empty() && err) *err = "没有弹幕";
    return xml;
}

// 解析 B站 xml 弹幕：<d p="time,mode,size,color,...">text</d>
std::vector<DanmakuItem> parseDanmakuXml(std::string_view xml) {
    std::vector<DanmakuItem> out;
    size_t pos = 0;
    while (true) {
        const size_t d = xml.find("<d ", pos);
        if (d == std::string_view::npos) break;
        const size_t pKey = xml.find("p=\"", d);
        if (pKey == std::string_view::npos) break;
        const size_t pVal = pKey + 3;
        const size_t pEnd = xml.find('"', pVal);
        if (pEnd == std::string_view::npos) break;
        const size_t gt = xml.find('>', pEnd);
        if (gt == std::string_view::npos) break;
        const size_t close = xml.find("</d>", gt + 1);
        if (close == std::string_view::npos) break;

        // p 的第一段是时间（秒，可能带小数）
        const std::string_view p = xml.substr(pVal, pEnd - pVal);
        const size_t comma = p.find(',');
        const std::string_view timePart = (comma == std::string_view::npos) ? p : p.substr(0, comma);
        double secs = 0.0;
        if (parseSeconds(timePart, secs) && secs >= 0.0) {
            DanmakuItem it;
            it.startCs = static_cast<int64_t>(std::floor(secs * 100.0 + 1e-6));
            it.text = xmlUnescape(xml.substr(gt + 1, close - gt - 1));
            if (!it.text.empty()) out.push_back(std::move(it));
        }
        pos = close + 4;
    }
    std::sort(out.begin(), out.end(),
              [](const DanmakuItem& a, const DanmakuItem& b) { return a.startCs < b.startCs; });
    return out;
}

// ASS 正文转义：\ { } 与换行
std::string assEscape(std::string_view s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (char c : s) {
        switch (c) {
            case '\\': out += "\\\\"; break;
            case '{':  out += "\\{";  break;
            case '}':  out += "\\}";  break;
            case '\r': break;
            case '\n': out += "\\N";  break;
            default:   out.push_back(c); break;
        }
    }
    return out;
}

std::string buildAss(const std::vector<DanmakuItem>& items) {
    std::string ass;
    ass.reserve(items.size() * 80 + 1024);

    ass += "[Script Info]\n";
    ass += "ScriptType: v4.00+\n";
    ass += "PlayResX: 1920\n";
    ass += "PlayResY: 1080\n";
    ass += "WrapStyle: 2\n";
    ass += "ScaledBorderAndShadow: yes\n";
    ass += "\n";

    ass += "[V4+ Styles]\n";
    ass += "Format: Name, Fontname, Fontsize, PrimaryColour, SecondaryColour, OutlineColour, BackColour, "
           "Bold, Italic, Underline, StrikeOut, ScaleX, ScaleY, Spacing, Angle, BorderStyle, Outline, Shadow, "
           "Alignment, MarginL, MarginR, MarginV, Encoding\n";
    ass += "Style: Danmaku,Microsoft YaHei,48,&H00FFFFFF,&H00FFFFFF,&H00000000,&H80000000,0,0,0,0,100,100,0,0,1,2,1,7,0,0,0,1\n";
    ass += "\n";

    ass += "[Events]\n";
    ass += "Format: Layer, Start, End, Style, Name, MarginL, MarginR, MarginV, Effect, Text\n";

    constexpr int64_t kDefaultDur = 400;   // 4 秒
    constexpr int64_t kMinDur     = 50;    // 0.5 秒

    for (size_t i = 0; i < items.size(); ++i) {
        const int64_t start = items[i].startCs;
        int64_t end = start + kDefaultDur;
        if (i + 1 < items.size()) {
            const int64_t next = items[i + 1].startCs;
            if (next < end) end = next;
        }
        if (end - start < kMinDur) end = start + kMinDur;

        ass += "Dialogue: 0,";
        ass += assTime(start);
        ass += ",";
        ass += assTime(end);
        ass += ",Danmaku,,0,0,0,,";
        ass += assEscape(items[i].text);
        ass += "\n";
    }
    return ass;
}

// ---------------------------------------------------------------- NFO

std::string buildNfo(const DownloadTask& t) {
    std::string x;
    x.reserve(1024);
    x += "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>\n";
    x += "<movie>\n";

    const std::string title = t.title.empty() ? t.outName : t.title;
    x += "  <title>" + xmlEscape(title) + "</title>\n";
    x += "  <originaltitle>" + xmlEscape(title) + "</originaltitle>\n";
    if (!t.desc.empty()) x += "  <plot>" + xmlEscape(t.desc) + "</plot>\n";
    if (t.duration > 0) x += "  <runtime>" + std::to_string(t.duration / 60) + "</runtime>\n";

    const std::string premiered = dateUtc8(t.pubdate);
    if (!premiered.empty()) x += "  <premiered>" + premiered + "</premiered>\n";

    if (!t.bvid.empty()) {
        x += "  <uniqueid type=\"bilibili\" default=\"true\">" + xmlEscape(t.bvid) + "</uniqueid>\n";
    }
    if (t.pageCount > 1) {
        x += "  <episode>" + std::to_string(t.page) + "</episode>\n";
    }
    x += "  <studio>哔哩哔哩</studio>\n";
    if (!t.cover.empty()) x += "  <thumb>" + xmlEscape(t.cover) + "</thumb>\n";

    x += "</movie>\n";
    return x;
}

// ---------------------------------------------------------------- 字幕

// B站字幕正文：{"body":[{"from":1.23,"to":4.5,"content":"..."}]}
std::string subtitleJsonToSrt(std::string_view json) {    JsonPtr root = JsonValue::parse(json);
    if (!root || !root->isObject()) return {};
    JsonPtr body = root->get("body");
    if (!body || !body->isArray()) return {};

    std::string srt;
    int idx = 1;
    for (const auto& it : body->items()) {
        if (!it || !it->isObject()) continue;
        const double from = it->get("from") ? it->get("from")->asNumber(0.0) : 0.0;
        const double to   = it->get("to")   ? it->get("to")->asNumber(0.0)   : 0.0;
        std::string text  = it->get("content") ? it->get("content")->asString() : std::string();
        if (text.empty()) continue;
        // 字幕正文里偶尔有 \n，SRT 用真实换行
        text = replaceAll(text, "\r\n", "\n");
        text = replaceAll(text, "\r", "\n");

        const int64_t ms0 = static_cast<int64_t>(std::llround(from * 1000.0));
        const int64_t ms1 = static_cast<int64_t>(std::llround(to * 1000.0));

        srt += std::to_string(idx++);
        srt += "\n";
        srt += srtTime(ms0);
        srt += " --> ";
        srt += srtTime(ms1);
        srt += "\n";
        srt += text;
        srt += "\n\n";
    }
    return srt;
}

// 同一份 json 转 ass（字幕样式跟弹幕区分开：底部居中、白字黑描边）
std::string subtitleJsonToAss(std::string_view json) {
    JsonPtr root = JsonValue::parse(json);
    if (!root || !root->isObject()) return {};
    JsonPtr body = root->get("body");
    if (!body || !body->isArray()) return {};

    std::string ass;
    ass.reserve(1024);
    ass += "[Script Info]\n";
    ass += "ScriptType: v4.00+\n";
    ass += "PlayResX: 1920\n";
    ass += "PlayResY: 1080\n";
    ass += "WrapStyle: 2\n";
    ass += "ScaledBorderAndShadow: yes\n\n";
    ass += "[V4+ Styles]\n";
    ass += "Format: Name, Fontname, Fontsize, PrimaryColour, SecondaryColour, OutlineColour, BackColour, "
           "Bold, Italic, Underline, StrikeOut, ScaleX, ScaleY, Spacing, Angle, BorderStyle, Outline, Shadow, "
           "Alignment, MarginL, MarginR, MarginV, Encoding\n";
    ass += "Style: Subtitle,Microsoft YaHei,52,&H00FFFFFF,&H00FFFFFF,&H00000000,&H80000000,0,0,0,0,100,100,0,0,1,3,1,2,60,60,48,1\n\n";
    ass += "[Events]\n";
    ass += "Format: Layer, Start, End, Style, Name, MarginL, MarginR, MarginV, Effect, Text\n";

    for (const auto& it : body->items()) {
        if (!it || !it->isObject()) continue;
        const double from = it->get("from") ? it->get("from")->asNumber(0.0) : 0.0;
        const double to   = it->get("to")   ? it->get("to")->asNumber(0.0)   : 0.0;
        std::string text  = it->get("content") ? it->get("content")->asString() : std::string();
        if (text.empty()) continue;
        text = replaceAll(text, "\r\n", "\n");
        text = replaceAll(text, "\r", "\n");
        text = replaceAll(text, "\n", "\\N");   // ass 里的软换行

        const int64_t cs0 = static_cast<int64_t>(std::llround(from * 100.0));
        int64_t cs1 = static_cast<int64_t>(std::llround(to * 100.0));
        if (cs1 - cs0 < 50) cs1 = cs0 + 50;

        ass += "Dialogue: 0,";
        ass += assTime(cs0);
        ass += ",";
        ass += assTime(cs1);
        ass += ",Subtitle,,0,0,0,,";
        ass += assEscape(text);
        ass += "\n";
    }
    return ass;
}

} // namespace

// ============================================================================
//  extrasTargetDir
// ============================================================================
std::wstring extrasTargetDir(const DownloadTask& t) {
    return t.folder;
}

// ============================================================================
//  1. 封面
// ============================================================================

bool saveCover(const DownloadTask& t, std::string* err) {
    if (err) err->clear();
    if (t.cover.empty()) {
        if (err) *err = "没有封面地址";
        logf("[extras] cover 跳过: 没有封面地址 (bvid=%s)", t.bvid.c_str());
        return false;
    }
    if (!ensureDir(t, err)) {
        logf("[extras] cover 失败: 目录不可用 (bvid=%s)", t.bvid.c_str());
        return false;
    }

    HttpResponse res = httpGet(t.cover, t.cookie);
    if (!res.ok || res.body.empty()) {
        if (err) *err = res.error.empty() ? ("封面下载失败 HTTP " + std::to_string(res.status)) : res.error;
        logf("[extras] cover 失败: %s (bvid=%s)", err ? err->c_str() : "", t.bvid.c_str());
        return false;
    }

    const std::string ext = coverExt(res, t.cover);
    const fs::path path = outPath(t, "-cover." + ext);
    if (!writeFile(path, res.body, err)) {
        logf("[extras] cover 写盘失败 (bvid=%s)", t.bvid.c_str());
        return false;
    }
    logf("[extras] cover ok: %s (%lld bytes)", ws2u8(path.filename().wstring()).c_str(),
         static_cast<long long>(res.body.size()));
    return true;
}

// ============================================================================
//  2. xml 弹幕
// ============================================================================

bool saveDanmakuXml(const DownloadTask& t, std::string* err) {
    if (err) err->clear();
    std::string xml = fetchDanmakuXml(t, err);
    if (xml.empty()) {
        if (err && err->empty()) *err = "没有弹幕";
        logf("[extras] danmaku-xml 失败: %s (cid=%lld)", err ? err->c_str() : "",
             static_cast<long long>(t.cid));
        return false;
    }
    if (!ensureDir(t, err)) {
        logf("[extras] danmaku-xml 失败: 目录不可用 (cid=%lld)", static_cast<long long>(t.cid));
        return false;
    }

    const fs::path path = outPath(t, ".xml");
    if (!writeFile(path, xml, err)) {
        logf("[extras] danmaku-xml 写盘失败 (cid=%lld)", static_cast<long long>(t.cid));
        return false;
    }
    size_t n = 0;
    for (size_t p = xml.find("<d p="); p != std::string::npos; p = xml.find("<d p=", p + 5)) ++n;
    logf("[extras] danmaku-xml ok: %s (%lld bytes, %zu 条)",
         ws2u8(path.filename().wstring()).c_str(), static_cast<long long>(xml.size()), n);
    return true;
}

// ============================================================================
//  3. ass 弹幕（内部只拉一次 xml，不重复请求）
// ============================================================================

bool saveDanmakuAss(const DownloadTask& t, std::string* err) {
    if (err) err->clear();
    std::string xml = fetchDanmakuXml(t, err);
    if (xml.empty()) {
        if (err && err->empty()) *err = "没有弹幕";
        logf("[extras] danmaku-ass 失败: %s (cid=%lld)", err ? err->c_str() : "",
             static_cast<long long>(t.cid));
        return false;
    }
    if (!ensureDir(t, err)) return false;

    std::vector<DanmakuItem> items = parseDanmakuXml(xml);
    if (items.empty()) {
        if (err) *err = "弹幕解析为空";
        logf("[extras] danmaku-ass 失败: 弹幕解析为空 (cid=%lld)", static_cast<long long>(t.cid));
        return false;
    }

    const std::string ass = buildAss(items);
    const fs::path path = outPath(t, ".ass");
    if (!writeFile(path, ass, err)) {
        logf("[extras] danmaku-ass 写盘失败 (cid=%lld)", static_cast<long long>(t.cid));
        return false;
    }
    logf("[extras] danmaku-ass ok: %s (%zu 条)", ws2u8(path.filename().wstring()).c_str(), items.size());
    return true;
}

// ============================================================================
//  4. nfo
// ============================================================================

bool saveNfo(const DownloadTask& t, std::string* err) {
    if (err) err->clear();
    if (!ensureDir(t, err)) {
        logf("[extras] nfo 失败: 目录不可用 (bvid=%s)", t.bvid.c_str());
        return false;
    }

    const std::string nfo = buildNfo(t);
    const fs::path path = outPath(t, ".nfo");
    if (!writeFile(path, nfo, err)) {
        logf("[extras] nfo 写盘失败 (bvid=%s)", t.bvid.c_str());
        return false;
    }
    logf("[extras] nfo ok: %s (%lld bytes)", ws2u8(path.filename().wstring()).c_str(),
         static_cast<long long>(nfo.size()));
    return true;
}

// ============================================================================
//  5. 字幕
// ============================================================================

bool saveSubtitle(const DownloadTask& t, std::string* err, const SubtitleOpts& opts) {
    if (err) err->clear();
    if (t.cid <= 0) {
        if (err) *err = "cid 为空，无法取字幕";
        logf("[extras] subtitle 失败: cid 为空 (bvid=%s)", t.bvid.c_str());
        return false;
    }
    if (!ensureDir(t, err)) return false;

    // DownloadTask 没有 aid 字段：用 bvid 反查一次（失败就给 0 试试）
    int64_t aid = 0;
    if (!t.bvid.empty()) {
        VideoInfo vi = getVideoInfo(t.bvid);
        aid = vi.aid;
    }

    std::vector<Subtitle> subs = getSubtitles(aid, t.cid);
    if (subs.empty() && aid != 0) subs = getSubtitles(0, t.cid);
    if (subs.empty()) {
        if (err) *err = "未登录或该视频无字幕";
        logf("[extras] subtitle 失败: 未登录或该视频无字幕 (bvid=%s cid=%lld aid=%lld)",
             t.bvid.c_str(), static_cast<long long>(t.cid), static_cast<long long>(aid));
        return false;
    }

    int okCount = 0;
    std::string firstErr;
    for (const auto& s : subs) {
        std::string url = s.url;
        if (startsWith(url, "//")) url = "https:" + url;
        if (url.empty()) continue;

        HttpResponse res = httpGet(url, t.cookie);
        if (!res.ok || res.body.empty()) {
            if (firstErr.empty()) firstErr = (s.lan.empty() ? std::string("字幕") : s.lan) + " 下载失败";
            continue;
        }
        const std::string srt = subtitleJsonToSrt(res.body);
        if (srt.empty()) {
            if (firstErr.empty()) firstErr = (s.lan.empty() ? std::string("字幕") : s.lan) + " 解析为空";
            continue;
        }

        std::string lan = s.lan.empty() ? std::string("und") : s.lan;
        // 文件名里不能出现 Windows 非法字符
        lan = sanitizeFileName(lan, 32);
        if (lan.empty()) lan = "und";

        // 按 opts 里勾的格式各写一份（srt / ass / xml=B站原始 json）
        int wrote = 0;
        if (opts.srt) {
            const fs::path p = outPath(t, "." + lan + ".srt");
            if (!srt.empty() && writeFile(p, srt, err)) ++wrote;
        }
        if (opts.ass) {
            const std::string ass = subtitleJsonToAss(res.body);
            const fs::path p = outPath(t, "." + lan + ".ass");
            if (!ass.empty() && writeFile(p, ass, err)) ++wrote;
        }
        if (opts.xml) {
            const fs::path p = outPath(t, "." + lan + ".xml");
            if (!res.body.empty() && writeFile(p, res.body, err)) ++wrote;
        }
        if (wrote == 0) {
            if (firstErr.empty()) firstErr = (s.lan.empty() ? std::string("字幕") : s.lan) + " 写盘失败";
            continue;
        }
        ++okCount;
        logf("[extras] subtitle ok: %s (<lan=%s> %d 个格式)", ws2u8(outPath(t, "." + lan).filename().wstring()).c_str(),
             s.lanDoc.c_str(), wrote);
    }

    if (okCount == 0) {
        if (err) *err = firstErr.empty() ? "字幕全部处理失败" : firstErr;
        logf("[extras] subtitle 失败: %s (bvid=%s)", err ? err->c_str() : "", t.bvid.c_str());
        return false;
    }
    logf("[extras] subtitle ok: %d 条 (bvid=%s)", okCount, t.bvid.c_str());
    return true;
}

// ============================================================================
//  6. 音乐（占位：下载器本身支持 audioOnly）
// ============================================================================

bool saveAudioMp3(const DownloadTask& t, std::string* err) {
    if (err) err->clear();

    // 下载完成后 Downloader 会把 URL 清掉（不写进 tasks.json），历史任务重取一次流
    std::string audioUrl = t.audioUrl;
    std::string codec = t.audioCodec;
    if (audioUrl.empty()) {
        if (t.bvid.empty() || t.cid == 0) {
            if (err) *err = "缺少 bvid/cid，无法重新取流";
            logf("[extras] mp3 跳过: 无 bvid/cid (bvid=%s cid=%lld)",
                 t.bvid.c_str(), (long long)t.cid);
            return false;
        }
        const int aq = t.audioQn > 0 ? t.audioQn : 192;
        PlayInfo pi = getPlayInfo(t.bvid, t.cid, t.qn > 0 ? t.qn : 80, aq);
        const StreamTrack* a = nullptr;
        for (const auto& it : pi.audios) {
            if (!a || (int)it.id == aq) a = &it;
            if ((int)it.id == aq) break;
        }
        if (!a && !pi.audios.empty()) a = &pi.audios.front();
        if (!a || a->baseUrl.empty()) {
            if (err) *err = pi.error.empty() ? "重新取流失败" : pi.error;
            logf("[extras] mp3 失败: 取流 %s (bvid=%s)", err ? err->c_str() : "",
                 t.bvid.c_str());
            return false;
        }
        audioUrl = a->baseUrl;
        codec = a->codecs;
        logf("[extras] mp3 重新取流: id=%lld %s", (long long)a->id, codec.c_str());
    }

    if (!ensureDir(t, err)) {
        logf("[extras] mp3 失败: 目录不可用 (bvid=%s)", t.bvid.c_str());
        return false;
    }

    // 落临时 m4s → 转 mp3 → 删临时（不覆盖已有的 .m4s 分片）
    const fs::path tmp = outPath(t, ".extras-audio.m4s");
    const fs::path mp3 = outPath(t, ".mp3");
    ::DeleteFileW(tmp.wstring().c_str());

    std::vector<std::pair<std::string, std::string>> hdrs;
    hdrs.emplace_back("Referer", t.referer);
    hdrs.emplace_back("User-Agent",
                      "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 "
                      "(KHTML, like Gecko) Chrome/112.0.0.0 Safari/537.36");
    if (!t.cookie.empty()) hdrs.emplace_back("Cookie", t.cookie);

    std::string derr;
    const bool dl = httpDownloadToFile(audioUrl, tmp.wstring(), hdrs, nullptr, nullptr, &derr);
    if (!dl) {
        if (err) *err = derr.empty() ? "音频下载失败" : derr;
        logf("[extras] mp3 失败: 音频下载 %s (bvid=%s)", derr.c_str(), t.bvid.c_str());
        ::DeleteFileW(tmp.wstring().c_str());
        return false;
    }

    // 优先内置路径（MF），失败再找 ffmpeg 兜底
    std::string mferr;
    bool mp3ok = encodeMp3WithMF(tmp.wstring(), mp3.wstring(), nullptr, &mferr);
    std::string flog;
    if (!mp3ok) {
        logf("[extras] MF 转 mp3 失败（%s），回退 ffmpeg (bvid=%s)", mferr.c_str(),
             t.bvid.c_str());
        FFmpegInfo ff = locateFFmpeg();
        if (!ff.found) {
            ::DeleteFileW(tmp.wstring().c_str());
            if (err) *err = "找不到 ffmpeg（内置转换失败：" + mferr + "）";
            logf("[extras] mp3 失败: 找不到 ffmpeg (bvid=%s)", t.bvid.c_str());
            return false;
        }
        const int rc = runFFmpegToMp3(ff.path, tmp.wstring(), mp3.wstring(), nullptr, &flog);
        mp3ok = (rc == 0);
        if (!mp3ok) {
            logf("[extras] mp3 失败: ffmpeg rc=%d (bvid=%s) %s", rc, t.bvid.c_str(),
                 flog.c_str());
        }
    }
    ::DeleteFileW(tmp.wstring().c_str());
    if (!mp3ok) {
        if (err) *err = "转 mp3 失败";
        return false;
    }

    std::error_code ec;
    const auto sz = fs::file_size(mp3, ec);
    logf("[extras] mp3 ok: %s (%lld bytes)", ws2u8(mp3.filename().wstring()).c_str(),
         ec ? -1LL : (long long)sz);
    return true;
}

// ============================================================================
//  7. 批量
// ============================================================================

bool saveAllExtras(const DownloadTask& t, uint32_t mask, std::string* err,
                   const SubtitleOpts& subOpts) {
    if (err) err->clear();
    std::string all;

    auto run = [&](uint32_t bit, const char* name, bool (*fn)(const DownloadTask&, std::string*)) {
        if ((mask & bit) == 0) return;
        std::string e;
        const bool ok = fn(t, &e);
        if (!ok) {
            std::string msg = e.empty() ? std::string(name) + " 失败" : e;
            if (!all.empty()) all += "；";
            all += msg;
        }
    };

    run(1u << 0, "封面", &saveCover);
    run(1u << 1, "xml弹幕", &saveDanmakuXml);
    run(1u << 2, "ass弹幕", &saveDanmakuAss);
    run(1u << 3, "nfo", &saveNfo);

    // 字幕走自己的重载（带格式选项）
    if ((mask & (1u << 4)) != 0) {
        std::string e;
        if (!saveSubtitle(t, &e, subOpts)) {
            if (!all.empty()) all += "；";
            all += e.empty() ? std::string("字幕 失败") : e;
        }
    }

    run(1u << 5, "音乐", &saveAudioMp3);
    // bit6 = 下载，由 Downloader 负责，这里跳过

    if (!all.empty()) {
        if (err) *err = all;
        logf("[extras] saveAll mask=0x%X 部分失败: %s", mask, all.c_str());
        return false;
    }
    logf("[extras] saveAll mask=0x%X 全部成功 (bvid=%s)", mask, t.bvid.c_str());
    return true;
}

} // namespace bd
