#pragma once
#include "core/base.h"
#include "dl/downloader.h"

#include <vector>

namespace bd {

// 任务列表落盘：%APPDATA%\bilidown-native\tasks.json
// 只存「可重建」的字段；不存 URL（会过期），不存进度里的瞬时速度。
void tasksSave(const std::vector<DownloadTask>& tasks);          // 全量覆盖写
std::vector<DownloadTask> tasksLoad();                            // 读，失败返回空

} // namespace bd
