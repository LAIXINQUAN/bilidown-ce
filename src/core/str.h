#pragma once
#include "core/base.h"

namespace bd {

std::string  ws2u8(std::wstring_view w);
std::wstring u82ws(std::string_view s);

std::string  lowerAscii(std::string_view s);
std::wstring lowerW(std::wstring_view s);

std::string  trim(std::string_view s);
std::wstring trimW(std::wstring_view s);

std::vector<std::string>  splitStr(std::string_view s, char sep);
std::vector<std::wstring> splitWs(std::wstring_view s, wchar_t sep);

bool startsWith(std::string_view s, std::string_view p);
bool endsWith(std::string_view s, std::string_view p);
bool contains(std::string_view s, std::string_view p);
bool containsI(std::string_view s, std::string_view p);   // ascii case-insensitive
bool startsWithW(std::wstring_view s, std::wstring_view p);
bool containsW(std::wstring_view s, std::wstring_view p);

std::string replaceAll(std::string s, std::string_view from, std::string_view to);
std::string  fmt(const char* f, ...);

std::string urlEncode(std::string_view s);          // RFC3986 strict (space -> %20)
std::string urlDecode(std::string_view s);
std::string queryEncode(const std::vector<std::pair<std::string, std::string>>& kv);  // sorted by key

// Human readable byte size, e.g. "12.3 MB"
std::string humanSize(int64_t bytes);
std::string humanTime(int64_t seconds);   // "12:34" or "1:02:03"

// Windows illegal chars removed + UTF-8 byte-truncated to `maxBytes` (default 199)
std::string sanitizeFileName(std::string_view name, size_t maxBytes = 199);

std::string nowStamp(bool withTime);      // 2026-12-01 or 2026-12-01_21:30
std::int64_t nowMs();

std::string baseNameU8(std::string_view path);
std::string baseNameNoExt(std::string_view path);

} // namespace bd