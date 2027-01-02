#pragma once

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace opendof::profiles {

// Minimal zero-dependency RFC-8259 JSON DOM for declarative Tier-1 device profiles & HTTP API payloads.
struct JsonValue {
    using Object = std::map<std::string, JsonValue>;
    using Array = std::vector<JsonValue>;
    using Storage = std::variant<std::nullptr_t, bool, double, std::string, Array, Object>;

    Storage data{nullptr};

    bool is_null() const { return std::holds_alternative<std::nullptr_t>(data); }
    bool is_bool() const { return std::holds_alternative<bool>(data); }
    bool is_number() const { return std::holds_alternative<double>(data); }
    bool is_string() const { return std::holds_alternative<std::string>(data); }
    bool is_array() const { return std::holds_alternative<Array>(data); }
    bool is_object() const { return std::holds_alternative<Object>(data); }

    bool as_bool(bool fb = false) const {
        if (auto* b = std::get_if<bool>(&data)) return *b;
        if (auto* d = std::get_if<double>(&data)) return *d != 0.0;
        return fb;
    }
    double as_double(double fb = 0.0) const {
        if (auto* d = std::get_if<double>(&data)) return *d;
        if (auto* b = std::get_if<bool>(&data)) return *b ? 1.0 : 0.0;
        return fb;
    }
    int64_t as_int(int64_t fb = 0) const {
        if (auto* d = std::get_if<double>(&data)) return static_cast<int64_t>(*d);
        if (auto* b = std::get_if<bool>(&data)) return *b ? 1 : 0;
        return fb;
    }
    std::string as_string(const std::string& fb = "") const {
        if (auto* s = std::get_if<std::string>(&data)) return *s;
        return fb;
    }
    const Array* as_array() const { return std::get_if<Array>(&data); }
    const Object* as_object() const { return std::get_if<Object>(&data); }

    const JsonValue* get(const std::string& key) const {
        const auto* obj = as_object();
        if (!obj) return nullptr;
        auto it = obj->find(key);
        return (it == obj->end()) ? nullptr : &it->second;
    }
    std::string get_string(const std::string& key, const std::string& fb = "") const {
        const auto* v = get(key);
        return v ? v->as_string(fb) : fb;
    }
    int64_t get_int(const std::string& key, int64_t fb = 0) const {
        const auto* v = get(key);
        return v ? v->as_int(fb) : fb;
    }
    double get_double(const std::string& key, double fb = 0.0) const {
        const auto* v = get(key);
        return v ? v->as_double(fb) : fb;
    }
    bool get_bool(const std::string& key, bool fb = false) const {
        const auto* v = get(key);
        return v ? v->as_bool(fb) : fb;
    }
};

struct JsonParseResult {
    bool ok{false};
    JsonValue value;
    std::string error;
};

JsonParseResult parse_json(const std::string& text);
std::string json_escape(const std::string& s);
std::string dump_json(const JsonValue& val);

}  // namespace opendof::profiles
