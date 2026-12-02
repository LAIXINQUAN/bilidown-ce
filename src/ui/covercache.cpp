#include "ui/covercache.h"

#include <algorithm>
#include <fstream>
#include <vector>

#include "core/http.h"
#include "core/log.h"
#include "core/md5.h"
#include "core/settings.h"
#include "core/str.h"

namespace bd {
namespace {

// 封面目录：%APPDATA%\bilidown-native\covers
std::wstring coverDir() {
    static std::wstring dir;
    static bool inited = false;
    if (!inited) {
        inited = true;
        dir = appDataDir() + L"\\covers";
        CreateDirectoryW(dir.c_str(), nullptr);
    }
    return dir;
}

std::wstring pathFor(const std::string& url) {
    return coverDir() + L"\\" + u82ws(md5Hex(url)) + L".img";
}

bool fileExists(const std::wstring& p) {
    const DWORD a = GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

bool writeAll(const std::wstring& p, const std::string& bytes) {
    std::ofstream f(p.c_str(), std::ios::binary | std::ios::trunc);
    if (!f) return false;
    f.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    return f.good();
}

// 小图（几百 KB）只留最近若干个，避免目录无限长
void trimCache() {
    static int counter = 0;
    if (++counter % 40 != 0) return;
    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW((coverDir() + L"\\*.img").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    struct Item { std::wstring name; FILETIME t; };
    std::vector<Item> items;
    do {
        items.push_back(Item{ fd.cFileName, fd.ftLastWriteTime });
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    if (items.size() <= 200) return;
    std::sort(items.begin(), items.end(), [](const Item& a, const Item& b) {
        return CompareFileTime(&a.t, &b.t) < 0;   // 旧的前面
    });
    for (size_t i = 0; i + 200 < items.size(); ++i) {
        DeleteFileW((coverDir() + L"\\" + items[i].name).c_str());
    }
}

} // namespace

CoverCache::~CoverCache() { stop(); }

void CoverCache::stop() {
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (!started_) return;
        stop_ = true;
    }
    cv_.notify_all();
    if (th_.joinable()) th_.join();
    std::lock_guard<std::mutex> lk(mu_);
    started_ = false;
    stop_ = false;
    q_.clear();
}

void CoverCache::ensureWorker() {
    if (started_) return;
    started_ = true;
    th_ = std::thread([this] { loop(); });
}

void CoverCache::loop() {
    for (;;) {
        std::string url;
        {
            std::unique_lock<std::mutex> lk(mu_);
            cv_.wait(lk, [this] { return stop_ || !q_.empty(); });
            if (stop_) return;
            url = q_.front();
            q_.pop_front();
            auto it = map_.find(url);
            if (it != map_.end()) it->second.state = 1;
        }

        const std::wstring dest = pathFor(url);
        bool ok = fileExists(dest);
        if (!ok) {
            HttpResponse r = httpGet(url, "");
            // B站封面走 CDN，不带 Referer 也能拿；失败就让 UI 画占位
            if (r.ok && r.status >= 200 && r.status < 300 && r.body.size() > 32) {
                ok = writeAll(dest, r.body);
                if (!ok) logf("cover: write failed for %s", url.c_str());
            } else {
                logf("cover: fetch failed status=%d err=%s url=%.120s",
                     r.status, r.error.c_str(), url.c_str());
            }
        }

        {
            std::lock_guard<std::mutex> lk(mu_);
            auto it = map_.find(url);
            if (it != map_.end()) {
                it->second.state = ok ? 2 : 3;
                if (ok) it->second.path = dest;
            }
        }
        if (ok) trimCache();
    }
}

std::wstring CoverCache::get(const std::string& url) {
    if (url.empty()) return std::wstring();

    std::lock_guard<std::mutex> lk(mu_);
    auto it = map_.find(url);
    if (it != map_.end()) {
        if (it->second.state == 2) return it->second.path;
        return std::wstring();          // 排队 / 下载中 / 失败
    }

    // 首次见到：先看磁盘上是否已有（上次运行留下的）
    if (fileExists(pathFor(url))) {
        Ent e;
        e.state = 2;
        e.path = pathFor(url);
        map_.emplace(url, std::move(e));
        return map_.find(url)->second.path;
    }

    Ent e;
    e.state = 0;
    map_.emplace(url, std::move(e));
    q_.push_back(url);
    ensureWorker();
    cv_.notify_one();
    return std::wstring();
}

} // namespace bd
