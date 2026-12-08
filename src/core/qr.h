#pragma once
#include <string>
#include <vector>
#include <cstdint>

namespace bd {

// 生成二维码并保存为 PNG（灰度 8bit，带 4 模块静区）。
// text 按 UTF-8 字节流编码（byte mode），自动选版本 1..10、纠错等级 M。
bool qrSavePng(const std::string& text, const std::wstring& pngPath);

// 只生成模块矩阵（1=深色），供自测/对比使用。返回 false 表示内容过长。
bool qrMatrix(const std::string& text, int& size, std::vector<uint8_t>& modules, int& version);

// 把模块矩阵画成灰度像素（255=白底，0=黑模块），含 quiet 模块的静区。
// qrSavePng 与二维码往返自测共用这一处渲染，避免两份绘制代码各自漂移：
// 只让自测走自己那套循环，PNG 真实产路出问题就测不出来。
void qrRenderGray(const std::vector<uint8_t>& modules, int size, int scale, int quiet,
                  int& w, int& h, std::vector<uint8_t>& px);

} // namespace bd