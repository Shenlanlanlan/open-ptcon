#include "profiles/mini_json.hpp"

#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <sstream>

namespace opendof::profiles {

namespace {

class Parser {
public:
    explicit Parser(const std::string& s) : s_(s) {}

    JsonParseResult run() {
        skip_ws();
        JsonParseResult r;
        auto v = parse_value(0);
        if (!v.has_value()) {
            r.ok = false;
            r.error = err_.empty() ? "invalid JSON" : err_;
            return r;
        }
        skip_ws();
        if (pos_ != s_.size()) {
            r.ok = false;
            r.error = "trailing characters after JSON root";
            return r;
        }
        r.ok = true;
        r.value = std::move(*v);
        return r;
    }

private:
    static constexpr int kMaxDepth = 64;

    void skip_ws() {
        while (pos_ < s_.size() && (s_[pos_] == ' ' || s_[pos_] == '\t' || s_[pos_] == '\r' || s_[pos_] == '\n')) {
            ++pos_;
        }
    }

    std::optional<JsonValue> fail(const std::string& msg) {
        if (err_.empty()) {
            err_ = msg + " at offset " + std::to_string(pos_);
        }
        return std::nullopt;
    }

    std::optional<JsonValue> parse_value(int depth) {
        if (depth > kMaxDepth) return fail("maximum nesting depth exceeded");
        skip_ws();
        if (pos_ >= s_.size()) return fail("unexpected end of input");
        char c = s_[pos_];
        if (c == '{') return parse_object(depth + 1);
        if (c == '[') return parse_array(depth + 1);
        if (c == '"') {
            auto str = parse_string();
            if (!str.has_value()) return std::nullopt;
            return JsonValue{*str};
        }
        if (c == 't') {
            if (s_.compare(pos_, 4, "true") == 0) { pos_ += 4; return JsonValue{true}; }
            return fail("invalid literal");
        }
        if (c == 'f') {
            if (s_.compare(pos_, 5, "false") == 0) { pos_ += 5; return JsonValue{false}; }
            return fail("invalid literal");
        }
        if (c == 'n') {
            if (s_.compare(pos_, 4, "null") == 0) { pos_ += 4; return JsonValue{nullptr}; }
            return fail("invalid literal");
        }
        if (c == '-' || std::isdigit(static_cast<unsigned char>(c))) {
            return parse_number();
        }
        return fail("unexpected token");
    }

    std::optional<std::string> parse_string() {
        if (pos_ >= s_.size() || s_[pos_] != '"') {
            fail("expected '\"'");
            return std::nullopt;
        }
        ++pos_;
        std::string out;
        while (pos_ < s_.size()) {
            char c = s_[pos_++];
            if (c == '"') return out;
            if (static_cast<unsigned char>(c) < 0x20) {
                fail("unescaped control character in string");
                return std::nullopt;
            }
            if (c == '\\') {
                if (pos_ >= s_.size()) { fail("unterminated escape"); return std::nullopt; }
                char e = s_[pos_++];
                switch (e) {
                    case '"': out.push_back('"'); break;
                    case '\\': out.push_back('\\'); break;
                    case '/': out.push_back('/'); break;
                    case 'b': out.push_back('\b'); break;
                    case 'f': out.push_back('\f'); break;
                    case 'n': out.push_back('\n'); break;
                    case 'r': out.push_back('\r'); break;
                    case 't': out.push_back('\t'); break;
                    case 'u': {
                        if (pos_ + 4 > s_.size()) { fail("short \\u escape"); return std::nullopt; }
                        uint32_t cp = 0;
                        for (int i = 0; i < 4; ++i) {
                            char h = s_[pos_++];
                            cp <<= 4;
                            if (h >= '0' && h <= '9') cp |= static_cast<uint32_t>(h - '0');
                            else if (h >= 'a' && h <= 'f') cp |= static_cast<uint32_t>(h - 'a' + 10);
                            else if (h >= 'A' && h <= 'F') cp |= static_cast<uint32_t>(h - 'A' + 10);
                            else { fail("invalid hex in \\u escape"); return std::nullopt; }
                        }
                        if (cp < 0x80) {
                            out.push_back(static_cast<char>(cp));
                        } else if (cp < 0x800) {
                            out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
                            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
                        } else {
                            out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
                            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
                            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
                        }
                        break;
                    }
                    default:
                        fail("unknown escape sequence");
                        return std::nullopt;
                }
            } else {
                out.push_back(c);
            }
        }
        fail("unterminated string");
        return std::nullopt;
    }

    std::optional<JsonValue> parse_number() {
        size_t start = pos_;
        if (s_[pos_] == '-') ++pos_;
        if (pos_ >= s_.size() || !std::isdigit(static_cast<unsigned char>(s_[pos_]))) {
            return fail("invalid number");
        }
        if (s_[pos_] == '0') {
            ++pos_;
        } else {
            while (pos_ < s_.size() && std::isdigit(static_cast<unsigned char>(s_[pos_]))) ++pos_;
        }
        if (pos_ < s_.size() && s_[pos_] == '.') {
            ++pos_;
            if (pos_ >= s_.size() || !std::isdigit(static_cast<unsigned char>(s_[pos_]))) {
                return fail("invalid fractional number");
            }
            while (pos_ < s_.size() && std::isdigit(static_cast<unsigned char>(s_[pos_]))) ++pos_;
        }
        if (pos_ < s_.size() && (s_[pos_] == 'e' || s_[pos_] == 'E')) {
            ++pos_;
            if (pos_ < s_.size() && (s_[pos_] == '+' || s_[pos_] == '-')) ++pos_;
            if (pos_ >= s_.size() || !std::isdigit(static_cast<unsigned char>(s_[pos_]))) {
                return fail("invalid exponent");
            }
            while (pos_ < s_.size() && std::isdigit(static_cast<unsigned char>(s_[pos_]))) ++pos_;
        }
        std::string sub = s_.substr(start, pos_ - start);
        char* endp = nullptr;
        double d = std::strtod(sub.c_str(), &endp);
        if (!endp || *endp != '\0' || !std::isfinite(d)) return fail("number out of range");
        return JsonValue{d};
    }

    std::optional<JsonValue> parse_array(int depth) {
        ++pos_;  // '['
        JsonValue::Array arr;
        skip_ws();
        if (pos_ < s_.size() && s_[pos_] == ']') {
            ++pos_;
            return JsonValue{std::move(arr)};
        }
        while (pos_ < s_.size()) {
            auto v = parse_value(depth);
            if (!v.has_value()) return std::nullopt;
            arr.push_back(std::move(*v));
            skip_ws();
            if (pos_ < s_.size() && s_[pos_] == ',') {
                ++pos_;
                continue;
            }
            if (pos_ < s_.size() && s_[pos_] == ']') {
                ++pos_;
                return JsonValue{std::move(arr)};
            }
            return fail("expected ',' or ']' in array");
        }
        return fail("unterminated array");
    }

    std::optional<JsonValue> parse_object(int depth) {
        ++pos_;  // '{'
        JsonValue::Object obj;
        skip_ws();
        if (pos_ < s_.size() && s_[pos_] == '}') {
            ++pos_;
            return JsonValue{std::move(obj)};
        }
        while (pos_ < s_.size()) {
            skip_ws();
            auto k = parse_string();
            if (!k.has_value()) return std::nullopt;
            skip_ws();
            if (pos_ >= s_.size() || s_[pos_] != ':') return fail("expected ':' after object key");
            ++pos_;
            auto v = parse_value(depth);
            if (!v.has_value()) return std::nullopt;
            obj[std::move(*k)] = std::move(*v);
            skip_ws();
            if (pos_ < s_.size() && s_[pos_] == ',') {
                ++pos_;
                continue;
            }
            if (pos_ < s_.size() && s_[pos_] == '}') {
                ++pos_;
                return JsonValue{std::move(obj)};
            }
            return fail("expected ',' or '}' in object");
        }
        return fail("unterminated object");
    }

    const std::string& s_;
    size_t pos_{0};
    std::string err_;
};

}  // namespace

JsonParseResult parse_json(const std::string& text) {
    Parser p(text);
    return p.run();
}

std::string json_escape(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (unsigned char c : s) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                    out += buf;
                } else {
                    out.push_back(static_cast<char>(c));
                }
        }
    }
    return out;
}

std::string dump_json(const JsonValue& val) {
    if (val.is_null()) return "null";
    if (val.is_bool()) return val.as_bool() ? "true" : "false";
    if (val.is_number()) {
        double d = val.as_double();
        double iv = 0.0;
        if (std::modf(d, &iv) == 0.0 && std::fabs(d) < 9e15) {
            return std::to_string(static_cast<int64_t>(d));
        }
        std::ostringstream oss;
        oss << d;
        return oss.str();
    }
    if (val.is_string()) return "\"" + json_escape(val.as_string()) + "\"";
    if (const auto* arr = val.as_array()) {
        std::string out = "[";
        for (size_t i = 0; i < arr->size(); ++i) {
            if (i > 0) out += ",";
            out += dump_json((*arr)[i]);
        }
        out += "]";
        return out;
    }
    if (const auto* obj = val.as_object()) {
        std::string out = "{";
        bool first = true;
        for (const auto& [k, v] : *obj) {
            if (!first) out += ",";
            first = false;
            out += "\"" + json_escape(k) + "\":" + dump_json(v);
        }
        out += "}";
        return out;
    }
    return "null";
}

}  // namespace opendof::profiles
