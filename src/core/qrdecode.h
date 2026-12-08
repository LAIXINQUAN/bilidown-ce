#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace bd {

// 用一个成熟的识别库（quirc）把二维码灰度图解回文本。
//
// 存在的意义只有一件事：**验证**。生成侧用 qrcodegen，但「生成的东西扫码枪
// 认不认」是它管不到的 —— 掩码选错、静区被裁、格式位错位，全都只会表现为
// 「手机扫不出来」。把 quirc 摆在对面做一次解码回读，就能在 selftest 里把
// 「扫码失败」从靠手机试变成一条自动断言。
//
// gray 是单通道 8bit，行优先，长度必须 >= w*h。w/h 是像素尺寸。
// 解不出来（没找到码 / 纠错失败）返回 false，*text 保持原样。
bool qrDecodeGray(const std::vector<uint8_t>& gray, int w, int h, std::string* text);

// 便捷版：把 qrMatrix 给的模块矩阵按 scale 放大、加 quiet 模块静区，编成
// 灰度图后解码。生成与识别用同一份几何参数，专门给自测用。
bool qrRoundTrip(const std::string& text, std::string* decoded);

}  // namespace bd
