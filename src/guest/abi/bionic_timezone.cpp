#include "guest/abi/bionic_diagnostics.hpp"

#include <algorithm>
#include <bit>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace artlet::guest::diagnostics {
namespace {
using Bytes = std::string_view;
uint32_t word(const char* p) {
    auto* b = reinterpret_cast<const uint8_t*>(p);
    return uint32_t(b[0]) << 24 | uint32_t(b[1]) << 16 | uint32_t(b[2]) << 8 | b[3];
}

// Android's packed tzdata has a fixed-size index followed by TZif files.
// Only the configured runtime pack is opened. A Guest ID is always an
// index key, never part of a host path.
std::string database;
Bytes find_file(Bytes id) {
    Bytes data = database;
    if (data.size() < 24 || !data.starts_with("tzdata")) return {};
    const size_t index = word(data.data() + 12), base = word(data.data() + 16);
    if (index < 24 || base > data.size() || index > base || (base - index) % 52) return {};
    for (size_t i = index; i < base; i += 52) {
        const char* p = data.data() + i;
        if (Bytes(p, strnlen(p, 40)) != id) continue;
        const size_t offset = word(p + 40), size = word(p + 44);
        if (offset > data.size() - base || size > data.size() - base - offset) return {};
        return data.substr(base + offset, size);
    }
    return {};
}

struct Type {
    int east;
    bool daylight;
    std::string label;
};

// Android's recurring rules use Mm.w.d[/time]. Time can fall on an
// adjacent day. Week 5 always means the last occurrence in the month.
struct Rule {
    int month = 0, week = 0, weekday = 0, seconds = 7200;
    bool parse(const char* text) {
        int consumed = 0;
        if (std::sscanf(text, "M%d.%d.%d%n", &month, &week, &weekday, &consumed) != 3 ||
            month < 1 || month > 12 || week < 1 || week > 5 || weekday < 0 || weekday > 6)
            return false;
        if (text[consumed] == '/') {
            int hours, minutes = 0;
            if (std::sscanf(text + consumed + 1, "%d:%d", &hours, &minutes) < 1 || hours < -167 ||
                hours > 167 || minutes < 0 || minutes > 59)
                return false;
            seconds = hours * 3600 + (hours < 0 ? -minutes : minutes) * 60;
        }
        return true;
    }
    time_t transition(int year, int east) const {
        tm first{};
        first.tm_year = year;
        first.tm_mon = month - 1 + (week == 5);
        first.tm_mday = 1;
        time_t start = ::timegm(&first);
        int day = (weekday - first.tm_wday + 7) % 7;
        if (week == 5)
            day -= 7;
        else
            day += 7 * (week - 1);
        return start + day * 86400 + seconds - east;
    }
};

struct Zone {
    std::vector<time_t> changes;
    std::vector<unsigned char> indices;
    std::vector<Type> types;
    Rule start, end;
    int standard = -1, summer = -1;
    bool recurring = false;

    bool load(Bytes data) {
        for (size_t width : {4, 8}) {
            if (data.size() < 44 || !data.starts_with("TZif")) return false;
            auto* p = data.data();
            size_t ut = word(p + 20), std_count = word(p + 24), leaps = word(p + 28),
                   n = word(p + 32), count = word(p + 36), chars = word(p + 40);
            size_t length =
                44 + (width + 1) * n + count * 6 + chars + leaps * (width + 4) + std_count + ut;
            if (length > data.size() || !count || count > 256) return false;
            data.remove_prefix(length);
            if (width == 4 && p[4] != 0) continue;
            p += 44;
            for (size_t i = 0; i < n; ++i, p += width) {
                time_t t = width == 4
                               ? std::bit_cast<int32_t>(word(p))
                               : std::bit_cast<int64_t>((uint64_t(word(p)) << 32) | word(p + 4));
                if (i && changes.back() >= t) return false;
                changes.push_back(t);
            }
            indices.assign(p, p + n);
            for (auto idx : indices)
                if (idx >= count) return false;
            p += n;
            Bytes labels(p + count * 6, chars);
            for (size_t i = 0; i < count; ++i, p += 6) {
                size_t label = uint8_t(p[5]);
                if (label >= chars) return false;
                auto text = labels.substr(label);
                auto length = text.find('\0');
                if (length == Bytes::npos) return false;
                types.push_back({std::bit_cast<int32_t>(word(p)), p[4] != 0,
                                 std::string(text.substr(0, length))});
            }
            // Use the last observed offsets and names for future transitions.
            for (auto idx : indices)
                (types[idx].daylight ? summer : standard) = idx;
            auto comma = data.find(',');
            if (comma != Bytes::npos && summer >= 0 && standard >= 0) {
                std::string rules(data.substr(comma + 1));
                auto split = rules.find(',');
                recurring = split != std::string::npos && start.parse(rules.c_str()) &&
                            end.parse(rules.c_str() + split + 1);
            }
            return true;
        }
        return false;
    }

    const Type& at(time_t t) const {
        if (recurring && t > changes.back()) {
            tm utc{};
            if (::gmtime_r(&t, &utc)) {
                auto a = start.transition(utc.tm_year, types[standard].east);
                auto b = end.transition(utc.tm_year, types[summer].east);
                bool dst = a < b ? (t >= a && t < b) : (t >= a || t < b);
                return types[dst ? summer : standard];
            }
        }
        auto it = std::upper_bound(changes.begin(), changes.end(), t);
        return types[it == changes.begin() ? 0 : indices[size_t(it - changes.begin() - 1)]];
    }

    bool local(time_t t, tm* out) const {
        const auto& type = at(t);
        time_t wall;
        if (__builtin_add_overflow(t, type.east, &wall) || !::gmtime_r(&wall, out)) return false;
        out->tm_gmtoff = type.east;
        out->tm_isdst = type.daylight;
        out->tm_zone = const_cast<char*>(type.label.c_str());
        return true;
    }
};

Zone* allocate(const char* name) {
    // The virtual device's persist.sys.timezone is UTC, independent of TZ.
    Bytes id = name ? name : "UTC";
    auto zone = std::make_unique<Zone>();
    if (id.starts_with(':')) id.remove_prefix(1);
    if (id.empty() || id == "UTC" || id == "Etc/UTC")
        zone->types.push_back({0, false, "UTC"});
    else if (auto data = find_file(id); data.empty() || !zone->load(data)) {
        set_host_error(data.empty() ? ENOENT : EINVAL);
        return nullptr;
    }
    return zone.release();
}

tm* convert(Zone* zone, const time_t* t, tm* out) {
    if (!zone || !t || !out) {
        set_host_error(EINVAL);
        return nullptr;
    }
    if (zone->local(*t, out)) return out;
    set_host_error(EOVERFLOW);
    return nullptr;
}

time_t make_time(Zone* zone, tm* in) {
    if (!zone || !in) {
        set_host_error(EINVAL);
        return -1;
    }
    // Normalize the wall-clock fields independently of the host timezone.
    tm normalized = *in;
    int saved = errno;
    errno = 0;
    time_t wall = ::timegm(&normalized);
    bool overflow = wall == -1 && errno == EOVERFLOW;
    errno = saved;
    if (!overflow) {
        // Try the offsets either side of a transition, including fractional
        // hour changes. tm_isdst selects between repeated local times.
        time_t best = -1;
        tm selected{};
        int rank = 0;
        for (int delta : {-172800, 0, 172800}) {
            time_t sample, instant;
            if (__builtin_add_overflow(wall, delta, &sample)) continue;
            const auto& type = zone->at(sample);
            int east = type.east;
            bool dst = type.daylight;
            if (__builtin_sub_overflow(wall, east, &instant)) continue;
            tm actual{};
            if (!zone->local(instant, &actual)) continue;
            bool exact = actual.tm_gmtoff == east;
            // Like Android tzcode, don't guess which side of a skipped
            // local time the caller meant when tm_isdst is unspecified.
            if (!exact && in->tm_isdst < 0) continue;
            int score = exact ? 3 : 1;
            if (in->tm_isdst >= 0 && (in->tm_isdst > 0) == dst) ++score;
            if (score <= rank) continue;
            rank = score;
            best = instant;
            selected = actual;
        }
        if (rank) {
            *in = selected;
            return best;
        }
    }
    set_host_error(EOVERFLOW);
    return -1;
}
}  // namespace

void configure_timezones(const char* pack_lib64) {
    if (!pack_lib64 || !*pack_lib64) return;
    static std::once_flag once;
    std::call_once(once, [&] {
        namespace fs = std::filesystem;
        const char* root = std::getenv("ANDROID_TZDATA_ROOT");
        fs::path dir = root && *root ? fs::path(root)
                                     : fs::path(pack_lib64).parent_path() / "com.android.tzdata";
        for (auto name : {"etc/tz/versioned/10/tzdata", "etc/tz/tzdata"}) {
            std::ifstream input(dir / name, std::ios::binary | std::ios::ate);
            if (!input) continue;
            auto size = input.tellg();
            if (size < 24 || size > 16 * 1024 * 1024) continue;
            std::string bytes(size_t(size), '\0');
            if (input.seekg(0).read(bytes.data(), size)) {
                database = std::move(bytes);
                break;
            }
        }
    });
}

void install_timezones(const Register& add) {
    auto reg = [&](const char* name, auto fn) {
        add(name, reinterpret_cast<void*>(fn));
    };
    reg("tzalloc", &allocate);
    reg("tzfree", +[](Zone* zone) { delete zone; });
    reg("localtime_rz", &convert);
    reg("mktime_z", &make_time);
}
}  // namespace artlet::guest::diagnostics
