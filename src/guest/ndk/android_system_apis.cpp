#include "guest/ndk/ndk_apis.hpp"

#include "graphics/host_egl.hpp"

#include <errno.h>
#include <sys/types.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <limits>
#include <mutex>
#include <string>
#include <vector>

namespace artlet::guest {
namespace {

// ---- ATrace_* ----

extern "C" {

bool bionic_ATrace_isEnabled() { return false; }
void bionic_ATrace_beginSection(const char*) {}
void bionic_ATrace_endSection() {}
void bionic_ATrace_beginAsyncSection(const char*, int32_t) {}
void bionic_ATrace_endAsyncSection(const char*, int32_t) {}
void bionic_ATrace_setCounter(const char*, int64_t) {}

// ---- AThermal_* ----

struct ArtletThermalManager {
    int dummy = 0;
};

struct ArtletThermalHeadroomThreshold {
    float headroom;
    int32_t thermal_status;
};

static_assert(sizeof(ArtletThermalHeadroomThreshold) == 8);

struct ThermalListener {
    void* callback;
    void* data;
};

std::mutex g_thermal_mu;
std::vector<ThermalListener> g_thermal_listeners;

ArtletThermalManager* bionic_AThermal_acquireManager() {
    return new ArtletThermalManager();
}

void bionic_AThermal_releaseManager(ArtletThermalManager* manager) {
    delete manager;
}

int32_t bionic_AThermal_getCurrentThermalStatus(ArtletThermalManager* manager) {
    return manager ? 0 /* ATHERMAL_STATUS_NONE */ : -1 /* ATHERMAL_STATUS_ERROR */;
}

int bionic_AThermal_registerThermalStatusListener(ArtletThermalManager* manager,
                                                  void* callback,
                                                  void* data) {
    if (!manager || !callback) return EINVAL;
    std::lock_guard<std::mutex> lock(g_thermal_mu);
    for (const auto& l : g_thermal_listeners) {
        if (l.callback == callback && l.data == data) return EINVAL;
    }
    g_thermal_listeners.push_back({callback, data});
    return 0;
}

int bionic_AThermal_unregisterThermalStatusListener(ArtletThermalManager* manager,
                                                    void* callback,
                                                    void* data) {
    if (!manager || !callback) return EINVAL;
    std::lock_guard<std::mutex> lock(g_thermal_mu);
    for (auto it = g_thermal_listeners.begin(); it != g_thermal_listeners.end(); ++it) {
        if (it->callback == callback && it->data == data) {
            g_thermal_listeners.erase(it);
            return 0;
        }
    }
    return EINVAL;
}

float bionic_AThermal_getThermalHeadroom(ArtletThermalManager* manager, int forecast_seconds) {
    if (!manager || forecast_seconds < 0 || forecast_seconds > 60) {
        return std::numeric_limits<float>::quiet_NaN();
    }
    return 0.0f;  // Cool / zero throttling pressure on desktop host
}

int bionic_AThermal_getThermalHeadroomThresholds(ArtletThermalManager* manager,
                                                 const ArtletThermalHeadroomThreshold** out_thresholds,
                                                 size_t* out_size) {
    if (!manager || !out_thresholds || !out_size) return EINVAL;
    static const ArtletThermalHeadroomThreshold kThresholds[] = {
        {0.75f, 1},  // ATHERMAL_STATUS_LIGHT
        {0.85f, 2},  // ATHERMAL_STATUS_MODERATE
        {0.95f, 3},  // ATHERMAL_STATUS_SEVERE
        {1.00f, 4},  // ATHERMAL_STATUS_CRITICAL
    };
    *out_thresholds = kThresholds;
    *out_size = sizeof(kThresholds) / sizeof(kThresholds[0]);
    return 0;
}

// ---- APerformanceHint_* & AWorkDuration_* ----

struct ArtletPerfHintManager {
    int dummy = 0;
};

struct ArtletPerfHintSession {
    std::vector<int32_t> thread_ids;
    int64_t target_duration_ns = 16666667LL;
    bool prefer_power_efficiency = false;
};

struct ArtletWorkDuration {
    int64_t start_timestamp_ns = 0;
    int64_t actual_total_ns = 0;
    int64_t actual_cpu_ns = 0;
    int64_t actual_gpu_ns = 0;
};

ArtletPerfHintManager* bionic_APerformanceHint_getManager() {
    static ArtletPerfHintManager s_manager;
    return &s_manager;
}

int64_t bionic_APerformanceHint_getPreferredUpdateRateNanos(ArtletPerfHintManager* manager) {
    if (!manager) return -1;
    const auto grid = gfx::HostEglLayer::instance().display_timeline();
    return grid.period_ns > 0 ? grid.period_ns : 16666667LL;
}

ArtletPerfHintSession* bionic_APerformanceHint_createSession(ArtletPerfHintManager* manager,
                                                             const int32_t* thread_ids,
                                                             size_t size,
                                                             int64_t initial_target_ns) {
    if (!manager || !thread_ids || size == 0 || initial_target_ns <= 0) return nullptr;
    auto* session = new ArtletPerfHintSession();
    session->thread_ids.assign(thread_ids, thread_ids + size);
    session->target_duration_ns = initial_target_ns;
    return session;
}

int bionic_APerformanceHint_updateTargetWorkDuration(ArtletPerfHintSession* session,
                                                     int64_t target_ns) {
    if (!session || target_ns <= 0) return EINVAL;
    session->target_duration_ns = target_ns;
    return 0;
}

int bionic_APerformanceHint_reportActualWorkDuration(ArtletPerfHintSession* session,
                                                     int64_t actual_ns) {
    if (!session || actual_ns <= 0) return EINVAL;
    return 0;
}

int bionic_APerformanceHint_reportActualWorkDuration2(ArtletPerfHintSession* session,
                                                      ArtletWorkDuration* duration) {
    if (!session || !duration || duration->actual_total_ns <= 0) return EINVAL;
    return 0;
}

int bionic_APerformanceHint_setThreads(ArtletPerfHintSession* session,
                                       const pid_t* thread_ids,
                                       size_t size) {
    if (!session || !thread_ids || size == 0) return EINVAL;
    session->thread_ids.clear();
    session->thread_ids.reserve(size);
    for (size_t i = 0; i < size; ++i) {
        session->thread_ids.push_back(static_cast<int32_t>(thread_ids[i]));
    }
    return 0;
}

int bionic_APerformanceHint_setPreferPowerEfficiency(ArtletPerfHintSession* session, bool enabled) {
    if (!session) return EINVAL;
    session->prefer_power_efficiency = enabled;
    return 0;
}

void bionic_APerformanceHint_closeSession(ArtletPerfHintSession* session) {
    delete session;
}

ArtletWorkDuration* bionic_AWorkDuration_create() {
    return new ArtletWorkDuration();
}

void bionic_AWorkDuration_release(ArtletWorkDuration* d) {
    delete d;
}

void bionic_AWorkDuration_setWorkPeriodStartTimestampNanos(ArtletWorkDuration* d, int64_t ns) {
    if (d) d->start_timestamp_ns = ns;
}

void bionic_AWorkDuration_setActualTotalDurationNanos(ArtletWorkDuration* d, int64_t ns) {
    if (d) d->actual_total_ns = ns;
}

void bionic_AWorkDuration_setActualCpuDurationNanos(ArtletWorkDuration* d, int64_t ns) {
    if (d) d->actual_cpu_ns = ns;
}

void bionic_AWorkDuration_setActualGpuDurationNanos(ArtletWorkDuration* d, int64_t ns) {
    if (d) d->actual_gpu_ns = ns;
}

// ---- AFont_* / AFontMatcher_* / ASystemFontIterator_* ----

struct FontRecord {
    std::string guest_path;
    uint16_t weight = 400;
    bool italic = false;
    bool monospace = false;
    bool serif = false;
    bool cjk_fallback = false;
    std::string locale;
};

struct ArtletFont {
    FontRecord rec;
};

struct ArtletFontIterator {
    std::vector<FontRecord> fonts;
    size_t index = 0;
};

struct ArtletFontMatcher {
    uint16_t weight = 400;
    bool italic = false;
    std::string locales;
    uint32_t family_variant = 0;
};

std::mutex g_fonts_mu;
std::string g_pack_fonts_dir;
std::vector<FontRecord> g_cached_fonts;
bool g_fonts_scanned = false;

std::string to_lower(std::string_view sv) {
    std::string out(sv.size(), '\0');
    for (size_t i = 0; i < sv.size(); ++i) {
        out[i] = static_cast<char>(std::tolower(static_cast<unsigned char>(sv[i])));
    }
    return out;
}

std::vector<FontRecord> load_system_fonts_snapshot() {
    std::lock_guard<std::mutex> lock(g_fonts_mu);
    if (g_fonts_scanned) return g_cached_fonts;
    g_fonts_scanned = true;
    g_cached_fonts.clear();

    if (!g_pack_fonts_dir.empty()) {
        std::error_code ec;
        std::vector<std::string> names;
        for (const auto& entry : std::filesystem::directory_iterator(g_pack_fonts_dir, ec)) {
            if (ec) break;
            if (!entry.is_regular_file(ec)) continue;
            std::string name = entry.path().filename().string();
            std::string low = to_lower(name);
            if (low.ends_with(".ttf") || low.ends_with(".otf") || low.ends_with(".ttc")) {
                names.push_back(std::move(name));
            }
        }
        std::sort(names.begin(), names.end());
        for (const auto& name : names) {
            std::string low = to_lower(name);
            FontRecord rec;
            rec.guest_path = "/system/fonts/" + name;
            if (low.find("black") != std::string::npos) rec.weight = 900;
            else if (low.find("bold") != std::string::npos) rec.weight = 700;
            else if (low.find("medium") != std::string::npos) rec.weight = 500;
            else if (low.find("light") != std::string::npos) rec.weight = 300;
            else if (low.find("thin") != std::string::npos) rec.weight = 100;
            else rec.weight = 400;
            rec.italic = (low.find("italic") != std::string::npos ||
                          low.find("oblique") != std::string::npos);
            rec.monospace = (low.find("mono") != std::string::npos);
            rec.serif = (low.find("serif") != std::string::npos &&
                         low.find("sans") == std::string::npos);
            rec.cjk_fallback = (low.find("cjk") != std::string::npos ||
                                low.find("fallback") != std::string::npos);
            g_cached_fonts.push_back(std::move(rec));
        }
    }
    if (g_cached_fonts.empty()) {
        FontRecord fallback;
        fallback.guest_path = "/system/fonts/Roboto-Regular.ttf";
        fallback.weight = 400;
        g_cached_fonts.push_back(std::move(fallback));
    }
    return g_cached_fonts;
}

ArtletFontIterator* bionic_ASystemFontIterator_open() {
    auto* it = new ArtletFontIterator();
    it->fonts = load_system_fonts_snapshot();
    it->index = 0;
    return it;
}

void bionic_ASystemFontIterator_close(ArtletFontIterator* it) {
    delete it;
}

ArtletFont* bionic_ASystemFontIterator_next(ArtletFontIterator* it) {
    if (!it || it->index >= it->fonts.size()) return nullptr;
    auto* font = new ArtletFont{it->fonts[it->index++]};
    return font;
}

void bionic_AFont_close(ArtletFont* font) {
    delete font;
}

const char* bionic_AFont_getFontFilePath(const ArtletFont* font) {
    return font ? font->rec.guest_path.c_str() : "";
}

uint16_t bionic_AFont_getWeight(const ArtletFont* font) {
    return font ? font->rec.weight : 400u;
}

bool bionic_AFont_isItalic(const ArtletFont* font) {
    return font ? font->rec.italic : false;
}

const char* bionic_AFont_getLocale(const ArtletFont* font) {
    if (!font || font->rec.locale.empty()) return nullptr;
    return font->rec.locale.c_str();
}

size_t bionic_AFont_getCollectionIndex(const ArtletFont*) { return 0; }
size_t bionic_AFont_getAxisCount(const ArtletFont*) { return 0; }
uint32_t bionic_AFont_getAxisTag(const ArtletFont*, uint32_t) { return 0; }
float bionic_AFont_getAxisValue(const ArtletFont*, uint32_t) { return 0.0f; }

ArtletFontMatcher* bionic_AFontMatcher_create() {
    return new ArtletFontMatcher();
}

void bionic_AFontMatcher_destroy(ArtletFontMatcher* matcher) {
    delete matcher;
}

void bionic_AFontMatcher_setStyle(ArtletFontMatcher* matcher, uint16_t weight, bool italic) {
    if (!matcher) return;
    matcher->weight = weight;
    matcher->italic = italic;
}

void bionic_AFontMatcher_setLocales(ArtletFontMatcher* matcher, const char* language_tags) {
    if (!matcher) return;
    matcher->locales = language_tags ? language_tags : "";
}

void bionic_AFontMatcher_setFamilyVariant(ArtletFontMatcher* matcher, uint32_t family_variant) {
    if (!matcher) return;
    matcher->family_variant = family_variant;
}

ArtletFont* bionic_AFontMatcher_match(const ArtletFontMatcher* matcher,
                                      const char* family_name,
                                      const uint16_t* text,
                                      const uint32_t text_length,
                                      uint32_t* run_length_out) {
    if (run_length_out) *run_length_out = text_length;
    auto fonts = load_system_fonts_snapshot();
    std::string fam = family_name ? to_lower(family_name) : "";
    const bool want_mono = (fam.find("mono") != std::string::npos);
    const bool want_serif = (fam.find("serif") != std::string::npos &&
                             fam.find("sans") == std::string::npos);
    bool has_cjk = false;
    if (text && text_length > 0) {
        for (uint32_t i = 0; i < std::min<uint32_t>(text_length, 32u); ++i) {
            uint16_t ch = text[i];
            if (ch >= 0x3000u && ch <= 0x9FFFu) {
                has_cjk = true;
                break;
            }
        }
    }
    const uint16_t want_weight = matcher ? matcher->weight : 400u;
    const bool want_italic = matcher ? matcher->italic : false;

    const FontRecord* best = &fonts.front();
    int best_score = std::numeric_limits<int>::max();
    for (const auto& f : fonts) {
        int score = std::abs(static_cast<int>(f.weight) - static_cast<int>(want_weight));
        if (f.italic != want_italic) score += 200;
        if (want_mono != f.monospace) score += 500;
        if (want_serif != f.serif) score += 400;
        if (has_cjk && !f.cjk_fallback) score += 600;
        if (!has_cjk && f.cjk_fallback) score += 300;
        if (score < best_score) {
            best_score = score;
            best = &f;
        }
    }
    return new ArtletFont{*best};
}

// ---- APermissionManager_* ----

int32_t bionic_APermissionManager_checkPermission(const char* permission,
                                                  pid_t /*pid*/,
                                                  uid_t /*uid*/,
                                                  int32_t* out_result) {
    if (!permission || !*permission || !out_result) {
        return -1;  // PERMISSION_MANAGER_STATUS_ERROR_UNKNOWN
    }
    *out_result = 0;  // PERMISSION_MANAGER_PERMISSION_GRANTED
    return 0;         // PERMISSION_MANAGER_STATUS_OK
}

}  // extern "C"

}  // namespace

void configure_ndk_fonts_dir(const std::string& runtime_pack_lib64) {
    if (runtime_pack_lib64.empty()) return;
    std::lock_guard<std::mutex> lock(g_fonts_mu);
    std::filesystem::path fonts_dir = std::filesystem::path(runtime_pack_lib64).parent_path() / "fonts";
    std::error_code ec;
    if (std::filesystem::is_directory(fonts_dir, ec)) {
        g_pack_fonts_dir = fonts_dir.string();
        g_fonts_scanned = false;
    }
}

void register_ndk_system_api_symbols(const std::function<void(const char*, void*)>& add) {
    auto reg = [&](const char* name, auto fn) { add(name, reinterpret_cast<void*>(fn)); };

    // ATrace_* (6)
    reg("ATrace_isEnabled", &bionic_ATrace_isEnabled);
    reg("ATrace_beginSection", &bionic_ATrace_beginSection);
    reg("ATrace_endSection", &bionic_ATrace_endSection);
    reg("ATrace_beginAsyncSection", &bionic_ATrace_beginAsyncSection);
    reg("ATrace_endAsyncSection", &bionic_ATrace_endAsyncSection);
    reg("ATrace_setCounter", &bionic_ATrace_setCounter);

    // AThermal_* (7)
    reg("AThermal_acquireManager", &bionic_AThermal_acquireManager);
    reg("AThermal_releaseManager", &bionic_AThermal_releaseManager);
    reg("AThermal_getCurrentThermalStatus", &bionic_AThermal_getCurrentThermalStatus);
    reg("AThermal_registerThermalStatusListener", &bionic_AThermal_registerThermalStatusListener);
    reg("AThermal_unregisterThermalStatusListener", &bionic_AThermal_unregisterThermalStatusListener);
    reg("AThermal_getThermalHeadroom", &bionic_AThermal_getThermalHeadroom);
    reg("AThermal_getThermalHeadroomThresholds", &bionic_AThermal_getThermalHeadroomThresholds);

    // APerformanceHint_* (9) + AWorkDuration_* (6)
    reg("APerformanceHint_getManager", &bionic_APerformanceHint_getManager);
    reg("APerformanceHint_getPreferredUpdateRateNanos",
        &bionic_APerformanceHint_getPreferredUpdateRateNanos);
    reg("APerformanceHint_createSession", &bionic_APerformanceHint_createSession);
    reg("APerformanceHint_updateTargetWorkDuration",
        &bionic_APerformanceHint_updateTargetWorkDuration);
    reg("APerformanceHint_reportActualWorkDuration",
        &bionic_APerformanceHint_reportActualWorkDuration);
    reg("APerformanceHint_reportActualWorkDuration2",
        &bionic_APerformanceHint_reportActualWorkDuration2);
    reg("APerformanceHint_setThreads", &bionic_APerformanceHint_setThreads);
    reg("APerformanceHint_setPreferPowerEfficiency",
        &bionic_APerformanceHint_setPreferPowerEfficiency);
    reg("APerformanceHint_closeSession", &bionic_APerformanceHint_closeSession);
    reg("AWorkDuration_create", &bionic_AWorkDuration_create);
    reg("AWorkDuration_release", &bionic_AWorkDuration_release);
    reg("AWorkDuration_setWorkPeriodStartTimestampNanos",
        &bionic_AWorkDuration_setWorkPeriodStartTimestampNanos);
    reg("AWorkDuration_setActualTotalDurationNanos",
        &bionic_AWorkDuration_setActualTotalDurationNanos);
    reg("AWorkDuration_setActualCpuDurationNanos",
        &bionic_AWorkDuration_setActualCpuDurationNanos);
    reg("AWorkDuration_setActualGpuDurationNanos",
        &bionic_AWorkDuration_setActualGpuDurationNanos);

    // AFont_* (9) + AFontMatcher_* (6) + ASystemFontIterator_* (3)
    reg("ASystemFontIterator_open", &bionic_ASystemFontIterator_open);
    reg("ASystemFontIterator_close", &bionic_ASystemFontIterator_close);
    reg("ASystemFontIterator_next", &bionic_ASystemFontIterator_next);
    reg("AFont_close", &bionic_AFont_close);
    reg("AFont_getFontFilePath", &bionic_AFont_getFontFilePath);
    reg("AFont_getWeight", &bionic_AFont_getWeight);
    reg("AFont_isItalic", &bionic_AFont_isItalic);
    reg("AFont_getLocale", &bionic_AFont_getLocale);
    reg("AFont_getCollectionIndex", &bionic_AFont_getCollectionIndex);
    reg("AFont_getAxisCount", &bionic_AFont_getAxisCount);
    reg("AFont_getAxisTag", &bionic_AFont_getAxisTag);
    reg("AFont_getAxisValue", &bionic_AFont_getAxisValue);
    reg("AFontMatcher_create", &bionic_AFontMatcher_create);
    reg("AFontMatcher_destroy", &bionic_AFontMatcher_destroy);
    reg("AFontMatcher_setStyle", &bionic_AFontMatcher_setStyle);
    reg("AFontMatcher_setLocales", &bionic_AFontMatcher_setLocales);
    reg("AFontMatcher_setFamilyVariant", &bionic_AFontMatcher_setFamilyVariant);
    reg("AFontMatcher_match", &bionic_AFontMatcher_match);

    // APermissionManager_* (1)
    reg("APermissionManager_checkPermission", &bionic_APermissionManager_checkPermission);
}

}  // namespace artlet::guest
