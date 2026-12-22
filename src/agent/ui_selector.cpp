#include "agent/ui_selector.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cmath>
#include <limits>
#include <sstream>
#include <unordered_map>

namespace artlet::agent {
namespace {

std::string to_lower_ascii(std::string_view s) {
    std::string out(s.size(), '\0');
    for (size_t i = 0; i < s.size(); ++i) {
        out[i] = static_cast<char>(std::tolower(static_cast<unsigned char>(s[i])));
    }
    return out;
}

bool str_equals(std::string_view a, std::string_view b, bool ignore_case) {
    if (!ignore_case) return a == b;
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(a[i])) !=
            std::tolower(static_cast<unsigned char>(b[i]))) {
            return false;
        }
    }
    return true;
}

bool str_contains(std::string_view haystack, std::string_view needle, bool ignore_case) {
    if (needle.empty()) return true;
    if (!ignore_case) return haystack.find(needle) != std::string_view::npos;
    return to_lower_ascii(haystack).find(to_lower_ascii(needle)) != std::string::npos;
}

bool str_ends_with(std::string_view value, std::string_view suffix, bool ignore_case) {
    if (suffix.size() > value.size()) return false;
    return str_equals(value.substr(value.size() - suffix.size()), suffix, ignore_case);
}

bool is_obfuscated_res_name(std::string_view s) {
    return s == "0_resource_name_obfuscated" ||
           str_ends_with(s, "/0_resource_name_obfuscated", false);
}

bool match_resource_id(std::string_view actual, std::string_view query, bool ignore_case) {
    if (actual.empty() || query.empty()) return false;
    if (str_equals(actual, query, ignore_case)) return true;
    std::string id_suffix = ":id/";
    id_suffix.append(query);
    if (str_ends_with(actual, id_suffix, ignore_case)) return true;
    std::string slash_suffix = "/";
    slash_suffix.append(query);
    return str_ends_with(actual, slash_suffix, ignore_case);
}

bool has_action(const runtime::UiNode& n, const char* name) {
    return std::find(n.actions.begin(), n.actions.end(), name) != n.actions.end();
}

bool eff_clickable(const runtime::UiNode& n) {
    return n.clickable || has_action(n, "click");
}

bool eff_long_clickable(const runtime::UiNode& n) {
    return n.long_clickable || has_action(n, "long_click");
}

bool eff_scrollable(const runtime::UiNode& n) {
    return n.scrollable || has_action(n, "scroll");
}

bool eff_editable(const runtime::UiNode& n) {
    return n.editable || has_action(n, "set_text") || n.role == "edit_text";
}

bool is_direct_som_role(std::string_view role) {
    return role == "button" || role == "checkbox" || role == "switch" ||
           role == "radio_button" || role == "tab" || role == "edit_text" ||
           role == "slider" || role == "dropdown";
}

bool is_meaningful_compact_role(std::string_view role) {
    return is_direct_som_role(role) || role == "heading" || role == "web_view" ||
           role == "list" || role == "scroll_view";
}

bool clip_to_screen(const runtime::UiNode& n,
                    int32_t fb_w,
                    int32_t fb_h,
                    int32_t* cl,
                    int32_t* ct,
                    int32_t* cr,
                    int32_t* cb) {
    if (n.right <= n.left || n.bottom <= n.top) return false;
    if (fb_w > 0 && fb_h > 0) {
        int32_t l = std::clamp(n.left, 0, fb_w);
        int32_t t = std::clamp(n.top, 0, fb_h);
        int32_t r = std::clamp(n.right, 0, fb_w);
        int32_t b = std::clamp(n.bottom, 0, fb_h);
        if (r <= l || b <= t) return false;
        if (cl) *cl = l;
        if (ct) *ct = t;
        if (cr) *cr = r;
        if (cb) *cb = b;
        return true;
    }
    if (cl) *cl = n.left;
    if (ct) *ct = n.top;
    if (cr) *cr = n.right;
    if (cb) *cb = n.bottom;
    return true;
}

bool is_on_screen(const runtime::UiNode& n, int32_t fb_w, int32_t fb_h) {
    return clip_to_screen(n, fb_w, fb_h, nullptr, nullptr, nullptr, nullptr);
}

int64_t node_area(const runtime::UiNode& n) {
    return static_cast<int64_t>(std::max(0, n.right - n.left)) *
           static_cast<int64_t>(std::max(0, n.bottom - n.top));
}

int info_richness_score(const runtime::UiNode& n) {
    int score = 0;
    if (!n.text.empty()) score += 8;
    if (!n.content_desc.empty()) score += 5;
    if (!n.hint.empty()) score += 4;
    if (!n.test_tag.empty()) score += 3;
    if (!n.resource_id.empty()) score += 2;
    if (eff_editable(n)) score += 6;
    if (n.checkable) score += 4;
    if (is_direct_som_role(n.role)) score += 3;
    if (n.role != "container" && n.role != "view") score += 2;
    return score;
}

bool matches_preference(const runtime::UiNode& n, MatchPreference pref) {
    switch (pref) {
        case MatchPreference::Click:
            return eff_clickable(n) || n.checkable || eff_editable(n);
        case MatchPreference::LongClick:
            return eff_long_clickable(n) || eff_clickable(n);
        case MatchPreference::Scroll:
            return eff_scrollable(n) || n.role == "list" || n.role == "scroll_view";
        case MatchPreference::Edit:
            return eff_editable(n);
        case MatchPreference::None:
        default:
            return false;
    }
}

bool matches_legacy_tag_primary(const runtime::UiNode& n, const std::string& tag, bool ignore_case) {
    return str_equals(n.test_tag, tag, ignore_case) ||
           str_equals(n.node_id, tag, ignore_case) ||
           str_equals(n.text, tag, ignore_case);
}

bool matches_selector_fields(const runtime::UiNode& n, const NodeSelector& sel) {
    if (!sel.node_id.empty() && n.node_id != sel.node_id) {
        return false;
    }
    if (!sel.tag.empty()) {
        const bool ok = matches_legacy_tag_primary(n, sel.tag, sel.ignore_case) ||
                        match_resource_id(n.resource_id, sel.tag, sel.ignore_case);
        if (!ok) return false;
    }
    if (!sel.resource_id.empty() && !match_resource_id(n.resource_id, sel.resource_id, sel.ignore_case)) {
        return false;
    }
    if (sel.text.has_value() && !str_equals(n.text, *sel.text, sel.ignore_case)) {
        return false;
    }
    if (!sel.text_contains.empty() && !str_contains(n.text, sel.text_contains, sel.ignore_case)) {
        return false;
    }
    if (sel.desc.has_value() && !str_equals(n.content_desc, *sel.desc, sel.ignore_case)) {
        return false;
    }
    if (!sel.desc_contains.empty() && !str_contains(n.content_desc, sel.desc_contains, sel.ignore_case)) {
        return false;
    }
    if (sel.hint.has_value() && !str_equals(n.hint, *sel.hint, sel.ignore_case)) {
        return false;
    }
    if (!sel.hint_contains.empty() && !str_contains(n.hint, sel.hint_contains, sel.ignore_case)) {
        return false;
    }
    if (!sel.role.empty() && !str_equals(n.role, sel.role, /*ignore_case=*/true)) {
        return false;
    }
    if (sel.enabled.has_value() && n.enabled != *sel.enabled) {
        return false;
    }
    if (sel.clickable.has_value() && eff_clickable(n) != *sel.clickable) {
        return false;
    }
    if (sel.checked.has_value()) {
        if (*sel.checked) {
            if (!n.checked) return false;
        } else {
            if (!n.checkable || n.checked) return false;
        }
    }
    if (sel.focused.has_value() && n.focused != *sel.focused) {
        return false;
    }
    if (sel.window_index.has_value() && n.window_index != *sel.window_index) {
        return false;
    }
    return true;
}

bool parse_int32_str(std::string_view s, int32_t* out) {
    if (s.empty() || !out) return false;
    int32_t val = 0;
    auto [ptr, ec] = std::from_chars(s.data(), s.data() + s.size(), val);
    if (ec != std::errc{} || ptr != s.data() + s.size()) return false;
    *out = val;
    return true;
}

int32_t compute_modal_window_floor(const std::vector<runtime::UiNode>& nodes) {
    int32_t modal_floor = -1;
    for (const auto& n : nodes) {
        if (n.window_touchable && n.window_modal && n.window_index > modal_floor) {
            modal_floor = n.window_index;
        }
    }
    return modal_floor;
}

}  // namespace

bool NodeSelector::has_criteria() const {
    return !node_id.empty() || !tag.empty() || !resource_id.empty() || text.has_value() ||
           !text_contains.empty() || desc.has_value() || !desc_contains.empty() ||
           hint.has_value() || !hint_contains.empty() || !role.empty() ||
           enabled.has_value() || clickable.has_value() || checked.has_value() ||
           focused.has_value() || window_index.has_value() || ref.has_value();
}

bool NodeSelector::is_legacy_tag_only() const {
    return !tag.empty() && node_id.empty() && resource_id.empty() && !text.has_value() &&
           text_contains.empty() && !desc.has_value() && desc_contains.empty() &&
           !hint.has_value() && hint_contains.empty() && role.empty() &&
           !enabled.has_value() && !clickable.has_value() && !checked.has_value() &&
           !focused.has_value() && !window_index.has_value() && !ref.has_value() &&
           !tree_version.has_value() && !ignore_case && !unmerged && !has_nth;
}

std::string NodeSelector::describe() const {
    std::ostringstream oss;
    bool first = true;
    auto add = [&](const char* k, const std::string& v) {
        if (!first) oss << ", ";
        first = false;
        oss << k << "=" << v;
    };
    if (ref.has_value()) add("ref", std::to_string(*ref));
    if (!node_id.empty()) add("nodeId", node_id);
    if (!tag.empty()) add("tag", tag);
    if (!resource_id.empty()) add("resourceId", resource_id);
    if (text.has_value()) add("text", *text);
    if (!text_contains.empty()) add("textContains", text_contains);
    if (desc.has_value()) add("desc", *desc);
    if (!desc_contains.empty()) add("descContains", desc_contains);
    if (hint.has_value()) add("hint", *hint);
    if (!hint_contains.empty()) add("hintContains", hint_contains);
    if (!role.empty()) add("role", role);
    if (enabled.has_value()) add("enabled", *enabled ? "true" : "false");
    if (clickable.has_value()) add("clickable", *clickable ? "true" : "false");
    if (checked.has_value()) add("checked", *checked ? "true" : "false");
    if (focused.has_value()) add("focused", *focused ? "true" : "false");
    if (window_index.has_value()) add("windowIndex", std::to_string(*window_index));
    if (has_nth) add("nth", std::to_string(nth));
    return oss.str();
}

bool parse_selector_params(const json::Value& params, NodeSelector* out, std::string* error) {
    if (!out) return false;
    NodeSelector sel;
    const json::Value& src = (params.has("selector") && params.get("selector").is_object())
                                 ? params.get("selector")
                                 : params;
    if (!src.is_object()) {
        *out = sel;
        return true;
    }

    auto take_non_empty_str = [&](const char* key, std::string& dst) -> bool {
        if (!src.has(key)) return true;
        const auto& v = src.get(key);
        if (!v.is_string() || v.as_string().empty()) {
            if (error) *error = std::string("'") + key + "' must be a non-empty string";
            return false;
        }
        dst = v.as_string();
        return true;
    };
    auto take_opt_str = [&](const char* key, std::optional<std::string>& dst) -> bool {
        if (!src.has(key)) return true;
        const auto& v = src.get(key);
        if (!v.is_string()) {
            if (error) *error = std::string("'") + key + "' must be a string";
            return false;
        }
        dst = v.as_string();
        return true;
    };
    auto take_opt_bool = [&](const char* key, std::optional<bool>& dst) -> bool {
        if (!src.has(key)) return true;
        const auto& v = src.get(key);
        if (!v.is_bool()) {
            if (error) *error = std::string("'") + key + "' must be a boolean";
            return false;
        }
        dst = v.as_bool();
        return true;
    };

    if (!take_non_empty_str("nodeId", sel.node_id)) return false;
    if (!take_non_empty_str("tag", sel.tag)) return false;
    if (!take_non_empty_str("resourceId", sel.resource_id)) return false;
    if (!take_opt_str("text", sel.text)) return false;
    if (!take_non_empty_str("textContains", sel.text_contains)) return false;
    if (!take_opt_str("desc", sel.desc)) return false;
    if (!take_non_empty_str("descContains", sel.desc_contains)) return false;
    if (!take_opt_str("hint", sel.hint)) return false;
    if (!take_non_empty_str("hintContains", sel.hint_contains)) return false;
    if (!take_non_empty_str("role", sel.role)) return false;

    if (!take_opt_bool("enabled", sel.enabled)) return false;
    if (!take_opt_bool("clickable", sel.clickable)) return false;
    if (!take_opt_bool("checked", sel.checked)) return false;
    if (!take_opt_bool("focused", sel.focused)) return false;

    constexpr int64_t kInt32Min = std::numeric_limits<int32_t>::min();
    constexpr int64_t kInt32Max = std::numeric_limits<int32_t>::max();

    if (src.has("windowIndex")) {
        const auto& v = src.get("windowIndex");
        if (!v.is_int() || v.as_int() < 0 || v.as_int() > kInt32Max) {
            if (error) *error = "'windowIndex' must be a non-negative 32-bit integer";
            return false;
        }
        sel.window_index = static_cast<int32_t>(v.as_int());
    }
    if (src.has("ref")) {
        const auto& v = src.get("ref");
        if (!v.is_int() || v.as_int() < 1 || v.as_int() > kInt32Max) {
            if (error) *error = "'ref' must be a 32-bit integer >= 1";
            return false;
        }
        sel.ref = static_cast<int32_t>(v.as_int());
    }
    if (src.has("treeVersion")) {
        const auto& v = src.get("treeVersion");
        if (!v.is_int() || v.as_int() < 0) {
            if (error) *error = "'treeVersion' must be a non-negative integer";
            return false;
        }
        sel.tree_version = static_cast<uint64_t>(v.as_int());
    } else if (params.has("treeVersion")) {
        const auto& v = params.get("treeVersion");
        if (!v.is_int() || v.as_int() < 0) {
            if (error) *error = "'treeVersion' must be a non-negative integer";
            return false;
        }
        sel.tree_version = static_cast<uint64_t>(v.as_int());
    }
    if (src.has("nth")) {
        const auto& v = src.get("nth");
        if (!v.is_int() || v.as_int() < kInt32Min || v.as_int() > kInt32Max) {
            if (error) *error = "'nth' must be a 32-bit integer";
            return false;
        }
        sel.nth = static_cast<int32_t>(v.as_int());
        sel.has_nth = true;
    }
    if (src.has("ignoreCase")) {
        if (!src.get("ignoreCase").is_bool()) {
            if (error) *error = "'ignoreCase' must be a boolean";
            return false;
        }
        sel.ignore_case = src.get("ignoreCase").as_bool();
    }
    if (src.has("unmerged")) {
        if (!src.get("unmerged").is_bool()) {
            if (error) *error = "'unmerged' must be a boolean";
            return false;
        }
        sel.unmerged = src.get("unmerged").as_bool();
    } else if (params.has("unmerged") && params.get("unmerged").is_bool()) {
        sel.unmerged = params.get("unmerged").as_bool();
    }

    *out = std::move(sel);
    return true;
}

std::vector<SomAnnotation> select_som_nodes(const std::vector<runtime::UiNode>& nodes,
                                            int32_t fb_w,
                                            int32_t fb_h,
                                            size_t max_marks) {
    struct Candidate {
        size_t node_index = 0;
        int32_t left = 0;
        int32_t top = 0;
        int32_t right = 0;
        int32_t bottom = 0;
        int32_t window_index = 0;
        int score = 0;
        int64_t area = 0;
    };

    const int32_t modal_floor = compute_modal_window_floor(nodes);

    std::vector<Candidate> candidates;
    candidates.reserve(nodes.size());
    const int32_t min_dim = (fb_w > 0 && fb_h > 0) ? 6 : 2;

    for (size_t i = 0; i < nodes.size(); ++i) {
        const auto& n = nodes[i];
        if (!n.enabled) continue;
        // Skip controls in non-touchable windows (e.g. Toasts) or occluded beneath a modal window.
        if (!n.window_touchable || n.window_index < modal_floor) continue;
        const bool direct_interactive =
            eff_clickable(n) || eff_long_clickable(n) || eff_editable(n) || n.checkable ||
            is_direct_som_role(n.role);
        if (!direct_interactive) continue;

        int32_t cl = 0, ct = 0, cr = 0, cb = 0;
        if (!clip_to_screen(n, fb_w, fb_h, &cl, &ct, &cr, &cb)) continue;
        const int32_t w = cr - cl;
        const int32_t h = cb - ct;
        if (w < min_dim || h < min_dim) continue;

        // Skip full-screen anonymous backdrop containers (e.g. DecorView/root FrameLayout
        // marked clickable to dismiss IME/popups) so SoM stays clean and readable.
        if (fb_w > 0 && fb_h > 0) {
            const bool almost_fullscreen = (w >= (fb_w * 96) / 100) && (h >= (fb_h * 90) / 100);
            const bool generic_container = (n.role == "container" || n.role == "view" ||
                                            n.role == "scroll_view" || n.role == "list");
            if (almost_fullscreen && generic_container && n.text.empty() &&
                n.content_desc.empty() && n.hint.empty() && !eff_editable(n) && !n.checkable) {
                continue;
            }
        }

        Candidate cand;
        cand.node_index = i;
        cand.left = cl;
        cand.top = ct;
        cand.right = cr;
        cand.bottom = cb;
        cand.window_index = n.window_index;
        cand.score = info_richness_score(n);
        cand.area = static_cast<int64_t>(w) * static_cast<int64_t>(h);
        candidates.push_back(cand);
    }

    // Deduplicate overlapping identical-box interactive nodes in the same window
    // (common when a clickable layout wraps a clickable child with identical bounds).
    std::vector<Candidate> deduped;
    deduped.reserve(candidates.size());
    constexpr int32_t kDupTol = 6;
    for (const auto& c : candidates) {
        bool merged = false;
        for (auto& existing : deduped) {
            if (existing.window_index == c.window_index &&
                std::abs(existing.left - c.left) <= kDupTol &&
                std::abs(existing.top - c.top) <= kDupTol &&
                std::abs(existing.right - c.right) <= kDupTol &&
                std::abs(existing.bottom - c.bottom) <= kDupTol) {
                if (c.score > existing.score ||
                    (c.score == existing.score && c.area < existing.area)) {
                    existing = c;
                }
                merged = true;
                break;
            }
        }
        if (!merged) deduped.push_back(c);
    }

    // Foreground windows first, then visual top-to-bottom, left-to-right.
    std::stable_sort(deduped.begin(), deduped.end(), [](const Candidate& a, const Candidate& b) {
        if (a.window_index != b.window_index) return a.window_index > b.window_index;
        if (a.top != b.top) return a.top < b.top;
        if (a.left != b.left) return a.left < b.left;
        return a.area < b.area;
    });

    if (deduped.size() > max_marks) {
        deduped.resize(max_marks);
    }

    std::vector<SomAnnotation> out;
    out.reserve(deduped.size());
    for (size_t i = 0; i < deduped.size(); ++i) {
        const auto& c = deduped[i];
        SomAnnotation ann;
        ann.ref = static_cast<int32_t>(i + 1);
        ann.node_index = c.node_index;
        ann.left = c.left;
        ann.top = c.top;
        ann.right = c.right;
        ann.bottom = c.bottom;
        ann.center_x = c.left + (c.right - c.left) / 2;
        ann.center_y = c.top + (c.bottom - c.top) / 2;
        out.push_back(ann);
    }
    return out;
}

json::Value annotations_to_json(const std::vector<runtime::UiNode>& nodes,
                                const std::vector<SomAnnotation>& annotations) {
    json::Value::Array arr;
    arr.reserve(annotations.size());
    for (const auto& ann : annotations) {
        if (ann.node_index >= nodes.size()) continue;
        const auto& n = nodes[ann.node_index];
        json::Value::Object obj;
        obj["ref"] = static_cast<int64_t>(ann.ref);
        obj["nodeId"] = n.node_id;
        obj["role"] = n.role;
        if (!n.text.empty()) obj["text"] = n.text;
        if (!n.content_desc.empty() && n.content_desc != n.text) obj["contentDesc"] = n.content_desc;
        if (!n.hint.empty()) obj["hint"] = n.hint;
        if (!n.test_tag.empty()) obj["testTag"] = n.test_tag;
        if (!n.resource_id.empty()) obj["resourceId"] = n.resource_id;
        if (n.window_index > 0) obj["windowIndex"] = static_cast<int64_t>(n.window_index);
        if (n.checkable) {
            obj["checkable"] = true;
            obj["checked"] = n.checked;
        } else if (n.checked) {
            obj["checked"] = true;
        }
        if (n.selected) obj["selected"] = true;
        if (n.focused) obj["focused"] = true;
        if (eff_editable(n)) obj["editable"] = true;

        json::Value::Array bounds;
        bounds.emplace_back(ann.left);
        bounds.emplace_back(ann.top);
        bounds.emplace_back(ann.right);
        bounds.emplace_back(ann.bottom);
        obj["bounds"] = json::Value(std::move(bounds));

        json::Value::Array center;
        center.emplace_back(ann.center_x);
        center.emplace_back(ann.center_y);
        obj["center"] = json::Value(std::move(center));

        if (!n.actions.empty()) {
            json::Value::Array actions;
            for (const auto& a : n.actions) actions.emplace_back(a);
            obj["actions"] = json::Value(std::move(actions));
        }
        arr.emplace_back(std::move(obj));
    }
    return json::Value(std::move(arr));
}

std::vector<size_t> filter_tree_indices(const std::vector<runtime::UiNode>& nodes,
                                        bool compact,
                                        bool interactive_only,
                                        int32_t fb_w,
                                        int32_t fb_h) {
    std::vector<size_t> out;
    out.reserve(nodes.size());
    for (size_t i = 0; i < nodes.size(); ++i) {
        const auto& n = nodes[i];
        if (!compact && !interactive_only) {
            out.push_back(i);
            continue;
        }
        if (!is_on_screen(n, fb_w, fb_h)) continue;
        const bool interactive = n.enabled && (eff_clickable(n) || eff_long_clickable(n) ||
                                               eff_scrollable(n) || eff_editable(n) || n.checkable);
        if (interactive_only) {
            if (interactive) out.push_back(i);
            continue;
        }
        // Compact mode: keep interactive elements, labeled elements, or meaningful stateful widgets.
        // Note: Android propagates View.setSelected(true) to every descendant wrapper, so ignore
        // bare `selected` on unlabeled anonymous container/view nodes.
        const bool is_generic = (n.role == "container" || n.role == "view");
        const bool has_human_label = !n.text.empty() || !n.content_desc.empty() || !n.hint.empty();
        const bool has_id_tag = (!n.test_tag.empty() && !is_obfuscated_res_name(n.test_tag)) ||
                                (!n.resource_id.empty() && !is_obfuscated_res_name(n.resource_id));
        const bool has_label = has_human_label || (!is_generic && has_id_tag);
        const bool stateful = n.focused || n.checkable || n.checked || n.password ||
                              (n.selected && (interactive || has_human_label || !is_generic));
        if (interactive || has_label || stateful || is_meaningful_compact_role(n.role)) {
            out.push_back(i);
        }
    }
    return out;
}

json::Value filtered_nodes_to_json(const std::vector<runtime::UiNode>& nodes,
                                   const std::vector<size_t>& indices,
                                   const runtime::TreeJsonOptions& options,
                                   const std::vector<SomAnnotation>* annotations) {
    std::unordered_map<size_t, int32_t> ref_by_index;
    if (annotations) {
        ref_by_index.reserve(annotations->size());
        for (const auto& ann : *annotations) {
            ref_by_index[ann.node_index] = ann.ref;
        }
    }
    json::Value::Array arr;
    arr.reserve(indices.size());
    for (size_t idx : indices) {
        if (idx >= nodes.size()) continue;
        json::Value item = runtime::node_to_json(nodes[idx], options);
        auto it = ref_by_index.find(idx);
        if (it != ref_by_index.end() && item.is_object()) {
            item.as_object()["ref"] = static_cast<int64_t>(it->second);
        }
        arr.emplace_back(std::move(item));
    }
    return json::Value(std::move(arr));
}

NodeMatchResult match_node(const std::vector<runtime::UiNode>& nodes,
                           const NodeSelector& selector,
                           int32_t fb_w,
                           int32_t fb_h,
                           MatchPreference preference,
                           std::string* error) {
    NodeMatchResult res;
    if (!selector.has_criteria()) {
        if (error) *error = "selector requires at least one matching criterion";
        return res;
    }

    // 1. Direct SoM ref resolution (1-based index into deterministic select_som_nodes()).
    if (selector.ref.has_value()) {
        auto anns = select_som_nodes(nodes, fb_w, fb_h);
        const int32_t target_ref = *selector.ref;
        for (const auto& ann : anns) {
            if (ann.ref == target_ref) {
                const auto& n = nodes[ann.node_index];
                if (!matches_selector_fields(n, selector)) {
                    if (error) {
                        *error = "annotated ref " + std::to_string(target_ref) +
                                 " did not satisfy additional selector criteria";
                    }
                    return res;
                }
                res.node = &n;
                res.node_index = ann.node_index;
                res.match_count = 1;
                res.ref = ann.ref;
                res.center_x = ann.center_x;
                res.center_y = ann.center_y;
                return res;
            }
        }
        if (error) {
            *error = "no annotated UI element matched ref " + std::to_string(target_ref) +
                     " (available: " + (anns.empty() ? "none" : ("1.." + std::to_string(anns.size()))) + ")";
        }
        return res;
    }

    const bool require_touchable = (preference != MatchPreference::None);
    const int32_t modal_floor = require_touchable ? compute_modal_window_floor(nodes) : -1;
    auto window_eligible = [&](const runtime::UiNode& n) -> bool {
        return !require_touchable || (n.window_touchable && n.window_index >= modal_floor);
    };

    // 2. Preserve exact legacy reverse-order precedence when only `tag` is specified,
    // excluding fully off-screen nodes (and modal-occluded / non-touchable windows for gestures)
    // and falling back to resourceId only if no legacy match exists.
    if (selector.is_legacy_tag_only()) {
        bool occluded_match = false;
        for (size_t rev = nodes.size(); rev > 0; --rev) {
            const size_t idx = rev - 1;
            const auto& n = nodes[idx];
            int32_t cl = 0, ct = 0, cr = 0, cb = 0;
            if (!clip_to_screen(n, fb_w, fb_h, &cl, &ct, &cr, &cb)) continue;
            if (matches_legacy_tag_primary(n, selector.tag, false)) {
                if (!window_eligible(n)) {
                    occluded_match = true;
                    continue;
                }
                res.node = &n;
                res.node_index = idx;
                res.match_count = 1;
                res.center_x = (cl + cr) / 2;
                res.center_y = (ct + cb) / 2;
                return res;
            }
        }
        for (size_t rev = nodes.size(); rev > 0; --rev) {
            const size_t idx = rev - 1;
            const auto& n = nodes[idx];
            int32_t cl = 0, ct = 0, cr = 0, cb = 0;
            if (!clip_to_screen(n, fb_w, fb_h, &cl, &ct, &cr, &cb)) continue;
            if (match_resource_id(n.resource_id, selector.tag, false)) {
                if (!window_eligible(n)) {
                    occluded_match = true;
                    continue;
                }
                res.node = &n;
                res.node_index = idx;
                res.match_count = 1;
                res.center_x = (cl + cr) / 2;
                res.center_y = (ct + cb) / 2;
                return res;
            }
        }
        if (error) {
            *error = occluded_match
                         ? ("UI node matching tag '" + selector.tag + "' is blocked by a foreground modal or non-touchable window")
                         : ("no visible UI node matched tag: " + selector.tag);
        }
        return res;
    }

    // 3. General multi-criteria matching over visible on-screen (and touchable for gestures) nodes.
    std::vector<size_t> matched;
    matched.reserve(16);
    bool occluded_match = false;
    for (size_t i = 0; i < nodes.size(); ++i) {
        const auto& n = nodes[i];
        if (!is_on_screen(n, fb_w, fb_h)) continue;
        if (matches_selector_fields(n, selector)) {
            if (!window_eligible(n)) {
                occluded_match = true;
                continue;
            }
            matched.push_back(i);
        }
    }

    if (matched.empty()) {
        if (error) {
            *error = occluded_match
                         ? ("UI node matching selector (" + selector.describe() +
                            ") is blocked by a foreground modal or non-touchable window")
                         : ("no visible UI node matched selector (" + selector.describe() + ")");
        }
        return res;
    }

    if (selector.has_nth) {
        std::stable_sort(matched.begin(), matched.end(), [&](size_t ia, size_t ib) {
            const auto& a = nodes[ia];
            const auto& b = nodes[ib];
            if (a.window_index != b.window_index) return a.window_index > b.window_index;
            if (a.top != b.top) return a.top < b.top;
            if (a.left != b.left) return a.left < b.left;
            return node_area(a) < node_area(b);
        });
    } else {
        std::stable_sort(matched.begin(), matched.end(), [&](size_t ia, size_t ib) {
            const auto& a = nodes[ia];
            const auto& b = nodes[ib];
            if (a.window_index != b.window_index) return a.window_index > b.window_index;
            if (!selector.tag.empty()) {
                const bool a_prim = matches_legacy_tag_primary(a, selector.tag, selector.ignore_case);
                const bool b_prim = matches_legacy_tag_primary(b, selector.tag, selector.ignore_case);
                if (a_prim != b_prim) return a_prim > b_prim;
            }
            if (a.enabled != b.enabled) return a.enabled > b.enabled;
            const bool a_pref = matches_preference(a, preference);
            const bool b_pref = matches_preference(b, preference);
            if (a_pref != b_pref) return a_pref > b_pref;
            const int64_t aa = node_area(a);
            const int64_t ba = node_area(b);
            if (aa != ba) return aa < ba;
            if (a.top != b.top) return a.top < b.top;
            return a.left < b.left;
        });
    }

    int64_t pick = 0;
    if (selector.has_nth) {
        pick = selector.nth >= 0
                   ? static_cast<int64_t>(selector.nth)
                   : static_cast<int64_t>(matched.size()) + static_cast<int64_t>(selector.nth);
        if (pick < 0 || static_cast<size_t>(pick) >= matched.size()) {
            if (error) {
                *error = "selector matched " + std::to_string(matched.size()) +
                         " node(s), nth=" + std::to_string(selector.nth) + " is out of range";
            }
            return res;
        }
    }

    const size_t idx = matched[static_cast<size_t>(pick)];
    const auto& chosen = nodes[idx];
    int32_t cl = chosen.left, ct = chosen.top, cr = chosen.right, cb = chosen.bottom;
    clip_to_screen(chosen, fb_w, fb_h, &cl, &ct, &cr, &cb);

    res.node = &chosen;
    res.node_index = idx;
    res.match_count = matched.size();
    res.center_x = (cl + cr) / 2;
    res.center_y = (ct + cb) / 2;
    return res;
}

bool resolve_android_keycode(const std::string& raw, int32_t* out_keycode, std::string* error) {
    if (!out_keycode || raw.empty()) {
        if (error) *error = "empty keycode";
        return false;
    }
    int32_t numeric = 0;
    if (parse_int32_str(raw, &numeric)) {
        if (numeric < 0 || numeric > 1000) {
            if (error) *error = "keycode out of range: " + raw;
            return false;
        }
        *out_keycode = numeric;
        return true;
    }

    std::string key = to_lower_ascii(raw);
    if (key.rfind("keycode_", 0) == 0) {
        key.erase(0, 8);
    }
    std::replace(key.begin(), key.end(), '-', '_');

    static const std::unordered_map<std::string, int32_t> kAliases = {
        {"home", 3},
        {"back", 4},
        {"call", 5},
        {"endcall", 6},
        {"dpad_up", 19},
        {"up", 19},
        {"dpad_down", 20},
        {"down", 20},
        {"dpad_left", 21},
        {"left", 21},
        {"dpad_right", 22},
        {"right", 22},
        {"dpad_center", 23},
        {"center", 23},
        {"volume_up", 24},
        {"vol_up", 24},
        {"volume_down", 25},
        {"vol_down", 25},
        {"power", 26},
        {"camera", 27},
        {"clear", 28},
        {"tab", 61},
        {"space", 62},
        {"enter", 66},
        {"return", 66},
        {"del", 67},
        {"backspace", 67},
        {"menu", 82},
        {"search", 84},
        {"media_play_pause", 85},
        {"media_stop", 86},
        {"media_next", 87},
        {"media_previous", 88},
        {"page_up", 92},
        {"page_down", 93},
        {"escape", 111},
        {"esc", 111},
        {"forward_del", 112},
        {"delete", 112},
        {"move_home", 122},
        {"move_end", 123},
        {"app_switch", 187},
        {"recent", 187},
        {"recents", 187},
        {"cut", 277},
        {"copy", 278},
        {"paste", 279},
    };
    auto it = kAliases.find(key);
    if (it != kAliases.end()) {
        *out_keycode = it->second;
        return true;
    }
    if (error) {
        *error = "unknown key name or invalid keycode: '" + raw +
                 "' (use numeric Android keycode or alias like back, home, enter, del, tab, esc, up, down, left, right, search)";
    }
    return false;
}

bool resolve_ime_action(const std::string& raw, int32_t* out_action_id, std::string* error) {
    if (!out_action_id || raw.empty()) {
        if (error) *error = "empty IME action";
        return false;
    }
    int32_t numeric = 0;
    if (parse_int32_str(raw, &numeric)) {
        if (numeric < 0 || numeric > 7) {
            if (error) *error = "IME action id must be between 0 and 7";
            return false;
        }
        *out_action_id = numeric;
        return true;
    }
    std::string name = to_lower_ascii(raw);
    if (name.rfind("ime_action_", 0) == 0) {
        name.erase(0, 11);
    }
    if (name == "auto" || name == "unspecified" || name == "default") {
        *out_action_id = 0;
        return true;
    }
    if (name == "none") { *out_action_id = 1; return true; }
    if (name == "go") { *out_action_id = 2; return true; }
    if (name == "search") { *out_action_id = 3; return true; }
    if (name == "send") { *out_action_id = 4; return true; }
    if (name == "next") { *out_action_id = 5; return true; }
    if (name == "done") { *out_action_id = 6; return true; }
    if (name == "previous" || name == "prev") { *out_action_id = 7; return true; }

    if (error) {
        *error = "unknown IME action: '" + raw +
                 "' (expected auto|go|search|send|next|done|previous or integer 0..7)";
    }
    return false;
}

std::string ime_action_name(int32_t action_id) {
    switch (action_id) {
        case 0: return "auto";
        case 1: return "none";
        case 2: return "go";
        case 3: return "search";
        case 4: return "send";
        case 5: return "next";
        case 6: return "done";
        case 7: return "previous";
        default: return std::to_string(action_id);
    }
}

}  // namespace artlet::agent
