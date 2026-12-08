// json.cpp —— 门面层，真正的解析/序列化交给 nlohmann::json。
//
// 为什么保留这层门面：src/ 下有 100 多处调用点用的是 path()/strPath()/
// intPath()/items() 这套窄接口，它们比 nlohmann 的 operator[] 更贴合
// 「B 站响应里到处是可选字段」的用法（缺字段返回默认值，不抛异常）。
// 换掉的只是底下那 300 行手写词法/语法分析。
//
// 三条语义必须原样保住，否则线上会出问题：
//   1. 对象成员按插入顺序输出 —— settings.json 是要人肉改的，排序后
//      每次保存都会把用户熟悉的字段顺序打乱。
//   2. 整数输出成纯整数 —— aid/cid/mid 是十几位整数，走浮点格式会变成
//      1.2345678901234568e+15，拿去拼 URL 直接 404。
//   3. 中文/emoji 原样输出 UTF-8 —— 转成 \uXXXX 会让配置文件不可读。
// 前两条靠 ordered_json + 按值域选整型/浮点，第三条靠 dump 的
// ensure_ascii=false（nlohmann 的默认值，这里显式写出来防止被改）。
#include "core/json.h"

#include <cmath>
#include <cstdio>

#include <nlohmann/json.hpp>

namespace bd {
namespace {

// 成员顺序 = 插入顺序。nlohmann 的 json 默认用 std::map 会按字典序排，
// 那正好违反上面第 1 条，所以这里必须用 ordered_json。
using OJson = nlohmann::ordered_json;

// nlohmann 的节点 -> 门面节点。
// 数值一律落到 double：门面只暴露 asNumber/asInt(double) 一套接口，
// B 站实际用到的 aid/cid/mid 都在 2^53 以内，double 表示无损。
JsonPtr fromOJson(const OJson& j) {
    switch (j.type()) {
        case OJson::value_t::null:
            return JsonValue::makeNull();
        case OJson::value_t::boolean:
            return JsonValue::makeBool(j.get<bool>());
        case OJson::value_t::number_integer:
            return JsonValue::makeNumber(static_cast<double>(j.get<int64_t>()));
        case OJson::value_t::number_unsigned:
            return JsonValue::makeNumber(static_cast<double>(j.get<uint64_t>()));
        case OJson::value_t::number_float:
            return JsonValue::makeNumber(j.get<double>());
        case OJson::value_t::string:
            return JsonValue::makeString(j.get<std::string>());
        case OJson::value_t::array: {
            auto out = JsonValue::makeArray();
            for (const OJson& item : j) out->push(fromOJson(item));
            return out;
        }
        case OJson::value_t::object: {
            auto out = JsonValue::makeObject();
            // ordered_json 的迭代顺序就是插入顺序，直接顺着塞。
            for (auto it = j.begin(); it != j.end(); ++it) {
                out->set(it.key(), fromOJson(it.value()));
            }
            return out;
        }
        default:
            // binary / discarded 之类不会从 parse 出来，当 null 处理。
            return JsonValue::makeNull();
    }
}

// 门面节点 -> nlohmann 节点。
// 数值这里要分叉：整数值塞 int64（nlohmann 输出 "42"），非整数塞 double
// （输出最短往返形式）。全塞 double 会让 settings.json 里出现 "42.0"。
OJson toOJson(const JsonValue& v) {
    switch (v.type()) {
        case JsonValue::Type::Null:
            return OJson(nullptr);
        case JsonValue::Type::Bool:
            return OJson(v.asBool());
        case JsonValue::Type::Number: {
            const double d = v.asNumber();
            // JSON 没有 NaN/Inf 字面量，和旧实现一致降级成 null。
            if (!std::isfinite(d)) return OJson(nullptr);
            const double t = std::trunc(d);
            // 1e15 是旧实现的分界线：再大就超出 double 能精确表示整数的
            // 范围，硬转 int64 会打印出错误的整数，不如走浮点。
            if (t == d && std::fabs(d) < 1e15) {
                return OJson(static_cast<int64_t>(d));
            }
            return OJson(d);
        }
        case JsonValue::Type::String:
            return OJson(v.asString());
        case JsonValue::Type::Array: {
            OJson out = OJson::array();
            for (const JsonPtr& item : v.items()) {
                out.push_back(item ? toOJson(*item) : OJson(nullptr));
            }
            return out;
        }
        case JsonValue::Type::Object: {
            OJson out = OJson::object();
            for (const auto& [key, item] : v.members()) {
                // 顺序靠 ordered_json 的插入顺序保住。
                out[key] = item ? toOJson(*item) : OJson(nullptr);
            }
            return out;
        }
    }
    return OJson(nullptr);
}

}  // namespace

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
    if (text.empty()) {
        if (err != nullptr) *err = "empty input";
        return nullptr;
    }

    // allow_exceptions=false：解析失败返回 discarded 值而不是抛异常。
    // 这里不用异常是因为调用方在下载线程里，异常穿过 win32 回调边界会
    // 直接把进程带走，而一个畸形响应只该让这一次请求失败。
    OJson j = OJson::parse(text.begin(), text.end(), nullptr, false);
    if (j.is_discarded()) {
        if (err != nullptr) *err = "parse error";
        return nullptr;
    }
    return fromOJson(j);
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
    const OJson j = toOJson(*this);
    // ensure_ascii=false 是 nlohmann 的默认值，显式写出来是因为它一旦变成
    // true，settings.json 里的中文路径就会全变成 \uXXXX，文件没法看。
    return j.dump(indent < 0 ? -1 : indent, ' ', false);
}

// 保留这个自由函数：门面里有地方需要单独转义一个字符串（不经过整棵树）。
// 实现交给 nlohmann 的 dump —— 它对字符串的转义规则（\" \\ \b \f \n \r \t
// 和 <0x20 走 \u00XX）与旧实现一致，非 ASCII 同样原样输出。
// 注意要剥掉 dump 加上的那对引号：调用方自己决定什么时候加，旧实现也
// 返回裸内容。
std::string jsonEscape(std::string_view s) {
    const std::string quoted = OJson(std::string(s)).dump(-1, ' ', false);
    if (quoted.size() >= 2 && quoted.front() == '"' && quoted.back() == '"') {
        return quoted.substr(1, quoted.size() - 2);
    }
    return quoted;
}

}  // namespace bd
