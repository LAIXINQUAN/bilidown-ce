#pragma once
#include "core/base.h"

namespace bd {

void logOpen(const std::wstring& filePath);
void logClose();
void logf(const char* fmt, ...);

} // namespace bd