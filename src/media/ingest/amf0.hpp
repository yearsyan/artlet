#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace artlet::media::ingest::amf0 {

struct Property;

struct Value {
    enum class Type : uint8_t {
        Null = 0,
        Undefined,
        Number,
        Boolean,
        String,
        Object,
        Array,
    };

    Value();
    ~Value();
    Value(const Value&);
    Value(Value&&) noexcept;
    Value& operator=(const Value&);
    Value& operator=(Value&&) noexcept;

    Type type = Type::Null;
    double number_val = 0.0;
    bool bool_val = false;
    std::string string_val;
    std::vector<Property> object_val;
    std::vector<Value> array_val;

    static Value make_null();
    static Value make_number(double v);
    static Value make_bool(bool v);
    static Value make_string(std::string v);
    static Value make_object(std::vector<Property> entries);

    bool is_string() const { return type == Type::String; }
    bool is_number() const { return type == Type::Number; }
    bool is_object() const { return type == Type::Object; }

    const Value* find_property(std::string_view key) const;
};

struct Property {
    std::string key;
    Value value;
};

// Strict bounded AMF0 decoder (max 64 KiB input, max depth 8, max 256 values).
bool decode_values(std::span<const uint8_t> input, std::vector<Value>* out_values);

// Minimal AMF0 encoder for RTMP server responses (_result, _error, onStatus, onBWDone).
void encode_value(const Value& value, std::vector<uint8_t>* out);
void encode_values(std::span<const Value> values, std::vector<uint8_t>* out);

}  // namespace artlet::media::ingest::amf0
