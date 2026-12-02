#pragma once
#include "core/base.h"
#include "core/json.h"

namespace bd {

struct VideoPage {          // 分P
    int     page   = 1;
    int64_t cid    = 0;
    std::string title;
    int     duration = 0;
};

struct VideoInfo {
    std::string bvid;
    int64_t aid = 0;
    int64_t cid = 0;
    std::string title;
    std::string cover;
    std::string desc;
    std::string uploader;
    int64_t uploaderMid = 0;
    std::wstring uploaderAvatar;
    std::vector<VideoPage> pages;
    int64_t pubdate = 0;
    int duration = 0;
    bool isSeason = false;
    std::string seasonTitle;
    int seasonCount = 0;
    std::vector<VideoInfo> sections;
};

struct StreamTrack {
    int64_t id = 0;         // quality / audio id
    std::string codecs;     // avc1.640032 / ec-3 ...
    int bandwidth = 0;
    std::string baseUrl;
    std::vector<std::string> backupUrls;
    int width = 0, height = 0;
    int frameRate = 0;
    int64_t size = 0;       // 流体积（字节，playurl 未给则为 0）
    bool isAv1 = false, isHevc = false, isDolby = false, is8k = false;
    std::string label;      // "1080P 高清"
};

struct PlayInfo {
    std::vector<StreamTrack> videos;
    std::vector<StreamTrack> audios;
    bool loginRequired = false;
    int  qn = 0;
    std::string error;
};

struct Subtitle {
    std::string lan;
    std::string lanDoc;
    std::string url;        // 可能以 // 开头
};

struct TaskProgress {
    int64_t totalBytes = 0;
    int64_t doneBytes = 0;
    int64_t speedBps = 0;
    int  connections = 1;
    double percent() const { return totalBytes > 0 ? (double)doneBytes * 100.0 / (double)totalBytes : 0.0; }
};

} // namespace bd