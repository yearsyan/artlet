#include "graphics/host_surface_registry.hpp"

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <unistd.h>

namespace gfx = artlet::gfx;
namespace hb = gfx::ahb;
static auto& graph = gfx::HostSurfaceRegistry::instance();

#define CHECK(expr) do { if (!(expr)) { \
    std::fprintf(stderr, "transaction test failed at %d: %s\n", __LINE__, #expr); \
    std::abort(); \
} } while (0)

struct Listener {
    uint64_t layer;
    int steps = 0;
    int64_t latch = 0;
};

static void commit(void* data, const gfx::TransactionStats* stats) {
    auto& test = *static_cast<Listener*>(data);
    CHECK(test.steps++ == 0);
    CHECK(stats->surfaces.size() == 1 && stats->surfaces.front().id == test.layer);
    test.latch = stats->latch_time;
    CHECK(stats->surfaces.front().acquire_time > 0);
    CHECK(stats->surfaces.front().acquire_time <= test.latch);
    // Reenter the registry while the outer submission is still draining.
    auto tx = graph.create_transaction();
    graph.tx_set_position(tx, test.layer, 11, 13);
    graph.apply_transaction(tx);
    graph.destroy_transaction(tx);
}

static void complete(void* data, const gfx::TransactionStats* stats) {
    auto& test = *static_cast<Listener*>(data);
    CHECK(test.steps++ == 1 && stats->latch_time == test.latch);
    CHECK(graph.copy_surface_control(test.layer) == test.layer);
    graph.release_surface_control(test.layer);
}

static hb::Buffer* buffer(uint32_t color) {
    hb::Desc desc{2, 2, 1, 1, 0x830, 0, 0, 0};
    hb::Buffer* b = nullptr;
    CHECK(!hb::allocate(&desc, &b));
    void* ptr;
    CHECK(!hb::lock(b, 0x30, -1, nullptr, &ptr));
    for (int i = 0; i < 4; ++i) static_cast<uint32_t*>(ptr)[i] = color;
    CHECK(!hb::unlock(b, nullptr));
    return b;
}

int main() {
    graph.set_scene_invalidation_hook([](uint64_t, uint64_t, void*) {}, nullptr);
    auto root = graph.create_surface_control("root", 0, 0, 0, 0);
    auto layer = graph.create_surface_control("buffer", root, 0, 0, 0);
    auto tx = graph.create_transaction();
    auto edit = graph.create_transaction();
    auto* red = buffer(0xff0000ff);
    auto* blue = buffer(0xffff0000);
    Listener listener{layer};
    int fence[2], old[2];
    CHECK(!pipe(fence) && !pipe(old));
    graph.tx_buffer(tx, layer, blue, old[0]);
    graph.tx_buffer(edit, layer, red, fence[0]);
    graph.tx_edit(edit, layer, [](auto& s) { s.back_pressure = true; });
    graph.tx_listener(edit, {&listener, commit, false});
    graph.tx_listener(edit, {&listener, complete, true});
    graph.merge_transaction(tx, edit);
    CHECK(fcntl(old[0], F_GETFD) < 0 && errno == EBADF);
    close(old[1]);
    graph.apply_transaction(tx);
    graph.apply_transaction(edit);
    CHECK(listener.steps == 0 && graph.snapshot_composited_layers(root).empty());

    // An unsignalled acquire fence must not block a different window.
    auto other = graph.create_surface_control("other", root, 0, 0, 0);
    graph.tx_buffer(edit, other, blue, -1);
    graph.apply_transaction(edit);
    CHECK(graph.snapshot_composited_layers(root).size() == 1);
    graph.release_surface_control(other);
    CHECK(write(fence[1], "!", 1) == 1);
    close(fence[1]);
    auto serial = graph.begin_frame();
    CHECK(listener.steps == 1);
    CHECK(fcntl(fence[0], F_GETFD) < 0 && errno == EBADF);
    auto layers = graph.snapshot_composited_layers(root);
    CHECK(layers.size() == 1 && layers[0].x == 11 && layers[0].y == 13);
    CHECK(layers[0].frame && layers[0].frame->rgba[0] == 255);

    graph.tx_buffer(tx, layer, blue, -1);
    graph.apply_transaction(tx);
    hb::release(red);
    hb::release(blue);
    CHECK(graph.snapshot_composited_layers(root)[0].frame->rgba[0] == 255);
    graph.frame_committed(serial);
    CHECK(listener.steps == 2);
    graph.frame_committed(graph.begin_frame());
    CHECK(graph.snapshot_composited_layers(root)[0].frame->rgba[2] == 255);
    CHECK(listener.steps == 2);

    // Parent clip is in parent space. A scaled child's own clip must be
    // intersected with it before translation into the host canvas.
    auto parent = graph.create_surface_control("container", root, 0, 0, 0);
    graph.tx_reparent(tx, layer, parent);
    graph.tx_set_matrix(tx, layer, 4, 0, 0, 3);
    graph.tx_set_crop(tx, layer, 1, 0, 2, 2);
    graph.tx_set_crop(tx, parent, 10, 14, 18, 20);
    graph.tx_set_position(tx, parent, 5, 6);
    graph.tx_set_matrix(tx, parent, 2, 0, 0, 2);
    graph.apply_transaction(tx);
    layers = graph.snapshot_composited_layers(root);
    CHECK(layers.size() == 1 && layers[0].has_crop);
    CHECK(layers[0].x == 27 && layers[0].y == 32);
    CHECK(layers[0].crop_l == 8 && layers[0].crop_r == 14);
    CHECK(layers[0].crop_t == 2 && layers[0].crop_b == 12);
    graph.tx_set_crop(tx, parent, 0, 0, 8, 8);
    graph.apply_transaction(tx);
    CHECK(graph.snapshot_composited_layers(root).empty());
    graph.release_surface_control(parent);
    graph.tx_reparent(tx, layer, 0);
    graph.release_surface_control(layer);
    CHECK(graph.stats().live_surface_controls == 2);
    graph.apply_transaction(tx);
    CHECK(graph.snapshot_composited_layers(root).empty());
    graph.destroy_transaction(tx);
    graph.destroy_transaction(edit);
    graph.release_surface_control(root);
    CHECK(graph.stats().live_surface_controls == 0 && graph.stats().live_transactions == 0);
}
