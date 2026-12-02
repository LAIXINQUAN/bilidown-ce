#pragma once
#include "core/base.h"
#include "dl/downloader.h"

#include <string>

namespace bd {

// ============================================================================
//  附加产物（下载页卡片右侧那排 chip）
//
//  位掩码约定（与 ui/dlpage.cpp 的 kExtraChips 一一对应）：
//    bit0 = 封面      <outName>-cover.<ext>
//    bit1 = xml 弹幕  <outName>.xml
//    bit2 = ass 弹幕  <outName>.ass
//    bit3 = nfo 刮削  <outName>.nfo
//    bit4 = 字幕      <outName>.<lan>.srt / .ass / .xml
//    bit5 = 音乐      （由 Downloader 的 audioOnly 负责，这里是占位）
//    bit6 = 下载      （由 Downloader 负责，本模块跳过）
//
//  所有函数都把产物落到 task.folder 下；失败时写 *err（可为 nullptr）。
//  全部为同步阻塞调用（网络 + 磁盘），UI 侧请丢到 Shell::runAsync 里。
// ============================================================================

// 字幕格式：多选，一种语言可以同时出多份
struct SubtitleOpts {
    bool srt = true;    // 默认只出 srt（和旧行为一致）
    bool ass = false;
    bool xml = false;   // B站原始字幕 json，便于二次处理
};

bool saveCover(const DownloadTask& t, std::string* err);
bool saveDanmakuXml(const DownloadTask& t, std::string* err);
bool saveDanmakuAss(const DownloadTask& t, std::string* err);
bool saveNfo(const DownloadTask& t, std::string* err);
bool saveSubtitle(const DownloadTask& t, std::string* err,
                  const SubtitleOpts& opts = SubtitleOpts{});
bool saveAudioMp3(const DownloadTask& t, std::string* err);

// 按 mask 依次执行（跳过 bit6），单项失败不中断，消息用「；」拼接。
bool saveAllExtras(const DownloadTask& t, uint32_t mask, std::string* err,
                   const SubtitleOpts& subOpts = SubtitleOpts{});

// 产物目录（task.folder 为空则返回空串）
std::wstring extrasTargetDir(const DownloadTask& t);

} // namespace bd
