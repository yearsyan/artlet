#include "runtime/backend.hpp"

#include <algorithm>

namespace artlet::runtime {

namespace {

bool has_action(const UiNode& n, const char* name) {
    return std::find(n.actions.begin(), n.actions.end(), name) != n.actions.end();
}

}  // namespace

json::Value node_to_json(const UiNode& n, const TreeJsonOptions& options) {
    json::Value::Object obj;
    obj["nodeId"] = n.node_id;
    if (!options.compact || !n.parent_id.empty()) {
        if (!n.parent_id.empty()) obj["parentId"] = n.parent_id;
    }
    if (!options.compact || !n.test_tag.empty()) {
        obj["testTag"] = n.test_tag;
    }
    if (!n.resource_id.empty()) obj["resourceId"] = n.resource_id;
    if (!n.content_desc.empty() && (!options.compact || n.content_desc != n.text)) {
        obj["contentDesc"] = n.content_desc;
    }
    if (!n.hint.empty()) obj["hint"] = n.hint;
    if (!options.compact && !n.class_name.empty()) {
        obj["className"] = n.class_name;
    }
    obj["role"] = n.role;
    if (!options.compact || !n.text.empty()) {
        obj["text"] = n.text;
    }
    obj["enabled"] = n.enabled;
    if (n.window_index > 0) obj["windowIndex"] = static_cast<int64_t>(n.window_index);
    if (!n.window_touchable) obj["windowTouchable"] = false;
    if (n.window_modal && n.window_index > 0) obj["windowModal"] = true;

    const bool clickable = n.clickable || has_action(n, "click");
    const bool long_clickable = n.long_clickable || has_action(n, "long_click");
    const bool scrollable = n.scrollable || has_action(n, "scroll");
    const bool editable = n.editable || has_action(n, "set_text");

    if (clickable) obj["clickable"] = true;
    if (long_clickable) obj["longClickable"] = true;
    if (scrollable) obj["scrollable"] = true;
    if (n.focusable && !options.compact) obj["focusable"] = true;
    if (n.focused) obj["focused"] = true;
    if (editable) obj["editable"] = true;
    if (n.checkable) {
        obj["checkable"] = true;
        obj["checked"] = n.checked;
    } else if (n.checked) {
        obj["checked"] = true;
    }
    if (n.selected) obj["selected"] = true;
    if (n.password) obj["password"] = true;

    json::Value::Array bounds;
    bounds.emplace_back(n.left);
    bounds.emplace_back(n.top);
    bounds.emplace_back(n.right);
    bounds.emplace_back(n.bottom);
    obj["bounds"] = json::Value(std::move(bounds));

    if (!options.compact || !n.actions.empty()) {
        json::Value::Array actions;
        for (const auto& a : n.actions) actions.emplace_back(a);
        obj["actions"] = json::Value(std::move(actions));
    }
    return json::Value(std::move(obj));
}

json::Value nodes_to_json(const std::vector<UiNode>& nodes) {
    return nodes_to_json(nodes, TreeJsonOptions{});
}

json::Value nodes_to_json(const std::vector<UiNode>& nodes, const TreeJsonOptions& options) {
    json::Value::Array arr;
    arr.reserve(nodes.size());
    for (const auto& n : nodes) {
        arr.emplace_back(node_to_json(n, options));
    }
    return json::Value(std::move(arr));
}

}  // namespace artlet::runtime
