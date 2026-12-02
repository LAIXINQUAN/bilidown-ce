// core/str.h 的全部实现：编码转换、ASCII 小写、裁剪、切分、URL 编解码、
// 人类可读尺寸/时长、文件名净化、时间戳、路径取基名。
#include "core/str.h"

#include <algorithm>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

namespace bd {
namespace {

inline bool isSpaceA(char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\v' || c == '\f';
}
inline bool isSpaceW(wchar_t c) {
    return c == L' ' || c == L'\t' || c == L'\n' || c == L'\r' || c == L'\v' || c == L'\f';
}
inline bool isDigitA(char c) { return c >= '0' && c <= '9'; }

inline char lowerOne(char c) {
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
}
inline wchar_t lowerOneW(wchar_t c) {
    return (c >= L'A' && c <= L'Z') ? static_cast<wchar_t>(c - L'A' + L'a') : c;
}

int hexVal(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

// 单个 UTF-8 序列应有的字节数；非法首字节按 1 处理（逐字节吞掉，不卡死）。
size_t utf8SeqLen(unsigned char c) {
    if (c < 0x80) return 1;
    if ((c & 0xE0) == 0xC0) return 2;
    if ((c & 0xF0) == 0xE0) return 3;
    if ((c & 0xF8) == 0xF0) return 4;
    return 1;
}

// 把 vsnprintf 的结果落到 std::string；两遍扫描先量长度再分配。
std::string vformat(const char* f, va_list ap) {
    if (f == nullptr) return {};
    va_list probe;
    va_copy(probe, ap);
    const int n = std::vsnprintf(nullptr, 0, f, probe);
    va_end(probe);
    if (n <= 0) return {};
    std::string out(static_cast<size_t>(n) + 1, '\0');
    std::vsnprintf(out.data(), out.size(), f, ap);
    out.resize(static_cast<size_t>(n));
    return out;
}

} // namespace

// ---------------------------------------------------------------- 编码转换

std::string ws2u8(std::wstring_view w) {
    if (w.empty()) return {};
    const int len = static_cast<int>(w.size() > 0x7FFFFFFFu ? 0x7FFFFFFFu : w.size());
    int n = ::WideCharToMultiByte(CP_UTF8, 0, w.data(), len, nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string out(static_cast<size_t>(n), '\0');
    n = ::WideCharToMultiByte(CP_UTF8, 0, w.data(), len, out.data(), n, nullptr, nullptr);
    if (n <= 0) return {};
    out.resize(static_cast<size_t>(n));
    return out;
}

std::wstring u82ws(std::string_view s) {
    if (s.empty()) return {};
    const int len = static_cast<int>(s.size() > 0x7FFFFFFFu ? 0x7FFFFFFFu : s.size());
    // 先按严格模式试一次；遇到非法字节退回宽松模式（非法序列替换成 U+FFFD）。
    DWORD flags = MB_ERR_INVALID_CHARS;
    int n = ::MultiByteToWideChar(CP_UTF8, flags, s.data(), len, nullptr, 0);
    if (n <= 0) {
        flags = 0;
        n = ::MultiByteToWideChar(CP_UTF8, flags, s.data(), len, nullptr, 0);
    }
    if (n <= 0) return {};
    std::wstring out(static_cast<size_t>(n), L'\0');
    n = ::MultiByteToWideChar(CP_UTF8, flags, s.data(), len, out.data(), n);
    if (n <= 0) return {};
    out.resize(static_cast<size_t>(n));
    return out;
}

// ---------------------------------------------------------------- 大小写 / 裁剪

std::string lowerAscii(std::string_view s) {
    std::string out(s);
    for (char& c : out) c = lowerOne(c);
    return out;
}

std::wstring lowerW(std::wstring_view s) {
    std::wstring out(s);
    for (wchar_t& c : out) c = lowerOneW(c);
    return out;
}

std::string trim(std::string_view s) {
    size_t b = 0, e = s.size();
    while (b < e && isSpaceA(s[b])) ++b;
    while (e > b && isSpaceA(s[e - 1])) --e;
    return std::string(s.substr(b, e - b));
}

std::wstring trimW(std::wstring_view s) {
    size_t b = 0, e = s.size();
    while (b < e && isSpaceW(s[b])) ++b;
    while (e > b && isSpaceW(s[e - 1])) --e;
    return std::wstring(s.substr(b, e - b));
}

// ---------------------------------------------------------------- 切分

std::vector<std::string> splitStr(std::string_view s, char sep) {
    std::vector<std::string> out;
    size_t start = 0;
    for (;;) {
        const size_t pos = s.find(sep, start);
        if (pos == std::string_view::npos) {
            out.emplace_back(s.substr(start));
            break;
        }
        out.emplace_back(s.substr(start, pos - start));
        start = pos + 1;
    }
    return out;
}

std::vector<std::wstring> splitWs(std::wstring_view s, wchar_t sep) {
    std::vector<std::wstring> out;
    size_t start = 0;
    for (;;) {
        const size_t pos = s.find(sep, start);
        if (pos == std::wstring_view::npos) {
            out.emplace_back(s.substr(start));
            break;
        }
        out.emplace_back(s.substr(start, pos - start));
        start = pos + 1;
    }
    return out;
}

// ---------------------------------------------------------------- 前后缀 / 包含

bool startsWith(std::string_view s, std::string_view p) {
    return s.size() >= p.size() && s.compare(0, p.size(), p) == 0;
}

bool endsWith(std::string_view s, std::string_view p) {
    return s.size() >= p.size() && s.compare(s.size() - p.size(), p.size(), p) == 0;
}

bool contains(std::string_view s, std::string_view p) {
    return s.find(p) != std::string_view::npos;
}

bool containsI(std::string_view s, std::string_view p) {
    if (p.empty()) return true;
    if (p.size() > s.size()) return false;
    const size_t last = s.size() - p.size();
    for (size_t i = 0; i <= last; ++i) {
        size_t k = 0;
        while (k < p.size() && lowerOne(s[i + k]) == lowerOne(p[k])) ++k;
        if (k == p.size()) return true;
    }
    return false;
}

bool startsWithW(std::wstring_view s, std::wstring_view p) {
    return s.size() >= p.size() && s.compare(0, p.size(), p) == 0;
}

bool containsW(std::wstring_view s, std::wstring_view p) {
    return s.find(p) != std::wstring_view::npos;
}

// ---------------------------------------------------------------- 替换 / 格式化

std::string replaceAll(std::string s, std::string_view from, std::string_view to) {
    if (from.empty()) return s;
    size_t pos = 0;
    while ((pos = s.find(from, pos)) != std::string::npos) {
        s.replace(pos, from.size(), to);
        pos += to.size();
    }
    return s;
}

std::string fmt(const char* f, ...) {
    va_list ap;
    va_start(ap, f);
    std::string out = vformat(f, ap);
    va_end(ap);
    return out;
}

// ---------------------------------------------------------------- URL 编解码

std::string urlEncode(std::string_view s) {
    static constexpr char kHex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(s.size() + s.size() / 4);
    for (const char ch : s) {
        const unsigned char c = static_cast<unsigned char>(ch);
        const bool unreserved = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                                (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~';
        if (unreserved) {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('%');
            out.push_back(kHex[(c >> 4) & 0x0Fu]);
            out.push_back(kHex[c & 0x0Fu]);
        }
    }
    return out;
}

std::string urlDecode(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        const char c = s[i];
        if (c == '+') {
            out.push_back(' ');
            continue;
        }
        if (c == '%' && i + 2 < s.size()) {
            const int hi = hexVal(s[i + 1]);
            const int lo = hexVal(s[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out.push_back(static_cast<char>((hi << 4) | lo));
                i += 2;
                continue;
            }
        }
        out.push_back(c);
    }
    return out;
}

std::string queryEncode(const std::vector<std::pair<std::string, std::string>>& kv) {
    std::vector<std::pair<std::string, std::string>> sorted(kv);
    // 按 raw key 的字节序升序；key 相同再比 value，保证输出完全确定。
    std::sort(sorted.begin(), sorted.end(),
              [](const std::pair<std::string, std::string>& a,
                 const std::pair<std::string, std::string>& b) {
                  const int c = std::string_view(a.first).compare(std::string_view(b.first));
                  if (c != 0) return c < 0;
                  return std::string_view(a.second).compare(std::string_view(b.second)) < 0;
              });
    std::string out;
    bool first = true;
    for (const auto& [k, v] : sorted) {
        if (!first) out.push_back('&');
        first = false;
        out += urlEncode(k);
        out.push_back('=');
        out += urlEncode(v);
    }
    return out;
}

// ---------------------------------------------------------------- 人类可读

std::string humanSize(int64_t bytes) {
    if (bytes < 0) bytes = 0;
    if (bytes < 1024) return std::to_string(bytes) + " B";
    static constexpr const char* kUnits[] = { "B", "KB", "MB", "GB", "TB" };
    double v = static_cast<double>(bytes);
    int u = 0;
    while (v >= 1024.0 && u < 4) {
        v /= 1024.0;
        ++u;
    }
    // 四舍五入会顶到 1024 时再升一级，避免出现 "1024.0 KB"
    while (v >= 1023.95 && u < 4) {
        v /= 1024.0;
        ++u;
    }
    char buf[64];
    if (v < 10.0) {
        std::snprintf(buf, sizeof buf, "%.2f %s", v, kUnits[u]);
    } else {
        std::snprintf(buf, sizeof buf, "%.1f %s", v, kUnits[u]);
    }
    return std::string(buf);
}

std::string humanTime(int64_t seconds) {
    if (seconds < 0) seconds = 0;
    const int64_t h = seconds / 3600;
    const int64_t m = (seconds % 3600) / 60;
    const int64_t s = seconds % 60;
    char buf[48];
    if (seconds < 60) {
        std::snprintf(buf, sizeof buf, "0:%02d", static_cast<int>(s));
    } else if (seconds < 3600) {
        std::snprintf(buf, sizeof buf, "%d:%02d", static_cast<int>(m), static_cast<int>(s));
    } else {
        std::snprintf(buf, sizeof buf, "%d:%02d:%02d", static_cast<int>(h), static_cast<int>(m),
                      static_cast<int>(s));
    }
    return std::string(buf);
}

// ---------------------------------------------------------------- 文件名净化

std::string sanitizeFileName(std::string_view name, size_t maxBytes) {
    std::string clean;
    clean.reserve(name.size());
    for (const char ch : name) {
        const unsigned char c = static_cast<unsigned char>(ch);
        if (c < 0x20) continue;                       // 控制字符
        switch (c) {
            case '\\': case '/': case ':': case '*':
            case '?':  case '"': case '<': case '>': case '|':
                continue;                             // Windows 非法字符
            default:
                break;
        }
        clean.push_back(static_cast<char>(c));
    }

    // 按 UTF-8 字节截断，且落在完整字符边界上。
    if (clean.size() > maxBytes) {
        size_t i = 0;
        while (i < clean.size()) {
            const size_t need = utf8SeqLen(static_cast<unsigned char>(clean[i]));
            if (i + need > maxBytes) break;
            i += need;
        }
        clean.resize(i);
    }

    if (clean.empty()) return "unnamed";
    return clean;
}

// ---------------------------------------------------------------- 时间

std::string nowStamp(bool withTime) {
    SYSTEMTIME st{};
    ::GetLocalTime(&st);
    char buf[64];
    if (withTime) {
        // 用 - 而不是 : 分隔时分：冒号在 Windows 文件名里非法
        std::snprintf(buf, sizeof buf, "%04d-%02d-%02d_%02d-%02d", static_cast<int>(st.wYear),
                      static_cast<int>(st.wMonth), static_cast<int>(st.wDay),
                      static_cast<int>(st.wHour), static_cast<int>(st.wMinute));
    } else {
        std::snprintf(buf, sizeof buf, "%04d-%02d-%02d", static_cast<int>(st.wYear),
                      static_cast<int>(st.wMonth), static_cast<int>(st.wDay));
    }
    return std::string(buf);
}

std::int64_t nowMs() {
    using namespace std::chrono;
    const auto ms = duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
    return static_cast<std::int64_t>(ms);
}

// ---------------------------------------------------------------- 路径

std::string baseNameU8(std::string_view path) {
    const size_t pos = path.find_last_of("\\/");
    if (pos == std::string_view::npos) return std::string(path);
    return std::string(path.substr(pos + 1));
}

std::string baseNameNoExt(std::string_view path) {
    std::string base = baseNameU8(path);
    const size_t dot = base.find_last_of('.');
    if (dot != std::string::npos && dot > 0) base.resize(dot);
    return base;
}

} // namespace bd
