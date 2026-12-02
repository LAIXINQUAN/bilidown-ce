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

} // namespace bd