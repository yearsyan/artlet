#pragma once

#include <cstdint>
#include <memory>

struct ANativeWindow;
class GrDirectContext;
class SkSurface;

namespace android::uirenderer::artlet {

// texture and ready are borrowed for this call. The consumer retains both and
// increments the texture's IOSurface use count until all readers have finished.
using MetalFrameCallback = void (*)(void* texture, void* ready, uint64_t number, void* userdata);
bool wantsMetalFrame(ANativeWindow* window);
bool publishMetalFrame(ANativeWindow* window, int width, int height, void* texture, void* ready);

class MetalTarget {
public:
    MetalTarget();
    ~MetalTarget();
    bool publish(ANativeWindow* window, GrDirectContext* context, SkSurface* source);
    void reset();
private:
    struct Impl;
    std::unique_ptr<Impl> mImpl;
};

// Keep Objective-C headers out of the AOSP translation units.
void* createMetalTexture(int width, int height);
bool metalTextureBusy(void* texture);
void releaseMetalObject(void* object);
}  // namespace android::uirenderer::artlet
