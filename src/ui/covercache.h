#pragma once
// 封面缓存：B站封面是 HTTP 图片，D2D 只能加载本地文件。
// 这里做「后台下载 + 落盘 + 路径记忆」，UI 侧只拿路径，拿不到就画占位框。
#include <condition_variable>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>

namespace bd {

class CoverCache {
public:
    CoverCache() = default;
    ~CoverCache();
    CoverCache(const CoverCache&) = delete;
    CoverCache& operator=(const CoverCache&) = delete;

    // 返回本地文件路径；未就绪返回空串（首次调用会在后台开始下载）。
    // 失败过的 URL 不会重试（省流量），返回空串。
    std::wstring get(const std::string& url);

    void stop();

private:
    void ensureWorker();
    void loop();

    struct Ent {
        std::wstring path;
        int state = 0;      // 0=排队 1=下载中 2=完成 3=失败
    };

    std::mutex mu_;
    std::condition_variable cv_;
    std::deque<std::string> q_;
    std::unordered_map<std::string, Ent> map_;
    std::thread th_;
    bool started_ = false;
    bool stop_ = false;
};

} // namespace bd
