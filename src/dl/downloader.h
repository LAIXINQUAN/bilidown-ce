#pragma once
#include "core/base.h"
#include "bili/model.h"

namespace bd {

enum class TaskState { Queued, Running, Paused, Merging, Done, Failed, Canceled };

const char* taskStateName(TaskState s);

struct DownloadTask {
    int      id = 0;
    std::string bvid;
    int64_t  cid = 0;
    int      page = 1;
    int      pageCount = 1;     // 所属视频的总分P 数，1 表示单视频（UI 不显示"第 N P"）
    std::string title;          // 原始标题
    std::string outName;        // 已清洗
    std::wstring folder;        // 目标目录（绝对）
    std::string videoUrl;
    std::string audioUrl;
    std::string videoCodec;
    std::string audioCodec;
    std::string referer = "https://www.bilibili.com";
    std::string cookie;
    int      qn = 0;
    int      audioQn = 0;
    bool     audioOnly = false;   // true: 只下音频，输出 .mp3

    // 卡片上展示用（入队时从 VideoInfo / PlayInfo 抄一份，UI 不必回查视频）
    std::string cover;            // 封面 URL
    int      duration = 0;        // 秒
    int64_t  pubdate = 0;         // Unix 秒
    std::string desc;             // 简介
    int64_t  audioBytes = 0;      // 音频轨体积（元数据里带的 size，未知为 0）
    int64_t  videoBytes = 0;      // 视频轨体积

    TaskState state = TaskState::Queued;
    // 停在「待下载」不自动开工。真正开始前用户可以随便改画质/音质/只有音频，
    // 改完点「开始下载」才置 false。省得入队即跑，画质只能在确认卡上赌一次。
    bool staged = false;
    TaskProgress progress;
    std::string error;

    // 输出文件
    std::wstring videoPath;
    std::wstring audioPath;
    std::wstring outPath;       // 最终 mp4
    bool deleteParts = true;
};

// 线程池下载器：多线程分块 + 断点续传
class Downloader {
public:
    static Downloader& get();
    ~Downloader();

    void setMaxConcurrent(int n);      // 同时下载任务数（默认 1，与原版一致）
    int  maxConcurrent() const;
    void setConnections(int n);        // 单文件连接数（默认 16）
    int  connections() const;

    void start();
    void stop();                        // 取消全部并退出工作线程

    int  enqueue(DownloadTask task);    // 返回 task id
    // 入队但停在「待下载」不自动开工：用户可以在待下载页慢慢改画质/音质/仅音频，
    // 改完点「开始下载」（startStaged）才真正跑。
    int  stage(DownloadTask task);
    // 让所有 staged 任务开始下载（不传 id 就全部放行）。
    void startStaged(int taskId = -1);
    // 把历史记录塞进列表，状态保持 Done/Failed/Canceled，不入队、不下载、不触发回调。
    // 用于启动时从 tasks.json 恢复已完成/失败的记录。
    void seedHistory(const DownloadTask& task);
    void cancel(int taskId);
    void cancelAll();
    void retry(int taskId);
    void remove(int taskId);            // 从列表彻底删掉（先取消）

    // 改画质/音质：只对还没开始的任务生效；生效后触发 onQualityChanged，
    // 由宿主重新解析 playurl 再调 updateResolved 填回真实地址。
    void setQuality(int taskId, int qn, int audioQn);
    void setAudioOnly(int taskId, bool onlyAudio);   // 批量面板：切成/切回「仅音频 mp3」
    // 宿主解析完新地址后回填
    void updateResolved(int taskId, const std::string& videoUrl, const std::string& audioUrl,
                        const std::string& videoCodec, const std::string& audioCodec,
                        int qn, int audioQn, int64_t videoBytes, int64_t audioBytes);

    std::vector<DownloadTask> snapshot() const;
    bool snapshotOf(int taskId, DownloadTask& out) const;
    int  runningCount() const;
    int  activeCount() const { return (int)snapshot().size(); }
    void removeFinished();

    // 回调（在 UI 线程外触发；宿主需自行 marshal 到 UI 线程）
    std::function<void(int)> onProgressChanged;     // taskId
    std::function<void(int)> onStateChanged;        // taskId

    void notifyProgress(int taskId);                // 内部用
    // 混流：ffmpeg -i v -i a -c copy
    static bool mergeWithFFmpeg(const std::wstring& ffmpegPath,
                                const std::wstring& video, const std::wstring& audio,
                                const std::wstring& out, std::string* log);

private:
    Downloader();
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// 极简 GET 到文件（断点续传 + 进度回调），失败返回 false
bool httpDownloadToFile(const std::string& url,
                        const std::wstring& destPath,
                        const std::vector<std::pair<std::string, std::string>>& headers,
                        std::atomic<bool>* cancelFlag,
                        std::function<void(int64_t done, int64_t total, int64_t speed)> onTick,
                        std::string* error);

} // namespace bd