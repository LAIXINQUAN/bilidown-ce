// dl/tasks_store.cpp —— 下载任务列表持久化（%APPDATA%\bilidown-native\tasks.json）
//
// 设计：
//  * 只落盘「可重建」的字段。videoUrl/audioUrl/cookie/referer 会过期，一律不写。
//  * 只保存终态任务（Done / Failed / Canceled）：正在下载的重启后没法续传，存了没意义。
//  * 原子写：先写 tasks.json.tmp，再 MoveFileExW(MOVEFILE_REPLACE_EXISTING) 覆盖。
//  * 全部 UTF-8；路径字段（folder/videoPath/audioPath/outPath）在 JSON 里是 UTF-8 字符串。
#include "dl/tasks_store.h"
#include "core/settings.h"
#include "core/json.h"
#include "core/str.h"
#include "core/log.h"

#include <cstdio>

namespace bd {
namespace {

std::wstring tasksFilePath() {
    return appDataDir() + L"\\tasks.json";
}

bool isTerminal(TaskState s) {
    return s == TaskState::Done || s == TaskState::Failed || s == TaskState::Canceled;
}

// 存盘条件：终态，或者停在「待下载」还没开工的（staged）。
// 后者存了才有意义 —— 用户精心调好的画质列表，关掉软件不该丢。
bool isPersistable(const DownloadTask& t) {
    if (isTerminal(t.state)) return true;
    return t.state == TaskState::Queued && t.staged;
}

std::string readWholeFile(const std::wstring& path) {
    FILE* f = _wfopen(path.c_str(), L"rb");
    if (!f) return std::string();
    std::string raw;
    char buf[4096];
    size_t n = 0;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0) raw.append(buf, n);
    fclose(f);
    return raw;
}

bool writeWholeFile(const std::wstring& path, const std::string& text) {
    FILE* f = _wfopen(path.c_str(), L"wb");
    if (!f) return false;
    size_t wrote = text.empty() ? 0 : fwrite(text.data(), 1, text.size(), f);
    fclose(f);
    return wrote == text.size();
}

} // namespace

void tasksSave(const std::vector<DownloadTask>& tasks) {
    auto arr = JsonValue::makeArray();
    int saved = 0;

    for (const auto& t : tasks) {
        if (!isPersistable(t)) continue;         // 正在下的不存（重启后无法续传）

        auto o = JsonValue::makeObject();
        o->set("id",         (int64_t)t.id);
        o->set("bvid",       t.bvid);
        o->set("cid",        (int64_t)t.cid);
        o->set("page",       (int64_t)t.page);
        o->set("pageCount",  (int64_t)t.pageCount);
        o->set("title",      t.title);
        o->set("outName",    t.outName);
        o->set("folder",     ws2u8(t.folder));
        o->set("videoCodec", t.videoCodec);
        o->set("audioCodec", t.audioCodec);
        o->set("qn",         (int64_t)t.qn);
        o->set("audioQn",    (int64_t)t.audioQn);
        o->set("audioOnly",  t.audioOnly);
        o->set("cover",      t.cover);
        o->set("duration",   (int64_t)t.duration);
        o->set("pubdate",    (int64_t)t.pubdate);
        o->set("desc",       t.desc);
        o->set("audioBytes", (int64_t)t.audioBytes);
        o->set("videoBytes", (int64_t)t.videoBytes);
        o->set("state",      (int64_t)(int)t.state);
        o->set("staged",     t.staged);
        o->set("error",      t.error);
        o->set("videoPath",  ws2u8(t.videoPath));
        o->set("audioPath",  ws2u8(t.audioPath));
        o->set("outPath",    ws2u8(t.outPath));
        o->set("deleteParts", t.deleteParts);
        o->set("totalBytes", (int64_t)t.progress.totalBytes);
        o->set("doneBytes",  (int64_t)t.progress.doneBytes);

        arr->push(o);
        ++saved;
    }

    const std::string text = arr->dump(2);
    const std::wstring path = tasksFilePath();
    const std::wstring tmp  = path + L".tmp";

    if (!writeWholeFile(tmp, text)) {
        logf("[store] save failed: cannot write %s", ws2u8(tmp).c_str());
        return;
    }
    if (!MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        DWORD e = GetLastError();
        logf("[store] save failed: MoveFileEx(%s -> %s) err=%lu",
             ws2u8(tmp).c_str(), ws2u8(path).c_str(), e);
        DeleteFileW(tmp.c_str());
        return;
    }
    logf("[store] saved %d tasks to %s", saved, ws2u8(path).c_str());
}

std::vector<DownloadTask> tasksLoad() {
    std::vector<DownloadTask> out;
    const std::wstring path = tasksFilePath();

    std::string raw = readWholeFile(path);
    if (raw.empty()) {
        logf("[store] no tasks.json at %s", ws2u8(path).c_str());
        return out;
    }

    std::string err;
    auto j = JsonValue::parse(raw, &err);
    if (!j || !j->isArray()) {
        logf("[store] load failed: parse error %s", err.c_str());
        return out;
    }

    auto str = [](const JsonPtr& p) -> std::string {
        return (p && p->isString()) ? p->asString() : std::string();
    };
    auto ws = [](const JsonPtr& p) -> std::wstring {
        std::string s = (p && p->isString()) ? p->asString() : std::string();
        return s.empty() ? std::wstring() : u82ws(s);
    };
    auto num = [](const JsonPtr& p, int64_t def) -> int64_t {
        return (p && p->isNumber()) ? p->asInt() : def;
    };
    auto boo = [](const JsonPtr& p, bool def) -> bool {
        return (p && p->isBool()) ? p->asBool() : def;
    };

    for (const auto& it : j->items()) {
        if (!it || !it->isObject()) continue;

        DownloadTask t;
        t.id         = (int)num(it->get("id"), 0);
        t.bvid       = str(it->get("bvid"));
        t.cid        = num(it->get("cid"), 0);
        t.page       = (int)num(it->get("page"), 1);
        t.pageCount  = (int)num(it->get("pageCount"), 1);
        t.title      = str(it->get("title"));
        t.outName    = str(it->get("outName"));
        t.folder     = ws(it->get("folder"));
        t.videoCodec = str(it->get("videoCodec"));
        t.audioCodec = str(it->get("audioCodec"));
        t.qn         = (int)num(it->get("qn"), 0);
        t.audioQn    = (int)num(it->get("audioQn"), 0);
        t.audioOnly  = boo(it->get("audioOnly"), false);
        t.cover      = str(it->get("cover"));
        t.duration   = (int)num(it->get("duration"), 0);
        t.pubdate    = num(it->get("pubdate"), 0);
        t.desc       = str(it->get("desc"));
        t.audioBytes = num(it->get("audioBytes"), 0);
        t.videoBytes = num(it->get("videoBytes"), 0);

        int st = (int)num(it->get("state"), (int64_t)TaskState::Done);
        if (st < (int)TaskState::Queued || st > (int)TaskState::Canceled) st = (int)TaskState::Done;
        t.state = (TaskState)st;
        t.staged = boo(it->get("staged"), false);

        // 不落盘的字段保持空：地址会过期，重启后需要重新解析
        t.videoUrl.clear();
        t.audioUrl.clear();
        t.cookie.clear();

        t.error     = str(it->get("error"));
        t.videoPath = ws(it->get("videoPath"));
        t.audioPath = ws(it->get("audioPath"));
        t.outPath   = ws(it->get("outPath"));
        t.deleteParts = boo(it->get("deleteParts"), true);
        t.progress.totalBytes = num(it->get("totalBytes"), 0);
        t.progress.doneBytes  = num(it->get("doneBytes"), 0);
        t.progress.speedBps   = 0;               // 瞬时速度不落盘
        t.progress.connections = 1;

        out.push_back(std::move(t));
    }

    logf("[store] loaded %d tasks from %s", (int)out.size(), ws2u8(path).c_str());
    return out;
}

} // namespace bd
