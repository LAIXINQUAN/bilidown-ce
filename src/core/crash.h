#pragma once
#include "core/base.h"

namespace bd {

// 崩溃报告目录：%APPDATA%\bilidown-native\crashes（首次查询时自动创建）。
std::wstring crashDir();

// 安装全局崩溃捕获。幂等，重复调用无副作用。
// 捕获范围：未处理 SEH 异常、std::terminate、purecall、CRT 非法参数、abort。
// 命中后写 <crashes>\crash-YYYYMMDD-HHMMSS-<pid>.txt（含异常码、地址、模块、
// 寄存器、调用栈）并在 dbghelp.dll 可用时同时落一份 .dmp。
//
// 本函数已由 core/crash.cpp 的静态初始化器在进程启动时自动调用，
// 业务代码通常无需手动调用；保留导出是为了让启动流程能显式确认安装结果。
void crashInstall();

// 主动上报一次非致命错误（不终止进程）。用于捕获到不该发生的状态时留痕，
// 例如 FFmpeg 返回 0 字节、索引越界前的防御性检查。
void crashReport(const char* why);

} // namespace bd
