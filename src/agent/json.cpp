#include "agent/json.hpp"

#include <cctype>
#include <cstdlib>
#include <iomanip>
#include <sstream>

namespace artlet::json {

namespace {

const Value kNullValue{};
const Value::Array kEmptyArray{};
const Value::Object kEmptyObject{};

void escape_string(const std::string& s, std::ostringstream& oss) {
    oss << '"';
    for (unsigned char c : s) {
        switch (c) {
            case '"': oss << "\\\""; break;
            case '\\': oss << "\\\\"; break;
            case '\b': oss << "\\b"; break;
            case '\f': oss << "\\f"; break;
            case '\n': oss << "\\n"; break;
            case '\r': oss << "\\r"; break;
            case '\t': oss << "\\t"; break;
            default:
                if (c < 0x20u) {
                    oss << "\\u00" << std::hex << std::setw(2) << std::setfill('0')
                        << static_cast<int>(c) << std::dec;
                } else {
                    oss << static_cast<char>(c);
                }
        }
    }
    oss << '"';
}

void dump_impl(const Value& v, std::ostringstream& oss) {
    if (v.is_null()) {
        oss << "null";
    } else if (v.is_bool()) {
        oss << (v.as_bool() ? "true" : "false");
    } else if (v.is_int()) {
        oss << v.as_int();
    } else if (v.is_number()) {
        oss << v.as_double();
    } else if (v.is_string()) {
        escape_string(v.as_string(), oss);
    } else if (v.is_array()) {
        oss << '[';
        const auto& arr = v.as_array();
        for (size_t i = 0; i < arr.size(); ++i) {
            if (i > 0) oss << ',';
            dump_impl(arr[i], oss);
        }
        oss << ']';
    } else if (v.is_object()) {
        oss << '{';
        const auto& obj = v.as_object();
        bool first = true;
        for (const auto& [k, val] : obj) {
            if (!first) oss << ',';
            first = false;
            escape_string(k, oss);
            oss << ':';
            dump_impl(val, oss);
        }
        oss << '}';
    }
}

class Parser {
public:
    explicit Parser(const std::string& text) : s_(text) {}

    bool parse_root(Value& out, std::string* error) {
        skip_ws();
        if (!parse_value(out, error)) return false;
        skip_ws();
        if (pos_ != s_.size()) {
            if (error) *error = "trailing characters in JSON";
            return false;
        }
        return true;
    }

private:
    void skip_ws() {
        while (pos_ < s_.size() && std::isspace(static_cast<unsigned char>(s_[pos_]))) {
            ++pos_;
        }
    }

    bool parse_value(Value& out, std::string* error) {
        skip_ws();
        if (pos_ >= s_.size()) {
            if (error) *error = "unexpected end of JSON";
            return false;
        }
        char c = s_[pos_];
        if (c == '{') return parse_object(out, error);
        if (c == '[') return parse_array(out, error);
        if (c == '"') {
            std::string str;
            if (!parse_string(str, error)) return false;
            out = Value(std::move(str));
            return true;
        }
        if (c == 't' && s_.compare(pos_, 4, "true") == 0) {
            pos_ += 4;
            out = Value(true);
            return true;
        }
        if (c == 'f' && s_.compare(pos_, 5, "false") == 0) {
            pos_ += 5;
            out = Value(false);
            return true;
        }
        if (c == 'n' && s_.compare(pos_, 4, "null") == 0) {
            pos_ += 4;
            out = Value(nullptr);
            return true;
        }
        if (c == '-' || std::isdigit(static_cast<unsigned char>(c))) {
            return parse_number(out, error);
        }
        if (error) *error = std::string("unexpected token in JSON: ") + c;
        return false;
    }

    bool parse_string(std::string& out, std::string* error) {
        if (pos_ >= s_.size() || s_[pos_] != '"') {
            if (error) *error = "expected '\"'";
            return false;
        }
        ++pos_;
        out.clear();
        while (pos_ < s_.size()) {
            char c = s_[pos_++];
            if (c == '"') return true;
            if (c == '\\') {
                if (pos_ >= s_.size()) {
                    if (error) *error = "unterminated escape in JSON string";
                    return false;
                }
                char esc = s_[pos_++];
                switch (esc) {
                    case '"': out.push_back('"'); break;
                    case '\\': out.push_back('\\'); break;
                    case '/': out.push_back('/'); break;
                    case 'b': out.push_back('\b'); break;
                    case 'f': out.push_back('\f'); break;
                    case 'n': out.push_back('\n'); break;
                    case 'r': out.push_back('\r'); break;
                    case 't': out.push_back('\t'); break;
                    default: out.push_back(esc); break;
                }
            } else {
                out.push_back(c);
            }
        }
        if (error) *error = "unterminated JSON string";
        return false;
    }

    bool parse_number(Value& out, std::string* error) {
        size_t start = pos_;
        if (s_[pos_] == '-') ++pos_;
        bool is_float = false;
        while (pos_ < s_.size() && std::isdigit(static_cast<unsigned char>(s_[pos_]))) ++pos_;
        if (pos_ < s_.size() && s_[pos_] == '.') {
            is_float = true;
            ++pos_;
            while (pos_ < s_.size() && std::isdigit(static_cast<unsigned char>(s_[pos_]))) ++pos_;
        }
        if (pos_ < s_.size() && (s_[pos_] == 'e' || s_[pos_] == 'E')) {
            is_float = true;
            ++pos_;
            if (pos_ < s_.size() && (s_[pos_] == '+' || s_[pos_] == '-')) ++pos_;
            while (pos_ < s_.size() && std::isdigit(static_cast<unsigned char>(s_[pos_]))) ++pos_;
        }
        std::string num_str = s_.substr(start, pos_ - start);
        char* endp = nullptr;
        if (is_float) {
            double v = std::strtod(num_str.c_str(), &endp);
            if (!endp || *endp != '\0') {
                if (error) *error = "invalid JSON float: " + num_str;
                return false;
            }
            out = Value(v);
        } else {
            long long v = std::strtoll(num_str.c_str(), &endp, 10);
            if (!endp || *endp != '\0') {
                if (error) *error = "invalid JSON int: " + num_str;
                return false;
            }
            out = Value(static_cast<int64_t>(v));
        }
        return true;
    }

    bool parse_array(Value& out, std::string* error) {
        ++pos_;  // '['
        Value::Array arr;
        skip_ws();
        if (pos_ < s_.size() && s_[pos_] == ']') {
            ++pos_;
            out = Value(std::move(arr));
            return true;
        }
        while (pos_ < s_.size()) {
            Value elem;
            if (!parse_value(elem, error)) return false;
            arr.push_back(std::move(elem));
            skip_ws();
            if (pos_ < s_.size() && s_[pos_] == ',') {
                ++pos_;
                continue;
            }
            if (pos_ < s_.size() && s_[pos_] == ']') {
                ++pos_;
                out = Value(std::move(arr));
                return true;
            }
            if (error) *error = "expected ',' or ']' in JSON array";
            return false;
        }
        if (error) *error = "unterminated JSON array";
        return false;
    }

    bool parse_object(Value& out, std::string* error) {
        ++pos_;  // '{'
        Value::Object obj;
        skip_ws();
        if (pos_ < s_.size() && s_[pos_] == '}') {
            ++pos_;
            out = Value(std::move(obj));
            return true;
        }
        while (pos_ < s_.size()) {
            skip_ws();
            std::string key;
            if (!parse_string(key, error)) return false;
            skip_ws();
            if (pos_ >= s_.size() || s_[pos_] != ':') {
                if (error) *error = "expected ':' in JSON object";
                return false;
            }
            ++pos_;
            Value val;
            if (!parse_value(val, error)) return false;
            obj.emplace(std::move(key), std::move(val));
            skip_ws();
            if (pos_ < s_.size() && s_[pos_] == ',') {
                ++pos_;
                continue;
            }
            if (pos_ < s_.size() && s_[pos_] == '}') {
                ++pos_;
                out = Value(std::move(obj));
                return true;
            }
            if (error) *error = "expected ',' or '}' in JSON object";
            return false;
        }
        if (error) *error = "unterminated JSON object";
        return false;
    }

    const std::string& s_;
    size_t pos_ = 0;
};

}  // namespace

bool Value::as_bool(bool def) const {
    return is_bool() ? std::get<bool>(data_) : def;
}

int64_t Value::as_int(int64_t def) const {
    if (is_int()) return std::get<int64_t>(data_);
    if (std::holds_alternative<double>(data_)) return static_cast<int64_t>(std::get<double>(data_));
    return def;
}

double Value::as_double(double def) const {
    if (std::holds_alternative<double>(data_)) return std::get<double>(data_);
    if (is_int()) return static_cast<double>(std::get<int64_t>(data_));
    return def;
}

std::string Value::as_string(const std::string& def) const {
    return is_string() ? std::get<std::string>(data_) : def;
}

const Value::Array& Value::as_array() const {
    return is_array() ? std::get<Array>(data_) : kEmptyArray;
}

const Value::Object& Value::as_object() const {
    return is_object() ? std::get<Object>(data_) : kEmptyObject;
}

Value::Array& Value::as_array() {
    if (!is_array()) data_ = Array{};
    return std::get<Array>(data_);
}

Value::Object& Value::as_object() {
    if (!is_object()) data_ = Object{};
    return std::get<Object>(data_);
}

bool Value::has(const std::string& key) const {
    if (!is_object()) return false;
    const auto& obj = std::get<Object>(data_);
    return obj.find(key) != obj.end();
}

const Value& Value::get(const std::string& key) const {
    if (!is_object()) return kNullValue;
    const auto& obj = std::get<Object>(data_);
    auto it = obj.find(key);
    return it != obj.end() ? it->second : kNullValue;
}

std::string Value::dump() const {
    std::ostringstream oss;
    dump_impl(*this, oss);
    return oss.str();
}

bool parse(const std::string& text, Value& out, std::string* error) {
    Parser p(text);
    return p.parse_root(out, error);
}

}  // namespace artlet::json
