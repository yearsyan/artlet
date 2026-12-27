#include "media/ingest/amf0.hpp"

#include <cstring>

namespace artlet::media::ingest::amf0 {
namespace {

constexpr size_t kMaxInputBytes = 64u * 1024u;
constexpr size_t kMaxStringBytes = 8u * 1024u;
constexpr int kMaxDepth = 8;
constexpr int kMaxValues = 256;

constexpr uint8_t kMarkerNumber = 0x00;
constexpr uint8_t kMarkerBoolean = 0x01;
constexpr uint8_t kMarkerString = 0x02;
constexpr uint8_t kMarkerObject = 0x03;
constexpr uint8_t kMarkerNull = 0x05;
constexpr uint8_t kMarkerUndefined = 0x06;
constexpr uint8_t kMarkerEcmaArray = 0x08;
constexpr uint8_t kMarkerObjectEnd = 0x09;
constexpr uint8_t kMarkerStrictArray = 0x0A;
constexpr uint8_t kMarkerDate = 0x0B;
constexpr uint8_t kMarkerLongString = 0x0C;
constexpr uint8_t kMarkerUnsupported = 0x0D;

struct Reader {
    const uint8_t* data = nullptr;
    size_t size = 0;
    size_t pos = 0;
    int value_count = 0;

    bool has(size_t n) const { return n <= size && pos <= size - n; }

    bool read_u8(uint8_t* out) {
        if (!has(1)) return false;
        *out = data[pos++];
        return true;
    }

    bool read_u16(uint16_t* out) {
        if (!has(2)) return false;
        *out = static_cast<uint16_t>((static_cast<uint16_t>(data[pos]) << 8) | data[pos + 1]);
        pos += 2;
        return true;
    }

    bool read_u32(uint32_t* out) {
        if (!has(4)) return false;
        *out = (static_cast<uint32_t>(data[pos]) << 24) |
               (static_cast<uint32_t>(data[pos + 1]) << 16) |
               (static_cast<uint32_t>(data[pos + 2]) << 8) |
               static_cast<uint32_t>(data[pos + 3]);
        pos += 4;
        return true;
    }

    bool read_f64(double* out) {
        if (!has(8)) return false;
        uint64_t bits = 0;
        for (int i = 0; i < 8; ++i) {
            bits = (bits << 8) | static_cast<uint64_t>(data[pos + i]);
        }
        pos += 8;
        std::memcpy(out, &bits, sizeof(double));
        return true;
    }

    bool read_string(size_t len, std::string* out) {
        if (len > kMaxStringBytes || !has(len)) return false;
        out->assign(reinterpret_cast<const char*>(data + pos), len);
        pos += len;
        return true;
    }
};

bool decode_one(Reader& r, int depth, Value* out);

bool decode_object_entries(Reader& r, int depth, std::vector<Property>* out) {
    if (depth >= kMaxDepth) return false;
    while (true) {
        uint16_t key_len = 0;
        if (!r.read_u16(&key_len)) return false;
        if (key_len == 0) {
            if (!r.has(1)) return false;
            if (r.data[r.pos] == kMarkerObjectEnd) {
                ++r.pos;
                return true;
            }
            // AMF0 allows an empty property name followed by a regular value marker.
            Value val;
            if (!decode_one(r, depth + 1, &val)) return false;
            out->push_back(Property{std::string{}, std::move(val)});
            continue;
        }
        std::string key;
        if (!r.read_string(key_len, &key)) return false;
        Value val;
        if (!decode_one(r, depth + 1, &val)) return false;
        out->push_back(Property{std::move(key), std::move(val)});
    }
}

bool decode_one(Reader& r, int depth, Value* out) {
    if (depth > kMaxDepth || ++r.value_count > kMaxValues) return false;
    uint8_t marker = 0;
    if (!r.read_u8(&marker)) return false;

    switch (marker) {
        case kMarkerNumber: {
            double v = 0.0;
            if (!r.read_f64(&v)) return false;
            *out = Value::make_number(v);
            return true;
        }
        case kMarkerBoolean: {
            uint8_t b = 0;
            if (!r.read_u8(&b)) return false;
            *out = Value::make_bool(b != 0);
            return true;
        }
        case kMarkerString: {
            uint16_t len = 0;
            if (!r.read_u16(&len)) return false;
            std::string s;
            if (!r.read_string(len, &s)) return false;
            *out = Value::make_string(std::move(s));
            return true;
        }
        case kMarkerLongString: {
            uint32_t len = 0;
            if (!r.read_u32(&len)) return false;
            std::string s;
            if (!r.read_string(len, &s)) return false;
            *out = Value::make_string(std::move(s));
            return true;
        }
        case kMarkerObject: {
            Value v;
            v.type = Value::Type::Object;
            if (!decode_object_entries(r, depth, &v.object_val)) return false;
            *out = std::move(v);
            return true;
        }
        case kMarkerEcmaArray: {
            uint32_t approx_count = 0;
            if (!r.read_u32(&approx_count)) return false;
            (void)approx_count;
            Value v;
            v.type = Value::Type::Object;
            if (!decode_object_entries(r, depth, &v.object_val)) return false;
            *out = std::move(v);
            return true;
        }
        case kMarkerStrictArray: {
            if (depth >= kMaxDepth) return false;
            uint32_t count = 0;
            if (!r.read_u32(&count) || count > static_cast<uint32_t>(kMaxValues)) return false;
            Value v;
            v.type = Value::Type::Array;
            v.array_val.reserve(count);
            for (uint32_t i = 0; i < count; ++i) {
                Value elem;
                if (!decode_one(r, depth + 1, &elem)) return false;
                v.array_val.push_back(std::move(elem));
            }
            *out = std::move(v);
            return true;
        }
        case kMarkerDate: {
            double ms = 0.0;
            uint16_t tz = 0;
            if (!r.read_f64(&ms) || !r.read_u16(&tz)) return false;
            (void)tz;
            *out = Value::make_number(ms);
            return true;
        }
        case kMarkerNull:
            *out = Value::make_null();
            return true;
        case kMarkerUndefined:
        case kMarkerUnsupported:
            out->type = Value::Type::Undefined;
            return true;
        default:
            return false;
    }
}

void write_u16(uint16_t v, std::vector<uint8_t>* out) {
    out->push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
    out->push_back(static_cast<uint8_t>(v & 0xFFu));
}

void write_u32(uint32_t v, std::vector<uint8_t>* out) {
    out->push_back(static_cast<uint8_t>((v >> 24) & 0xFFu));
    out->push_back(static_cast<uint8_t>((v >> 16) & 0xFFu));
    out->push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
    out->push_back(static_cast<uint8_t>(v & 0xFFu));
}

void write_f64(double v, std::vector<uint8_t>* out) {
    uint64_t bits = 0;
    std::memcpy(&bits, &v, sizeof(double));
    for (int shift = 56; shift >= 0; shift -= 8) {
        out->push_back(static_cast<uint8_t>((bits >> shift) & 0xFFu));
    }
}

void write_string_body(std::string_view s, std::vector<uint8_t>* out) {
    const uint16_t len = static_cast<uint16_t>(s.size() > 65535u ? 65535u : s.size());
    write_u16(len, out);
    out->insert(out->end(),
                reinterpret_cast<const uint8_t*>(s.data()),
                reinterpret_cast<const uint8_t*>(s.data()) + len);
}

}  // namespace

Value::Value() = default;
Value::~Value() = default;
Value::Value(const Value&) = default;
Value::Value(Value&&) noexcept = default;
Value& Value::operator=(const Value&) = default;
Value& Value::operator=(Value&&) noexcept = default;

Value Value::make_null() {
    Value v;
    v.type = Type::Null;
    return v;
}

Value Value::make_number(double n) {
    Value v;
    v.type = Type::Number;
    v.number_val = n;
    return v;
}

Value Value::make_bool(bool b) {
    Value v;
    v.type = Type::Boolean;
    v.bool_val = b;
    return v;
}

Value Value::make_string(std::string s) {
    Value v;
    v.type = Type::String;
    v.string_val = std::move(s);
    return v;
}

Value Value::make_object(std::vector<Property> entries) {
    Value v;
    v.type = Type::Object;
    v.object_val = std::move(entries);
    return v;
}

const Value* Value::find_property(std::string_view key) const {
    if (type != Type::Object) return nullptr;
    for (const auto& prop : object_val) {
        if (prop.key == key) return &prop.value;
    }
    return nullptr;
}

bool decode_values(std::span<const uint8_t> input, std::vector<Value>* out_values) {
    if (!out_values || input.size() > kMaxInputBytes) return false;
    out_values->clear();
    Reader r{input.data(), input.size(), 0, 0};
    while (r.pos < r.size) {
        Value v;
        if (!decode_one(r, 0, &v)) {
            out_values->clear();
            return false;
        }
        out_values->push_back(std::move(v));
    }
    return true;
}

void encode_value(const Value& value, std::vector<uint8_t>* out) {
    if (!out) return;
    switch (value.type) {
        case Value::Type::Null:
            out->push_back(kMarkerNull);
            break;
        case Value::Type::Undefined:
            out->push_back(kMarkerUndefined);
            break;
        case Value::Type::Number:
            out->push_back(kMarkerNumber);
            write_f64(value.number_val, out);
            break;
        case Value::Type::Boolean:
            out->push_back(kMarkerBoolean);
            out->push_back(value.bool_val ? 1u : 0u);
            break;
        case Value::Type::String:
            out->push_back(kMarkerString);
            write_string_body(value.string_val, out);
            break;
        case Value::Type::Object:
            out->push_back(kMarkerObject);
            for (const auto& prop : value.object_val) {
                write_string_body(prop.key, out);
                encode_value(prop.value, out);
            }
            out->push_back(0x00);
            out->push_back(0x00);
            out->push_back(kMarkerObjectEnd);
            break;
        case Value::Type::Array:
            out->push_back(kMarkerStrictArray);
            write_u32(static_cast<uint32_t>(value.array_val.size()), out);
            for (const auto& elem : value.array_val) {
                encode_value(elem, out);
            }
            break;
    }
}

void encode_values(std::span<const Value> values, std::vector<uint8_t>* out) {
    for (const auto& v : values) {
        encode_value(v, out);
    }
}

}  // namespace artlet::media::ingest::amf0
