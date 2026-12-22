#include "runtime/camera/camera_metadata.hpp"

#include <unordered_map>

namespace artlet::runtime::art::camera {
namespace {

constexpr TagDefinition kStandardTags[] = {
#define ARTLET_CAM_TAG(tag_id, native_type, full_name) \
    TagDefinition{tag_id, static_cast<MetadataType>(native_type), full_name},
#include "runtime/camera/camera_metadata_tags.inc"
#undef ARTLET_CAM_TAG
};

struct TagLookupTables {
    std::unordered_map<std::string_view, const TagDefinition*> by_name;
    std::unordered_map<uint32_t, const TagDefinition*> by_id;

    TagLookupTables() {
        constexpr size_t count = sizeof(kStandardTags) / sizeof(kStandardTags[0]);
        by_name.reserve(count * 2u);
        by_id.reserve(count * 2u);
        for (const auto& def : kStandardTags) {
            by_name.emplace(def.name, &def);
            by_id.emplace(def.tag, &def);
        }
    }
};

const TagLookupTables& lookup_tables() {
    static const TagLookupTables* tables = new TagLookupTables();
    return *tables;
}

}  // namespace

size_t metadata_type_element_size(MetadataType type) {
    switch (type) {
        case MetadataType::Byte:
            return 1u;
        case MetadataType::Int32:
        case MetadataType::Float:
            return 4u;
        case MetadataType::Int64:
        case MetadataType::Double:
        case MetadataType::Rational:
            return 8u;
    }
    return 0u;
}

const TagDefinition* find_tag_by_name(std::string_view name) {
    const auto& map = lookup_tables().by_name;
    auto it = map.find(name);
    return it != map.end() ? it->second : nullptr;
}

const TagDefinition* find_tag_by_id(uint32_t tag) {
    const auto& map = lookup_tables().by_id;
    auto it = map.find(tag);
    return it != map.end() ? it->second : nullptr;
}

size_t MetadataStore::estimated_buffer_size() const {
    size_t total = 64u;
    for (const auto& [tag, bytes] : entries) {
        (void)tag;
        total += 16u + bytes.size();
    }
    return total;
}

}  // namespace artlet::runtime::art::camera
