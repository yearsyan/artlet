#include "runtime/backend.hpp"

namespace artlet::runtime {

json::Value nodes_to_json(const std::vector<UiNode>& nodes) {
    json::Value::Array arr;
    arr.reserve(nodes.size());
    for (const auto& n : nodes) {
        json::Value::Object obj;
        obj["nodeId"] = n.node_id;
        obj["testTag"] = n.test_tag;
        obj["role"] = n.role;
        obj["text"] = n.text;
        obj["enabled"] = n.enabled;

        json::Value::Array bounds;
        bounds.emplace_back(n.left);
        bounds.emplace_back(n.top);
        bounds.emplace_back(n.right);
        bounds.emplace_back(n.bottom);
        obj["bounds"] = json::Value(std::move(bounds));

        json::Value::Array actions;
        for (const auto& a : n.actions) actions.emplace_back(a);
        obj["actions"] = json::Value(std::move(actions));

        arr.emplace_back(std::move(obj));
    }
    return json::Value(std::move(arr));
}

}  // namespace artlet::runtime
