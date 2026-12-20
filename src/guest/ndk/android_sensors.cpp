#include "guest/ndk/ndk_apis.hpp"

#include <cerrno>
#include <cstdint>

namespace artlet::guest {

void register_ndk_sensor_symbols(const std::function<void(const char*, void*)>& add) {
    static int manager;
    static const void* empty[] = {nullptr};
    auto reg = [&](const char* name, auto fn) { add(name, reinterpret_cast<void*>(+fn)); };
    reg("ASensorManager_getInstance", [] { return &manager; });
    reg("ASensorManager_getInstanceForPackage", [](const char*) { return &manager; });
    reg("ASensorManager_getSensorList", [](void*, const void*** out) {
        if (!out) return -EINVAL;
        *out = empty;
        return 0;
    });
    reg("ASensorManager_getDynamicSensorList", [](void*, const void*** out) -> intptr_t {
        if (!out) return -EINVAL;
        *out = empty;
        return 0;
    });
    reg("ASensorManager_getDefaultSensor", [](void*, int) -> void* { return nullptr; });
    reg("ASensorManager_getDefaultSensorEx", [](void*, int, bool) -> void* { return nullptr; });
    reg("ASensorManager_createEventQueue", [](void*, void*, int, void*, void*) -> void* {
        return nullptr;
    });
    reg("ASensorManager_destroyEventQueue", [](void*, void*) { return -EINVAL; });
    reg("ASensorManager_createSharedMemoryDirectChannel", [](void*, int, size_t) { return -ENODEV; });
    reg("ASensorManager_createHardwareBufferDirectChannel", [](void*, const void*, size_t) {
        return -ENODEV;
    });
    reg("ASensorManager_destroyDirectChannel", [](void*, int) {});
    reg("ASensorManager_configureDirectReport", [](void*, const void*, int, int) { return -ENODEV; });
    reg("ASensorEventQueue_registerSensor", [](void*, const void*, int32_t, int64_t) {
        return -ENODEV;
    });
    reg("ASensorEventQueue_enableSensor", [](void*, void*) { return -ENODEV; });
    reg("ASensorEventQueue_disableSensor", [](void*, void*) { return -ENODEV; });
    reg("ASensorEventQueue_setEventRate", [](void*, void*, int) { return -ENODEV; });
    reg("ASensorEventQueue_hasEvents", [](void*) { return 0; });
    reg("ASensorEventQueue_getEvents", [](void*, void*, size_t) { return intptr_t(-EINVAL); });
    reg("ASensorEventQueue_requestAdditionalInfoEvents", [](void*, bool) { return -ENODEV; });
    reg("ASensor_getMinDelay", [](void*) { return -EINVAL; });
    reg("ASensor_getType", [](void*) { return -EINVAL; });
    reg("ASensor_getName", [](void*) -> const char* { return nullptr; });
    reg("ASensor_getVendor", [](void*) -> const char* { return nullptr; });
    reg("ASensor_getResolution", [](void*) { return 0.f; });
    reg("ASensor_getFifoMaxEventCount", [](void*) { return 0; });
    reg("ASensor_getFifoReservedEventCount", [](void*) { return 0; });
    reg("ASensor_getStringType", [](void*) -> const char* { return nullptr; });
    reg("ASensor_getReportingMode", [](void*) { return -EINVAL; });
    reg("ASensor_isWakeUpSensor", [](void*) { return false; });
    reg("ASensor_isDirectChannelTypeSupported", [](void*, int) { return false; });
    reg("ASensor_getHighestDirectReportRateLevel", [](void*) { return 0; });
    reg("ASensor_getHandle", [](void*) { return -1; });
}

} // namespace artlet::guest
