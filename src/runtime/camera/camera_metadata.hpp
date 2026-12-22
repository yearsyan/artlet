#pragma once

#include <jni.h>

#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace artlet::runtime::art::camera {

enum class MetadataType : int32_t {
    Byte = 0,
    Int32 = 1,
    Float = 2,
    Int64 = 3,
    Double = 4,
    Rational = 5,
};

struct TagDefinition {
    uint32_t tag = 0;
    MetadataType type = MetadataType::Byte;
    std::string_view name;
};

size_t metadata_type_element_size(MetadataType type);
const TagDefinition* find_tag_by_name(std::string_view name);
const TagDefinition* find_tag_by_id(uint32_t tag);

struct MetadataStore {
    int64_t vendor_id = 0x7fffffffffffffffLL;  // CAMERA_METADATA_INVALID_VENDOR_ID
    std::map<uint32_t, std::vector<uint8_t>> entries;

    size_t estimated_buffer_size() const;
};

// Registers all 20 JNI native methods for android.hardware.camera2.impl.CameraMetadataNative.
bool register_camera_metadata_jni(JNIEnv* env, std::string* error);

// Clears any remaining metadata handles during VM teardown.
void shutdown_camera_metadata_jni();

}  // namespace artlet::runtime::art::camera
