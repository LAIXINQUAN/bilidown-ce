#pragma once
#include "core/base.h"

namespace bd {

class JsonValue;
using JsonPtr = std::shared_ptr<JsonValue>;

class JsonValue {
public:
    enum class Type { Null, Bool, Number, String, Array, Object };

    static JsonPtr parse(std::string_view text, std::string* err = nullptr);
    static JsonPtr makeNull();
    static JsonPtr makeObject();
    static JsonPtr makeArray();
    static JsonPtr makeString(std::string s);
    static JsonPtr makeNumber(double d);
    static JsonPtr makeBool(bool b);

    Type type() const { return type_; }
    bool isNull() const { return type_ == Type::Null; }
    bool isObject() const { return type_ == Type::Object; }
    bool isArray() const { return type_ == Type::Array; }
    bool isString() const { return type_ == Type::String; }
    bool isNumber() const { return type_ == Type::Number; }
    bool isBool() const { return type_ == Type::Bool; }

    double      asNumber(double def = 0) const { return type_ == Type::Number ? num_ : def; }
    int64_t     asInt(int64_t def = 0) const { return type_ == Type::Number ? (int64_t)num_ : def; }
    bool        asBool(bool def = false) const { return type_ == Type::Bool ? bool_ : def; }
    std::string asString(std::string_view def = "") const { return type_ == Type::String ? str_ : std::string(def); }

    // object access
    JsonPtr get(const std::string& key) const;
    JsonPtr operator[](const std::string& key) const { return get(key); }
    bool    has(const std::string& key) const;
    const std::vector<std::pair<std::string, JsonPtr>>& members() const { return obj_; }
    const std::vector<JsonPtr>& items() const { return arr_; }
    size_t size() const { return type_ == Type::Array ? arr_.size() : obj_.size(); }

    // 便捷：a.b.c / "a.0.b"
    JsonPtr path(const std::string& dotted) const;
    std::string strPath(const std::string& dotted, std::string_view def = "") const;
    int64_t intPath(const std::string& dotted, int64_t def = 0) const;

    // mutation
    void set(const std::string& key, JsonPtr v);
    void set(const std::string& key, std::string v) { set(key, makeString(std::move(v))); }
    void set(const std::string& key, int64_t v) { set(key, makeNumber((double)v)); }
    void set(const std::string& key, bool v) { set(key, makeBool(v)); }
    void push(JsonPtr v);

    std::string dump(int indent = -1) const;

private:
    Type type_ = Type::Null;
    bool bool_ = false;
    double num_ = 0;
    std::string str_;
    std::vector<std::pair<std::string, JsonPtr>> obj_;
    std::vector<JsonPtr> arr_;
};

std::string jsonEscape(std::string_view s);

} // namespace bd