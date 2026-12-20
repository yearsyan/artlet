// Copyright 2018 The Android Open Source Project
// SPDX-License-Identifier: Apache-2.0

// Host port of frameworks/base/native/android/surface_control.cpp. The Java
// SurfaceControl JNI and NDK share the same LP64 handles, transaction queue
// and compositor, in place of the device's SurfaceComposerClient and Binder.
#include "guest/ndk/ndk_apis.hpp"
#include "graphics/host_surface_registry.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <jni.h>

namespace artlet::guest {
namespace {
using Id = uint64_t;
using Rect = gfx::ahb::Rect;
using Stats = gfx::TransactionStats;
using Callback = void (*)(void*, const Stats*);
static_assert(sizeof(Id) == sizeof(void*));

auto& registry() { return gfx::HostSurfaceRegistry::instance(); }

Id native_object(JNIEnv* env, jobject obj, const char* name) {
    if (!obj) return 0;
    auto cls = env->FindClass(name);
    if (!cls) return 0;
    auto field = env->IsInstanceOf(obj, cls) ? env->GetFieldID(cls, "mNativeObject", "J") : nullptr;
    env->DeleteLocalRef(cls);
    return field ? Id(env->GetLongField(obj, field)) : 0;
}

void set_transform(Id tx, Id sc, int32_t transform) {
    registry().tx_edit(tx, sc, [=](auto& state) {
        state.transform = transform;
        state.dirty = true;
    });
}

void set_geometry(Id tx, Id sc, const Rect* source, const Rect* destination, int32_t transform) {
    if (!source || !destination) return;
    Rect src = *source;
    // As in AOSP, source coordinates are relative to the buffer, not the
    // destination frame. A negative destination origin is legal.
    src.left = std::max(src.left, 0);
    src.top = std::max(src.top, 0);
    const int64_t width = int64_t(destination->right) - destination->left;
    const int64_t height = int64_t(destination->bottom) - destination->top;
    if (width <= 0 || height <= 0 || width > INT32_MAX || height > INT32_MAX) return;
    registry().tx_edit(tx, sc, [=](auto& state) {
        state.source_crop = src;
        state.transform = transform;
        state.dirty = true;
    });
    registry().tx_set_position(tx, sc, destination->left, destination->top);
    registry().tx_set_destination_frame(tx, sc, int32_t(width), int32_t(height));
}

void set_rate(Id tx, Id sc, float rate, int8_t compatibility, int8_t strategy) {
    if (!std::isfinite(rate) || rate < 0.f) return;
    registry().tx_edit(tx, sc, [=](auto& state) {
        state.frame_rate = rate;
        state.compatibility = compatibility;
        state.change_strategy = strategy;
    });
}

template<size_t N>
void set_hdr(Id tx, Id sc, const void* metadata) {
    std::array<float, N> values{};
    if (metadata) memcpy(values.data(), metadata, sizeof(values));
    registry().tx_edit(tx, sc, [values](auto& state) {
        if constexpr (N == 10) state.mastering = values;
        else state.light = values;
    });
}

void controls(const Stats* stats, Id** out, size_t* count) {
    if (!out || !count) return;
    *count = stats ? stats->surfaces.size() : 0;
    auto* controls = new Id[*count];
    for (size_t i = 0; i < *count; ++i) controls[i] = stats->surfaces[i].id;
    *out = controls;
}

}  // namespace

void register_ndk_surface_control_symbols(const std::function<void(const char*, void*)>& add) {
    auto reg = [&](const char* name, auto fn) { add(name, reinterpret_cast<void*>(+fn)); };
    reg("ASurfaceControl_createFromWindow", [](void* window, const char* name) {
        return registry().create_from_window(window, name);
    });
    reg("ASurfaceControl_create", [](Id parent, const char* name) -> Id {
        if (!parent || !name) return 0;
        return registry().create_surface_control(name, parent, 0, 0, 0);
    });
    reg("ASurfaceControl_acquire", [](Id sc) { registry().copy_surface_control(sc); });
    reg("ASurfaceControl_release", [](Id sc) { registry().release_surface_control(sc); });
    reg("ASurfaceControl_fromJava", [](JNIEnv* env, jobject obj) {
        return registry().copy_surface_control(native_object(env, obj, "android/view/SurfaceControl"));
    });
    reg("ASurfaceTransaction_fromJava", [](JNIEnv* env, jobject obj) {
        // Borrowed: the Java Transaction retains its NativeAllocationRegistry entry.
        return native_object(env, obj, "android/view/SurfaceControl$Transaction");
    });
    reg("ASurfaceTransaction_create", [] { return registry().create_transaction(); });
    reg("ASurfaceTransaction_delete", [](Id tx) { registry().destroy_transaction(tx); });
    reg("ASurfaceTransaction_apply", [](Id tx) { registry().apply_transaction(tx); });
    reg("ASurfaceTransaction_setOnCommit", [](Id tx, void* context, Callback cb) {
        registry().tx_listener(tx, {context, cb, false});
    });
    reg("ASurfaceTransaction_setOnComplete", [](Id tx, void* context, Callback cb) {
        registry().tx_listener(tx, {context, cb, true});
    });
    reg("ASurfaceTransaction_reparent", [](Id tx, Id sc, Id parent) {
        registry().tx_reparent(tx, sc, parent);
    });
    reg("ASurfaceTransaction_setVisibility", [](Id tx, Id sc, int8_t show) {
        registry().tx_set_flags(tx, sc, show ? 0 : 1, 1);
    });
    reg("ASurfaceTransaction_setZOrder", [](Id tx, Id sc, int32_t z) {
        registry().tx_set_layer(tx, sc, z);
    });
    reg("ASurfaceTransaction_setBuffer", [](Id tx, Id sc, gfx::ahb::Buffer* b, int32_t fence) {
        registry().tx_buffer(tx, sc, b, fence);
    });
    reg("ASurfaceTransaction_setGeometry", set_geometry);
    reg("ASurfaceTransaction_setCrop", [](Id tx, Id sc, const Rect* crop) {
        Rect r = crop ? *crop : Rect{};
        registry().tx_set_crop(tx, sc, r.left, r.top, r.right, r.bottom);
    });
    reg("ASurfaceTransaction_setPosition", [](Id tx, Id sc, int32_t x, int32_t y) {
        registry().tx_set_position(tx, sc, x, y);
    });
    reg("ASurfaceTransaction_setBufferTransform", set_transform);
    reg("ASurfaceTransaction_setScale", [](Id tx, Id sc, float x, float y) {
        if (x >= 0 && y >= 0 && std::isfinite(x) && std::isfinite(y))
            registry().tx_set_matrix(tx, sc, x, 0, 0, y);
    });
    reg("ASurfaceTransaction_setBufferTransparency", [](Id tx, Id sc, int8_t mode) {
        registry().tx_set_flags(tx, sc, mode == 2 ? 2 : 0, 2);
    });
    reg("ASurfaceTransaction_setBufferAlpha", [](Id tx, Id sc, float alpha) {
        if (std::isfinite(alpha)) registry().tx_set_alpha(tx, sc, alpha);
    });
    reg("ASurfaceTransaction_setColor", [](Id tx, Id sc, float r, float g, float b,
                                           float a, int32_t space) {
        registry().tx_edit(tx, sc, [=](auto& state) {
            state.has_color = a > 0;
            state.red = r;
            state.green = g;
            state.blue = b;
            state.color_alpha = std::clamp(a, 0.f, 1.f);
            state.color_dataspace = space;
        });
    });
    reg("ASurfaceTransaction_setDamageRegion", [](Id tx, Id sc, const Rect* rects, uint32_t count) {
        std::vector<Rect> region;
        if (rects && count) region.assign(rects, rects + count);
        registry().tx_edit(tx, sc, [region = std::move(region)](auto& s) { s.damage = region; });
    });
    reg("ASurfaceTransaction_setDesiredPresentTime", [](Id tx, int64_t nanos) {
        registry().tx_timing(tx, nanos, false);
    });
    reg("ASurfaceTransaction_setFrameTimeline", [](Id tx, int64_t vsync) {
        registry().tx_timing(tx, vsync, true);
    });
    reg("ASurfaceTransaction_setBufferDataSpace", [](Id tx, Id sc, int32_t space) {
        registry().tx_edit(tx, sc, [=](auto& s) { s.dataspace = space; });
    });
    reg("ASurfaceTransaction_setHdrMetadata_smpte2086", set_hdr<10>);
    reg("ASurfaceTransaction_setHdrMetadata_cta861_3", set_hdr<2>);
    reg("ASurfaceTransaction_setExtendedRangeBrightness", [](Id tx, Id sc, float current, float desired) {
        if (std::isfinite(current) && std::isfinite(desired) && current >= 1 && desired >= 1)
            registry().tx_edit(tx, sc, [=](auto& s) {
                s.brightness = current;
                s.desired_brightness = desired;
            });
    });
    reg("ASurfaceTransaction_setDesiredHdrHeadroom", [](Id tx, Id sc, float headroom) {
        if (std::isfinite(headroom) && (headroom == 0 || headroom >= 1))
            registry().tx_edit(tx, sc, [=](auto& s) { s.headroom = headroom; });
    });
    reg("ASurfaceTransaction_setFrameRateWithChangeStrategy", set_rate);
    reg("ASurfaceTransaction_setFrameRate", [](Id tx, Id sc, float rate, int8_t compatibility) {
        set_rate(tx, sc, rate, compatibility, 0);
    });
    reg("ASurfaceTransaction_clearFrameRate", [](Id tx, Id sc) { set_rate(tx, sc, 0, 0, 0); });
    reg("ASurfaceTransaction_setEnableBackPressure", [](Id tx, Id sc, uint8_t enable) {
        registry().tx_edit(tx, sc, [=](auto& s) { s.back_pressure = enable != 0; });
    });

    reg("ASurfaceTransactionStats_getASurfaceControls", controls);
    reg("ASurfaceTransactionStats_releaseASurfaceControls", [](Id* array) { delete[] array; });
    reg("ASurfaceTransactionStats_getLatchTime", [](const Stats* s) -> int64_t {
        return s ? s->latch_time : -1;
    });
    reg("ASurfaceTransactionStats_getAcquireTime", [](const Stats* s, Id sc) -> int64_t {
        if (s) for (const auto& item : s->surfaces) if (item.id == sc) return item.acquire_time;
        return -1;
    });
    // CPU snapshots have finished reading the old mapping before completion.
    // The host exposes no sync_file for a physical Android display.
    reg("ASurfaceTransactionStats_getPresentFenceFd", [](const Stats*) { return -1; });
    reg("ASurfaceTransactionStats_getPreviousReleaseFenceFd", [](const Stats*, Id) { return -1; });
}

}  // namespace artlet::guest
