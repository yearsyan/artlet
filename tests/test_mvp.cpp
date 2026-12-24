#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <future>
#include <iostream>
#include <poll.h>
#include <string>
#include <sys/mman.h>
#include <thread>
#include <unistd.h>
#if defined(__linux__)
#include <sys/eventfd.h>
#endif
#include <vector>

#include "agent/control_server.hpp"
#include "agent/json.hpp"
#include "cli/cli_config.hpp"
#include "fake_backend.hpp"
#include "graphics/frame_telemetry.hpp"
#include "graphics/framebuffer.hpp"
#include "graphics/swap_timeline.hpp"
#include "graphics/host_vsync.hpp"
#include "graphics/host_egl.hpp"
#include "graphics/graphics_policy.hpp"
#include "graphics/resize_transition.hpp"
#include "guest/ndk/vulkan_dispatch.hpp"
#include "platform/app_paths.hpp"
#include "platform/pal.hpp"

#define ARTLET_CHECK(cond)                                                              \
    do {                                                                                  \
        if (!(cond)) {                                                                    \
            std::cerr << "CHECK FAILED at " << __FILE__ << ":" << __LINE__ << ": " #cond \
                      << "\n";                                                            \
            std::exit(1);                                                                 \
        }                                                                                 \
    } while (0)

namespace {

void test_vulkan_capabilities() {
    using namespace artlet;
    // Supply host properties without initializing a driver on the test machine.
    struct Device {
        VkPhysicalDeviceType type;
        VkPhysicalDeviceFeatures features{};
        VkQueueFlags queues = VK_QUEUE_GRAPHICS_BIT;
        uint32_t version = VK_API_VERSION_1_1;
    };
    static std::vector<Device> devices;
    guest::vk::Driver vk;
    vk.vkEnumeratePhysicalDevices = [](VkInstance, uint32_t* count, VkPhysicalDevice* out) {
        if (out) {
            for (size_t i = 0; i < devices.size(); ++i)
                out[i] = reinterpret_cast<VkPhysicalDevice>(&devices[i]);
        }
        *count = static_cast<uint32_t>(devices.size());
        return VK_SUCCESS;
    };
    vk.vkGetPhysicalDeviceQueueFamilyProperties =
        [](VkPhysicalDevice gpu, uint32_t* count, VkQueueFamilyProperties* out) {
            *count = 1;
            if (out) {
                out->queueCount = 1;
                out->queueFlags = reinterpret_cast<Device*>(gpu)->queues;
            }
        };
    vk.vkGetPhysicalDeviceProperties = [](VkPhysicalDevice gpu, VkPhysicalDeviceProperties* out) {
        out->deviceType = reinterpret_cast<Device*>(gpu)->type;
        out->apiVersion = reinterpret_cast<Device*>(gpu)->version;
    };
    vk.vkGetPhysicalDeviceFeatures = [](VkPhysicalDevice gpu, VkPhysicalDeviceFeatures* out) {
        *out = reinterpret_cast<Device*>(gpu)->features;
    };
    const auto inspect = [&] { return guest::vk::inspect_devices(vk, VK_NULL_HANDLE); };
    ARTLET_CHECK(!inspect().api_version);
    devices.push_back({VK_PHYSICAL_DEVICE_TYPE_CPU});
    auto& f = devices.front().features;
    f.textureCompressionETC2 = f.fullDrawIndexUint32 = f.imageCubeArray = f.independentBlend =
        f.geometryShader = f.tessellationShader = f.sampleRateShading = f.textureCompressionASTC_LDR =
        f.fragmentStoresAndAtomics = f.shaderImageGatherExtended =
        f.shaderUniformBufferArrayDynamicIndexing = f.shaderSampledImageArrayDynamicIndexing = VK_TRUE;
    auto caps = inspect();
    ARTLET_CHECK(caps.api_version == VK_API_VERSION_1_0 && caps.hardware_level == -1);
    ARTLET_CHECK(std::string_view(caps.reason) == "software_device");
    devices.push_back({VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU, f, VK_QUEUE_COMPUTE_BIT});
    ARTLET_CHECK(inspect().hardware_level == -1);
    devices[1].queues = VK_QUEUE_GRAPHICS_BIT;
    devices[1].features.textureCompressionETC2 = VK_FALSE;
    ARTLET_CHECK(std::string_view(inspect().reason) == "missing_etc2");
    devices.push_back({VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU});
    devices[2].features.textureCompressionETC2 = VK_TRUE;
    ARTLET_CHECK(inspect().hardware_level == 0);  // No union of features across devices.
    devices[1].features.textureCompressionETC2 = VK_TRUE;
    caps = inspect();
    ARTLET_CHECK(caps.hardware_level == 1 && caps.api_version == VK_API_VERSION_1_0);
    ARTLET_CHECK(std::string_view(caps.type) == "discrete");
    vk.api_version = VK_API_VERSION_1_1;
    ARTLET_CHECK(inspect().api_version == VK_API_VERSION_1_1);
    devices[1].version = VK_API_VERSION_1_0;
    ARTLET_CHECK(inspect().api_version == VK_API_VERSION_1_0);
    ARTLET_CHECK(!gfx::probed_vulkan_capabilities());
}

void test_graphics_policy() {
    using namespace artlet::gfx;
    GraphicsPolicy p;
    const auto gles = BufferProducer::Gles;
    ARTLET_CHECK(!p.layer_fallback(true, true, gles));
    ARTLET_CHECK(std::string_view(p.layer_fallback(false, true, gles)) == "cpu_renderer");
    ARTLET_CHECK(std::string_view(p.layer_fallback(true, false, gles)) == "pack_missing_buffer_draw");
    p.gles_sharing = false;
    ARTLET_CHECK(std::string_view(p.layer_fallback(true, true, gles)) == "sharing_disabled");
    ARTLET_CHECK(!p.layer_fallback(true, true, BufferProducer::Vulkan));
    p.gles_sharing = true;
    auto mesa = p.workarounds("D3D12 (GPU)", "OpenGL ES 3.1 Mesa 23.2.1", "");
    ARTLET_CHECK(mesa.filter_shadow_lod && mesa.readback_on_shadow);
    ARTLET_CHECK(!p.workarounds("D3D12 (GPU)", "Mesa 24.0.0", "").readback_on_shadow);
    ARTLET_CHECK(!p.workarounds("Intel", "Mesa 23.2.1", "").filter_shadow_lod);
    p.force_gles_sharing = true;
    ARTLET_CHECK(!p.workarounds("D3D12 (GPU)", "Mesa 23.2.1", "").readback_on_shadow);
    ARTLET_CHECK(!p.use_angle_vulkan(0x30000) && p.use_angle_vulkan(0x30001));
    auto metal = p.workarounds("ANGLE Metal", "", "GL_OES_EGL_image_external_essl3");
    ARTLET_CHECK(metal.finish_offscreen_pass && metal.emulate_external_texture);
    auto vk = p.workarounds("ANGLE Vulkan", "", "GL_A GL_OES_EGL_image_external GL_B");
    ARTLET_CHECK(!vk.finish_offscreen_pass && !vk.emulate_external_texture);
}

void test_shared_frame_lifetime() {
    uint8_t pixels[] = {3, 2, 1, 255, 40, 50, 60, 255};
    ARTLET_CHECK(artlet::gfx::normalize_opaque_pixels(pixels, 2, true));
    ARTLET_CHECK(pixels[0] == 1 && pixels[2] == 3 && pixels[4] == 60 && pixels[6] == 40);
    ARTLET_CHECK(artlet::gfx::normalize_opaque_pixels(pixels, 2, false));
    ARTLET_CHECK(pixels[0] == 1 && pixels[2] == 3);
    pixels[7] = 127;
    ARTLET_CHECK(!artlet::gfx::normalize_opaque_pixels(pixels, 2, false));

    artlet::gfx::SharedFrame reader;
    {
        artlet::gfx::PixelPool pool;
        auto first = pool.acquire(256);
        first->front() = 37;
        reader.rgba = std::move(first);
        auto next = pool.acquire(256);
        ARTLET_CHECK(next->data() != reader.pixels());
        next->front() = 99;
        auto* released = next->data();
        next.reset();
        auto recycled = pool.acquire(256);
        ARTLET_CHECK(recycled->data() == released);
        ARTLET_CHECK(reader.pixels()[0] == 37);
    }
    ARTLET_CHECK(reader.pixels()[0] == 37);
    reader = {};
    ARTLET_CHECK(!reader && reader.pixels() == nullptr);
    std::cout << "[PASS] test_shared_frame_lifetime\n";
}

void test_pal_and_clock() {
    size_t ps = artlet::pal::page_size();
    ARTLET_CHECK(ps >= 4096u && (ps & (ps - 1u)) == 0u);

    artlet::pal::RuntimeClock clk(ARTLET_CLOCK_CONTROLLED);
    ARTLET_CHECK(clk.monotonic_ns() == 0);
    clk.advance_ns(16'666'666LL);
    ARTLET_CHECK(clk.monotonic_ns() == 16'666'666LL);
    ARTLET_CHECK(clk.uptime_ms() == 16);

    std::string err;
    auto shm = artlet::pal::SharedMemory::create("artlet-unit", 4096, &err);
    ARTLET_CHECK(shm.valid());
    shm.data()[0] = 0xAB;
    ARTLET_CHECK(shm.data()[0] == 0xAB);
    std::cout << "[PASS] test_pal_and_clock (page_size=" << ps << ")\n";
}

void test_json_roundtrip() {
    std::string raw =
        R"({"jsonrpc":"2.0","id":7,"method":"tap","params":{"x":120,"y":340,"ok":true,"arr":[1,2,"hi"]}})";
    artlet::json::Value v;
    std::string err;
    ARTLET_CHECK(artlet::json::parse(raw, v, &err));
    ARTLET_CHECK(v.get("id").as_int() == 7);
    ARTLET_CHECK(v.get("method").as_string() == "tap");
    ARTLET_CHECK(v.get("params").get("x").as_int() == 120);
    ARTLET_CHECK(v.get("params").get("ok").as_bool() == true);
    ARTLET_CHECK(v.get("params").get("arr").as_array().size() == 3u);
    std::cout << "[PASS] test_json_roundtrip\n";
}

void test_control_socket_shm_and_png() {
    auto tmp_dir = std::filesystem::temp_directory_path() /
                   ("artlet-test-" + std::to_string(::getpid()));
    std::string err;
    ARTLET_CHECK(artlet::pal::ensure_directory(tmp_dir, &err));

    artlet::tests::FakeBackend backend;
    artlet_runtime_config_t cfg{};
    cfg.api_version = ARTLET_RUNTIME_API_VERSION;
    cfg.display_width = 360;
    cfg.display_height = 640;
    cfg.display_dpi = 320;
    cfg.logical_uid = 10042;
    cfg.headless = 1;
    ARTLET_CHECK(backend.start(cfg, &err) == ARTLET_OK);

    auto sock = tmp_dir / "artlet.sock";
    artlet::agent::ControlServer server(sock, backend);
    ARTLET_CHECK(server.start(&err));

    auto capture_snapshot = [&](std::vector<uint8_t>& out_pixels, std::string& out_count_text) -> uint64_t {
        artlet::agent::RpcResponse resp;
        artlet::json::Value::Object params;
        params["includeImage"] = true;
        ARTLET_CHECK(artlet::agent::send_rpc(
            sock, "snapshot", artlet::json::Value(std::move(params)), &resp, &err));
        ARTLET_CHECK(resp.attached_fd >= 0);

        const auto& res = resp.payload.get("result");
        const auto& img = res.get("image");
        size_t bytes = static_cast<size_t>(img.get("byteSize").as_int());
        auto shm = artlet::pal::SharedMemory::from_fd(resp.attached_fd, bytes, true, &err);
        ARTLET_CHECK(shm.valid());
        out_pixels.assign(shm.data(), shm.data() + bytes);

        for (const auto& node : res.get("tree").as_array()) {
            if (node.get("testTag").as_string() == "count") {
                out_count_text = node.get("text").as_string();
            }
        }
        return static_cast<uint64_t>(res.get("frameId").as_int());
    };

    std::vector<uint8_t> frame1, frame2;
    std::string count1, count2;
    uint64_t fid1 = capture_snapshot(frame1, count1);
    ARTLET_CHECK(count1 == "COUNT: 0");

    // Tap the increment button via semantic tag over RPC.
    {
        artlet::agent::RpcResponse resp;
        artlet::json::Value::Object params;
        params["tag"] = "increment";
        ARTLET_CHECK(artlet::agent::send_rpc(
            sock, "tap", artlet::json::Value(std::move(params)), &resp, &err));
        ARTLET_CHECK(resp.payload.get("result").get("inputSequence").as_int() == 1);
    }

    // Verify key & text RPCs advance inputSequence cleanly.
    {
        artlet::agent::RpcResponse resp;
        artlet::json::Value::Object params;
        params["keycode"] = 66;
        ARTLET_CHECK(artlet::agent::send_rpc(
            sock, "key", artlet::json::Value(std::move(params)), &resp, &err));
        ARTLET_CHECK(resp.payload.get("result").get("inputSequence").as_int() == 2);
    }
    {
        artlet::agent::RpcResponse resp;
        artlet::json::Value::Object params;
        params["text"] = "hello";
        ARTLET_CHECK(artlet::agent::send_rpc(
            sock, "text", artlet::json::Value(std::move(params)), &resp, &err));
        ARTLET_CHECK(resp.payload.get("result").get("inputSequence").as_int() == 3);
    }

    // Verify wait_idle RPC.
    {
        artlet::agent::RpcResponse resp;
        artlet::json::Value::Object params;
        params["mode"] = "ui";
        ARTLET_CHECK(artlet::agent::send_rpc(
            sock, "wait_idle", artlet::json::Value(std::move(params)), &resp, &err));
        ARTLET_CHECK(resp.payload.get("result").get("idle").as_bool() == true);
    }

    uint64_t fid2 = capture_snapshot(frame2, count2);
    ARTLET_CHECK(fid2 > fid1);
    ARTLET_CHECK(count2 == "COUNT: 1");
    ARTLET_CHECK(frame1 != frame2);

    // Write PNG and verify standard PNG magic header.
    auto png_path = tmp_dir / "snapshot.png";
    ARTLET_CHECK(artlet::gfx::write_png_rgba(png_path, 360, 640, 360 * 4u, frame2.data(), &err));
    std::ifstream ifs(png_path, std::ios::binary);
    uint8_t sig[8] = {};
    ifs.read(reinterpret_cast<char*>(sig), 8);
    static constexpr uint8_t kExpectedSig[8] = {137, 80, 78, 71, 13, 10, 26, 10};
    ARTLET_CHECK(std::memcmp(sig, kExpectedSig, 8) == 0);

    server.stop();
    backend.stop();
    std::filesystem::remove_all(tmp_dir);
    std::cout << "[PASS] test_control_socket_shm_and_png (frame " << fid1 << " -> " << fid2 << ")\n";
}

void test_snapshot_immutability_and_gesture_rpcs() {
    auto tmp_dir = std::filesystem::temp_directory_path() /
                   ("artlet-test-stagea-" + std::to_string(::getpid()));
    std::string err;
    ARTLET_CHECK(artlet::pal::ensure_directory(tmp_dir, &err));

    artlet::tests::FakeBackend backend;
    artlet_runtime_config_t cfg{};
    cfg.api_version = ARTLET_RUNTIME_API_VERSION;
    cfg.display_width = 360;
    cfg.display_height = 640;
    cfg.display_dpi = 320;
    cfg.logical_uid = 10043;
    cfg.headless = 1;
    ARTLET_CHECK(backend.start(cfg, &err) == ARTLET_OK);

    auto sock = tmp_dir / "artlet.sock";
    artlet::agent::ControlServer server(sock, backend);
    ARTLET_CHECK(server.start(&err));

    // 1. Verify `tree` RPC omits shared-memory FD.
    {
        artlet::agent::RpcResponse tree_resp;
        ARTLET_CHECK(artlet::agent::send_rpc(
            sock, "tree", artlet::json::Value(artlet::json::Value::Object{}), &tree_resp, &err));
        ARTLET_CHECK(tree_resp.attached_fd < 0);
        ARTLET_CHECK(!tree_resp.payload.get("result").has("image"));
    }

    // 2. Capture baseline pixels (COUNT: 0) immediately.
    std::vector<uint8_t> baseline_pixels;
    size_t frame_bytes = 0;
    {
        artlet::agent::RpcResponse resp;
        artlet::json::Value::Object params;
        params["includeImage"] = true;
        ARTLET_CHECK(artlet::agent::send_rpc(
            sock, "snapshot", artlet::json::Value(std::move(params)), &resp, &err));
        ARTLET_CHECK(resp.attached_fd >= 0);
        frame_bytes = static_cast<size_t>(
            resp.payload.get("result").get("image").get("byteSize").as_int());
        auto shm = artlet::pal::SharedMemory::from_fd(resp.attached_fd, frame_bytes, true, &err);
        ARTLET_CHECK(shm.valid());
        baseline_pixels.assign(shm.data(), shm.data() + frame_bytes);
    }

    // 3. Request snapshot #1 and deliberately HOLD its FD unread while mutating the live frame.
    artlet::agent::RpcResponse delayed_resp;
    {
        artlet::json::Value::Object params;
        params["includeImage"] = true;
        ARTLET_CHECK(artlet::agent::send_rpc(
            sock, "snapshot", artlet::json::Value(std::move(params)), &delayed_resp, &err));
        ARTLET_CHECK(delayed_resp.attached_fd >= 0);
    }

    // Mutate live framebuffer via tap (COUNT: 0 -> COUNT: 1).
    {
        artlet::agent::RpcResponse tap_resp;
        artlet::json::Value::Object params;
        params["tag"] = "increment";
        ARTLET_CHECK(artlet::agent::send_rpc(
            sock, "tap", artlet::json::Value(std::move(params)), &tap_resp, &err));
        ARTLET_CHECK(!tap_resp.payload.has("error"));
    }

    // Capture snapshot #2 (COUNT: 1).
    std::vector<uint8_t> after_pixels;
    {
        artlet::agent::RpcResponse resp2;
        artlet::json::Value::Object params;
        params["includeImage"] = true;
        ARTLET_CHECK(artlet::agent::send_rpc(
            sock, "snapshot", artlet::json::Value(std::move(params)), &resp2, &err));
        ARTLET_CHECK(resp2.attached_fd >= 0);
        auto shm2 = artlet::pal::SharedMemory::from_fd(resp2.attached_fd, frame_bytes, true, &err);
        ARTLET_CHECK(shm2.valid());
        after_pixels.assign(shm2.data(), shm2.data() + frame_bytes);
    }

    // 4. Now inspect the delayed snapshot #1 FD:
    ARTLET_CHECK((::fcntl(delayed_resp.attached_fd, F_GETFD) & FD_CLOEXEC) != 0);
    ARTLET_CHECK((::fcntl(delayed_resp.attached_fd, F_GETFL) & O_ACCMODE) == O_RDONLY);
#if defined(__linux__)
    //    (a) Verify Linux kernel memfd seals are locked (SHRINK | GROW | WRITE | SEAL).
    const int expected_seals = F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_WRITE | F_SEAL_SEAL;
    int actual_seals = ::fcntl(delayed_resp.attached_fd, F_GET_SEALS);
    ARTLET_CHECK((actual_seals & expected_seals) == expected_seals);

#endif
    // A received snapshot must not permit writable shared mappings on either platform.
    void* rw_attempt = ::mmap(nullptr, frame_bytes, PROT_READ | PROT_WRITE, MAP_SHARED,
                              delayed_resp.attached_fd, 0);
    ARTLET_CHECK(rw_attempt == MAP_FAILED);

    //    (c) Delayed read must still see COUNT: 0 pixels (identical to baseline, different from after).
    {
        auto delayed_shm = artlet::pal::SharedMemory::from_fd(
            delayed_resp.attached_fd, frame_bytes, true, &err);
        ARTLET_CHECK(delayed_shm.valid());
        std::vector<uint8_t> delayed_pixels(delayed_shm.data(), delayed_shm.data() + frame_bytes);
        ARTLET_CHECK(delayed_pixels == baseline_pixels);
        ARTLET_CHECK(delayed_pixels != after_pixels);
    }

    // 5. Verify continuous touch, swipe, long_press, and scroll RPCs.
    {
        // Touch down + move + up over increment button (center around x=180, y=520).
        artlet::agent::RpcResponse r;
        {
            artlet::json::Value::Object p;
            p["action"] = "down";
            p["x"] = 180;
            p["y"] = 520;
            ARTLET_CHECK(artlet::agent::send_rpc(sock, "touch", artlet::json::Value(std::move(p)), &r, &err));
            ARTLET_CHECK(!r.payload.has("error"));
        }
        {
            artlet::json::Value::Object p;
            p["action"] = "move";
            p["x"] = 182;
            p["y"] = 522;
            ARTLET_CHECK(artlet::agent::send_rpc(sock, "touch", artlet::json::Value(std::move(p)), &r, &err));
            ARTLET_CHECK(!r.payload.has("error"));
        }
        {
            artlet::json::Value::Object p;
            p["action"] = "up";
            p["x"] = 182;
            p["y"] = 522;
            ARTLET_CHECK(artlet::agent::send_rpc(sock, "touch", artlet::json::Value(std::move(p)), &r, &err));
            ARTLET_CHECK(!r.payload.has("error"));
        }
        // Touch cancel
        {
            artlet::json::Value::Object p;
            p["action"] = "cancel";
            ARTLET_CHECK(artlet::agent::send_rpc(sock, "touch", artlet::json::Value(std::move(p)), &r, &err));
            ARTLET_CHECK(!r.payload.has("error"));
        }
        // Long-press on increment adds +10 (COUNT: 2 -> COUNT: 12)
        {
            artlet::json::Value::Object p;
            p["tag"] = "increment";
            p["durationMs"] = 700;
            ARTLET_CHECK(artlet::agent::send_rpc(sock, "long_press", artlet::json::Value(std::move(p)), &r, &err));
            ARTLET_CHECK(!r.payload.has("error"));
        }
        // Swipe & Scroll
        {
            artlet::json::Value::Object p;
            p["x1"] = 180;
            p["y1"] = 500;
            p["x2"] = 180;
            p["y2"] = 200;
            p["durationMs"] = 250;
            ARTLET_CHECK(artlet::agent::send_rpc(sock, "swipe", artlet::json::Value(std::move(p)), &r, &err));
            ARTLET_CHECK(!r.payload.has("error"));
        }
        {
            artlet::json::Value::Object p;
            p["direction"] = "down";
            ARTLET_CHECK(artlet::agent::send_rpc(sock, "scroll", artlet::json::Value(std::move(p)), &r, &err));
            ARTLET_CHECK(!r.payload.has("error"));
        }
        // Invalid scroll direction returns JSON-RPC error
        {
            artlet::json::Value::Object p;
            p["direction"] = "diagonal";
            ARTLET_CHECK(artlet::agent::send_rpc(sock, "scroll", artlet::json::Value(std::move(p)), &r, &err));
            ARTLET_CHECK(r.payload.has("error"));
        }
        // Confirm COUNT: 12 in tree
        ARTLET_CHECK(artlet::agent::send_rpc(
            sock, "tree", artlet::json::Value(artlet::json::Value::Object{}), &r, &err));
        std::string count_txt;
        for (const auto& node : r.payload.get("result").get("tree").as_array()) {
            if (node.get("testTag").as_string() == "count") {
                count_txt = node.get("text").as_string();
            }
        }
        ARTLET_CHECK(count_txt == "COUNT: 12");

        // Validate before narrowing to int32_t or mutating network state.
        using artlet::json::Value;
        for (auto bad : {Value("not-a-number"), Value(1.5), Value(-1), Value(30001), Value(int64_t{4294967296})}) {
            Value::Object p;
            p["online"] = false;
            p["latencyMs"] = bad;
            ARTLET_CHECK(artlet::agent::send_rpc(sock, "network", Value(std::move(p)), &r, &err));
            ARTLET_CHECK(r.payload.get("error").get("code").as_int() == -32602);
        }
        {
            Value::Object p;
            p["online"] = "false";
            ARTLET_CHECK(artlet::agent::send_rpc(sock, "network", Value(std::move(p)), &r, &err));
            ARTLET_CHECK(r.payload.get("error").get("code").as_int() == -32602);
            ARTLET_CHECK(artlet::agent::send_rpc(sock, "network", Value::Object{}, &r, &err));
            ARTLET_CHECK(r.payload.get("result").get("online").as_bool());
            ARTLET_CHECK(r.payload.get("result").get("latencyMs").as_int() == 0);
        }

        // Verify network control RPC (offline / latency / online / status)
        {
            artlet::json::Value::Object p;
            p["online"] = false;
            ARTLET_CHECK(artlet::agent::send_rpc(sock, "network", artlet::json::Value(std::move(p)), &r, &err));
            ARTLET_CHECK(!r.payload.has("error"));
            ARTLET_CHECK(!r.payload.get("result").get("online").as_bool(true));
            ARTLET_CHECK(r.payload.get("result").get("transport").as_string() == "none");
        }
        {
            artlet::json::Value::Object p;
            p["latencyMs"] = 250;
            ARTLET_CHECK(artlet::agent::send_rpc(sock, "network", artlet::json::Value(std::move(p)), &r, &err));
            ARTLET_CHECK(!r.payload.has("error"));
            ARTLET_CHECK(r.payload.get("result").get("latencyMs").as_int() == 250);
        }
        {
            artlet::json::Value::Object p;
            p["online"] = true;
            ARTLET_CHECK(artlet::agent::send_rpc(sock, "network", artlet::json::Value(std::move(p)), &r, &err));
            ARTLET_CHECK(!r.payload.has("error"));
            ARTLET_CHECK(r.payload.get("result").get("online").as_bool(false));
            ARTLET_CHECK(r.payload.get("result").get("latencyMs").as_int() == 250);
            ARTLET_CHECK(r.payload.get("result").get("transport").as_string() == "wifi");
        }
    }

    server.stop();
    backend.stop();
    std::filesystem::remove_all(tmp_dir);
    std::cout << "[PASS] test_snapshot_immutability_and_gesture_rpcs\n";
}

void test_frame_telemetry() {
    auto& tel = artlet::gfx::FrameTelemetry::instance();
    tel.set_enabled(false);
    tel.reset();

    // Recording while disabled must be a no-op.
    artlet::gfx::VsyncSample v_off;
    v_off.vsync_id = 1;
    v_off.scheduled_ns = 100'000'000LL;
    v_off.dispatch_ns = 101'000'000LL;
    tel.record_vsync(v_off);
    auto st_off = tel.build_stats_json(false);
    ARTLET_CHECK(!st_off.get("enabled").as_bool(true));
    ARTLET_CHECK(st_off.get("vsync").get("total").as_int() == 0);

    // Enable and verify VSync, Frame, SDL, Input correlation and drift math.
    tel.set_enabled(true);
    const uint64_t gen1 = tel.reset();
    tel.set_display_config(artlet::gfx::VsyncSourceTag::Software, 60.0, 16'666'667LL, 0);

    const int64_t t0 = 1'000'000'000LL;
    tel.record_input_received(7, artlet::gfx::InputSourceTag::ControlRpc,
                              artlet::gfx::InputKindTag::Tap, t0 + 1'000'000LL);
    tel.record_input_dispatched(7, t0 + 3'000'000LL);

    for (int i = 0; i < 10; ++i) {
        const int64_t sched = t0 + static_cast<int64_t>(i) * 16'666'667LL;
        const int64_t disp = sched + 500'000LL;  // +0.5 ms dispatch deviation
        artlet::gfx::VsyncSample vs;
        vs.generation = 1;
        vs.slot = i + 1;
        vs.vsync_id = static_cast<uint64_t>(i + 1);
        vs.request_ns = i == 2 ? sched + 50'000LL : sched - 10'000'000LL;
        vs.scheduled_ns = sched;
        vs.wake_ns = sched + 100'000LL;
        vs.dispatch_ns = disp;
        vs.missed_slots = (i == 5) ? 1 : 0;
        vs.receiver_count = 1;
        vs.source_kind = static_cast<uint32_t>(artlet::gfx::VsyncSourceTag::Software);
        tel.record_vsync(vs);

        artlet::gfx::PendingFrameTiming pt;
        pt.valid = true;
        pt.cause = static_cast<uint32_t>(artlet::gfx::FrameCause::RealtimeVsync);
        pt.vsync_id = static_cast<uint64_t>(i + 1);
        pt.intended_vsync_ns = sched;
        pt.traversal_start_ns = disp + 200'000LL;
        pt.draw_start_ns = disp + 1'200'000LL;
        pt.tree_dump_ns = 300'000LL;
        tel.set_pending_frame_timing(pt);

        const int64_t commit_enter = disp + 4'200'000LL;
        const int64_t commit_done = disp + 5'000'000LL;
        tel.record_frame_commit(
            static_cast<uint64_t>(i + 1),
            1,
            (i >= 1) ? 7u : 0u,
            static_cast<uint64_t>(100 + (i >= 2 ? i : 0)),  // visual changes starting at frame 3
            static_cast<uint64_t>(200 + (i >= 2 ? i : 0)),
            artlet::gfx::RendererKindTag::Cpu,
            commit_enter,
            200'000LL,
            300'000LL,
            200'000LL,
            100'000LL,
            commit_done);

        if (i % 2 == 1) {
            artlet::gfx::SdlPresentSample sp;
            sp.frame_id = static_cast<uint64_t>(i + 1);
            sp.superseded_frames = (i > 1) ? 1u : 0u;
            sp.wake_received_ns = commit_done + 100'000LL;
            sp.copy_start_ns = commit_done + 150'000LL;
            sp.copy_end_ns = commit_done + 450'000LL;
            sp.upload_start_ns = commit_done + 500'000LL;
            sp.upload_end_ns = commit_done + 1'000'000LL;
            sp.present_start_ns = commit_done + 1'100'000LL;
            sp.present_return_ns = commit_done + 2'100'000LL;
            sp.new_frame = 1;
            tel.record_sdl_present(sp);
        }
    }

    auto stats = tel.build_stats_json(true);
    ARTLET_CHECK(stats.get("enabled").as_bool(false));
    ARTLET_CHECK(stats.get("resetGeneration").as_int() == static_cast<int64_t>(gen1));
    ARTLET_CHECK(stats.get("vsync").get("total").as_int() == 10);
    ARTLET_CHECK(stats.get("vsync").get("missedSlotsTotal").as_int() == 1);
    ARTLET_CHECK(stats.get("vsync").get("lateLatchesTotal").as_int() == 1);
    ARTLET_CHECK(stats.get("vsync").get("requestToDispatchMs").get("count").as_int() == 10);
    ARTLET_CHECK(stats.get("vsync").get("dispatchDeviationMs").get("p50").as_double() > 0.49);
    ARTLET_CHECK(stats.get("vsync").get("dispatchDeviationMs").get("p50").as_double() < 0.51);
    // Missed slot at index 5 splits the 10 samples into two clean streaks of 5 (P2c).
    ARTLET_CHECK(stats.get("vsync").get("timelineDrift").get("longestStreakCount").as_int() == 5);
    ARTLET_CHECK(std::abs(stats.get("vsync").get("timelineDrift").get("cumulativeDriftMs").as_double()) < 0.01);
    ARTLET_CHECK(stats.get("frames").get("total").as_int() == 10);
    ARTLET_CHECK(stats.get("frames").get("byCause").get("REALTIME_VSYNC").as_int() == 10);
    ARTLET_CHECK(stats.get("frames").get("commitIntervalVsyncMs").get("count").as_int() == 9);
    ARTLET_CHECK(stats.get("sdl").get("newFramePresents").as_int() == 5);
    ARTLET_CHECK(stats.get("sdl").get("supersededFramesTotal").as_int() == 4);
    ARTLET_CHECK(stats.get("input").get("receivedToFirstCommitMs").get("count").as_int() == 1);
    ARTLET_CHECK(stats.get("input").get("receivedToFirstVisualChangeMs").get("count").as_int() == 1);
    ARTLET_CHECK(stats.get("input").get("receivedToSdlPresentReturnMs").get("count").as_int() == 1);
    ARTLET_CHECK(stats.get("input").get("receivedToFirstVisualChangeMs").get("p50").as_double() >
                 stats.get("input").get("receivedToFirstCommitMs").get("p50").as_double());
    ARTLET_CHECK(stats.get("vsyncSamples").as_array().size() == 10);
    ARTLET_CHECK(stats.get("frameSamples").as_array().size() == 10);

    // P1 #11: Coalesced inputs (seqs 20, 21, 22) covered by a single commit must ALL be stamped.
    const int64_t t_coal = t0 + 500'000'000LL;
    tel.record_input_received(20, artlet::gfx::InputSourceTag::SdlInteractive,
                              artlet::gfx::InputKindTag::TouchMove, t_coal);
    tel.record_input_received(21, artlet::gfx::InputSourceTag::SdlInteractive,
                              artlet::gfx::InputKindTag::TouchMove, t_coal + 1'000'000LL);
    tel.record_input_received(22, artlet::gfx::InputSourceTag::SdlInteractive,
                              artlet::gfx::InputKindTag::TouchUp, t_coal + 2'000'000LL);
    tel.record_frame_commit(20, 1, 22, 9999, 8888, artlet::gfx::RendererKindTag::Cpu,
                            t_coal + 5'000'000LL, 100'000LL, 100'000LL, 100'000LL, 0,
                            t_coal + 6'000'000LL);
    artlet::gfx::SdlPresentSample sp_coal;
    sp_coal.frame_id = 20;
    sp_coal.wake_received_ns = t_coal + 6'100'000LL;
    sp_coal.present_start_ns = t_coal + 6'200'000LL;
    sp_coal.present_return_ns = t_coal + 7'000'000LL;
    sp_coal.new_frame = 1;
    tel.record_sdl_present(sp_coal);
    // P1 #12: Explicit timeline anomaly recording reaches anomaliesTotal.
    tel.record_vsync_anomaly(2);
    auto stats_coal = tel.build_stats_json(false);
    ARTLET_CHECK(stats_coal.get("input").get("receivedToFirstCommitMs").get("count").as_int() == 4);
    ARTLET_CHECK(stats_coal.get("input").get("receivedToFirstVisualChangeMs").get("count").as_int() == 4);
    ARTLET_CHECK(stats_coal.get("input").get("receivedToSdlPresentReturnMs").get("count").as_int() == 4);
    ARTLET_CHECK(stats_coal.get("vsync").get("anomaliesTotal").as_int() == 2);

    const uint64_t gen2 = tel.reset();
    ARTLET_CHECK(gen2 == gen1 + 1);
    ARTLET_CHECK(tel.build_stats_json(false).get("vsync").get("lateLatchesTotal").as_int() == 0);
    ARTLET_CHECK(tel.build_stats_json(false).get("frames").get("total").as_int() == 0);
    // Simulate a retained frame waiting on a fence, followed by a queued read.
    // The worker must observe cancellation and release both jobs before teardown.
    auto submit = [&](uint64_t id, artlet::gfx::FrameTelemetry::ReadFingerprint read) {
        tel.record_frame_commit(id, 1, 0, 0, 0, artlet::gfx::RendererKindTag::Cpu,
                                t0, 0, 0, 0, 0, t0 + 1, std::move(read));
    };
    using namespace std::chrono_literals;
    std::promise<void> started;
    bool cancelled = false, queued_ran = false;
    submit(21, [&](const std::atomic_bool& stop) {
        const auto deadline = std::chrono::steady_clock::now() + 3s;
        started.set_value();
        while (!stop.load() && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(1ms);
        cancelled = stop.load();
        return 42;
    });
    ARTLET_CHECK(started.get_future().wait_for(3s) == std::future_status::ready);
    submit(22, [&](const auto&) { queued_ran = true; return 43; });
    tel.shutdown();
    tel.shutdown();
    ARTLET_CHECK(cancelled && !queued_ran && !tel.enabled());
    auto stopped = tel.build_stats_json(false);
    ARTLET_CHECK(stopped.get("frames").get("visualPending").as_int() == 0);
    ARTLET_CHECK(stopped.get("frames").get("visualSkippedTotal").as_int() == 2);
    ARTLET_CHECK(stopped.get("frames").get("visualChangedTotal").as_int() == 0);
    tel.set_enabled(true);
    tel.reset();
    std::promise<bool> restarted;
    submit(23, [&](const std::atomic_bool& stop) { restarted.set_value(!stop.load()); return 44; });
    auto result = restarted.get_future();
    ARTLET_CHECK(result.wait_for(3s) == std::future_status::ready && result.get());
    tel.set_enabled(false);
    std::cout << "[PASS] test_frame_telemetry\n";
}

void test_swap_timeline() {
    using artlet::gfx::SwapTimeline;
    constexpr int64_t t0 = 1'000'000'000;
    constexpr int64_t frame = 16'666'667;
    SwapTimeline clock;
    ARTLET_CHECK(clock.target(0, 1) == 0);
    ARTLET_CHECK(clock.target(t0, 0) == 0);
    ARTLET_CHECK(clock.target(t0, 4) == t0 + 4 * frame);
    // Repeated late timeouts cannot move the cadence. A real stall rebases.
    int64_t slot = t0;
    for (int i = 1; i <= 240; ++i) {
        const auto target = clock.target(slot, 1);
        slot = clock.release(target, target + 4'000'000);
        ARTLET_CHECK(slot == t0 + frame * i);
    }
    ARTLET_CHECK(clock.release(t0, t0 + 3 * frame) == t0 + 3 * frame);
    // A pulse during rendering pays for this swap exactly once, even if the
    // intended timestamp was rounded down by a nanosecond.
    clock.pulse_ns = t0 + frame - 1;
    ARTLET_CHECK(clock.reached(clock.target(t0, 1)));
    ARTLET_CHECK(!clock.reached(clock.target(t0, 2)));
    slot = clock.release(clock.target(t0, 1), t0 + frame + 300'000);
    ARTLET_CHECK(slot == clock.pulse_ns);
    ARTLET_CHECK(!clock.reached(clock.target(slot, 1)));
    clock.period_ns = 8'333'333;
    ARTLET_CHECK(clock.target(slot, 2) == slot + 16'666'666);
}

void test_vsync_timeline_and_engine() {
    using namespace artlet::gfx;

    // 1. Exact rational drift-free math over 10,000+ frames across standard refresh rates.
    {
        VsyncTimeline tl;
        const int64_t t0 = 10'000'000'000LL;
        tl.reset(60, 1, 1);
        auto arm0 = tl.arm(t0);
        ARTLET_CHECK(arm0.newly_armed);
        ARTLET_CHECK(arm0.target_slot == 1);
        ARTLET_CHECK(tl.slot_time_ns(60) == t0 + 1'000'000'000LL);
        ARTLET_CHECK(tl.slot_time_ns(6000) == t0 + 100'000'000'000LL);

        // 59.94Hz (60000/1001): 60,000 frames == exact 1,001 seconds!
        tl.reset(60000, 1001, 1);
        tl.arm(t0);
        ARTLET_CHECK(tl.slot_time_ns(60000) == t0 + 1'001'000'000'000LL);

        // 90Hz, 120Hz, 144Hz
        tl.reset(90, 1, 1);
        tl.arm(t0);
        ARTLET_CHECK(tl.slot_time_ns(90) == t0 + 1'000'000'000LL);
        tl.reset(120, 1, 1);
        tl.arm(t0);
        ARTLET_CHECK(tl.slot_time_ns(120) == t0 + 1'000'000'000LL);
        tl.reset(144, 1, 1);
        tl.arm(t0);
        ARTLET_CHECK(tl.slot_time_ns(144) == t0 + 1'000'000'000LL);
    }

    // 2. Separate arm vs consume, early-wake guard, zero work-time drift, missed-slot skip, idle gap.
    {
        VsyncTimeline tl;
        tl.reset(60, 1, 1);
        const int64_t t0 = 1'000'000'000LL;

        auto a1 = tl.arm(t0);
        ARTLET_CHECK(a1.newly_armed && a1.target_slot == 1);
        ARTLET_CHECK(a1.target_ns == t0 + 16'666'666LL);

        // Idempotent second arm while already armed.
        auto a1_dup = tl.arm(t0 + 2'000'000LL);
        ARTLET_CHECK(!a1_dup.newly_armed && a1_dup.target_slot == 1);

        // Early wakeup must Rearm, NEVER deliver early.
        auto early = tl.consume_due(a1.target_ns - 500'000LL);
        ARTLET_CHECK(early.action == VsyncConsumeResult::Action::Rearm);
        ARTLET_CHECK(early.rearm_target_ns == a1.target_ns);

        // On-time wakeup delivers slot 1 with intended T(1), zero missed slots.
        auto c1 = tl.consume_due(a1.target_ns + 100'000LL);
        ARTLET_CHECK(c1.action == VsyncConsumeResult::Action::Deliver);
        ARTLET_CHECK(c1.pulse.slot == 1);
        ARTLET_CHECK(c1.pulse.intended_vsync_ns == a1.target_ns);
        ARTLET_CHECK(c1.pulse.missed_slots == 0);
        ARTLET_CHECK(c1.pulse.deadline_ns == tl.slot_time_ns(2));
        ARTLET_CHECK(c1.pulse.expected_presentation_ns == tl.slot_time_ns(3));

        // Frame work takes 6ms -> arming at T(1) + 6ms MUST still target exact T(2) (no drift!).
        auto a2 = tl.arm(a1.target_ns + 6'000'000LL);
        ARTLET_CHECK(a2.newly_armed && a2.target_slot == 2);
        ARTLET_CHECK(a2.target_ns == tl.slot_time_ns(2));

        // Blocked Looper wakes at T(4) + 1ms (missed slots 2 and 3) -> single delivery at slot 4, missed=2.
        auto c4 = tl.consume_due(tl.slot_time_ns(4) + 1'000'000LL);
        ARTLET_CHECK(c4.action == VsyncConsumeResult::Action::Deliver);
        ARTLET_CHECK(c4.pulse.slot == 4);
        ARTLET_CHECK(c4.pulse.missed_slots == 2);
        ARTLET_CHECK(tl.total_missed_slots() == 2);

        // Stale wakeup when disarmed -> Action::None.
        auto stale = tl.consume_due(tl.slot_time_ns(4) + 2'000'000LL);
        ARTLET_CHECK(stale.action == VsyncConsumeResult::Action::None);

        // 5 seconds of idle time MUST NOT count as missed frames!
        const int64_t after_idle = tl.slot_time_ns(4) + 5'000'000'000LL;
        auto a_idle = tl.arm(after_idle);
        ARTLET_CHECK(a_idle.newly_armed && a_idle.target_ns > after_idle);
        auto c_idle = tl.consume_due(a_idle.target_ns + 50'000LL);
        ARTLET_CHECK(c_idle.action == VsyncConsumeResult::Action::Deliver);
        ARTLET_CHECK(c_idle.pulse.missed_slots == 0);
        ARTLET_CHECK(tl.total_missed_slots() == 2);

        // Sync pump invalidates armed timer and stays strictly monotonic even under rapid calls.
        auto a_pre_pump = tl.arm(c_idle.pulse.intended_vsync_ns + 1'000'000LL);
        ARTLET_CHECK(a_pre_pump.newly_armed);
        int64_t prev_ts = c_idle.pulse.intended_vsync_ns;
        uint64_t prev_id = c_idle.pulse.vsync_id;
        for (int i = 0; i < 10; ++i) {
            auto p = tl.consume_sync_pump(prev_ts);
            ARTLET_CHECK(p.pumped_sync);
            ARTLET_CHECK(p.intended_vsync_ns > prev_ts);
            ARTLET_CHECK(p.vsync_id > prev_id);
            prev_ts = p.intended_vsync_ns;
            prev_id = p.vsync_id;
        }
        ARTLET_CHECK(!tl.is_armed());

        // Dynamic rate change (60 -> 120Hz -> invalid 0Hz fallback to 60Hz) keeps timestamps/IDs monotonic.
        int64_t rearm_ns = 0;
        tl.arm(prev_ts + 100'000LL);
        const bool need_rearm = tl.reconfigure_rate(120, 1, 1, prev_ts + 200'000LL, &rearm_ns);
        ARTLET_CHECK(need_rearm);
        ARTLET_CHECK(rearm_ns > prev_ts);
        ARTLET_CHECK(std::abs(tl.effective_refresh_hz() - 120.0) < 0.01);
        auto c120 = tl.consume_due(rearm_ns + 100'000LL);
        ARTLET_CHECK(c120.action == VsyncConsumeResult::Action::Deliver);
        ARTLET_CHECK(c120.pulse.intended_vsync_ns > prev_ts);
        ARTLET_CHECK(c120.pulse.vsync_id > prev_id);

        // Implausible 0Hz rate must fall back safely to 60Hz (never 24Hz).
        tl.reconfigure_rate(0, 1, 1, c120.pulse.intended_vsync_ns + 100'000LL);
        ARTLET_CHECK(std::abs(tl.effective_refresh_hz() - 60.0) < 0.01);

        // Cadence divisor: 120Hz display with divisor 2 -> 60Hz app cadence.
        tl.reconfigure_rate(120, 1, 2, c120.pulse.intended_vsync_ns + 200'000LL);
        ARTLET_CHECK(std::abs(tl.display_refresh_hz() - 120.0) < 0.01);
        ARTLET_CHECK(std::abs(tl.effective_refresh_hz() - 60.0) < 0.01);

        // Coherent query_latest_data returns future deadline and unique vsync_id.
        auto latest = tl.query_latest_data(c120.pulse.intended_vsync_ns + 300'000LL);
        ARTLET_CHECK(latest.deadline_ns > c120.pulse.intended_vsync_ns + 300'000LL);
        ARTLET_CHECK(latest.expected_presentation_ns > latest.deadline_ns);
        ARTLET_CHECK(latest.vsync_id > c120.pulse.vsync_id);
    }

    // A child producer can straddle consecutive display boundaries. Preserve
    // the exact grid, including when the UI receives the update one tick late.
    for (const auto hz : {60u, 120u}) {
        VsyncTimeline tl;
        tl.reset(hz, 1, 1);
        const auto first = tl.arm(1'000'000'000LL);
        tl.consume_due(first.target_ns);
        const int64_t jitter = tl.frame_interval_ns() / 10;
        for (int slot = 2; slot <= 121; ++slot) {
            const auto boundary = tl.slot_time_ns(slot);
            const auto request = boundary + (slot % 2 ? -jitter : jitter);
            const auto update = request - 100'000;
            const auto armed = tl.arm(request, update);
            ARTLET_CHECK(armed.newly_armed && armed.target_ns == boundary);
            ARTLET_CHECK(!tl.arm(request, update).newly_armed);
            const auto wake = std::max(request, boundary);
            const auto pulse = tl.consume_due(wake);
            ARTLET_CHECK(pulse.action == VsyncConsumeResult::Action::Deliver);
            ARTLET_CHECK(pulse.pulse.slot == slot && pulse.pulse.missed_slots == 0);
            ARTLET_CHECK(pulse.pulse.request_ns == request);
            ARTLET_CHECK(pulse.pulse.deadline_ns == tl.slot_time_ns(slot + 1));
            ARTLET_CHECK(tl.consume_due(wake).action == VsyncConsumeResult::Action::None);
        }

        const auto t = tl.slot_time_ns(122);
        const auto window = tl.frame_interval_ns() / 2;
        const auto next = [&tl](int64_t now, int64_t update) {
            auto copy = tl;
            return copy.arm(now, update).target_slot;
        };
        ARTLET_CHECK(next(t + window, t - window) == 122);
        ARTLET_CHECK(next(t + window + 1, t) == 123);
        ARTLET_CHECK(next(t + jitter, t - window - 1) == 123);
        ARTLET_CHECK(next(t + jitter, 0) == 123);
        const auto idle = tl.slot_time_ns(130);
        ARTLET_CHECK(next(idle, idle) == 131);

        auto paused = tl;
        paused.cancel_arm();
        ARTLET_CHECK(paused.arm(t, t).target_slot == 123);
        auto pumped = tl;
        pumped.consume_sync_pump(tl.slot_time_ns(121) + jitter);
        ARTLET_CHECK(pumped.arm(t, t).target_slot == 123);

        auto changed = tl;
        changed.reconfigure_rate(144, 1, 1, t);
        const auto next_rate_tick = changed.slot_time_ns(1);
        ARTLET_CHECK(changed.arm(next_rate_tick, next_rate_tick).target_slot == 2);

        // The Looper woke near the end of its previous slot. It must not
        // deliver two callbacks only a few microseconds apart.
        tl.arm(t - jitter);
        const auto following = tl.slot_time_ns(123);
        tl.consume_due(following - 50'000);
        ARTLET_CHECK(tl.arm(following, following).target_slot == 124);
    }

    // 2b. Zero-epoch arming (P2a), 120Hz DisplayLink + divisor 2 phase stability & non-starvation (P0 #3),
    //     and dynamic rate/divisor recalculation including high divisors (P1 #6).
    {
        // Zero timestamp epoch must NOT be treated as uninitialized.
        VsyncTimeline tl0;
        tl0.reset(60, 1, 1);
        auto a0 = tl0.arm(0);
        ARTLET_CHECK(a0.newly_armed && a0.target_slot == 1 && a0.target_ns == 16'666'666LL);
        auto c0 = tl0.consume_due(a0.target_ns + 10'000LL);
        ARTLET_CHECK(c0.action == VsyncConsumeResult::Action::Deliver && c0.pulse.slot == 1);

        // 120Hz physical DisplayLink samples with cadence divisor 2 (60 FPS cap):
        // Case A: timely consumption must maintain ~16.67ms cadence (NEVER collapse to 8.33ms).
        VsyncTimeline tlc;
        tlc.reset(120, 1, 2);
        const int64_t base = 5'000'000'000LL;
        const int64_t phys_ns = 8'333'333LL;
        int64_t prev_deliv = 0;
        int deliveries = 0;
        for (int i = 0; i < 20; ++i) {
            const int64_t now = base + i * phys_ns;
            if (!tlc.is_armed()) {
                tlc.arm(now);
            }
            DisplayTimingSample s;
            s.refresh_num = 120;
            s.refresh_den = 1;
            s.kind = TimingSampleKind::Predicted;
            s.timestamp_ns = now + phys_ns;
            tlc.apply_display_sample(s, now);
            auto r = tlc.consume_due(now + 100'000LL);
            if (r.action == VsyncConsumeResult::Action::Deliver) {
                if (prev_deliv > 0) {
                    const int64_t delta = r.pulse.intended_vsync_ns - prev_deliv;
                    ARTLET_CHECK(delta >= 16'000'000LL && delta <= 17'400'000LL);
                }
                prev_deliv = r.pulse.intended_vsync_ns;
                ++deliveries;
            }
        }
        ARTLET_CHECK(deliveries >= 8);

        // Case B: DisplayLink sample arrives BEFORE slightly delayed FD consumption -> ZERO starvation!
        VsyncTimeline tld;
        tld.reset(120, 1, 2);
        auto da = tld.arm(base);
        ARTLET_CHECK(da.newly_armed);
        DisplayTimingSample next_s;
        next_s.refresh_num = 120;
        next_s.refresh_den = 1;
        next_s.kind = TimingSampleKind::Predicted;
        next_s.timestamp_ns = da.target_ns + phys_ns;
        // Sample processed 150us AFTER da.target_ns, right before FD wakeup runs:
        int64_t rearm_ns = 0;
        const bool moved = tld.apply_display_sample(next_s, da.target_ns + 150'000LL, &rearm_ns);
        ARTLET_CHECK(!moved);  // Must NOT push already-due armed deadline forward!
        auto dc = tld.consume_due(da.target_ns + 200'000LL);
        ARTLET_CHECK(dc.action == VsyncConsumeResult::Action::Deliver);

        // High divisor support: 360Hz capped to 30 FPS -> divisor 12 -> exact 30Hz.
        tlc.reconfigure_rate(360, 1, 12, base + 1'000'000'000LL);
        ARTLET_CHECK(std::abs(tlc.effective_refresh_hz() - 30.0) < 0.01);
    }

    // 2c. HostVsyncEngine external display pulse rate change recalculates divisor & queues notification.
    {
        auto& engine = HostVsyncEngine::instance();
        const int fd = engine.init(/*controlled=*/false);
        ARTLET_CHECK(fd >= 0);
        engine.set_refresh_rate_override(0, 1);
        engine.set_max_fps_cap(60);

        DisplayTimingSample s120;
        s120.refresh_num = 120;
        s120.refresh_den = 1;
        s120.kind = TimingSampleKind::Nominal;
        engine.update_display_timing(s120);
        ARTLET_CHECK(std::abs(engine.effective_refresh_hz() - 60.0) < 0.01);

        // External DisplayLink drops to 60Hz: divisor MUST drop 2->1 so effective stays 60Hz (not 30Hz!).
        DisplayTimingSample s60;
        s60.refresh_num = 60;
        s60.refresh_den = 1;
        s60.kind = TimingSampleKind::Predicted;
        s60.timestamp_ns = artlet::pal::host_monotonic_ns() + 16'666'667LL;
        engine.signal_external_display_pulse(s60);
        ARTLET_CHECK(std::abs(engine.effective_refresh_hz() - 60.0) < 0.01);

        // External DisplayLink moves to 144Hz under 60 cap -> divisor 3 -> 48Hz + notification queued.
        static int64_t native_period = 0;
        HostEglLayer::instance().set_refresh_callback([](int64_t period) { native_period = period; });
        DisplayTimingSample s144;
        s144.refresh_num = 144;
        s144.refresh_den = 1;
        s144.kind = TimingSampleKind::Predicted;
        s144.timestamp_ns = artlet::pal::host_monotonic_ns() + 6'944'444LL;
        engine.signal_external_display_pulse(s144);
        ARTLET_CHECK(std::abs(engine.effective_refresh_hz() - 48.0) < 0.05);
        ARTLET_CHECK(native_period == engine.frame_interval_ns());
        ARTLET_CHECK(HostEglLayer::instance().display_timeline().period_ns == native_period);
        HostEglLayer::instance().set_refresh_callback(nullptr);
        float notified_hz = 0.0f;
        ARTLET_CHECK(engine.consume_pending_rate_notification(&notified_hz));
        ARTLET_CHECK(std::abs(notified_hz - 48.0f) < 0.1f);
        ARTLET_CHECK(!engine.consume_pending_rate_notification(&notified_hz));

        engine.set_max_fps_cap(0);
        engine.shutdown();
    }

    // 3. Live HostVsyncEngine OS timer wakeup accuracy test (5 consecutive 60Hz pulses).
    {
        auto& engine = HostVsyncEngine::instance();
        const int fd = engine.init(/*controlled=*/false);
        ARTLET_CHECK(fd >= 0);

        int64_t prev_intended = 0;
        uint64_t prev_id = 0;
        for (int i = 0; i < 5; ++i) {
            engine.schedule_next();
            struct pollfd pfd {};
            pfd.fd = fd;
            pfd.events = POLLIN;
            const int pr = ::poll(&pfd, 1, 200);
            ARTLET_CHECK(pr == 1 && (pfd.revents & POLLIN) != 0);

            VsyncPulse pulse{};
            int64_t wake_ns = 0;
            ARTLET_CHECK(engine.consume_fd_wakeup(&pulse, &wake_ns));
            ARTLET_CHECK(pulse.intended_vsync_ns > prev_intended);
            ARTLET_CHECK(pulse.vsync_id > prev_id);
            ARTLET_CHECK(wake_ns >= pulse.intended_vsync_ns);
            prev_intended = pulse.intended_vsync_ns;
            prev_id = pulse.vsync_id;
        }
        // When disarmed, poll must timeout cleanly (0 idle wakeups).
        struct pollfd pfd {};
        pfd.fd = fd;
        pfd.events = POLLIN;
        ARTLET_CHECK(::poll(&pfd, 1, 25) == 0);
        // Cancel after expiry but before draining the descriptor.
        engine.schedule_next();
        ARTLET_CHECK(::poll(&pfd, 1, 200) == 1);
        engine.cancel_pending();
        ARTLET_CHECK(::poll(&pfd, 1, 0) == 0);
        engine.schedule_next();
        engine.set_paused(true);
        ARTLET_CHECK(::poll(&pfd, 1, 25) == 0);
        engine.set_paused(false);
        engine.schedule_next();
        engine.set_refresh_rate_override(90);
        ARTLET_CHECK(::poll(&pfd, 1, 200) == 1);
        VsyncPulse resumed{};
        ARTLET_CHECK(engine.consume_fd_wakeup(&resumed, nullptr));
        ARTLET_CHECK(resumed.vsync_id > prev_id);
        ARTLET_CHECK(::poll(&pfd, 1, 0) == 0);
        engine.set_refresh_rate_override(0);
        engine.shutdown();
    }

    std::cout << "[PASS] test_vsync_timeline_and_engine\n";
}

void test_resize_transition_and_blur() {
    using namespace artlet::gfx;
    constexpr int64_t kMs = 1'000'000LL;

    // 1. Cover crop & fit geometry checks.
    {
        // Portrait snapshot (108x192) displayed in landscape window (1280x720):
        // must crop vertically centered without exceeding source bounds.
        const CoverRectF cov = compute_cover_src_rect(108, 192, 1280, 720, 1.04f);
        ARTLET_CHECK(cov.x >= 0.0f && cov.y > 0.0f);
        ARTLET_CHECK(cov.x + cov.w <= 108.01f && cov.y + cov.h <= 192.01f);
        const float aspect = cov.w / cov.h;
        ARTLET_CHECK(std::abs(aspect - (1280.0f / 720.0f)) < 0.02f);

        const CoverUvRect uv = compute_cover_uv_rect(108, 192, 1280, 720, 1.04f);
        ARTLET_CHECK(uv.u0 >= 0.0f && uv.u1 <= 1.0f && uv.v0 > 0.0f && uv.v1 < 1.0f);
        ARTLET_CHECK(uv.u1 > uv.u0 && uv.v1 > uv.v0);

        const CoverRectF fit = compute_fit_dst_rect(720, 1280, 1280, 720);
        ARTLET_CHECK(std::abs(fit.h - 720.0f) < 0.5f);
        ARTLET_CHECK(std::abs(fit.w - 405.0f) < 0.5f);
        ARTLET_CHECK(std::abs(fit.x - (1280.0f - 405.0f) * 0.5f) < 0.5f);
    }

    // 2. Luminance-adaptive frosted veil tint.
    {
        const FrostVeilColor dark_veil = compute_frost_veil(0.10f);
        const FrostVeilColor light_veil = compute_frost_veil(0.90f);
        ARTLET_CHECK(dark_veil.r < 40 && light_veil.r > 230);
        ARTLET_CHECK(dark_veil.max_alpha > light_veil.max_alpha);
    }

    // 3. Fast RGBA downsample + 3-pass separable Gaussian blur.
    {
        constexpr uint32_t kW = 720;
        constexpr uint32_t kH = 1280;
        std::vector<uint8_t> src(static_cast<size_t>(kW) * kH * 4u, 0);
        // Split image: left half pure white, right half pure black -> sharp step edge at x=kW/2.
        for (uint32_t y = 0; y < kH; ++y) {
            for (uint32_t x = 0; x < kW; ++x) {
                const uint8_t v = (x < kW / 2) ? 255u : 0u;
                uint8_t* p = src.data() + (static_cast<size_t>(y) * kW + x) * 4u;
                p[0] = v;
                p[1] = v;
                p[2] = v;
                p[3] = 255u;
            }
        }
        BlurredSnapshot snap{};
        ARTLET_CHECK(generate_blurred_snapshot_rgba(src.data(), kW, kH, kW * 4u, &snap, 192));
        ARTLET_CHECK(snap.valid());
        ARTLET_CHECK(snap.height == 192u && snap.width == 108u);
        ARTLET_CHECK(std::abs(snap.avg_luma - 0.5f) < 0.03f);

        // Verify smooth gradient across the blurred center boundary (not a 0/255 step).
        const uint32_t mid_y = snap.height / 2;
        const uint8_t far_left = snap.rgba[(mid_y * snap.width + 2) * 4u];
        const uint8_t mid_px = snap.rgba[(mid_y * snap.width + snap.width / 2) * 4u];
        const uint8_t far_right = snap.rgba[(mid_y * snap.width + snap.width - 3) * 4u];
        ARTLET_CHECK(far_left > 240u);
        ARTLET_CHECK(mid_px > 95u && mid_px < 160u);
        ARTLET_CHECK(far_right < 15u);
        ARTLET_CHECK(snap.rgba[(mid_y * snap.width + snap.width / 2) * 4u + 3] == 255u);
    }

    // 4. ResizeTransitionController state machine: Idle -> Blurring -> Revealing -> Idle.
    {
        ResizeTransitionConfig cfg{};
        cfg.enabled = true;
        cfg.blur_in_ms = 90;
        cfg.reveal_ms = 160;
        cfg.settle_timeout_ms = 900;
        ResizeTransitionController ctrl(cfg);

        int64_t t = 1000 * kMs;
        ARTLET_CHECK(ctrl.phase() == ResizeTransitionPhase::Idle);
        ARTLET_CHECK(!ctrl.is_active());

        // First drag event triggers snapshot capture + Blurring.
        ARTLET_CHECK(ctrl.on_window_resize(t, 900, 1200, 720, 1280, /*has_presented_frame=*/true));
        ARTLET_CHECK(ctrl.phase() == ResizeTransitionPhase::Blurring);

        // Continued dragging updates target without requesting a re-snapshot.
        ARTLET_CHECK(!ctrl.on_window_resize(t + 30 * kMs, 1080, 900, 720, 1280, true));
        auto s_mid = ctrl.sample(t + 45 * kMs, /*has_pending_resize=*/true);
        ARTLET_CHECK(s_mid.active && !s_mid.show_new_frame && s_mid.needs_animation_tick);
        ARTLET_CHECK(s_mid.blur_alpha > 0.5f && s_mid.blur_alpha < 1.0f);
        ARTLET_CHECK(std::abs((s_mid.blur_alpha + s_mid.sharp_snapshot_alpha) - 1.0f) < 0.01f);

        // Once ramp completes while waiting for Android, animation tick pauses (no busy spin).
        ctrl.on_resize_dispatched(t + 110 * kMs, 1080, 900);
        auto s_hold = ctrl.sample(t + 120 * kMs, /*has_pending_resize=*/false);
        ARTLET_CHECK(s_hold.active && !s_hold.show_new_frame && !s_hold.needs_animation_tick);
        ARTLET_CHECK(std::abs(s_hold.blur_alpha - 1.0f) < 0.001f);
        ARTLET_CHECK(s_hold.next_timeout_ms > 0);

        // Stale old-size frame arriving during Blurring must NOT dismiss blur prematurely.
        ctrl.on_frame_committed(t + 140 * kMs, 720, 1280, /*has_pending_resize=*/false);
        ARTLET_CHECK(ctrl.phase() == ResizeTransitionPhase::Blurring);

        // Target-size relaid-out frame arrives -> transitions to Revealing.
        ctrl.on_frame_committed(t + 160 * kMs, 1080, 900, /*has_pending_resize=*/false);
        ARTLET_CHECK(ctrl.phase() == ResizeTransitionPhase::Revealing);

        auto s_rev_mid = ctrl.sample(t + 240 * kMs, false);
        ARTLET_CHECK(s_rev_mid.active && s_rev_mid.show_new_frame && s_rev_mid.needs_animation_tick);
        ARTLET_CHECK(s_rev_mid.blur_alpha > 0.0f && s_rev_mid.blur_alpha < 0.5f);

        // Re-dragging mid-reveal requests a fresh snapshot and smoothly ramps from current blur.
        ARTLET_CHECK(ctrl.on_window_resize(t + 250 * kMs, 1200, 800, 1080, 900, true));
        ARTLET_CHECK(ctrl.phase() == ResizeTransitionPhase::Blurring);
        auto s_redrag = ctrl.sample(t + 250 * kMs, true);
        ARTLET_CHECK(s_redrag.blur_alpha > 0.05f && s_redrag.blur_alpha < 0.5f);

        // Finish reveal after new size commits.
        ctrl.on_resize_dispatched(t + 330 * kMs, 1200, 800);
        ctrl.on_frame_committed(t + 360 * kMs, 1200, 800, false);
        auto s_done = ctrl.sample(t + 530 * kMs, false);
        ARTLET_CHECK(!s_done.active && s_done.phase == ResizeTransitionPhase::Idle);
        ARTLET_CHECK(s_done.blur_alpha == 0.0f && !s_done.needs_animation_tick);

        // Timeout safety: if app ignores resize, Blurring automatically reveals after settle_timeout_ms.
        ARTLET_CHECK(ctrl.on_window_resize(t + 600 * kMs, 640, 960, 1200, 800, true));
        ctrl.on_resize_dispatched(t + 680 * kMs, 640, 960);
        auto s_to = ctrl.sample(t + 1600 * kMs, false);
        ARTLET_CHECK(s_to.phase == ResizeTransitionPhase::Revealing && s_to.show_new_frame);
        auto s_to_end = ctrl.sample(t + 1800 * kMs, false);
        ARTLET_CHECK(s_to_end.phase == ResizeTransitionPhase::Idle && !s_to_end.active);

        // Dragging away and immediately back to exact current fb size reveals cleanly.
        ARTLET_CHECK(ctrl.on_window_resize(t + 2000 * kMs, 900, 800, 1200, 800, true));
        ARTLET_CHECK(!ctrl.on_window_resize(t + 2040 * kMs, 1200, 800, 1200, 800, true));
        ARTLET_CHECK(ctrl.phase() == ResizeTransitionPhase::Revealing);
    }

    std::cout << "[PASS] test_resize_transition_and_blur\n";
}

void test_presented_vsync_and_dmabuf() {
    using namespace artlet::gfx;

    // 1. Cross-platform: TimingSampleKind::Presented switches HostVsyncEngine to HostDisplay
    //    and phase-aligns monotonically (used by Linux DRM VBlank / present phase-lock).
    {
        auto& engine = HostVsyncEngine::instance();
        const int fd = engine.init(/*controlled=*/false);
        ARTLET_CHECK(fd >= 0);
        engine.set_refresh_rate_override(0, 1);
        engine.set_max_fps_cap(0);
        ARTLET_CHECK(engine.source_kind() == VsyncSourceKind::Software);

        DisplayTimingSample pres{};
        pres.kind = TimingSampleKind::Presented;
        pres.refresh_num = 60;
        pres.refresh_den = 1;
        pres.display_id = 1;
        pres.generation = 1;
        pres.timestamp_ns = artlet::pal::host_monotonic_ns();
        engine.signal_external_display_pulse(pres);
        ARTLET_CHECK(engine.source_kind() == VsyncSourceKind::HostDisplay);
        ARTLET_CHECK(std::abs(engine.effective_refresh_hz() - 60.0) < 0.01);

        // Verify a 120Hz Presented pulse updates effective rate and queues Java rate notification.
        DisplayTimingSample pres120{};
        pres120.kind = TimingSampleKind::Presented;
        pres120.refresh_num = 120;
        pres120.refresh_den = 1;
        pres120.display_id = 1;
        pres120.generation = 2;
        pres120.timestamp_ns = artlet::pal::host_monotonic_ns();
        engine.signal_external_display_pulse(pres120);
        ARTLET_CHECK(std::abs(engine.effective_refresh_hz() - 120.0) < 0.01);
        float notified_hz = 0.0f;
        ARTLET_CHECK(engine.consume_pending_rate_notification(&notified_hz));
        ARTLET_CHECK(std::abs(notified_hz - 120.0f) < 0.1f);

        engine.shutdown();
    }

#if defined(__linux__)
    // 2. Linux DmaBufFrame FD ownership, sync_fd wait semantics, and SharedFrame integration.
    {
        int pipe_fds[2] = {-1, -1};
        ARTLET_CHECK(::pipe(pipe_fds) == 0);
        int efd = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
        ARTLET_CHECK(efd >= 0);

        DmaBufDescriptor desc{};
        desc.dmabuf_fd = pipe_fds[0];
        desc.sync_fd = efd;
        desc.width = 64;
        desc.height = 64;
        desc.drm_fourcc = 0x34324241u;  // AB24 (RGBA8888)
        desc.stride = 256;
        desc.offset = 0;
        desc.drm_modifier = 0;

        int dup_dmabuf_fd = -1;
        int dup_sync_fd = -1;
        {
            auto frame = std::make_shared<DmaBufFrame>(desc);
            ARTLET_CHECK(frame->valid());
            ARTLET_CHECK(frame->width() == 64 && frame->height() == 64);
            ARTLET_CHECK(frame->fd() >= 0 && frame->fd() != pipe_fds[0]);
            ARTLET_CHECK(frame->sync_fd() >= 0 && frame->sync_fd() != efd);
            dup_dmabuf_fd = frame->fd();
            dup_sync_fd = frame->sync_fd();

            // Unsignaled eventfd times out cleanly.
            ARTLET_CHECK(!frame->wait_until_ready(5));
            // Signaling eventfd makes wait_until_ready() return true immediately.
            uint64_t sig = 1;
            ARTLET_CHECK(::write(efd, &sig, sizeof(sig)) == static_cast<ssize_t>(sizeof(sig)));
            ARTLET_CHECK(frame->wait_until_ready(50));

            SharedFrame sf;
            sf.dmabuf = frame;
            ARTLET_CHECK(static_cast<bool>(sf));
            ARTLET_CHECK(sf.is_dmabuf());
            ARTLET_CHECK(!sf.is_metal());
            sf = {};
        }
        // DmaBufFrame destructor MUST close its duplicated fds without closing caller's originals.
        ARTLET_CHECK(::fcntl(dup_dmabuf_fd, F_GETFD) < 0);
        ARTLET_CHECK(::fcntl(dup_sync_fd, F_GETFD) < 0);
        ARTLET_CHECK(::fcntl(pipe_fds[0], F_GETFD) >= 0);
        ARTLET_CHECK(::fcntl(efd, F_GETFD) >= 0);
        ::close(pipe_fds[0]);
        ::close(pipe_fds[1]);
        ::close(efd);
    }
#endif

    std::cout << "[PASS] test_presented_vsync_and_dmabuf\n";
}

void write_touch_file(const std::filesystem::path& p, const std::string& content = "x") {
    std::filesystem::create_directories(p.parent_path());
    std::ofstream ofs(p, std::ios::binary);
    ofs << content;
}

void create_minimal_runtime_pack(const std::filesystem::path& dir, const std::string& host_abi) {
    std::filesystem::create_directories(dir / "lib64");
    write_touch_file(dir / "lib64/libart.so");
#if defined(__APPLE__)
    write_touch_file(dir / "boot/core.jar");
    write_touch_file(dir / "icu/icudt.dat");
    write_touch_file(dir / "com.android.tzdata/etc/tz/versioned/10/tzdata");
    write_touch_file(dir / "lib64/libicu_jni.so");
    write_touch_file(dir / "lib64/libjavacore.so");
    write_touch_file(dir / "lib64/libopenjdk.so");
    const std::string manifest =
        "{\"runtimeApiVersion\":1,\"androidApiLevel\":36,\"hostAbi\":\"" + host_abi +
        "\",\"libart\":\"lib64/libart.so\",\"bootclasspath\":[\"boot/core.jar\"],"
        "\"icuDataFile\":\"icu/icudt.dat\",\"tzdataDir\":\"com.android.tzdata\"}";
#else
    const std::string manifest =
        "{\"runtimeApiVersion\":1,\"androidApiLevel\":36,\"hostAbi\":\"" + host_abi +
        "\",\"libart\":\"lib64/libart.so\"}";
#endif
    write_touch_file(dir / "manifest.json", manifest);
}

void test_cli_config_and_runtime_pack_locator() {
    namespace fs = std::filesystem;
    using namespace artlet::cli;

    const fs::path base = fs::temp_directory_path() /
                          ("artlet-cli-cfg-" + std::to_string(static_cast<long>(::getpid())));
    fs::remove_all(base);
    fs::create_directories(base);

    const std::string valid_abi = host_abi_tag();
    const std::string wrong_abi = (valid_abi == "darwin-arm64") ? "linux-x86_64" : "darwin-arm64";

    const fs::path exe_dir = base / "bin";
    const fs::path bundled_pack = exe_dir / "runtime";
    const fs::path env_pack = base / "env-pack";
    const fs::path cli_pack = base / "cli-pack";
    const fs::path bad_pack = base / "bad-abi-pack";
    const fs::path apk = base / "demo.apk";
    const fs::path home_dir = base / "home";
    create_minimal_runtime_pack(bundled_pack, valid_abi);
    create_minimal_runtime_pack(env_pack, valid_abi);
    create_minimal_runtime_pack(cli_pack, valid_abi);
    create_minimal_runtime_pack(bad_pack, wrong_abi);
    write_touch_file(apk, "PK");
    fs::create_directories(home_dir);

    auto empty_env = [&](const char* k) -> std::optional<std::string> {
        if (std::strcmp(k, "HOME") == 0) return home_dir.string();
        return std::nullopt;
    };

    {
        fs::create_directories(base / "plugins");
        auto plugins = resolve_webview_plugins("", exe_dir, empty_env);
        ARTLET_CHECK(plugins.found && plugins.path == fs::canonical(base / "plugins"));
        fs::create_directories(exe_dir / "plugins");
        plugins = resolve_webview_plugins("", exe_dir, empty_env);
        ARTLET_CHECK(plugins.found && plugins.path == fs::canonical(exe_dir / "plugins"));
    }

    // 1. Bundled <exe_dir>/runtime auto-discovery.
    {
        auto r = resolve_runtime_pack("", exe_dir, empty_env);
        ARTLET_CHECK(r.ok && r.found && r.source == "bundled");
        ARTLET_CHECK(r.path == fs::weakly_canonical(bundled_pack));
    }

    // 2. Env overrides bundled; CLI overrides env.
    auto with_env_pack = [&](const char* k) -> std::optional<std::string> {
        if (std::strcmp(k, "ARTLET_RUNTIME_PACK") == 0) return env_pack.string();
        return empty_env(k);
    };
    {
        auto r = resolve_runtime_pack("", exe_dir, with_env_pack);
        ARTLET_CHECK(r.ok && r.source == "env" && r.path == fs::weakly_canonical(env_pack));

        auto r2 = resolve_runtime_pack(cli_pack.string(), exe_dir, with_env_pack);
        ARTLET_CHECK(r2.ok && r2.source == "cli" && r2.path == fs::weakly_canonical(cli_pack));
    }

    // 3. Fail-fast when explicit CLI or env pack is invalid (must NOT silently fall back to bundled).
    {
        auto r = resolve_runtime_pack(bad_pack.string(), exe_dir, empty_env);
        ARTLET_CHECK(!r.ok && r.source == "cli");

        auto bad_env = [&](const char* k) -> std::optional<std::string> {
            if (std::strcmp(k, "ARTLET_RUNTIME_PACK") == 0) return bad_pack.string();
            return empty_env(k);
        };
        auto r2 = resolve_runtime_pack("", exe_dir, bad_env);
        ARTLET_CHECK(!r2.ok && r2.source == "env");
    }

    // 4. Safe parsing & --size shorthand.
    {
        uint32_t w = 0, h = 0;
        ARTLET_CHECK(parse_size_wxh("1080x2400", &w, &h) && w == 1080 && h == 2400);
        ARTLET_CHECK(!parse_size_wxh("abcx1280", &w, &h));
        ARTLET_CHECK(!parse_size_wxh("100x1280", &w, &h));
    }

    // 5. Positional APK, auto data-dir, default renderer=auto, and CLI > Env > Default precedence.
    {
        std::string apk_s = apk.string();
        const char* default_argv[] = {"artlet", apk_s.c_str()};
        RunCliOptions def_opts;
        std::string err;
        ARTLET_CHECK(parse_run_args(2, default_argv, &def_opts, &err, empty_env, exe_dir));
        ARTLET_CHECK(def_opts.renderer_choice == "auto");
    }
    {
        auto rich_env = [&](const char* k) -> std::optional<std::string> {
            if (std::strcmp(k, "ARTLET_RENDERER") == 0) return std::string("gpu");
            if (std::strcmp(k, "ARTLET_HEADLESS") == 0) return std::string("1");
            if (std::strcmp(k, "ARTLET_AUDIO") == 0) return std::string("off");
            if (std::strcmp(k, "ARTLET_HW_VIDEO") == 0) return std::string("0");
            return empty_env(k);
        };
        std::string apk_s = apk.string();
        const char* argv[] = {"artlet", apk_s.c_str(), "--size", "800x1600", "--renderer", "cpu"};
        RunCliOptions opts;
        std::string err;
        ARTLET_CHECK(parse_run_args(6, argv, &opts, &err, rich_env, exe_dir));
        ARTLET_CHECK(opts.apk_path == apk_s);
        ARTLET_CHECK(opts.width == 800 && opts.height == 1600);
        ARTLET_CHECK(opts.renderer_choice == "cpu");  // CLI beats ARTLET_RENDERER=gpu
        ARTLET_CHECK(opts.headless);                   // From ARTLET_HEADLESS=1
        ARTLET_CHECK(opts.audio_choice == "off");
        ARTLET_CHECK(opts.hw_video_choice == "0");
        ARTLET_CHECK(opts.runtime_pack_source == "bundled");
        ARTLET_CHECK(opts.data_dir_source == "auto");
        ARTLET_CHECK(opts.data_dir.string().find(home_dir.string()) == 0);
    }

    // 6. Invalid numeric flag returns clean error instead of throwing.
    {
        std::string apk_s = apk.string();
        const char* argv[] = {"artlet", apk_s.c_str(), "--width", "not-a-number"};
        RunCliOptions opts;
        std::string err;
        ARTLET_CHECK(!parse_run_args(4, argv, &opts, &err, empty_env, exe_dir));
        ARTLET_CHECK(err.find("--width") != std::string::npos);
    }

    // 7. ctl data-dir resolution via ARTLET_DATA_DIR.
    {
        fs::path ctl_dir;
        std::string err;
        auto env_with_data = [&](const char* k) -> std::optional<std::string> {
            if (std::strcmp(k, "ARTLET_DATA_DIR") == 0) return (base / "custom-data").string();
            return empty_env(k);
        };
        ARTLET_CHECK(resolve_ctl_data_dir({}, &ctl_dir, &err, env_with_data));
        ARTLET_CHECK(ctl_dir == base / "custom-data");
    }

    fs::remove_all(base);
    std::cout << "[PASS] test_cli_config_and_runtime_pack_locator\n";
}

void test_vfs_container_host_isolation() {
    namespace fs = std::filesystem;
    namespace paths = artlet::vfs::paths;

    const fs::path base = fs::temp_directory_path() /
                          ("artlet-vfs-container-" + std::to_string(static_cast<long>(::getpid())));
    fs::remove_all(base);
    const fs::path container = base / "container";
    const fs::path pack = base / "pack";
    const fs::path apk = base / "demo.apk";
    fs::create_directories(container / "host" / "secure");
    fs::create_directories(pack / "bootclasspath");
    write_touch_file(apk, "PK");
    write_touch_file(container / "host" / "secure" / "storage.key", "0123456789abcdef0123456789abcdef");
    write_touch_file(container / "artlet.sock", "sock");
    write_touch_file(container / "artlet-compat.json", "{}");
    write_touch_file(container / "device-env.json", "{\"device\":{\"model\":\"Test\"}}");

    const auto plugins = base / "plugins";
    const auto provider = plugins / "webview-system";
    const auto archive = provider / "webview.apk";
    const auto glue = provider / "lib/arm64-v8a/libwebviewchromium_plat_support.so";
    write_touch_file(archive, "APK");
    write_touch_file(glue, "lib");
    write_touch_file(provider / "private.txt");
    fs::create_directories(provider / "lib/x86_64");
    fs::create_symlink(glue, provider / "lib/x86_64" / glue.filename());
    ARTLET_CHECK(paths::install("dev.artlet.isolation", apk.string(), container.string(),
                                pack.string(), "", plugins.string(), 10042));
    const fs::path canon = fs::canonical(container);
    const char* guest_apk = "/system/app/WebView/WebView.apk";
    const char* guest_glue = "/system/app/WebView/lib/arm64-v8a/libwebviewchromium_plat_support.so";
    ARTLET_CHECK(paths::resolve(AT_FDCWD, guest_apk) == fs::canonical(archive).string());
    ARTLET_CHECK(paths::resolve(AT_FDCWD, guest_glue) == fs::canonical(glue).string());
    ARTLET_CHECK(paths::webview_guest_path(fs::canonical(archive).string()) == guest_apk);
    ARTLET_CHECK(paths::webview_guest_path(fs::canonical(glue).string()) == guest_glue);
    ARTLET_CHECK(paths::resolve(AT_FDCWD, fs::canonical(archive).c_str()).empty());
    ARTLET_CHECK(paths::resolve(AT_FDCWD, guest_apk, paths::Intent::Write).empty());
    ARTLET_CHECK(paths::resolve(AT_FDCWD, guest_glue, paths::Intent::Mutate).empty());
    ARTLET_CHECK(paths::resolve(AT_FDCWD, "/system/app/WebView/private.txt").empty());
    ARTLET_CHECK(paths::webview_guest_path(fs::canonical(provider / "private.txt").string()).empty());
    artlet::vfs::Node lib_dir;
    ARTLET_CHECK(paths::directory("/system/app/WebView/lib", &lib_dir));
    ARTLET_CHECK(lib_dir.children.size() == 1 && !paths::directory("/system/app/WebView/lib/x86_64"));
    const int provider_fd = paths::open_host(AT_FDCWD, guest_apk, O_RDONLY, 0);
    ARTLET_CHECK(provider_fd >= 0);
    ARTLET_CHECK(paths::readable_file_path(provider_fd) == fs::canonical(archive).string());
    ARTLET_CHECK(paths::readable_file_path(provider_fd, true).empty());
    ::close(provider_fd);

    // 1. App internal storage (<container>/app) and standard Android aliases are writable.
    ARTLET_CHECK(paths::resolve(AT_FDCWD, "/data/data/dev.artlet.isolation/files/a.txt",
                                paths::Intent::Mutate) == (canon / "app/files/a.txt").string());
    ARTLET_CHECK(paths::resolve(AT_FDCWD, "/data/user/0/dev.artlet.isolation/cache/b.tmp",
                                paths::Intent::Mutate) == (canon / "app/cache/b.tmp").string());
    ARTLET_CHECK(paths::resolve(AT_FDCWD, (canon / "app/shared_prefs/p.xml").c_str(),
                                paths::Intent::Mutate) == (canon / "app/shared_prefs/p.xml").string());

    // 2. Host-private paths are completely unreachable by guest VFS (neither read nor write).
    ARTLET_CHECK(paths::resolve(AT_FDCWD, canon.c_str(), paths::Intent::Read).empty());
    ARTLET_CHECK(paths::resolve(AT_FDCWD, (canon / "host").c_str(), paths::Intent::Read).empty());
    ARTLET_CHECK(paths::resolve(AT_FDCWD, (canon / "host/secure/storage.key").c_str(),
                                paths::Intent::Read).empty());
    ARTLET_CHECK(paths::resolve(AT_FDCWD, (canon / "host/secure/10042-dev.artlet.isolation/keys.bin").c_str(),
                                paths::Intent::Read).empty());
    ARTLET_CHECK(paths::resolve(AT_FDCWD, (canon / "host/aot").c_str(), paths::Intent::Read).empty());
    ARTLET_CHECK(paths::resolve(AT_FDCWD, (canon / "host/aot/base.oat").c_str(),
                                paths::Intent::Mutate).empty());
    ARTLET_CHECK(paths::resolve(AT_FDCWD, (canon / "artlet.sock").c_str(), paths::Intent::Read).empty());
    ARTLET_CHECK(paths::resolve(AT_FDCWD, (canon / "artlet-compat.json").c_str(),
                                paths::Intent::Mutate).empty());
    ARTLET_CHECK(paths::resolve(AT_FDCWD, (canon / "host/system/picker-queue.txt").c_str(),
                                paths::Intent::Mutate).empty());

    // 3. device-env.json is read-only single file; host/code/dex & lib are read-only.
    ARTLET_CHECK(!paths::resolve(AT_FDCWD, (canon / "device-env.json").c_str(),
                                 paths::Intent::Read).empty());
    ARTLET_CHECK(paths::resolve(AT_FDCWD, (canon / "device-env.json").c_str(),
                                paths::Intent::Mutate).empty());
    ARTLET_CHECK(paths::resolve(AT_FDCWD, "/data/app/dev.artlet.isolation/lib/arm64/libx.so",
                                paths::Intent::Mutate).empty());
    ARTLET_CHECK(paths::resolve(AT_FDCWD, (canon / "host/code/dex/classes.dex").c_str(),
                                paths::Intent::Mutate).empty());

    // 4. Reserved host/aot directory exists on disk and immutable accessors report exact roots.
    ARTLET_CHECK(fs::is_directory(canon / "host" / "aot"));
    ARTLET_CHECK(paths::container_root() == canon.string());
    ARTLET_CHECK(paths::host_secure_dir() == (canon / "host/secure/10042-dev.artlet.isolation").string());

    // 5. POSIX/Linux mkdir(2) returns EEXIST for existing virtual parents, data ancestors,
    //    and mounted root directories (required by mkdir -p / sentry_path_create_dir_all),
    //    while keeping unmounted host paths and read-only creation denied with EACCES.
    errno = 0;
    ARTLET_CHECK(paths::mkdir("/", 0700) == -1 && errno == EEXIST);
    errno = 0;
    ARTLET_CHECK(paths::mkdir("/data", 0700) == -1 && errno == EEXIST);
    errno = 0;
    ARTLET_CHECK(paths::mkdir("/data/user", 0700) == -1 && errno == EEXIST);
    errno = 0;
    ARTLET_CHECK(paths::mkdir("/data/user/0", 0700) == -1 && errno == EEXIST);
    errno = 0;
    ARTLET_CHECK(paths::mkdir("/data/user/0/dev.artlet.isolation", 0700) == -1 && errno == EEXIST);
    errno = 0;
    ARTLET_CHECK(paths::mkdir(canon.c_str(), 0700) == -1 && errno == EEXIST);
    errno = 0;
    ARTLET_CHECK(paths::mkdir((canon / "app").c_str(), 0700) == -1 && errno == EEXIST);
    errno = 0;
    ARTLET_CHECK(paths::mkdir((canon / "host/secure").c_str(), 0700) == -1 && errno == EACCES);
    errno = 0;
    ARTLET_CHECK(paths::mkdir("/etc", 0700) == -1 && errno == EACCES);
    errno = 0;
    ARTLET_CHECK(paths::mkdir("/data/app/dev.artlet.isolation/new_ro_dir", 0700) == -1 && errno == EACCES);
    errno = 0;
    ARTLET_CHECK(paths::rmdir("/data/user/0/dev.artlet.isolation") == -1 && errno == EACCES);

    // 6. open(O_RDONLY | O_CREAT | O_TRUNC) succeeds on writable app paths (Linux/sentry-native
    //    filelock semantics), truncates existing non-empty writable files, and still denies
    //    truncation of read-only files and hardlinks.
    {
        const char* lock_path = "/data/user/0/dev.artlet.isolation/files/run.lock";
        int fd1 = paths::open_host(AT_FDCWD, lock_path, O_RDONLY | O_CREAT | O_TRUNC, 0666);
        ARTLET_CHECK(fd1 >= 0);
        ::close(fd1);

        // Pre-populate and re-open with O_RDONLY | O_CREAT | O_TRUNC -> must truncate to 0.
        write_touch_file(canon / "app/files/run.lock", "non-empty-payload");
        ARTLET_CHECK(fs::file_size(canon / "app/files/run.lock") > 0);
        int fd2 = paths::open_host(AT_FDCWD, lock_path, O_RDONLY | O_CREAT | O_TRUNC, 0666);
        ARTLET_CHECK(fd2 >= 0);
        ::close(fd2);
        ARTLET_CHECK(fs::file_size(canon / "app/files/run.lock") == 0);

        // Read-only file must reject O_RDONLY | O_TRUNC with EACCES.
        const fs::path ro_file = canon / "app/files/ro.lock";
        write_touch_file(ro_file, "keep");
        ARTLET_CHECK(::chmod(ro_file.c_str(), 0444) == 0);
        errno = 0;
        int fd_ro = paths::open_host(AT_FDCWD, "/data/user/0/dev.artlet.isolation/files/ro.lock",
                                     O_RDONLY | O_TRUNC, 0666);
        ARTLET_CHECK(fd_ro == -1 && errno == EACCES);
        ARTLET_CHECK(fs::file_size(ro_file) == 4);
        ::chmod(ro_file.c_str(), 0644);
    }

    fs::remove_all(base);
    std::cout << "[PASS] test_vfs_container_host_isolation\n";
}

}  // namespace

int main() {
    test_vulkan_capabilities();
    test_graphics_policy();
    test_shared_frame_lifetime();
    test_pal_and_clock();
    test_json_roundtrip();
    test_control_socket_shm_and_png();
    test_snapshot_immutability_and_gesture_rpcs();
    test_frame_telemetry();
    test_swap_timeline();
    test_vsync_timeline_and_engine();
    test_resize_transition_and_blur();
    test_presented_vsync_and_dmabuf();
    test_cli_config_and_runtime_pack_locator();
    test_vfs_container_host_isolation();
    std::cout << "All Artlet MVP tests passed!\n";
    return 0;
}
