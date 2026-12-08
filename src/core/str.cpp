// core/str.h 的实现。
// 窄/宽两套基本是同构的，能共用的都收成了模板，剩下的差异点是编码转换和
// Windows 文件名规则，那两块没法抽象。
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

template <typename Ch>
constexpr bool spaceLike(Ch c) {
    return c == Ch(' ') || c == Ch('\t') || c == Ch('\n') || c == Ch('\r') || c == Ch('\v') ||
           c == Ch('\f');
}

template <typename Ch>
constexpr Ch lowerOne(Ch c) {
    // 只折 ASCII。B 站标题里有大量全角英文和希腊字母，交给 towlower 会让
    // 文件名的字节长度跟着 locale 变，去重和截断都会跟着抖，不值。
    return (c >= Ch('A') && c <= Ch('Z')) ? static_cast<Ch>(c - Ch('A') + Ch('a')) : c;
}

template <typename Ch>
size_t trimLeft(std::basic_string_view<Ch> s) {
    size_t b = 0;
    while (b < s.size() && spaceLike(s[b])) ++b;
    return b;
}

int hexVal(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

// UTF-8 首字节声明的序列长。非法首字节返 1：逐字节吞掉，不会卡在原地。
size_t utf8SeqLen(unsigned char c) {
    if (c < 0x80) return 1;
    if ((c & 0xE0) == 0xC0) return 2;
    if ((c & 0xF0) == 0xE0) return 3;
    if ((c & 0xF8) == 0xF0) return 4;
    return 1;
}

// vsnprintf 要走两遍：第一遍传 nullptr 只量长度，第二遍按量到的长度分配。
// 用固定大小的缓冲区重试会在超长输入上截断（长标题 + 完整 URL 就够超）。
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
    // 参数是 int：超过 2G 个 wchar 的串不属于本工具的输入范围，钳住比截断崩好。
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

    // 先按 MB_ERR_INVALID_CHARS 严格走一遍。走不通说明服务端返回了半截 UTF-8
    // （B 站偶发的长简介截断就是这样），退回宽松模式换成 U+FFFD 继续，
    // 总比整条信息丢掉强。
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
    for (wchar_t& c : out) c = lowerOne(c);
    return out;
}

std::string trim(std::string_view s) {
    const size_t b = trimLeft(s);
    size_t e = s.size();
    while (e > b && spaceLike(s[e - 1])) --e;
    return std::string(s.substr(b, e - b));
}

std::wstring trimW(std::wstring_view s) {
    const size_t b = trimLeft(s);
    size_t e = s.size();
    while (e > b && spaceLike(s[e - 1])) --e;
    return std::wstring(s.substr(b, e - b));
}

// ---------------------------------------------------------------- 切分
//
// 语义是「至少返回一段」：空串进来得到 {""}，末尾有分隔符会多出一个空段。
// 调用方（选集列表、字幕行）都按这个前提写的，不要顺手改成过滤空段。

template <typename Ch>
std::vector<std::basic_string<Ch>> splitOn(std::basic_string_view<Ch> s, Ch sep) {
    std::vector<std::basic_string<Ch>> out;
    size_t start = 0;
    for (;;) {
        const size_t pos = s.find(sep, start);
        if (pos == std::basic_string_view<Ch>::npos) {
            out.emplace_back(s.substr(start));
            return out;
        }
        out.emplace_back(s.substr(start, pos - start));
        start = pos + 1;
    }
}

std::vector<std::string> splitStr(std::string_view s, char sep) { return splitOn(s, sep); }

std::vector<std::wstring> splitWs(std::wstring_view s, wchar_t sep) { return splitOn(s, sep); }

// ---------------------------------------------------------------- 前后缀 / 包含

bool startsWith(std::string_view s, std::string_view p) {
    return s.size() >= p.size() && s.compare(0, p.size(), p) == 0;
}

bool endsWith(std::string_view s, std::string_view p) {
    return s.size() >= p.size() && s.compare(s.size() - p.size(), p.size(), p) == 0;
}

bool contains(std::string_view s, std::string_view p) { return s.find(p) != std::string_view::npos; }

bool containsI(std::string_view s, std::string_view p) {
    if (p.empty()) return true;
    if (p.size() > s.size()) return false;
    // 这里不用 std::search + 自定义谓词：这个函数在解析热路径上，每条字符串
    // 字段都要过一遍关键字检查，裸循环省掉迭代器的层层包装。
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
    // pos 跳的是 to.size()，所以 to 里含 from 也不会原地打转。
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
        // RFC 3986 的 unreserved 集合，七个标记字符里 - _ . ~ 四个放过。
        // 这几个少放一个，签名串就会和浏览器里算出来的对不上。
        const bool keep = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                          (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~';
        if (keep) {
            out.push_back(static_cast<char>(c));
            continue;
        }
        out.push_back('%');
        out.push_back(kHex[(c >> 4) & 0x0Fu]);
        out.push_back(kHex[c & 0x0Fu]);
    }
    return out;
}

std::string urlDecode(std::string_view s) {
    std::string out;
    out.reserve(s.size());

    size_t i = 0;
    while (i < s.size()) {
        const char c = s[i];
        if (c == '+') {
            out.push_back(' ');
            ++i;
            continue;
        }
        if (c == '%' && i + 2 < s.size()) {
            const int hi = hexVal(s[i + 1]);
            const int lo = hexVal(s[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out.push_back(static_cast<char>((hi << 4) | lo));
                i += 3;
                continue;
            }
        }
        out.push_back(c);
        ++i;
    }
    return out;
}

std::string queryEncode(const std::vector<std::pair<std::string, std::string>>& kv) {
    std::vector<std::pair<std::string, std::string>> sorted(kv);

    // 按 raw key 的字节序升序，key 相同再比 value。
    // 排序必须发生在 urlEncode 之前——编码后的大小写和百分号会改变比较结果，
    // 换个顺序签出来的 wbi 就和浏览器对不上了。
    std::sort(sorted.begin(), sorted.end(),
              [](const std::pair<std::string, std::string>& a,
                 const std::pair<std::string, std::string>& b) {
                  const int c = std::string_view(a.first).compare(std::string_view(b.first));
                  return c != 0 ? c < 0
                                : std::string_view(a.second).compare(std::string_view(b.second)) < 0;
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

    // 先按 1024 除到合适的档，再补一次进位：否则 1048546 字节会四舍五入成
    // "1024.0 KB"，看着像单位算错了。
    while (v >= 1024.0 && u < 4) {
        v /= 1024.0;
        ++u;
    }
    while (v >= 1023.95 && u < 4) {
        v /= 1024.0;
        ++u;
    }

    char buf[64];
    // 个位数给两位小数（1.25 GB 有信息量），两位数以上给一位（12.3 MB 够看）。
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
        if (c < 0x20) continue;

        // Windows 的九个非法字符。用 switch 而不是查表，是因为表要判大小写和
        // locale，反而更容易写错。
        switch (c) {
            case '\\': case '/': case ':': case '*':
            case '?':  case '"': case '<': case '>': case '|':
                break;
            default:
                clean.push_back(static_cast<char>(c));
                break;
        }
    }

    // 按字节截，但必须落在完整字符的边界上：截在 UTF-8 中间那个字节，
    // CreateFileW 会直接失败，用户看到的是「下载完成但文件不见了」。
    if (clean.size() > maxBytes) {
        size_t i = 0;
        while (i < clean.size()) {
            const size_t need = utf8SeqLen(static_cast<unsigned char>(clean[i]));
            if (i + need > maxBytes) break;
            i += need;
        }
        clean.resize(i);
    }

    // 纯控制字符的标题净化完是空的，给个兜底名字，否则文件建不出来。
    return clean.empty() ? std::string("unnamed") : clean;
}

// ---------------------------------------------------------------- 时间

std::string nowStamp(bool withTime) {
    SYSTEMTIME st{};
    ::GetLocalTime(&st);

    char buf[64];
    if (withTime) {
        // 时分用 - 不用 :：冒号在 Windows 文件名里非法，写进去会静默失败。
        std::snprintf(buf, sizeof buf, "%04d-%02d-%02d_%02d-%02d", st.wYear, st.wMonth, st.wDay,
                      st.wHour, st.wMinute);
    } else {
        std::snprintf(buf, sizeof buf, "%04d-%02d-%02d", st.wYear, st.wMonth, st.wDay);
    }
    return std::string(buf);
}

std::int64_t nowMs() {
    using namespace std::chrono;
    return static_cast<std::int64_t>(
        duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count());
}

// ---------------------------------------------------------------- 路径

std::string baseNameU8(std::string_view path) {
    // 正斜杠和反斜杠都当分隔符：解析出来的流地址可能来自 JSON，里面是 /。
    const size_t pos = path.find_last_of("\\/");
    if (pos == std::string_view::npos) return std::string(path);
    return std::string(path.substr(pos + 1));
}

std::string baseNameNoExt(std::string_view path) {
    std::string base = baseNameU8(path);
    const size_t dot = base.find_last_of('.');
    // dot > 0 而不是 != npos：".gitignore" 这种以点开头的名字，去掉「扩展名」会变成空串。
    if (dot != std::string::npos && dot > 0) base.resize(dot);
    return base;
}

} // namespace bd
