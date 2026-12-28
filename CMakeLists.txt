cmake_minimum_required(VERSION 3.22)
project(artlet VERSION 0.1.21 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

option(ARTLET_BUILD_TESTS "Build Artlet unit and integration tests" ON)
option(ARTLET_BUILD_GRAPHICS_PROBE "Build standalone EGL/GLES graphics probe" ON)
option(ARTLET_ENABLE_SDL "Enable optional SDL3 interactive desktop window" OFF)
option(ARTLET_SYNC_COMPILE_COMMANDS "Sync compile_commands.json to source root for clangd" ON)
option(ARTLET_ENABLE_SANITIZERS "Enable AddressSanitizer and UndefinedBehaviorSanitizer" OFF)

add_library(artlet_warnings INTERFACE)
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
    target_compile_options(artlet_warnings INTERFACE
        -Wall -Wextra -Wpedantic -Wno-unused-parameter
    )
    if(ARTLET_ENABLE_SANITIZERS)
        target_compile_options(artlet_warnings INTERFACE
            -fsanitize=address,undefined
            -fno-omit-frame-pointer
            -fno-optimize-sibling-calls
        )
        target_link_options(artlet_warnings INTERFACE
            -fsanitize=address,undefined
        )
    endif()
elseif(ARTLET_ENABLE_SANITIZERS)
    message(WARNING "ARTLET_ENABLE_SANITIZERS is only supported on Clang/GCC")
endif()

set(ARTLET_PAL src/platform/pal_posix.cpp)
if(APPLE)
    if(NOT CMAKE_SYSTEM_NAME STREQUAL "Darwin" OR NOT CMAKE_SYSTEM_PROCESSOR MATCHES "^(arm64|aarch64)$"
       OR (CMAKE_OSX_ARCHITECTURES AND NOT CMAKE_OSX_ARCHITECTURES STREQUAL "arm64"))
        message(FATAL_ERROR "Artlet requires a native macOS arm64 build on Apple Silicon")
    endif()
    list(APPEND ARTLET_PAL src/platform/pal_darwin.cpp)
    set(ARTLET_JNI_PLATFORM darwin)
else()
    list(APPEND ARTLET_PAL src/platform/pal_linux.cpp)
    set(ARTLET_JNI_PLATFORM linux)
endif()

# Single process-wide shared graphics library (HostEglLayer, HostGlesDispatch,
# HostSurfaceRegistry, HostSurfaceTextureRegistry) linked by BOTH artlet_core and
# libartlet_nb.so so Java OpenGL/SurfaceView and Guest NDK libEGL/libGLES share ONE state.
add_library(artlet_gfx SHARED
    src/graphics/graphics_policy.cpp
    src/guest/ndk/vulkan_host.cpp
    src/platform/startup_trace.cpp
    # One view for the ART executable, shell and dynamically loaded NativeBridge.
    src/guest/proc_maps.cpp
    src/platform/virtual_files.cpp
    src/platform/app_paths.cpp
    src/platform/obb.cpp
    src/platform/obb_fat.cpp
    src/platform/obb_zip.cpp
    src/platform/shared_region.cpp
    src/platform/documents.cpp
    src/platform/proc_nodes.cpp
    src/platform/resource_limits.cpp
    src/platform/process_metrics.cpp
    src/platform/guest_session.cpp
    src/platform/thread_scheduling.cpp
    src/guest/abi/bionic_accounts.cpp
    src/platform/file_policy.cpp
    src/platform/system_properties.cpp
    src/graphics/host_surface_registry.cpp
    src/graphics/surface_transaction.cpp
    src/graphics/host_gles_dispatch.cpp
    src/graphics/host_egl.cpp
    src/graphics/webview_functor.cpp
    src/graphics/gles_frame.cpp
    src/graphics/host_surface_texture.cpp
    src/graphics/hardware_buffer.cpp
)
target_include_directories(artlet_gfx PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_CURRENT_SOURCE_DIR}/src
)
target_link_libraries(artlet_gfx PUBLIC
    artlet_warnings
    ${CMAKE_DL_LIBS}
)
set_target_properties(artlet_gfx PROPERTIES
    OUTPUT_NAME "artlet_gfx"
)

add_library(artlet_core STATIC
    ${ARTLET_PAL}
    src/platform/memory_watchdog.cpp
    src/graphics/debug_overlay.cpp
    src/graphics/framebuffer.cpp
    src/graphics/frame_telemetry.cpp
    src/graphics/host_vsync.cpp
    src/graphics/resize_transition.cpp
    src/graphics/snapshot_image.cpp
    src/agent/json.cpp
    src/agent/ui_selector.cpp
    src/agent/control_server.cpp
    src/shell/virtual_fs.cpp
    src/shell/virtual_shell.cpp
    src/shell/shell_host.cpp
    src/adb/adb_device_server.cpp
    src/adb/h264_ipcm.cpp
    src/adb/scrcpy_bridge.cpp
    src/media/video_codec.cpp
    src/media/ingest/amf0.cpp
    src/media/ingest/rtmp_session.cpp
    src/runtime/backend.cpp
    src/runtime/runtime_pack.cpp
    src/runtime/art_backend.cpp
    src/runtime/art_vm.cpp
    src/runtime/virtual_files_jni.cpp
    src/runtime/virtual_nio.cpp
    src/runtime/framework_paths.cpp
    src/runtime/art_jni.cpp
    src/runtime/debug_process_jni.cpp
    src/runtime/display_capabilities_jni.cpp
    src/runtime/media_capabilities_jni.cpp
    src/runtime/camera/camera_metadata.cpp
    src/runtime/camera/camera_metadata_jni.cpp
    src/runtime/camera/camera_surface_jni.cpp
    src/runtime/camera/static_frame_source.cpp
    src/runtime/camera/live_frame_source.cpp
    src/runtime/camera/camera_frame_router.cpp
    src/runtime/camera/camera_ingest.cpp
    src/runtime/media/image_reader_queue.cpp
    src/runtime/media/image_reader_jni.cpp
    src/runtime/hardware_buffer_jni.cpp
    src/runtime/media_codec_jni.cpp
    src/runtime/shared_memory_jni.cpp
    src/runtime/audio_jni.cpp
    src/runtime/surface_control_jni.cpp
    src/runtime/opengl_jni.cpp
    src/runtime/gles20_30_jni.cpp
    src/runtime/art_input.cpp
    src/runtime/art_ui.cpp
    src/cli/cli_config.cpp
)

target_include_directories(artlet_core PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_CURRENT_SOURCE_DIR}/src
)

target_link_libraries(artlet_core PUBLIC
    artlet_gfx
    artlet_warnings
    ${CMAKE_DL_LIBS}
)
target_compile_definitions(artlet_core PUBLIC
    ARTLET_VERSION_STRING="${PROJECT_VERSION}"
)

find_package(Threads REQUIRED)
target_link_libraries(artlet_gfx PUBLIC Threads::Threads)
target_link_libraries(artlet_core PUBLIC Threads::Threads)

option(ARTLET_HW_VIDEO "Enable native hardware AVC/HEVC for scrcpy and MediaCodec" ON)
target_compile_definitions(artlet_core PRIVATE ARTLET_HW_VIDEO=$<BOOL:${ARTLET_HW_VIDEO}>)
target_sources(artlet_core PRIVATE src/media/video_bitstream.cpp src/media/video_pixels.cpp)
if(ARTLET_HW_VIDEO)
    if(APPLE)
        target_sources(artlet_core PRIVATE src/media/video_videotoolbox.cpp)
        target_link_libraries(artlet_core PRIVATE "-framework VideoToolbox" "-framework CoreMedia"
                              "-framework CoreVideo" "-framework CoreFoundation")
    else()
        target_sources(artlet_core PRIVATE src/media/video_nvidia.cpp src/media/video_intel.cpp)
        target_include_directories(artlet_core SYSTEM PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/third_party/video")
    endif()
endif()

option(ARTLET_AUDIO_DECODING "Enable native OpenSL ES and SoundPool audio decoding" ON)
add_library(artlet_audio_decoder STATIC src/media/audio_decoder.cpp)
target_include_directories(artlet_audio_decoder PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(artlet_audio_decoder PUBLIC ARTLET_AUDIO_DECODING=$<BOOL:${ARTLET_AUDIO_DECODING}>)
target_link_libraries(artlet_audio_decoder PRIVATE artlet_warnings)
set_target_properties(artlet_audio_decoder PROPERTIES CXX_VISIBILITY_PRESET hidden)
if(ARTLET_AUDIO_DECODING)
    add_subdirectory(src/media/codecs)
    target_sources(artlet_audio_decoder PRIVATE src/media/audio_aac.cpp src/media/audio_xiph.cpp)
    if(APPLE)
        target_sources(artlet_audio_decoder PRIVATE src/media/audio_darwin.cpp)
    else()
        target_sources(artlet_audio_decoder PRIVATE src/media/audio_linux.cpp)
    endif()
    target_link_libraries(artlet_audio_decoder PRIVATE artlet_audio_codecs)
endif()

if(APPLE)
    # Like startup_trace, the priority table must be shared by the host and NativeBridge.
    target_sources(artlet_gfx PRIVATE src/platform/thread_priority_darwin.cpp)
    enable_language(OBJCXX)
    set_target_properties(artlet_gfx PROPERTIES OBJCXX_STANDARD 20)
    target_sources(artlet_gfx PRIVATE src/graphics/hardware_buffer_metal.mm)
    set_source_files_properties(src/graphics/hardware_buffer_metal.mm PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
    target_link_libraries(artlet_gfx PRIVATE "-framework Foundation" "-framework Metal")
    set_target_properties(artlet_core PROPERTIES OBJCXX_STANDARD 20)
    target_sources(artlet_core PRIVATE
        src/graphics/metal_frame.mm
        src/runtime/darwin_os.cpp
        src/runtime/file_observer_darwin.cpp
    )
    set_source_files_properties(src/graphics/metal_frame.mm PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
    target_link_libraries(artlet_core PUBLIC "-framework Foundation" "-framework Metal" "-framework IOSurface")
elseif(UNIX AND NOT APPLE)
    target_sources(artlet_core PRIVATE src/graphics/dmabuf_frame.cpp)
endif()

# ART is loaded from the Runtime Pack. Compilation needs JNI headers only,
# including with a headless JDK where FindJNI cannot find AWT or libjvm.
find_package(JNI QUIET)
if(NOT JNI_FOUND)
    set(ARTLET_JDK_HOME "$ENV{JAVA_HOME}")
    if(NOT EXISTS "${ARTLET_JDK_HOME}/include/jni.h")
        find_program(ARTLET_JAVAC javac)
        if(ARTLET_JAVAC)
            get_filename_component(ARTLET_JAVAC_REAL "${ARTLET_JAVAC}" REALPATH)
            get_filename_component(ARTLET_JDK_BIN "${ARTLET_JAVAC_REAL}" DIRECTORY)
            get_filename_component(ARTLET_JDK_HOME "${ARTLET_JDK_BIN}" DIRECTORY)
        endif()
    endif()
    if(NOT EXISTS "${ARTLET_JDK_HOME}/include/jni.h" OR
       NOT EXISTS "${ARTLET_JDK_HOME}/include/${ARTLET_JNI_PLATFORM}/jni_md.h")
        message(FATAL_ERROR "JNI headers are required. Set JAVA_HOME to a JDK with include/jni.h and include/${ARTLET_JNI_PLATFORM}/jni_md.h")
    endif()
    set(JNI_INCLUDE_DIRS "${ARTLET_JDK_HOME}/include" "${ARTLET_JDK_HOME}/include/${ARTLET_JNI_PLATFORM}")
endif()
target_include_directories(artlet_core PRIVATE ${JNI_INCLUDE_DIRS})

add_executable(artlet
    src/cli/main.cpp
)
target_compile_definitions(artlet PRIVATE
    ARTLET_BUILD_HW_VIDEO=$<BOOL:${ARTLET_HW_VIDEO}>
    ARTLET_BUILD_AUDIO_DECODING=$<BOOL:${ARTLET_AUDIO_DECODING}>
)
target_link_libraries(artlet PRIVATE artlet_core)
if(APPLE)
    set_target_properties(artlet PROPERTIES BUILD_RPATH "@loader_path")
else()
    set_target_properties(artlet PROPERTIES BUILD_RPATH "$ORIGIN")
endif()

if(ARTLET_ENABLE_SDL)
    find_package(SDL3 CONFIG REQUIRED)
    if(TARGET SDL3::SDL3)
        set(ARTLET_SDL_TARGET SDL3::SDL3)
    elseif(TARGET sdl::sdl)
        set(ARTLET_SDL_TARGET sdl::sdl)
    else()
        message(FATAL_ERROR "SDL3 found, but neither SDL3::SDL3 nor sdl::sdl target exists")
    endif()
    target_sources(artlet PRIVATE src/graphics/sdl_window.cpp src/audio/sdl_audio.cpp)
    target_compile_definitions(artlet PRIVATE ARTLET_ENABLE_SDL=1)
    target_link_libraries(artlet PRIVATE ${ARTLET_SDL_TARGET})
    if(APPLE)
        enable_language(OBJCXX)
        set_source_files_properties(src/graphics/host_vsync_darwin.mm src/graphics/metal_presenter.mm
            src/platform/darwin_scroll.mm PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
        target_sources(artlet PRIVATE src/graphics/host_vsync_darwin.mm src/graphics/metal_presenter.mm
            src/platform/darwin_scroll.mm)
        target_link_libraries(artlet PRIVATE "-framework Cocoa" "-framework QuartzCore" "-framework CoreVideo")
        set_target_properties(artlet PROPERTIES OBJCXX_STANDARD 20)
    elseif(UNIX AND NOT APPLE)
        target_sources(artlet PRIVATE src/graphics/host_vsync_linux.cpp src/graphics/gl_presenter.cpp)
    endif()

    if(APPLE AND ARTLET_BUILD_TESTS)
        # The test executable accepts process-local AppKit events via stdin.
        # No automation code or extra input channel is linked into the CLI.
        add_executable(artlet-sdl-test EXCLUDE_FROM_ALL src/cli/main.cpp src/cli/prepare_macos.cpp
            src/audio/sdl_audio.cpp src/graphics/sdl_window.cpp src/graphics/host_vsync_darwin.mm
            src/graphics/metal_presenter.mm src/platform/darwin_scroll.mm tests/darwin_sdl_driver.mm)
        target_compile_definitions(artlet-sdl-test PRIVATE ARTLET_ENABLE_SDL=1 ARTLET_SDL_TEST_DRIVER=1)
        target_link_libraries(artlet-sdl-test PRIVATE artlet_core ${ARTLET_SDL_TARGET}
            "-framework Cocoa" "-framework QuartzCore" "-framework CoreVideo")
        set_target_properties(artlet-sdl-test PROPERTIES OBJCXX_STANDARD 20)
        add_dependencies(artlet-sdl-test artlet)
    endif()
endif()

# Lightweight host JNI libraries loaded by Android 17 bootclasspath classes
# (android.util.StatsLog -> libstats_jni.so, android.net.NetworkUtils -> libframework-connectivity-jni.so).
add_library(media_jni SHARED src/runtime/media_jni_stub.cpp)
add_library(soundpool SHARED src/runtime/soundpool_jni.cpp)
target_link_libraries(soundpool PRIVATE artlet_audio_decoder artlet_warnings Threads::Threads)
set_target_properties(soundpool PROPERTIES CXX_VISIBILITY_PRESET hidden VISIBILITY_INLINES_HIDDEN ON)
add_library(stats_jni SHARED src/runtime/stats_jni_stub.cpp)
add_library(audioeffect_jni SHARED src/runtime/audioeffect_jni_stub.cpp)
add_library(rs_jni SHARED src/runtime/rs_jni_stub.cpp)
add_library(framework_connectivity_jni SHARED src/runtime/connectivity_jni.cpp)
set_target_properties(framework_connectivity_jni PROPERTIES OUTPUT_NAME "framework-connectivity-jni")
target_link_libraries(framework_connectivity_jni PRIVATE artlet_warnings Threads::Threads resolv)
add_library(framework_connectivity_t_jni SHARED src/runtime/connectivity_t_jni.cpp)
set_target_properties(framework_connectivity_t_jni PROPERTIES OUTPUT_NAME "framework-connectivity-tiramisu-jni")
target_link_libraries(framework_connectivity_t_jni PRIVATE artlet_warnings framework_connectivity_jni)
foreach(jni_lib IN ITEMS media_jni soundpool stats_jni rs_jni audioeffect_jni framework_connectivity_jni framework_connectivity_t_jni)
    target_include_directories(${jni_lib} PRIVATE ${JNI_INCLUDE_DIRS})
    add_dependencies(artlet ${jni_lib})
endforeach()

# NativeBridge v9 and ELF source/mapping primitives are shared by both hosts.
enable_language(ASM)
add_library(artlet_guest STATIC
    src/platform/guest_memory_posix.cpp
    src/guest/abi/bionic_mutex.cpp
    src/guest/abi/guest_tls.cpp
    src/guest/elf/apk_elf_source.cpp
    src/guest/elf/elf_android_packed.cpp
    src/guest/guest_module.cpp
    src/guest/abi/bionic_system.cpp
    src/guest/abi/bionic_timer.cpp
    src/guest/abi/bionic_callbacks.cpp
    src/guest/abi/bionic_search.cpp
    src/guest/abi/bionic_getopt.cpp
    src/guest/abi/bionic_diagnostics.cpp
    src/guest/abi/bionic_terminal.cpp
    src/guest/abi/bionic_session.cpp
    src/guest/abi/bionic_timezone.cpp
    src/guest/abi/bionic_trace.cpp
    src/guest/abi/bionic_stdio.cpp
    src/guest/abi/bionic_format.cpp
    src/guest/abi/bionic_iconv.cpp
    src/guest/abi/bionic_files.cpp
    src/guest/abi/bionic_walk.cpp
    src/guest/abi/bionic_mounts.cpp
    src/guest/abi/bionic_fts.cpp
    src/guest/abi/bionic_netdb.cpp
    src/guest/abi/bionic_hosts.cpp
    src/guest/abi/bionic_dns.cpp
    src/guest/abi/bionic_resolver.cpp
    src/guest/abi/bionic_pipe.cpp
    src/guest/abi/bionic_sem.cpp
    src/guest/libdl.cpp
    src/guest/unload.cpp
    src/guest/dlext.cpp
    src/guest/linker_namespace.cpp
    src/guest/ndk/android_audio.cpp
    src/guest/ndk/opensl_interfaces.cpp
    src/guest/ndk/opensl_configuration.cpp
    src/guest/ndk/opensl_stream.cpp
    src/guest/ndk/opensl_media.cpp
    src/guest/ndk/opensl_encoded.cpp
    src/guest/ndk/android_aaudio.cpp
    src/guest/ndk/android_media_drm.cpp
    src/guest/ndk/android_media_format.cpp
    src/guest/ndk/android_media_codec.cpp
    src/guest/ndk/aaudio_stream.cpp
    src/guest/ndk/android_activity.cpp
    src/guest/ndk/android_sensors.cpp
    src/guest/ndk/android_gles.cpp
    src/guest/ndk/android_egl.cpp
    src/guest/ndk/android_vulkan.cpp
    src/guest/ndk/vulkan_extensions.cpp
    src/guest/ndk/vulkan_pipeline_cache.cpp
    src/guest/ndk/vulkan_buffer.cpp
    src/guest/ndk/vulkan_transfer.cpp
    src/guest/ndk/vulkan_wsi.cpp
    src/guest/ndk/android_native_window.cpp
    src/guest/ndk/android_surface_control.cpp
    src/guest/ndk/android_graphics.cpp
    src/guest/ndk/android_bitmap.cpp
    src/guest/ndk/android_shared_memory.cpp
    src/guest/ndk/android_storage.cpp
    src/guest/ndk/android_input_receiver.cpp
    src/guest/ndk/android_runtime.cpp
    src/guest/ndk/android_sync_and_nativehelper.cpp
    src/guest/ndk/android_system_apis.cpp
    src/guest/ndk/android_icu.cpp
)
target_include_directories(artlet_guest PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_CURRENT_SOURCE_DIR}/src
)
target_include_directories(artlet_guest PRIVATE ${JNI_INCLUDE_DIRS})
# Only the Vulkan declarations are needed. Load a driver on demand so APKs
# using GLES continue to run on installations without a Vulkan loader.
find_path(ARTLET_VULKAN_HEADERS vulkan/vulkan_android.h)
if(NOT ARTLET_VULKAN_HEADERS)
    include(FetchContent)
    FetchContent_Declare(artlet_vulkan_headers
        URL https://codeload.github.com/KhronosGroup/Vulkan-Headers/tar.gz/refs/tags/v1.3.296
        URL_HASH SHA256=e204e0b3c19f622d197df945737f5db913d6621830999b8578d34e80a7c90585
        SOURCE_SUBDIR headers_only)
    FetchContent_MakeAvailable(artlet_vulkan_headers)
    set(ARTLET_VULKAN_HEADERS "${artlet_vulkan_headers_SOURCE_DIR}/include")
endif()
target_include_directories(artlet_guest SYSTEM PRIVATE ${ARTLET_VULKAN_HEADERS})
target_include_directories(artlet_gfx SYSTEM PRIVATE ${ARTLET_VULKAN_HEADERS})
find_package(ZLIB REQUIRED)
target_link_libraries(artlet_guest PRIVATE artlet_audio_decoder ZLIB::ZLIB)
target_link_libraries(artlet_guest PUBLIC artlet_gfx artlet_warnings ${CMAKE_DL_LIBS} Threads::Threads resolv)
target_link_libraries(artlet_guest PRIVATE framework_connectivity_jni)
if(APPLE)
    # The only Android native execution backend on Apple Silicon.
    find_path(CAPSTONE_INCLUDE_DIR capstone/capstone.h REQUIRED)
    find_file(CAPSTONE_ARCHIVE libcapstone.a PATH_SUFFIXES lib REQUIRED)
    target_sources(artlet_guest PRIVATE
        src/guest/elf/aarch64_image.cpp
        src/guest/rewriter/code.cpp
        src/guest/rewriter/gateway.S
        src/guest/rewriter/rewriter.cpp
        src/guest/rewriter/loader.cpp
        src/guest/rewriter/jni.cpp
        src/guest/rewriter/imports.cpp
        src/guest/rewriter/platform.cpp
        src/guest/rewriter/threads.cpp
        src/guest/rewriter/io.cpp
        src/guest/rewriter/net.cpp
        src/guest/translate/aapcs64.cpp
    )
    target_include_directories(artlet_guest SYSTEM PRIVATE ${CAPSTONE_INCLUDE_DIR})
    target_link_libraries(artlet_guest PUBLIC ${CAPSTONE_ARCHIVE})
    set_target_properties(artlet_guest PROPERTIES CXX_VISIBILITY_PRESET hidden)
else()
    target_sources(artlet_guest PRIVATE
        src/guest/abi/bionic_libc_ext.cpp
        src/guest/abi/bionic_pthread.cpp
        src/guest/abi/bionic_setjmp.cpp
        src/guest/abi/bionic_setjmp_x86_64.S
        src/guest/abi/bionic_signal.cpp
        src/guest/guest_abi.cpp
        src/guest/guest_loader.cpp
    )
endif()

if(APPLE)
    target_sources(artlet PRIVATE src/cli/prepare_macos.cpp)
    add_custom_target(artlet-prepare COMMAND $<TARGET_FILE:artlet> prepare
        DEPENDS artlet COMMENT "Check installed macOS host libraries" VERBATIM)
endif()

add_library(artlet_nb SHARED
    src/guest/native_bridge_adapter.cpp
    ${ARTLET_PAL}
)
set_target_properties(artlet_nb PROPERTIES
    OUTPUT_NAME "artlet_nb"
    CXX_VISIBILITY_PRESET hidden
)
if(APPLE)
    set_target_properties(artlet_nb PROPERTIES BUILD_WITH_INSTALL_RPATH ON INSTALL_RPATH "@loader_path")
else()
    set_target_properties(artlet_nb PROPERTIES BUILD_RPATH "$ORIGIN")
endif()
target_include_directories(artlet_nb PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_CURRENT_SOURCE_DIR}/src
)
target_include_directories(artlet_nb PRIVATE ${JNI_INCLUDE_DIRS})
target_link_libraries(artlet_nb PRIVATE
    artlet_guest
    artlet_warnings
    ${CMAKE_DL_LIBS}
    Threads::Threads
)
add_dependencies(artlet artlet_nb)

# Build the lightweight Artlet Java host framework into artlet-framework.jar next to the CLI
# binary when javac and the Android SDK are available.
file(GLOB_RECURSE ARTLET_JAVA_SRCS CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/java/src/*.java"
    "${CMAKE_CURRENT_SOURCE_DIR}/java/compile-stubs/*.java"
)
option(ARTLET_BUILD_FRAMEWORK "Build the Java host framework for APKs (requires Android SDK)" ON)
if(ARTLET_JAVA_SRCS AND ARTLET_BUILD_FRAMEWORK)
    set(ARTLET_FRAMEWORK_JAR "${CMAKE_CURRENT_BINARY_DIR}/artlet-framework.jar")
    add_custom_command(
        OUTPUT "${ARTLET_FRAMEWORK_JAR}"
        COMMAND bash "${CMAKE_CURRENT_SOURCE_DIR}/java/build.sh" "${ARTLET_FRAMEWORK_JAR}"
        DEPENDS ${ARTLET_JAVA_SRCS} "${CMAKE_CURRENT_SOURCE_DIR}/java/build.sh"
        COMMENT "Building Artlet Java host framework JAR (artlet-framework.jar)"
        VERBATIM
    )
    add_custom_target(artlet_framework_jar ALL DEPENDS "${ARTLET_FRAMEWORK_JAR}")
    add_dependencies(artlet artlet_framework_jar)
endif()

if(ARTLET_BUILD_GRAPHICS_PROBE)
    find_package(PkgConfig QUIET)
    if(PkgConfig_FOUND)
        pkg_check_modules(EGL QUIET egl)
        pkg_check_modules(GLESV2 QUIET glesv2)
    endif()
    if(EGL_FOUND AND GLESV2_FOUND)
        add_executable(artlet-graphics-probe
            src/graphics/graphics_probe.cpp
        )
        target_include_directories(artlet-graphics-probe PRIVATE
            ${EGL_INCLUDE_DIRS}
            ${GLESV2_INCLUDE_DIRS}
        )
        target_link_libraries(artlet-graphics-probe PRIVATE
            artlet_core
            ${EGL_LIBRARIES}
            ${GLESV2_LIBRARIES}
        )
        if(APPLE)
            set_target_properties(artlet-graphics-probe PROPERTIES BUILD_RPATH "@loader_path")
        else()
            set_target_properties(artlet-graphics-probe PROPERTIES BUILD_RPATH "$ORIGIN")
        endif()
    else()
        message(STATUS "EGL/GLESv2 pkg-config modules not found; skipping artlet-graphics-probe")
    endif()
endif()

if(ARTLET_BUILD_TESTS)
    enable_testing()
    add_executable(artlet_buffer_tests tests/test_hardware_buffer.cpp)
    target_link_libraries(artlet_buffer_tests PRIVATE artlet_gfx)
    add_test(NAME artlet_buffer_tests COMMAND artlet_buffer_tests)
    set_tests_properties(artlet_buffer_tests PROPERTIES TIMEOUT 15)
    add_executable(artlet_buffer_gpu_tests tests/test_hardware_buffer_gpu.cpp)
    target_link_libraries(artlet_buffer_gpu_tests PRIVATE artlet_gfx)
    add_test(NAME artlet_buffer_gpu_tests COMMAND artlet_buffer_gpu_tests)
    set_tests_properties(artlet_buffer_gpu_tests PROPERTIES TIMEOUT 30 SKIP_RETURN_CODE 77)
    add_executable(artlet_vulkan_tests tests/test_vulkan.cpp)
    target_link_libraries(artlet_vulkan_tests PRIVATE artlet_guest artlet_core)
    target_include_directories(artlet_vulkan_tests SYSTEM PRIVATE ${ARTLET_VULKAN_HEADERS})
    add_test(NAME artlet_vulkan_tests COMMAND artlet_vulkan_tests)
    set_tests_properties(artlet_vulkan_tests PROPERTIES TIMEOUT 30)
    add_executable(artlet_transaction_tests tests/test_surface_transaction.cpp)
    target_link_libraries(artlet_transaction_tests PRIVATE artlet_gfx)
    add_test(NAME artlet_transaction_tests COMMAND artlet_transaction_tests)
    set_tests_properties(artlet_transaction_tests PROPERTIES TIMEOUT 15)

    add_executable(artlet_video_tests tests/test_video.cpp)
    target_link_libraries(artlet_video_tests PRIVATE artlet_core)
    add_test(NAME artlet_video_tests COMMAND artlet_video_tests)
    add_test(NAME artlet_video_disabled COMMAND artlet_video_tests --disabled)
    set_tests_properties(artlet_video_disabled PROPERTIES ENVIRONMENT "ARTLET_HW_VIDEO=0")
    add_executable(artlet_tests
        tests/test_mvp.cpp
        tests/fake_backend.cpp
    )
    target_link_libraries(artlet_tests PRIVATE artlet_core)
    target_include_directories(artlet_tests SYSTEM PRIVATE ${ARTLET_VULKAN_HEADERS})
    if(APPLE)
        set_target_properties(artlet_tests PROPERTIES BUILD_RPATH "@loader_path")
    else()
        set_target_properties(artlet_tests PROPERTIES BUILD_RPATH "$ORIGIN")
    endif()
    add_test(NAME artlet_mvp_tests COMMAND artlet_tests)

    add_executable(artlet_adb_shell_tests
        tests/test_adb_shell.cpp
        tests/fake_backend.cpp
    )
    target_link_libraries(artlet_adb_shell_tests PRIVATE artlet_core)
    if(APPLE)
        set_target_properties(artlet_adb_shell_tests PROPERTIES BUILD_RPATH "@loader_path")
    else()
        set_target_properties(artlet_adb_shell_tests PROPERTIES BUILD_RPATH "$ORIGIN")
    endif()
    add_test(NAME artlet_adb_shell_tests COMMAND artlet_adb_shell_tests)

    if(ARTLET_AUDIO_DECODING)
        add_executable(artlet_audio_decoder_tests tests/test_audio_decoder.cpp)
        target_link_libraries(artlet_audio_decoder_tests PRIVATE artlet_guest)
        add_test(NAME artlet_audio_decoder_tests COMMAND artlet_audio_decoder_tests)
        set_tests_properties(artlet_audio_decoder_tests PROPERTIES TIMEOUT 10)
    endif()

    add_executable(artlet_aaudio_tests tests/test_aaudio.cpp)
    target_link_libraries(artlet_aaudio_tests PRIVATE artlet_guest artlet_core)
    add_test(NAME artlet_aaudio_tests COMMAND artlet_aaudio_tests)
    set_tests_properties(artlet_aaudio_tests PROPERTIES TIMEOUT 10)

    if(APPLE)
        add_executable(artlet_rewriter_tests
            tests/rewriter/test_rewriter.cpp
            tests/rewriter/kernels.S
            ${ARTLET_PAL}
        )
        target_link_libraries(artlet_rewriter_tests PRIVATE artlet_guest)
        add_test(NAME artlet_rewriter_tests COMMAND artlet_rewriter_tests)
        add_executable(artlet_a64_inspect tests/rewriter/inspect.cpp ${ARTLET_PAL})
        target_link_libraries(artlet_a64_inspect PRIVATE artlet_guest)
    else()
        add_executable(artlet_guest_tests
            tests/test_guest_loader.cpp
        )
        target_link_libraries(artlet_guest_tests PRIVATE artlet_guest artlet_core)
        target_include_directories(artlet_guest_tests SYSTEM PRIVATE ${ARTLET_VULKAN_HEADERS})
        set_target_properties(artlet_guest_tests PROPERTIES BUILD_RPATH "$ORIGIN")
        add_test(NAME artlet_guest_tests COMMAND artlet_guest_tests)
        add_test(NAME artlet_no_vulkan_driver COMMAND artlet_guest_tests --no-vulkan-driver)
        set_tests_properties(artlet_no_vulkan_driver PROPERTIES
            ENVIRONMENT "VK_DRIVER_FILES=/dev/null;VK_ICD_FILENAMES=/dev/null")
    endif()
endif()

option(ARTLET_ENABLE_ARM64_TRANSLATION "Enable ARM64->x86_64 Dynarmic binary translation" OFF)
if(ARTLET_ENABLE_ARM64_TRANSLATION AND NOT APPLE AND TARGET artlet_guest)
    add_subdirectory(src/guest/translate)
    set_target_properties(artlet_translate PROPERTIES POSITION_INDEPENDENT_CODE ON)
    target_link_libraries(artlet_nb PRIVATE artlet_translate)
    target_compile_definitions(artlet_nb PRIVATE ARTLET_ENABLE_ARM64_TRANSLATION=1)
    target_compile_definitions(artlet PRIVATE ARTLET_BUILD_ARM64_TRANSLATION=1)
endif()

if(ARTLET_BUILD_TESTS AND (APPLE OR TARGET artlet_translate))
    add_executable(artlet_arm64_compat_tests tests/test_arm64_compat.cpp)
    if(APPLE)
        target_link_libraries(artlet_arm64_compat_tests PRIVATE artlet_guest artlet_core)
    else()
        target_link_libraries(artlet_arm64_compat_tests PRIVATE artlet_translate artlet_core)
    endif()
    find_package(ZLIB REQUIRED)
    target_link_libraries(artlet_arm64_compat_tests PRIVATE ZLIB::ZLIB)
    add_test(NAME artlet_arm64_compat_tests COMMAND artlet_arm64_compat_tests)
    set_tests_properties(artlet_arm64_compat_tests PROPERTIES TIMEOUT 10)
endif()

# Sync compile_commands.json to source root for clangd when building out-of-tree.
if(ARTLET_SYNC_COMPILE_COMMANDS AND CMAKE_EXPORT_COMPILE_COMMANDS
   AND CMAKE_GENERATOR MATCHES "Ninja|Unix Makefiles"
   AND NOT "${CMAKE_BINARY_DIR}" STREQUAL "${CMAKE_SOURCE_DIR}")
    add_custom_target(sync_compile_commands ALL
        COMMAND "${CMAKE_COMMAND}" -E copy_if_different
            "${CMAKE_BINARY_DIR}/compile_commands.json"
            "${CMAKE_SOURCE_DIR}/compile_commands.json"
        COMMENT "Syncing compile_commands.json to source root for clangd"
        VERBATIM
    )
endif()
