// core/json.h 的实现。
//
// 自己写而不是拉 nlohmann：这个解析器只需要吃 B 站接口那几种固定形状，
// 但要求两件事是现成库给不了的——空对象/空数组不能被折叠成 null
// （接口里 "data":{} 和 "data":null 语义不一样），以及键顺序要原样保住
// （settings.json 是给人看的，字段顺序变动会让 diff 变成一团）。
#include "core/json.h"

#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

namespace bd {
namespace {

// 恶意深嵌套会把默认的 8MB 栈打穿，200 层对真实接口够用（B 站响应最深十来层）。
constexpr int kMaxDepth = 200;

// 码点转 UTF-8。代理区码点和越过 U+10FFFF 的码点一律落 U+FFFD：
// 宁可显示成问号，也不要往 std::string 里塞非法字节——上游 HTTP 层按
// 严格 UTF-8 校验，漏一个坏字节整包解析就报错了。
void appendUtf8(std::string& out, uint32_t cp) {
    if (cp > 0x10FFFFu || (cp >= 0xD800u && cp <= 0xDFFFu)) cp = 0xFFFDu;

    if (cp < 0x80u) {
        out.push_back(static_cast<char>(cp));
        return;
    }
    if (cp < 0x800u) {
        out.push_back(static_cast<char>(0xC0u | (cp >> 6)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
        return;
    }
    if (cp < 0x10000u) {
        out.push_back(static_cast<char>(0xE0u | (cp >> 12)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
        return;
    }
    out.push_back(static_cast<char>(0xF0u | (cp >> 18)));
    out.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
    out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
    out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
}

int hexDigit(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

// 整个解析过程只有一个游标和一个错误槽，做成结构体而不是给每个函数传引用。
// err 只有第一次写入生效：错误链会把根因埋在最后一层，只留第一条。
struct Parser {
    std::string_view s;
    size_t i = 0;
    std::string* err = nullptr;

    Parser(std::string_view text, std::string* e) : s(text), err(e) {}

    bool fail(const char* what) {
        if (err != nullptr && err->empty()) {
            char buf[160];
            std::snprintf(buf, sizeof buf, "offset %zu: %s", i, what);
            *err = buf;
        }
        return false;
    }

    bool eof() const { return i >= s.size(); }
    char cur() const { return i < s.size() ? s[i] : '\0'; }

    void skipWs() {
        while (i < s.size()) {
            const char c = s[i];
            if (c != ' ' && c != '\t' && c != '\n' && c != '\r') break;
            ++i;
        }
    }

    bool read4Hex(uint32_t& out) {
        if (i + 4 > s.size()) return fail("truncated \\u escape");
        uint32_t v = 0;
        for (size_t k = 0; k < 4; ++k) {
            const int d = hexDigit(s[i + k]);
            if (d < 0) return fail("invalid hex digit in \\u escape");
            v = (v << 4) | static_cast<uint32_t>(d);
        }
        i += 4;
        out = v;
        return true;
    }

    // 把 \uXXXX 折成 UTF-8 追加到 out。代理对必须成对出现，
    // 落单的一律出 U+FFFD——前端 JS 的 JSON.stringify 有时会把一对
    // 表情符号拆成两个独立的 \u，那是它自己在拼字符串时的 bug，上游照收。
    bool appendUnicodeEscape(std::string& out) {
        uint32_t cp = 0;
        if (!read4Hex(cp)) return false;

        if (cp < 0xD800u || cp > 0xDFFFu) {
            appendUtf8(out, cp);
            return true;
        }
        if (cp > 0xDBFFu) {          // 落单低代理
            appendUtf8(out, 0xFFFDu);
            return true;
        }
        // 高代理：只有紧跟 \uDC00-\uDFFF 才能合成一个补充平面码点。
        if (i + 1 >= s.size() || s[i] != '\\' || s[i + 1] != 'u') {
            appendUtf8(out, 0xFFFDu);
            return true;
        }
        const size_t save = i;
        i += 2;
        uint32_t lo = 0;
        if (!read4Hex(lo)) return false;
        if (lo < 0xDC00u || lo > 0xDFFFu) {
            // 后面那个 \u 是另一个独立码点，退回让外层循环自己处理。
            appendUtf8(out, 0xFFFDu);
            i = save;
            return true;
        }
        appendUtf8(out, 0x10000u + ((cp - 0xD800u) << 10) + (lo - 0xDC00u));
        return true;
    }

    bool parseString(std::string& out) {
        if (cur() != '"') return fail("expected '\"'");
        ++i;
        out.clear();

        while (i < s.size()) {
            const unsigned char c = static_cast<unsigned char>(s[i]);

            if (c == '"') {
                ++i;
                return true;
            }

            if (c != '\\') {
                // 未转义的控制字符（0x00-0x1F）在规范里非法。真实接口偶尔带进
                // 裸 0x1B（终端转义残留），这里坚持报错而不是放过，因为
                // 放过之后它会作为合法内容流进文件名和日志。
                if (c < 0x20u) return fail("raw control character in string");
                out.push_back(static_cast<char>(c));
                ++i;
                continue;
            }

            ++i;
            if (i >= s.size()) return fail("truncated escape");
            switch (s[i++]) {
                case '"':  out.push_back('"');  break;
                case '\\': out.push_back('\\'); break;
                case '/':  out.push_back('/');  break;
                case 'b':  out.push_back('\b'); break;
                case 'f':  out.push_back('\f'); break;
                case 'n':  out.push_back('\n'); break;
                case 'r':  out.push_back('\r'); break;
                case 't':  out.push_back('\t'); break;
                case 'u':
                    if (!appendUnicodeEscape(out)) return false;
                    break;
                default:
                    return fail("invalid escape character");
            }
        }
        return fail("unterminated string");
    }

    // 数字先按 JSON 文法手工走一遍（这是唯一能确定合法边界的方式），
    // 再交给 from_chars 做十进制转浮点。
    bool parseNumber(double& out) {
        const size_t start = i;

        if (cur() == '-') ++i;
        if (eof()) return fail("truncated number");
        if (cur() == '0') {
            ++i;                                   // 前导零只允许一个
        } else if (cur() >= '1' && cur() <= '9') {
            while (!eof() && cur() >= '0' && cur() <= '9') ++i;
        } else {
            return fail("invalid number");
        }

        if (!eof() && cur() == '.') {
            ++i;
            if (eof() || cur() < '0' || cur() > '9') return fail("digit expected after '.'");
            while (!eof() && cur() >= '0' && cur() <= '9') ++i;
        }

        if (!eof() && (cur() == 'e' || cur() == 'E')) {
            ++i;
            if (!eof() && (cur() == '+' || cur() == '-')) ++i;
            if (eof() || cur() < '0' || cur() > '9') return fail("digit expected in exponent");
            while (!eof() && cur() >= '0' && cur() <= '9') ++i;
        }

        const char* first = s.data() + start;
        const char* last = s.data() + i;
        double v = 0;
        const auto rc = std::from_chars(first, last, v);
        if (rc.ec != std::errc{} || rc.ptr != last) {
            i = start;
            return fail("malformed number literal");
        }
        out = v;
        return true;
    }

    bool matchLiteral(std::string_view lit) {
        if (s.compare(i, lit.size(), lit) != 0) return false;
        i += lit.size();
        return true;
    }

    JsonPtr parseValue(int depth) {
        if (depth > kMaxDepth) {
            fail("nesting too deep");
            return nullptr;
        }
        skipWs();
        if (eof()) {
            fail("unexpected end of input");
            return nullptr;
        }

        switch (cur()) {
            case '{': return parseObject(depth);
            case '[': return parseArray(depth);
            case '"': {
                std::string str;
                if (!parseString(str)) return nullptr;
                return JsonValue::makeString(std::move(str));
            }
            // 三个字面量共用 matchLiteral，但对不上时报的是同一条
            // "invalid literal"——调用方（崩溃日志 / 设置页的「配置已损坏」提示）
            // 按这个字符串判断，别拆成三条各写一遍。
            case 't':
                if (matchLiteral("true")) return JsonValue::makeBool(true);
                fail("invalid literal");
                return nullptr;
            case 'f':
                if (matchLiteral("false")) return JsonValue::makeBool(false);
                fail("invalid literal");
                return nullptr;
            case 'n':
                if (matchLiteral("null")) return JsonValue::makeNull();
                fail("invalid literal");
                return nullptr;
            default:
                if (cur() == '-' || (cur() >= '0' && cur() <= '9')) {
                    double d = 0;
                    if (!parseNumber(d)) return nullptr;
                    return JsonValue::makeNumber(d);
                }
                break;
        }

        fail("unexpected character");
        return nullptr;
    }

    JsonPtr parseArray(int depth) {
        ++i;                                       // 吃掉 '['
        auto arr = JsonValue::makeArray();
        skipWs();

        if (!eof() && cur() == ']') {
            ++i;
            return arr;
        }

        for (;;) {
            JsonPtr v = parseValue(depth + 1);
            if (!v) return nullptr;
            arr->push(std::move(v));

            skipWs();
            if (eof()) {
                fail("unterminated array");
                return nullptr;
            }
            if (cur() == ',') {
                ++i;
                continue;
            }
            if (cur() == ']') {
                ++i;
                return arr;
            }
            fail("expected ',' or ']' in array");
            return nullptr;
        }
    }

    JsonPtr parseObject(int depth) {
        ++i;                                       // 吃掉 '{'
        auto obj = JsonValue::makeObject();
        skipWs();

        if (!eof() && cur() == '}') {
            ++i;
            return obj;
        }

        for (;;) {
            skipWs();
            std::string key;
            if (!parseString(key)) return nullptr;

            skipWs();
            if (eof() || cur() != ':') {
                fail("expected ':' after object key");
                return nullptr;
            }
            ++i;

            JsonPtr v = parseValue(depth + 1);
            if (!v) return nullptr;
            // 重复键后者覆盖前者，和 JSON.parse 一致。
            obj->set(key, std::move(v));

            skipWs();
            if (eof()) {
                fail("unterminated object");
                return nullptr;
            }
            if (cur() == ',') {
                ++i;
                continue;
            }
            if (cur() == '}') {
                ++i;
                return obj;
            }
            fail("expected ',' or '}' in object");
            return nullptr;
        }
    }
};

// 数值 -> 文本。
// 整数走整型 printf：B 站的 aid / mid / cid 都是十几位的大整数，走 to_chars
// 的通用浮点路径会给出 1.2345678901234568e+15 这种，客户端拿去拼 URL 直接 404。
// 非整数用 to_chars 的最短往返表示，保证 dump 出来的能被原样解析回去。
std::string numberToText(double d) {
    if (!std::isfinite(d)) return "null";          // JSON 没有 NaN/Inf 字面量

    const double t = std::trunc(d);
    if (t == d && std::fabs(d) < 1e15) {
        char buf[32];
        std::snprintf(buf, sizeof buf, "%lld", static_cast<long long>(d));
        return std::string(buf);
    }

    char buf[40];
    const auto rc = std::to_chars(buf, buf + sizeof buf, d);
    if (rc.ec != std::errc{}) return "null";
    return std::string(buf, rc.ptr);
}

std::string padFor(int indent, int level) {
    return std::string(static_cast<size_t>(indent) * static_cast<size_t>(level), ' ');
}

// 缩进模式下，容器内元素的换行与缩进完全一样：换行 + 比父级深一层的 pad。
// 对象和数组两处要写得一模一样，抽出来只维护一份。
void openChild(std::string& out, bool pretty, const std::string& padIn, bool& first) {
    if (!first) out.push_back(',');
    first = false;
    if (pretty) {
        out.push_back('\n');
        out += padIn;
    }
}

void closeContainer(std::string& out, bool pretty, const std::string& pad, char bracket) {
    if (pretty) {
        out.push_back('\n');
        out += pad;
    }
    out.push_back(bracket);
}

void dumpInto(std::string& out, const JsonValue& v, int indent, int level) {
    const bool pretty = indent >= 0;
    const std::string pad = pretty ? padFor(indent, level) : std::string();
    const std::string padIn = pretty ? padFor(indent, level + 1) : std::string();

    switch (v.type()) {
        case JsonValue::Type::Null:
            out += "null";
            return;
        case JsonValue::Type::Bool:
            out += v.asBool() ? "true" : "false";
            return;
        case JsonValue::Type::Number:
            out += numberToText(v.asNumber());
            return;
        case JsonValue::Type::String:
            out.push_back('"');
            out += jsonEscape(v.asString());
            out.push_back('"');
            return;
        case JsonValue::Type::Array: {
            // 空容器必须输出 []，不能省成 null。
            if (v.items().empty()) {
                out += "[]";
                return;
            }
            out.push_back('[');
            bool first = true;
            for (const JsonPtr& item : v.items()) {
                openChild(out, pretty, padIn, first);
                if (item) {
                    dumpInto(out, *item, indent, level + 1);
                } else {
                    out += "null";
                }
            }
            closeContainer(out, pretty, pad, ']');
            return;
        }
        case JsonValue::Type::Object: {
            if (v.members().empty()) {
                out += "{}";
                return;
            }
            out.push_back('{');
            bool first = true;
            // 成员按插入顺序输出，不排序：settings.json 的可读性靠这个。
            for (const auto& [key, item] : v.members()) {
                openChild(out, pretty, padIn, first);
                out.push_back('"');
                out += jsonEscape(key);
                out.push_back('"');
                out.push_back(':');
                if (pretty) out.push_back(' ');
                if (item) {
                    dumpInto(out, *item, indent, level + 1);
                } else {
                    out += "null";
                }
            }
            closeContainer(out, pretty, pad, '}');
            return;
        }
    }
}

} // namespace

// ---------------------------------------------------------------- 静态工厂

JsonPtr JsonValue::makeNull() { return std::make_shared<JsonValue>(); }

JsonPtr JsonValue::makeObject() {
    auto v = std::make_shared<JsonValue>();
    v->type_ = Type::Object;
    return v;
}

JsonPtr JsonValue::makeArray() {
    auto v = std::make_shared<JsonValue>();
    v->type_ = Type::Array;
    return v;
}

JsonPtr JsonValue::makeString(std::string s) {
    auto v = std::make_shared<JsonValue>();
    v->type_ = Type::String;
    v->str_ = std::move(s);
    return v;
}

JsonPtr JsonValue::makeNumber(double d) {
    auto v = std::make_shared<JsonValue>();
    v->type_ = Type::Number;
    v->num_ = d;
    return v;
}

JsonPtr JsonValue::makeBool(bool b) {
    auto v = std::make_shared<JsonValue>();
    v->type_ = Type::Bool;
    v->bool_ = b;
    return v;
}

// ---------------------------------------------------------------- 解析

JsonPtr JsonValue::parse(std::string_view text, std::string* err) {
    if (err != nullptr) err->clear();

    Parser p(text, err);
    JsonPtr v = p.parseValue(0);
    if (!v) return nullptr;

    // 顶层值之后不允许还有内容。这一步很容易漏：漏了的话
    // `{"a":1}{"b":2}` 会被当成合法的单对象，把第二个响应悄悄丢掉。
    p.skipWs();
    if (!p.eof()) {
        p.fail("trailing characters after top-level value");
        return nullptr;
    }
    return v;
}

// ---------------------------------------------------------------- 访问

JsonPtr JsonValue::get(const std::string& key) const {
    if (type_ != Type::Object) return nullptr;
    // 线性扫描。B 站响应里单个对象的成员很少有超过 30 个的，
    // 建哈希表的开销比扫一遍还大。
    for (const auto& [k, v] : obj_) {
        if (k == key) return v;
    }
    return nullptr;
}

bool JsonValue::has(const std::string& key) const { return get(key) != nullptr; }

JsonPtr JsonValue::path(const std::string& dotted) const {
    if (dotted.empty()) return nullptr;

    // this 不一定被 shared_ptr 持有（有栈上构造的用法），所以不能对自己调
    // shared_from_this。做法是每取到一层就把该层的 shared_ptr 接过来，
    // 父节点的引用计数由 owned 这个变量维持，出了函数才释放。
    JsonPtr owned;
    const JsonValue* cur = this;
    size_t start = 0;

    for (;;) {
        const size_t pos = dotted.find('.', start);
        const std::string_view seg =
            (pos == std::string::npos) ? std::string_view(dotted).substr(start)
                                       : std::string_view(dotted).substr(start, pos - start);

        JsonPtr next;
        if (cur->type_ == Type::Object) {
            next = cur->get(std::string(seg));
        } else if (cur->type_ == Type::Array) {
            if (seg.empty()) return nullptr;
            size_t idx = 0;
            for (const char c : seg) {
                if (c < '0' || c > '9') return nullptr;
                idx = idx * 10 + static_cast<size_t>(c - '0');
                // 边算边比，避免十几位数字把 size_t 撑爆。
                if (idx >= cur->arr_.size()) return nullptr;
            }
            next = cur->arr_[idx];
        } else {
            return nullptr;
        }

        if (!next) return nullptr;
        cur = next.get();
        owned = std::move(next);
        if (pos == std::string::npos) break;
        start = pos + 1;
    }
    return owned;
}

std::string JsonValue::strPath(const std::string& dotted, std::string_view def) const {
    const JsonPtr v = path(dotted);
    if (!v || !v->isString()) return std::string(def);
    return v->asString();
}

int64_t JsonValue::intPath(const std::string& dotted, int64_t def) const {
    const JsonPtr v = path(dotted);
    if (!v || !v->isNumber()) return def;
    return v->asInt(def);
}

// ---------------------------------------------------------------- 变更

void JsonValue::set(const std::string& key, JsonPtr v) {
    if (type_ != Type::Object) {
        // 类型不符就地转型：调用方基本是「拿到一个 null 就开始往里塞字段」，
        // 要求他们先 makeObject 反而更容易写错。
        type_ = Type::Object;
        obj_.clear();
        arr_.clear();
        str_.clear();
        bool_ = false;
        num_ = 0;
    }

    for (auto& [k, slot] : obj_) {
        if (k == key) {
            slot = std::move(v);
            return;
        }
    }
    obj_.emplace_back(key, std::move(v));
}

void JsonValue::push(JsonPtr v) {
    if (type_ != Type::Array) {
        type_ = Type::Array;
        arr_.clear();
        obj_.clear();
        str_.clear();
        bool_ = false;
        num_ = 0;
    }
    arr_.push_back(std::move(v));
}

// ---------------------------------------------------------------- 序列化

std::string JsonValue::dump(int indent) const {
    std::string out;
    dumpInto(out, *this, indent < 0 ? -1 : indent, 0);
    return out;
}

// 只转义 JSON 要求必须转义的那几个。中文和 emoji 原样输出成 UTF-8：
// 转成 \uXXXX 会让 settings.json 完全不可读，而这个文件是要人肉改的。
std::string jsonEscape(std::string_view s) {
    static constexpr char kHex[] = "0123456789abcdef";

    std::string out;
    out.reserve(s.size() + s.size() / 8);

    for (const char ch : s) {
        const unsigned char c = static_cast<unsigned char>(ch);
        switch (c) {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b";  break;
            case '\f': out += "\\f";  break;
            case '\n': out += "\\n";  break;
            case '\r': out += "\\r";  break;
            case '\t': out += "\\t";  break;
            default:
                if (c < 0x20u) {
                    // 其余控制字符走 \u00XX。JSON 没有 \x 形式。
                    out += "\\u00";
                    out.push_back(kHex[(c >> 4) & 0x0Fu]);
                    out.push_back(kHex[c & 0x0Fu]);
                } else {
                    out.push_back(static_cast<char>(c));
                }
                break;
        }
    }
    return out;
}

} // namespace bd
