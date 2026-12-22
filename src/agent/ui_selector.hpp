#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "agent/json.hpp"
#include "runtime/backend.hpp"

namespace artlet::agent {

struct NodeSelector {
    std::string node_id;
    std::string tag;
    std::string resource_id;
    std::optional<std::string> text;
    std::string text_contains;
    std::optional<std::string> desc;
    std::string desc_contains;
    std::optional<std::string> hint;
    std::string hint_contains;
    std::string role;
    std::optional<bool> enabled;
    std::optional<bool> clickable;
    std::optional<bool> checked;
    std::optional<bool> focused;
    std::optional<int32_t> window_index;
    std::optional<int32_t> ref;
    std::optional<uint64_t> tree_version;
    bool ignore_case = false;
    bool unmerged = false;
    int32_t nth = 0;
    bool has_nth = false;

    bool has_criteria() const;
    bool is_legacy_tag_only() const;
    std::string describe() const;
};

enum class MatchPreference {
    None,
    Click,
    LongClick,
    Scroll,
    Edit,
};

struct SomAnnotation {
    int32_t ref = 0;         // 1-based mark index shown on annotated screenshot
    size_t node_index = 0;   // Index into the full UiNode vector
    int32_t left = 0;        // Visible screen-clamped bounds
    int32_t top = 0;
    int32_t right = 0;
    int32_t bottom = 0;
    int32_t center_x = 0;
    int32_t center_y = 0;
};

struct NodeMatchResult {
    const runtime::UiNode* node = nullptr;
    size_t node_index = 0;
    size_t match_count = 0;
    int32_t ref = 0;
    int32_t center_x = 0;
    int32_t center_y = 0;
};

bool parse_selector_params(const json::Value& params, NodeSelector* out, std::string* error);

std::vector<SomAnnotation> select_som_nodes(const std::vector<runtime::UiNode>& nodes,
                                            int32_t fb_w,
                                            int32_t fb_h,
                                            size_t max_marks = 200);

json::Value annotations_to_json(const std::vector<runtime::UiNode>& nodes,
                                const std::vector<SomAnnotation>& annotations);

std::vector<size_t> filter_tree_indices(const std::vector<runtime::UiNode>& nodes,
                                        bool compact,
                                        bool interactive_only,
                                        int32_t fb_w,
                                        int32_t fb_h);

json::Value filtered_nodes_to_json(const std::vector<runtime::UiNode>& nodes,
                                   const std::vector<size_t>& indices,
                                   const runtime::TreeJsonOptions& options,
                                   const std::vector<SomAnnotation>* annotations = nullptr);

NodeMatchResult match_node(const std::vector<runtime::UiNode>& nodes,
                           const NodeSelector& selector,
                           int32_t fb_w,
                           int32_t fb_h,
                           MatchPreference preference = MatchPreference::None,
                           std::string* error = nullptr);

bool resolve_android_keycode(const std::string& raw, int32_t* out_keycode, std::string* error = nullptr);

bool resolve_ime_action(const std::string& raw, int32_t* out_action_id, std::string* error = nullptr);

std::string ime_action_name(int32_t action_id);

}  // namespace artlet::agent
