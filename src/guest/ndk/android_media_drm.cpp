#include "guest/ndk/ndk_apis.hpp"

#include <atomic>

namespace artlet::guest {
namespace {

// Match android.media.MediaDrm and MediaCrypto on a host without DRM plugins.
// AOSP NdkMediaDrm still returns an opaque wrapper when plugin creation fails.
// No resources or device identifiers are associated with these handles.
constexpr int32_t invalid_object = -10003; // AMEDIA_ERROR_INVALID_OBJECT

bool crypto_supported(const uint8_t*) {
    return false;
}

bool drm_supported(const uint8_t*, const char*) {
    return false;
}

uintptr_t create_drm(const uint8_t* uuid) {
    static std::atomic<uintptr_t> next{1};
    return uuid ? next.fetch_add(1, std::memory_order_relaxed) : 0;
}

void release_drm(uintptr_t) {}

int32_t get_property(uintptr_t, const char*, void*) {
    // NdkMediaDrm checks for a plugin before touching either output buffer.
    return invalid_object;
}

} // namespace

void register_ndk_media_drm_symbols(const std::function<void(const char*, void*)>& add) {
    add("AMediaCrypto_isCryptoSchemeSupported", reinterpret_cast<void*>(&crypto_supported));
    add("AMediaDrm_isCryptoSchemeSupported", reinterpret_cast<void*>(&drm_supported));
    add("AMediaDrm_createByUUID", reinterpret_cast<void*>(&create_drm));
    add("AMediaDrm_release", reinterpret_cast<void*>(&release_drm));
    add("AMediaDrm_getPropertyString", reinterpret_cast<void*>(&get_property));
    add("AMediaDrm_getPropertyByteArray", reinterpret_cast<void*>(&get_property));
}

} // namespace artlet::guest
