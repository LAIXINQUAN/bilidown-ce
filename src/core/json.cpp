// core/json.h 的实现：递归下降解析器（含 \uXXXX 代理对合成 UTF-8）、
// 紧凑/缩进 dump、点路径访问、insert-or-assign 变更。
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

constexpr int kMaxDepth = 200;          // 防恶意深嵌套打爆栈

// 把码点按 UTF-8 追加；代理区/超范围一律落 U+FFFD，绝不产生非法序列。
void appendUtf8(std::string& out, uint32_t cp) {
    if (cp > 0x10FFFFu || (cp >= 0xD800u && cp <= 0xDFFFu)) cp = 0xFFFDu;
    if (cp < 0x80u) {
        out.push_back(static_cast<char>(cp));
    } else if (cp < 0x800u) {
        out.push_back(static_cast<char>(0xC0u | (cp >> 6)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else if (cp < 0x10000u) {
        out.push_back(static_cast<char>(0xE0u | (cp >> 12)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else {
        out.push_back(static_cast<char>(0xF0u | (cp >> 18)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    }
}

int hexDigit(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

// 单次解析的游标 + 错误槽。
struct Parser {
    std::string_view s;
    size_t i = 0;
    std::string* err = nullptr;

    explicit Parser(std::string_view text, std::string* e) : s(text), err(e) {}

    bool fail(const char* what) {
        if (err && err->empty()) {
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
            if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
                ++i;
            } else {
                break;
            }
        }
    }

    bool read4Hex(uint32_t& out) {
        if (i + 4 > s.size()) return fail("truncated \\u escape");
        uint32_t v = 0;
        for (int k = 0; k < 4; ++k) {
            const int d = hexDigit(s[i + static_cast<size_t>(k)]);
            if (d < 0) return fail("invalid hex digit in \\u escape");
            v = (v << 4) | static_cast<uint32_t>(d);
        }
        i += 4;
        out = v;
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
            if (c == '\\') {
                ++i;
                if (i >= s.size()) return fail("truncated escape");
                const char e = s[i++];
                switch (e) {
                    case '"':  out.push_back('"');  break;
                    case '\\': out.push_back('\\'); break;
                    case '/':  out.push_back('/');  break;
                    case 'b':  out.push_back('\b'); break;
                    case 'f':  out.push_back('\f'); break;
                    case 'n':  out.push_back('\n'); break;
                    case 'r':  out.push_back('\r'); break;
                    case 't':  out.push_back('\t'); break;
                    case 'u': {
                        uint32_t cp = 0;
                        if (!read4Hex(cp)) return false;
                        if (cp >= 0xD800u && cp <= 0xDBFFu) {
                            // 高代理：必须紧跟 \uDC00-\uDFFF 才能合成
                            if (i + 1 < s.size() && s[i] == '\\' && s[i + 1] == 'u') {
                                const size_t save = i;
                                i += 2;
                                uint32_t lo = 0;
                                if (!read4Hex(lo)) return false;
                                if (lo >= 0xDC00u && lo <= 0xDFFFu) {
                                    const uint32_t full =
                                        0x10000u + ((cp - 0xD800u) << 10) + (lo - 0xDC00u);
                                    appendUtf8(out, full);
                                } else {
                                    appendUtf8(out, 0xFFFDu);   // 落单高代理
                                    i = save;                   // 回退，让低代理自己解析
                                }
                            } else {
                                appendUtf8(out, 0xFFFDu);
                            }
                        } else if (cp >= 0xDC00u && cp <= 0xDFFFu) {
                            appendUtf8(out, 0xFFFDu);           // 落单低代理
                        } else {
                            appendUtf8(out, cp);
                        }
                        break;
                    }
                    default:
                        return fail("invalid escape character");
                }
                continue;
            }
            if (c < 0x20u) return fail("raw control character in string");
            out.push_back(static_cast<char>(c));
            ++i;
        }
        return fail("unterminated string");
    }

    bool parseNumber(double& out) {
        const size_t start = i;
        if (cur() == '-') ++i;
        if (eof()) return fail("truncated number");
        if (cur() == '0') {
            ++i;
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
            case 't':
                if (s.compare(i, 4, "true") == 0) {
                    i += 4;
                    return JsonValue::makeBool(true);
                }
                fail("invalid literal");
                return nullptr;
            case 'f':
                if (s.compare(i, 5, "false") == 0) {
                    i += 5;
                    return JsonValue::makeBool(false);
                }
                fail("invalid literal");
                return nullptr;
            case 'n':
                if (s.compare(i, 4, "null") == 0) {
                    i += 4;
                    return JsonValue::makeNull();
                }
                fail("invalid literal");
                return nullptr;
            default:
                break;
        }
        if (cur() == '-' || (cur() >= '0' && cur() <= '9')) {
            double d = 0;
            if (!parseNumber(d)) return nullptr;
            return JsonValue::makeNumber(d);
        }
        fail("unexpected character");
        return nullptr;
    }

    JsonPtr parseArray(int depth) {
        ++i;                                   // '['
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
        ++i;                                   // '{'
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

// 数值 -> 文本：整数走整型，其余用最短往返表示，避免出现 1e+09 这类尾数。
std::string numberToText(double d) {
    if (!std::isfinite(d)) return "null";          // JSON 不接受 NaN/Inf
    const double t = std::trunc(d);
    if (t == d && std::fabs(d) < 1e15) {
        char buf[32];
        const long long iv = static_cast<long long>(d);
        std::snprintf(buf, sizeof buf, "%lld", iv);
        return std::string(buf);
    }
    char buf[40];
    const auto rc = std::to_chars(buf, buf + sizeof buf, d);
    if (rc.ec != std::errc{}) return "null";
    return std::string(buf, rc.ptr);
}

void dumpInto(std::string& out, const JsonValue& v, int indent, int level) {
    const bool pretty = indent >= 0;
    const std::string pad = pretty ? std::string(static_cast<size_t>(indent) * static_cast<size_t>(level), ' ') : std::string();
    const std::string padIn = pretty ? std::string(static_cast<size_t>(indent) * static_cast<size_t>(level + 1), ' ') : std::string();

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
            if (v.items().empty()) {
                out += "[]";
                return;
            }
            out.push_back('[');
            bool first = true;
            for (const JsonPtr& item : v.items()) {
                if (!first) out.push_back(',');
                first = false;
                if (pretty) {
                    out.push_back('\n');
                    out += padIn;
                }
                if (item) {
                    dumpInto(out, *item, indent, level + 1);
                } else {
                    out += "null";
                }
            }
            if (pretty) {
                out.push_back('\n');
                out += pad;
            }
            out.push_back(']');
            return;
        }
        case JsonValue::Type::Object: {
            if (v.members().empty()) {
                out += "{}";
                return;
            }
            out.push_back('{');
            bool first = true;
            for (const auto& [key, item] : v.members()) {
                if (!first) out.push_back(',');
                first = false;
                if (pretty) {
                    out.push_back('\n');
                    out += padIn;
                }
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
            if (pretty) {
                out.push_back('\n');
                out += pad;
            }
            out.push_back('}');
            return;
        }
    }
}

} // namespace

// ---------------------------------------------------------------- 静态工厂

JsonPtr JsonValue::makeNull() {
    return std::make_shared<JsonValue>();
}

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
    if (err) err->clear();
    Parser p(text, err);
    JsonPtr v = p.parseValue(0);
    if (!v) return nullptr;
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
    for (const auto& [k, v] : obj_) {
        if (k == key) return v;
    }
    return nullptr;
}

bool JsonValue::has(const std::string& key) const {
    return get(key) != nullptr;
}

JsonPtr JsonValue::path(const std::string& dotted) const {
    if (dotted.empty()) return nullptr;
    // `this` 未必由 shared_ptr 持有（例如栈上对象），所以只对成员节点持 shared_ptr；
    // 第一段从 this 的 obj_/arr_ 里取出共享指针后，后续都在该指针上走。
    JsonPtr owned;
    const JsonValue* cur = this;
    size_t start = 0;
    for (;;) {
        const size_t pos = dotted.find('.', start);
        const std::string_view seg = (pos == std::string::npos)
                                         ? std::string_view(dotted).substr(start)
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
                if (idx >= cur->arr_.size()) return nullptr;      // 早退，防溢出
            }
            next = cur->arr_[idx];
        } else {
            return nullptr;
        }
        if (!next) return nullptr;
        cur = next.get();
        owned = std::move(next);          // 释放父节点也安全：子节点已被 owned 持有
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
                    out += "\\u00";
                    out.push_back(kHex[(c >> 4) & 0x0Fu]);
                    out.push_back(kHex[c & 0x0Fu]);
                } else {
                    out.push_back(static_cast<char>(c));    // 非 ASCII 原样输出
                }
                break;
        }
    }
    return out;
}

} // namespace bd
