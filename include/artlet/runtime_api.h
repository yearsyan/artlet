#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Narrow, versioned C ABI separating the Artlet host engine from
// runtime backends (e.g., Host ART Runtime Pack or test backends).
// No C++ STL types, exceptions, or AOSP internal headers may cross this boundary.

#define ARTLET_RUNTIME_API_VERSION 1u

typedef enum artlet_status_t {
    ARTLET_OK = 0,
    ARTLET_ERR_INVALID_ARG = 1,
    ARTLET_ERR_NOT_FOUND = 2,
    ARTLET_ERR_UNSUPPORTED = 3,
    ARTLET_ERR_RUNTIME_INIT = 4,
    ARTLET_ERR_EXECUTION = 5,
    ARTLET_ERR_TIMEOUT = 6,
    ARTLET_ERR_IO = 7,
} artlet_status_t;

typedef enum artlet_pixel_format_t {
    ARTLET_PIXEL_FORMAT_RGBA8888 = 1,
} artlet_pixel_format_t;

typedef enum artlet_clock_mode_t {
    ARTLET_CLOCK_REALTIME = 0,
    ARTLET_CLOCK_CONTROLLED = 1,
} artlet_clock_mode_t;

typedef enum artlet_idle_mode_t {
    ARTLET_IDLE_MAIN = 0,
    ARTLET_IDLE_FRAME = 1,
    ARTLET_IDLE_UI = 2,
    ARTLET_IDLE_TEST = 3,
    ARTLET_IDLE_STABLE = 4,
} artlet_idle_mode_t;

typedef struct artlet_buffer_desc_t {
    uint32_t width;
    uint32_t height;
    uint32_t stride;
    artlet_pixel_format_t format;
    uint64_t usage;
} artlet_buffer_desc_t;

typedef struct artlet_runtime_config_t {
    uint32_t api_version;
    const char* runtime_pack_dir;   // Optional for mock backend; required for ART backend
    const char* data_dir;           // Isolated per-instance app data directory
    const char* target_path;        // APK path
    const char* entry_class;        // Optional Activity class override
    uint32_t display_width;
    uint32_t display_height;
    uint32_t display_dpi;
    uint32_t logical_uid;           // Android logical UID (must be >= 10000 for apps)
    uint32_t headless;              // Non-zero for headless mode
    artlet_clock_mode_t clock_mode;
} artlet_runtime_config_t;

typedef struct artlet_frame_metadata_t {
    uint64_t frame_id;
    uint64_t tree_version;
    uint64_t input_sequence;
    int64_t timestamp_ns;
    artlet_buffer_desc_t buffer;
} artlet_frame_metadata_t;

typedef struct artlet_idle_report_t {
    uint32_t is_idle;
    uint64_t last_committed_frame;
    uint64_t last_input_sequence;
    const char* reason;             // Static or backend-owned diagnostic string
} artlet_idle_report_t;

#ifdef __cplusplus
}
#endif
