#include "agent/control_server.hpp"
#include "agent/ui_selector.hpp"
#include "platform/app_paths.hpp"
#include "platform/documents.hpp"
#include "runtime/camera/camera_ingest.hpp"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <unordered_map>
#include <vector>

namespace artlet::agent {

namespace {

constexpr uint32_t kMaxPayloadBytes = 16u * 1024u * 1024u;
constexpr size_t kMaxPendingWaits = 32u;

#if defined(__APPLE__)
// Darwin lacks SOCK_CLOEXEC, accept4 and MSG_CMSG_CLOEXEC. Never hand a
// descriptor to the caller if its close-on-exec flag could not be set.
int close_on_exec(int fd) {
    if (fd >= 0 && ::fcntl(fd, F_SETFD, FD_CLOEXEC) < 0) {
        int saved = errno;
        ::close(fd);
        errno = saved;
        return -1;
    }
    return fd;
}

constexpr int kReceiveFlags = 0;
int create_socket() { return close_on_exec(::socket(AF_UNIX, SOCK_STREAM, 0)); }
int accept_client(int fd) { return close_on_exec(::accept(fd, nullptr, nullptr)); }
#else
constexpr int kReceiveFlags = MSG_CMSG_CLOEXEC;
int create_socket() { return ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0); }
int accept_client(int fd) { return ::accept4(fd, nullptr, nullptr, SOCK_CLOEXEC); }
#endif

bool send_frame(int sock_fd, const std::string& json_payload, int attach_fd, std::string* error) {
    uint32_t len = static_cast<uint32_t>(json_payload.size());
    std::vector<uint8_t> buf(4u + len);
    buf[0] = static_cast<uint8_t>((len >> 24) & 0xFFu);
    buf[1] = static_cast<uint8_t>((len >> 16) & 0xFFu);
    buf[2] = static_cast<uint8_t>((len >> 8) & 0xFFu);
    buf[3] = static_cast<uint8_t>(len & 0xFFu);
    if (len > 0) {
        std::memcpy(buf.data() + 4, json_payload.data(), len);
    }

    size_t sent = 0;
    bool fd_sent = (attach_fd < 0);
    while (sent < buf.size()) {
        struct msghdr msg {};
        struct iovec iov {};
        iov.iov_base = buf.data() + sent;
        iov.iov_len = buf.size() - sent;
        msg.msg_iov = &iov;
        msg.msg_iovlen = 1;

        alignas(struct cmsghdr) char cmsg_buf[CMSG_SPACE(sizeof(int))];
        if (!fd_sent) {
            std::memset(cmsg_buf, 0, sizeof(cmsg_buf));
            msg.msg_control = cmsg_buf;
            msg.msg_controllen = sizeof(cmsg_buf);
            struct cmsghdr* cmsg = CMSG_FIRSTHDR(&msg);
            cmsg->cmsg_level = SOL_SOCKET;
            cmsg->cmsg_type = SCM_RIGHTS;
            cmsg->cmsg_len = CMSG_LEN(sizeof(int));
            std::memcpy(CMSG_DATA(cmsg), &attach_fd, sizeof(int));
        }

        ssize_t n = ::sendmsg(sock_fd, &msg, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR) continue;
            if (error) *error = std::string("sendmsg failed: ") + std::strerror(errno);
            return false;
        }
        if (n == 0) {
            if (error) *error = "peer closed socket during send";
            return false;
        }
        sent += static_cast<size_t>(n);
        fd_sent = true;
    }
    return true;
}

bool recv_exact(int sock_fd, uint8_t* dst, size_t count, int* out_fd, std::string* error) {
    size_t got = 0;
    while (got < count) {
        struct msghdr msg {};
        struct iovec iov {};
        iov.iov_base = dst + got;
        iov.iov_len = count - got;
        msg.msg_iov = &iov;
        msg.msg_iovlen = 1;

        alignas(struct cmsghdr) char cmsg_buf[CMSG_SPACE(sizeof(int))];
        msg.msg_control = cmsg_buf;
        msg.msg_controllen = sizeof(cmsg_buf);

        ssize_t n = ::recvmsg(sock_fd, &msg, kReceiveFlags);
        if (n < 0) {
            if (errno == EINTR) continue;
            if (error) *error = std::string("recvmsg failed: ") + std::strerror(errno);
            return false;
        }
        if (n == 0) {
            if (error) *error = "peer closed socket during recv";
            return false;
        }
        for (struct cmsghdr* cmsg = CMSG_FIRSTHDR(&msg); cmsg != nullptr; cmsg = CMSG_NXTHDR(&msg, cmsg)) {
            if (cmsg->cmsg_level == SOL_SOCKET && cmsg->cmsg_type == SCM_RIGHTS &&
                cmsg->cmsg_len >= CMSG_LEN(sizeof(int))) {
                int received_fd = -1;
                std::memcpy(&received_fd, CMSG_DATA(cmsg), sizeof(int));
                if (out_fd && *out_fd < 0) {
#if defined(__APPLE__)
                    if (close_on_exec(received_fd) < 0) {
                        if (error) *error = std::string("fcntl(FD_CLOEXEC): ") + std::strerror(errno);
                        return false;
                    }
#endif
                    *out_fd = received_fd;
                } else if (received_fd >= 0) {
                    ::close(received_fd);
                }
            }
        }
        got += static_cast<size_t>(n);
    }
    return true;
}

bool recv_frame(int sock_fd, std::string* out_json, int* out_fd, std::string* error) {
    if (out_fd) *out_fd = -1;
    uint8_t hdr[4] = {};
    if (!recv_exact(sock_fd, hdr, 4, out_fd, error)) {
        return false;
    }
    uint32_t len = (static_cast<uint32_t>(hdr[0]) << 24) |
                   (static_cast<uint32_t>(hdr[1]) << 16) |
                   (static_cast<uint32_t>(hdr[2]) << 8) |
                   static_cast<uint32_t>(hdr[3]);
    if (len > kMaxPayloadBytes) {
        if (error) *error = "RPC frame exceeds maximum allowed size";
        return false;
    }
    std::string payload(len, '\0');
    if (len > 0 && !recv_exact(sock_fd, reinterpret_cast<uint8_t*>(payload.data()), len, out_fd, error)) {
        return false;
    }
    *out_json = std::move(payload);
    return true;
}

bool client_disconnected(int fd) {
    char probe = 0;
    ssize_t n = ::recv(fd, &probe, 1, MSG_PEEK | MSG_DONTWAIT);
    if (n == 0) return true;
    if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) return true;
    return false;
}

json::Value make_ok(const json::Value& id, json::Value result) {
    json::Value::Object obj;
    obj["jsonrpc"] = "2.0";
    obj["id"] = id;
    obj["result"] = std::move(result);
    return json::Value(std::move(obj));
}

json::Value make_err(const json::Value& id, int code, const std::string& message) {
    json::Value::Object err;
    err["code"] = code;
    err["message"] = message;
    json::Value::Object obj;
    obj["jsonrpc"] = "2.0";
    obj["id"] = id;
    obj["error"] = json::Value(std::move(err));
    return json::Value(std::move(obj));
}

artlet_idle_mode_t parse_idle_mode(const std::string& s) {
    if (s == "main") return ARTLET_IDLE_MAIN;
    if (s == "frame") return ARTLET_IDLE_FRAME;
    if (s == "test") return ARTLET_IDLE_TEST;
    if (s == "stable") return ARTLET_IDLE_STABLE;
    return ARTLET_IDLE_UI;
}

std::string to_lower_ascii(std::string_view s) {
    std::string out(s.size(), '\0');
    for (size_t i = 0; i < s.size(); ++i) {
        out[i] = static_cast<char>(std::tolower(static_cast<unsigned char>(s[i])));
    }
    return out;
}

bool activity_matches(std::string_view actual, std::string_view pattern, bool ignore_case) {
    if (pattern.empty()) return true;
    if (actual.empty()) return false;
    if (!ignore_case) {
        return actual.find(pattern) != std::string_view::npos;
    }
    return to_lower_ascii(actual).find(to_lower_ascii(pattern)) != std::string::npos;
}

bool is_node_editable(const runtime::UiNode& n) {
    return n.editable || n.role == "edit_text" ||
           std::find(n.actions.begin(), n.actions.end(), "set_text") != n.actions.end();
}

bool is_virtual_node_id(std::string_view node_id) {
    return node_id.rfind("compose:", 0) == 0 || node_id.rfind("a11y:", 0) == 0;
}

bool rects_overlap(int32_t l1, int32_t t1, int32_t r1, int32_t b1,
                   int32_t l2, int32_t t2, int32_t r2, int32_t b2) {
    return std::min(r1, r2) > std::max(l1, l2) && std::min(b1, b2) > std::max(t1, t2);
}

int32_t top_modal_window_index(const std::vector<runtime::UiNode>& nodes) {
    int32_t floor_idx = -1;
    for (const auto& n : nodes) {
        if (n.window_touchable && n.window_modal && n.window_index > floor_idx) {
            floor_idx = n.window_index;
        }
    }
    return floor_idx;
}

bool is_ancestor_of(const std::unordered_map<std::string, const runtime::UiNode*>& by_id,
                    const std::string& ancestor_id,
                    const std::string& descendant_id) {
    if (ancestor_id.empty() || descendant_id.empty()) return false;
    std::string cur = descendant_id;
    for (int hop = 0; hop < 64; ++hop) {
        auto it = by_id.find(cur);
        if (it == by_id.end() || it->second->parent_id.empty()) return false;
        if (it->second->parent_id == ancestor_id) return true;
        cur = it->second->parent_id;
    }
    return false;
}

artlet_status_t resolve_target_node(runtime::IRuntimeBackend& backend,
                                    const NodeSelector& sel,
                                    MatchPreference pref,
                                    runtime::SnapshotResult* out_snap,
                                    NodeMatchResult* out_match,
                                    std::string* error) {
    if (!out_snap || !out_match) return ARTLET_ERR_INVALID_ARG;
    auto st = backend.snapshot(out_snap, error, /*include_pixels=*/false, sel.unmerged);
    if (st != ARTLET_OK) return st;

    if (sel.tree_version.has_value() && out_snap->meta.tree_version != *sel.tree_version) {
        if (error) {
            *error = "stale treeVersion: expected " + std::to_string(*sel.tree_version) +
                     ", current " + std::to_string(out_snap->meta.tree_version);
        }
        return ARTLET_ERR_EXECUTION;
    }

    const int32_t fb_w = static_cast<int32_t>(out_snap->meta.buffer.width);
    const int32_t fb_h = static_cast<int32_t>(out_snap->meta.buffer.height);
    *out_match = match_node(out_snap->nodes, sel, fb_w, fb_h, pref, error);
    if (!out_match->node) {
        return ARTLET_ERR_NOT_FOUND;
    }
    return ARTLET_OK;
}

struct FocusedEditorHandle {
    NodeSelector selector;
    std::string target_node_id;
    std::string editor_node_id;
    std::string resource_id;
    std::string test_tag;
    std::string hint;
    std::string desc;
    std::string expected_text;
    std::string class_name;
    std::string role;
    int32_t left = 0;
    int32_t top = 0;
    int32_t right = 0;
    int32_t bottom = 0;
    int32_t window_index = 0;
    bool is_virtual = false;
    bool was_wrapper = false;
    bool allow_text_drift = false;
    std::vector<std::string> excluded_prior_focused_ids;
};

bool verify_editor_still_focused(runtime::IRuntimeBackend& backend,
                                 FocusedEditorHandle& handle,
                                 const char* phase,
                                 std::string* error) {
    runtime::SnapshotResult post_snap;
    std::string snap_err;
    if (backend.snapshot(&post_snap, &snap_err, /*include_pixels=*/false, handle.selector.unmerged) != ARTLET_OK) {
        if (error) *error = std::string("failed to verify editor focus ") + phase + ": " + snap_err;
        return false;
    }

    const int32_t post_fb_w = static_cast<int32_t>(post_snap.meta.buffer.width);
    const int32_t post_fb_h = static_cast<int32_t>(post_snap.meta.buffer.height);
    const int32_t post_modal = top_modal_window_index(post_snap.nodes);

    std::unordered_map<std::string, const runtime::UiNode*> post_by_id;
    post_by_id.reserve(post_snap.nodes.size());
    for (const auto& n : post_snap.nodes) post_by_id[n.node_id] = &n;

    // Re-evaluate the original selector (dropping treeVersion/ref/text if text just mutated).
    std::string rematched_id;
    size_t rematch_count = 0;
    NodeSelector post_sel = handle.selector;
    post_sel.tree_version.reset();
    post_sel.ref.reset();
    if (handle.allow_text_drift) {
        post_sel.text.reset();
        post_sel.text_contains.clear();
    }
    if (post_sel.has_criteria()) {
        NodeMatchResult post_match = match_node(
            post_snap.nodes, post_sel, post_fb_w, post_fb_h, MatchPreference::Edit, nullptr);
        if (post_match.node) {
            rematched_id = post_match.node->node_id;
            rematch_count = post_match.match_count;
        }
    }

    const bool has_stable_attrs =
        !handle.resource_id.empty() || !handle.test_tag.empty() ||
        !handle.hint.empty() || !handle.desc.empty();

    auto attrs_compatible = [&](const runtime::UiNode& n) -> bool {
        if (n.role != handle.role || (!handle.class_name.empty() && n.class_name != handle.class_name)) {
            return false;
        }
        if (!handle.resource_id.empty() && n.resource_id != handle.resource_id) return false;
        if (!handle.test_tag.empty() && n.test_tag != handle.test_tag) return false;
        if (!handle.hint.empty() && n.hint != handle.hint) return false;
        if (!handle.desc.empty() && n.content_desc != handle.desc) return false;
        return true;
    };

    // Count how many enabled editable nodes in the same window share identical stable attributes
    // so duplicated rows (e.g. identical RecyclerView inputs) can never be confused for one another.
    size_t same_attr_editors = 0;
    if (has_stable_attrs) {
        for (const auto& n : post_snap.nodes) {
            if (!n.enabled || !n.window_touchable ||
                n.window_index != handle.window_index || n.window_index < post_modal) {
                continue;
            }
            if (!is_node_editable(n)) continue;
            if (handle.is_virtual && !is_virtual_node_id(n.node_id)) continue;
            if (attrs_compatible(n)) ++same_attr_editors;
        }
    }

    auto was_unrelated_prior_focus = [&](const std::string& nid) -> bool {
        return std::find(handle.excluded_prior_focused_ids.begin(),
                         handle.excluded_prior_focused_ids.end(),
                         nid) != handle.excluded_prior_focused_ids.end();
    };

    const runtime::UiNode* verified = nullptr;
    for (const auto& n : post_snap.nodes) {
        if (!n.focused || !n.enabled || !n.window_touchable ||
            n.window_index != handle.window_index || n.window_index < post_modal) {
            continue;
        }
        if (!is_node_editable(n)) continue;
        if (handle.is_virtual && !is_virtual_node_id(n.node_id)) continue;
        if (was_unrelated_prior_focus(n.node_id)) continue;
        if (!attrs_compatible(n)) continue;

        bool matched_identity = false;
        if (!rematched_id.empty() && (rematch_count == 1 || handle.selector.has_nth)) {
            if (n.node_id == rematched_id) {
                matched_identity = true;
            } else if (handle.was_wrapper && is_ancestor_of(post_by_id, rematched_id, n.node_id)) {
                matched_identity = true;
            } else if (!handle.selector.node_id.empty()) {
                matched_identity = false;
            }
        }
        if (!matched_identity && n.node_id == handle.editor_node_id) {
            if (handle.allow_text_drift || has_stable_attrs || n.text == handle.expected_text) {
                matched_identity = true;
            }
        }
        if (!matched_identity && has_stable_attrs && same_attr_editors == 1) {
            matched_identity = true;
        }
        if (!matched_identity &&
            rects_overlap(n.left, n.top, n.right, n.bottom,
                          handle.left, handle.top, handle.right, handle.bottom) &&
            (handle.allow_text_drift || n.text == handle.expected_text)) {
            matched_identity = true;
        }

        if (matched_identity) {
            verified = &n;
            break;
        }
    }

    if (!verified) {
        if (error) {
            *error = std::string("target editor is not focused ") + phase + ": " + handle.editor_node_id;
        }
        return false;
    }

    // Refresh retained handle to track the verified node across subsequent steps in a chained edit.
    handle.editor_node_id = verified->node_id;
    handle.left = verified->left;
    handle.top = verified->top;
    handle.right = verified->right;
    handle.bottom = verified->bottom;
    handle.expected_text = verified->text;
    handle.excluded_prior_focused_ids.clear();
    return true;
}

// Verify the matched target is an enabled, touchable editor (or wraps one), tap it to focus,
// and verify the intended editor actually holds focus before any clear/text/ime-action mutates state.
artlet_status_t focus_target_editor(runtime::IRuntimeBackend& backend,
                                    const NodeSelector& sel,
                                    runtime::SnapshotResult* out_snap,
                                    NodeMatchResult* out_match,
                                    FocusedEditorHandle* out_handle,
                                    uint64_t* out_seq,
                                    std::string* error) {
    auto st = resolve_target_node(backend, sel, MatchPreference::Edit, out_snap, out_match, error);
    if (st != ARTLET_OK) return st;

    const runtime::UiNode* target = out_match->node;
    if (!target->enabled) {
        if (error) *error = "matched target editor is disabled: " + target->node_id;
        return ARTLET_ERR_EXECUTION;
    }
    const int32_t modal_floor = top_modal_window_index(out_snap->nodes);
    if (!target->window_touchable || target->window_index < modal_floor) {
        if (error) *error = "matched target editor is blocked by a foreground modal window: " + target->node_id;
        return ARTLET_ERR_EXECUTION;
    }

    const int32_t fb_w = static_cast<int32_t>(out_snap->meta.buffer.width);
    const int32_t fb_h = static_cast<int32_t>(out_snap->meta.buffer.height);

    // If the matched node is a wrapper (e.g. TextInputLayout), locate its enabled editable child.
    const runtime::UiNode* editor = is_node_editable(*target) ? target : nullptr;
    if (!editor) {
        std::unordered_map<std::string, const runtime::UiNode*> by_id;
        by_id.reserve(out_snap->nodes.size());
        for (const auto& n : out_snap->nodes) by_id[n.node_id] = &n;
        for (const auto& n : out_snap->nodes) {
            if (!n.enabled || !is_node_editable(n) || n.window_index != target->window_index) continue;
            if (is_ancestor_of(by_id, target->node_id, n.node_id)) {
                editor = &n;
                break;
            }
        }
    }
    if (!editor) {
        if (error) *error = "matched target node is not editable: " + target->node_id;
        return ARTLET_ERR_EXECUTION;
    }

    FocusedEditorHandle handle;
    handle.selector = sel;
    handle.target_node_id = target->node_id;
    handle.editor_node_id = editor->node_id;
    handle.resource_id = editor->resource_id;
    handle.test_tag = editor->test_tag;
    handle.hint = editor->hint;
    handle.desc = editor->content_desc;
    handle.expected_text = editor->text;
    handle.class_name = editor->class_name;
    handle.role = editor->role;
    handle.left = editor->left;
    handle.top = editor->top;
    handle.right = editor->right;
    handle.bottom = editor->bottom;
    handle.window_index = editor->window_index;
    handle.is_virtual = is_virtual_node_id(editor->node_id);
    handle.was_wrapper = (editor != target);

    int32_t tap_x = out_match->center_x;
    int32_t tap_y = out_match->center_y;
    if (handle.was_wrapper && handle.right > handle.left && handle.bottom > handle.top) {
        const int32_t cl = fb_w > 0 ? std::clamp(handle.left, 0, fb_w) : handle.left;
        const int32_t ct = fb_h > 0 ? std::clamp(handle.top, 0, fb_h) : handle.top;
        const int32_t cr = fb_w > 0 ? std::clamp(handle.right, 0, fb_w) : handle.right;
        const int32_t cb = fb_h > 0 ? std::clamp(handle.bottom, 0, fb_h) : handle.bottom;
        if (cr > cl && cb > ct) {
            tap_x = (cl + cr) / 2;
            tap_y = (ct + cb) / 2;
        }
    }

    int32_t max_win = 0;
    for (const auto& n : out_snap->nodes) {
        if (n.window_index > max_win) max_win = n.window_index;
        // Record any DIFFERENT editable node that already held focus before our tap so a failed
        // focus transfer on identical sibling rows can never misidentify the old focused row.
        if (!editor->focused && n.focused && is_node_editable(n) && n.node_id != editor->node_id) {
            handle.excluded_prior_focused_ids.push_back(n.node_id);
        }
    }

    if (!editor->focused || max_win > handle.window_index) {
        st = backend.tap(tap_x, tap_y, out_seq, error);
        if (st != ARTLET_OK) return st;

        if (!verify_editor_still_focused(backend, handle, "after tap", error)) {
            return ARTLET_ERR_EXECUTION;
        }
    }

    out_match->center_x = tap_x;
    out_match->center_y = tap_y;
    if (out_handle) *out_handle = std::move(handle);
    return ARTLET_OK;
}

void attach_matched_node(json::Value::Object& res, const NodeMatchResult& match) {
    if (!match.node) return;
    res["x"] = static_cast<int64_t>(match.center_x);
    res["y"] = static_cast<int64_t>(match.center_y);
    res["nodeId"] = match.node->node_id;
    res["matchCount"] = static_cast<uint64_t>(match.match_count);
    if (match.ref > 0) {
        res["ref"] = static_cast<int64_t>(match.ref);
    }
    res["matchedNode"] = runtime::node_to_json(*match.node, runtime::TreeJsonOptions{.compact = true});
}

bool compute_scroll_swipe_in_rect(int32_t left,
                                  int32_t top,
                                  int32_t right,
                                  int32_t bottom,
                                  const std::string& direction,
                                  int32_t distance_px,
                                  int32_t* x1,
                                  int32_t* y1,
                                  int32_t* x2,
                                  int32_t* y2,
                                  std::string* error) {
    const int32_t w = right - left;
    const int32_t h = bottom - top;
    if (w <= 4 || h <= 4) {
        if (error) *error = "scroll target bounds too small";
        return false;
    }
    const int32_t cx = left + w / 2;
    const int32_t cy = top + h / 2;
    const int32_t pad_x = std::max(8, std::min(32, w / 10));
    const int32_t pad_y = std::max(8, std::min(32, h / 10));
    const int32_t min_x = std::min(right - 1, left + pad_x);
    const int32_t max_x = std::max(min_x, right - pad_x);
    const int32_t min_y = std::min(bottom - 1, top + pad_y);
    const int32_t max_y = std::max(min_y, bottom - pad_y);

    *x1 = cx;
    *y1 = cy;
    *x2 = cx;
    *y2 = cy;
    if (direction == "down" || direction == "up") {
        const int32_t avail = std::max(1, max_y - min_y);
        const int32_t dist = distance_px > 0 ? std::min(distance_px, avail)
                                             : std::max(1, (avail * 85) / 100);
        if (direction == "down") {
            *y1 = std::min(max_y, cy + dist / 2);
            *y2 = std::max(min_y, *y1 - dist);
        } else {
            *y1 = std::max(min_y, cy - dist / 2);
            *y2 = std::min(max_y, *y1 + dist);
        }
    } else {
        const int32_t avail = std::max(1, max_x - min_x);
        const int32_t dist = distance_px > 0 ? std::min(distance_px, avail)
                                             : std::max(1, (avail * 85) / 100);
        if (direction == "right") {
            *x1 = std::min(max_x, cx + dist / 2);
            *x2 = std::max(min_x, *x1 - dist);
        } else {
            *x1 = std::max(min_x, cx - dist / 2);
            *x2 = std::min(max_x, *x1 + dist);
        }
    }
    return true;
}

bool maybe_wait_idle_after_action(runtime::IRuntimeBackend& backend,
                                  const json::Value& params,
                                  uint64_t seq,
                                  json::Value::Object* res,
                                  std::string* error) {
    if (!params.has("waitIdle")) return true;
    const auto& wi = params.get("waitIdle");
    artlet_idle_mode_t mode = ARTLET_IDLE_UI;
    if (wi.is_bool()) {
        if (!wi.as_bool()) return true;
    } else if (wi.is_string()) {
        const std::string s = wi.as_string();
        if (s.empty() || s == "false" || s == "off") return true;
        mode = parse_idle_mode(s);
    } else {
        if (error) *error = "'waitIdle' must be a boolean or idle mode string";
        return false;
    }

    int64_t timeout_raw = params.get("waitIdleTimeoutMs").as_int(3000);
    if (timeout_raw <= 0) timeout_raw = 3000;
    if (timeout_raw > 600000) timeout_raw = 600000;
    artlet_idle_report_t report{};
    std::string idle_err;
    if (backend.wait_idle(mode, seq, static_cast<uint32_t>(timeout_raw), &report, &idle_err) != ARTLET_OK) {
        if (error) *error = idle_err;
        return false;
    }
    if (res) {
        (*res)["idle"] = (report.is_idle != 0);
        (*res)["lastCommittedFrame"] = report.last_committed_frame;
        (*res)["idleReason"] = report.reason ? report.reason : "ok";
    }
    return true;
}

bool is_mutating_method(std::string_view method) {
    return method == "tap" || method == "touch" || method == "swipe" || method == "long_press" ||
           method == "scroll" || method == "key" || method == "text" || method == "clear_text" ||
           method == "ime_action" || method == "advance_clock" || method == "resize" ||
           method == "network" || method == "picker" || method == "device_reload" ||
           method == "stop";
}

}  // namespace

ControlServer::ControlServer(std::filesystem::path socket_path, runtime::IRuntimeBackend& backend)
    : socket_path_(std::move(socket_path)), backend_(backend) {}

ControlServer::~ControlServer() {
    stop();
}

bool ControlServer::start(std::string* error) {
    if (running_.load()) return true;

    struct sockaddr_un addr {};
    const std::string path_str = socket_path_.string();
    if (path_str.size() >= sizeof(addr.sun_path)) {
        if (error) *error = "Unix socket path too long: " + path_str;
        return false;
    }

    ::unlink(path_str.c_str());

    int fd = create_socket();
    if (fd < 0) {
        if (error) *error = std::string("socket(AF_UNIX) failed: ") + std::strerror(errno);
        return false;
    }

    addr.sun_family = AF_UNIX;
    std::strncpy(addr.sun_path, path_str.c_str(), sizeof(addr.sun_path) - 1);

    if (::bind(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) != 0) {
        if (error) *error = std::string("bind(") + path_str + ") failed: " + std::strerror(errno);
        ::close(fd);
        return false;
    }

    if (::listen(fd, 16) != 0) {
        if (error) *error = std::string("listen failed: ") + std::strerror(errno);
        ::close(fd);
        ::unlink(path_str.c_str());
        return false;
    }

    listen_fd_ = fd;
    running_.store(true, std::memory_order_release);
    stop_requested_.store(false, std::memory_order_release);
    server_thread_ = std::thread(&ControlServer::serve_loop, this);
    return true;
}

void ControlServer::stop() {
    bool was_running = running_.exchange(false, std::memory_order_acq_rel);
    if (listen_fd_ >= 0) {
        ::shutdown(listen_fd_, SHUT_RDWR);
        ::close(listen_fd_);
        listen_fd_ = -1;
    }
    if (was_running && server_thread_.joinable()) {
        server_thread_.join();
    }
    for (auto& pw : pending_waits_) {
        if (pw.client_fd >= 0) {
            ::close(pw.client_fd);
            pw.client_fd = -1;
        }
    }
    pending_waits_.clear();
    if (!socket_path_.empty()) {
        ::unlink(socket_path_.c_str());
    }
}

void ControlServer::set_aux_listener(int fd, std::function<void()> on_readable) {
    aux_listen_fd_ = fd;
    aux_on_readable_ = std::move(on_readable);
}

void ControlServer::serve_loop() {
    while (running_.load(std::memory_order_acquire)) {
        std::vector<struct pollfd> pfds;
        pfds.reserve(2u + pending_waits_.size());

        struct pollfd p_listen{};
        p_listen.fd = listen_fd_;
        p_listen.events = POLLIN;
        pfds.push_back(p_listen);

        const size_t aux_idx = (aux_listen_fd_ >= 0) ? pfds.size() : static_cast<size_t>(-1);
        if (aux_listen_fd_ >= 0) {
            struct pollfd p_aux{};
            p_aux.fd = aux_listen_fd_;
            p_aux.events = POLLIN;
            pfds.push_back(p_aux);
        }

        const size_t wait_base_idx = pfds.size();
        int poll_timeout_ms = 50;
        const auto now = std::chrono::steady_clock::now();
        for (const auto& pw : pending_waits_) {
            struct pollfd p_wait{};
            p_wait.fd = pw.client_fd;
            p_wait.events = POLLIN;
            pfds.push_back(p_wait);

            const auto next_wake = std::min(pw.next_poll_tp, pw.deadline);
            const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(next_wake - now).count();
            poll_timeout_ms = std::min<int>(poll_timeout_ms, static_cast<int>(std::clamp<int64_t>(ms, 1, 50)));
        }

        int pr = ::poll(pfds.data(), static_cast<nfds_t>(pfds.size()), poll_timeout_ms);
        if (pr < 0) {
            if (errno == EINTR) continue;
            if (!running_.load(std::memory_order_acquire)) break;
            continue;
        }

        // Drop any waiting clients that disconnected before checking new events.
        if (pr > 0 && !pending_waits_.empty()) {
            size_t out_idx = 0;
            for (size_t i = 0; i < pending_waits_.size(); ++i) {
                const short revents = pfds[wait_base_idx + i].revents;
                const bool closed = ((revents & (POLLHUP | POLLERR | POLLNVAL)) != 0) ||
                                    (((revents & POLLIN) != 0) && client_disconnected(pending_waits_[i].client_fd));
                if (closed) {
                    ::close(pending_waits_[i].client_fd);
                    continue;
                }
                if (out_idx != i) {
                    pending_waits_[out_idx] = std::move(pending_waits_[i]);
                }
                ++out_idx;
            }
            pending_waits_.resize(out_idx);
        }

        if (pr > 0 && aux_idx != static_cast<size_t>(-1) &&
            (pfds[aux_idx].revents & POLLIN) != 0 && aux_on_readable_) {
            aux_on_readable_();
        }

        bool state_mutated = false;
        if (pr > 0 && (pfds[0].revents & POLLIN) != 0) {
            int client_fd = accept_client(listen_fd_);
            if (client_fd >= 0) {
                // The guest shares our PID. Only an external host client may send
                // control requests (including picker grants).
#ifdef __APPLE__
                pid_t peer = 0;
                socklen_t size = sizeof(peer);
                const bool external =
                    !::getsockopt(client_fd, SOL_LOCAL, LOCAL_PEERPID, &peer, &size) &&
                    peer != getpid();
#else
                struct ucred peer{};
                socklen_t size = sizeof(peer);
                const bool external = !::getsockopt(client_fd, SOL_SOCKET, SO_PEERCRED, &peer, &size) &&
                                      peer.pid != getpid() && peer.uid == geteuid();
#endif
                bool close_now = true;
                if (external || !vfs::paths::installed()) {
                    close_now = handle_client(client_fd, &state_mutated);
                }
                if (close_now) {
                    ::close(client_fd);
                }
            }
        }

        if (!pending_waits_.empty()) {
            service_pending_waits(state_mutated);
        }
    }

    // Drain remaining waiters cleanly on shutdown.
    if (!pending_waits_.empty()) {
        service_pending_waits(/*force_now=*/true);
        for (auto& pw : pending_waits_) {
            if (pw.client_fd >= 0) {
                ::close(pw.client_fd);
                pw.client_fd = -1;
            }
        }
        pending_waits_.clear();
    }
}

void ControlServer::service_pending_waits(bool force_now) {
    const auto now = std::chrono::steady_clock::now();
    size_t out_idx = 0;
    for (size_t i = 0; i < pending_waits_.size(); ++i) {
        auto& pw = pending_waits_[i];
        const bool stopping = !running_.load(std::memory_order_acquire) ||
                              stop_requested_.load(std::memory_order_acquire);
        const bool due = force_now || stopping || now >= pw.next_poll_tp || now >= pw.deadline;
        if (due) {
            RpcResponse resp;
            if (evaluate_wait(pw, &resp)) {
                send_frame(pw.client_fd, resp.payload.dump(), resp.attached_fd, nullptr);
                ::close(pw.client_fd);
                pw.client_fd = -1;
                continue;
            }
            const auto after = std::chrono::steady_clock::now();
            pw.next_poll_tp = std::min(pw.deadline, after + std::chrono::milliseconds(pw.interval_ms));
        }
        if (out_idx != i) {
            pending_waits_[out_idx] = std::move(pw);
        }
        ++out_idx;
    }
    pending_waits_.resize(out_idx);
}

bool ControlServer::evaluate_wait(PendingWait& pw, RpcResponse* out_resp) {
    const auto now = std::chrono::steady_clock::now();
    const auto elapsed_now = [&]() {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
                   std::chrono::steady_clock::now() - pw.start_tp)
            .count();
    };

    auto finish_failed = [&](const std::string& reason,
                             uint64_t frame_id,
                             uint64_t tree_ver,
                             const std::string& act_name) -> bool {
        json::Value::Object res;
        res["matched"] = false;
        res["reason"] = reason;
        res["elapsedMs"] = static_cast<int64_t>(elapsed_now());
        res["frameId"] = frame_id;
        res["treeVersion"] = tree_ver;
        if (!act_name.empty()) res["activityName"] = act_name;
        *out_resp = {make_ok(pw.id, json::Value(std::move(res))), -1};
        return true;
    };

    if (!running_.load(std::memory_order_acquire) ||
        stop_requested_.load(std::memory_order_acquire)) {
        return finish_failed("stopped", pw.base_frame_id, pw.base_tree_version, pw.base_activity);
    }

    json::Value st_json = backend_.status_json();
    uint64_t cur_frame_id = static_cast<uint64_t>(st_json.get("frameId").as_int(0));
    uint64_t cur_tree_ver = static_cast<uint64_t>(st_json.get("treeVersion").as_int(0));
    const std::string pre_activity = st_json.get("activityName").as_string();
    std::string cur_activity = pre_activity;

    if (!st_json.get("running").as_bool(true)) {
        return finish_failed("not_running", cur_frame_id, cur_tree_ver, cur_activity);
    }
    if (backend_.has_uncaught_error()) {
        return finish_failed("app_error: " + st_json.get("lastError").as_string(),
                             cur_frame_id, cur_tree_ver, cur_activity);
    }

    // If we already ran at least one check and deadline has elapsed, fail cleanly without late matches.
    if (pw.eval_count > 0 && now >= pw.deadline) {
        return finish_failed("timeout", cur_frame_id, cur_tree_ver, cur_activity);
    }

    bool prelim_ok = true;
    if (pw.wait_change) {
        const bool changed = (cur_frame_id != pw.base_frame_id) ||
                             (cur_tree_ver != pw.base_tree_version) ||
                             (cur_activity != pw.base_activity);
        if (!changed) prelim_ok = false;
    }
    if (prelim_ok && !pw.activity.empty() && !pw.selector.has_criteria()) {
        const bool act_hit = activity_matches(cur_activity, pw.activity, pw.selector.ignore_case);
        const bool act_want = pw.gone ? !act_hit : act_hit;
        if (!act_want) prelim_ok = false;
    }

    const bool need_snap = prelim_ok && (pw.selector.has_criteria() || pw.include_tree);
    runtime::SnapshotResult snap;
    bool has_snap = false;
    bool snap_failed = false;

    if (need_snap) {
        const auto rem_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                pw.deadline - std::chrono::steady_clock::now())
                                .count();
        if (pw.eval_count > 0 && rem_ms <= 0) {
            return finish_failed("timeout", cur_frame_id, cur_tree_ver, cur_activity);
        }
        const uint32_t snap_budget = static_cast<uint32_t>(
            std::clamp<int64_t>(rem_ms > 0 ? rem_ms : 50, 10, 2000));
        std::string snap_err;
        if (backend_.snapshot_with_timeout(&snap, &snap_err, /*include_pixels=*/false,
                                           pw.selector.unmerged, snap_budget) == ARTLET_OK) {
            has_snap = true;
            cur_frame_id = snap.meta.frame_id;
            cur_tree_ver = snap.meta.tree_version;
            if (!snap.activity_name.empty()) {
                cur_activity = snap.activity_name;
            } else if (!pw.activity.empty()) {
                // Revalidate Activity name on backends that do not populate snap.activity_name
                // so activity + tree cannot be mixed across a transition.
                const std::string post_activity = backend_.status_json().get("activityName").as_string();
                if (post_activity != pre_activity) {
                    has_snap = false;
                    snap_failed = true;
                }
            }
        } else {
            snap_failed = true;
        }
    }

    // Check deadline after potentially blocking snapshot acquisition so a late completion
    // past timeoutMs is never reported as matched.
    if (std::chrono::steady_clock::now() > pw.deadline) {
        return finish_failed(snap_failed && pw.include_tree ? "timeout_waiting_tree" : "timeout",
                             cur_frame_id, cur_tree_ver, cur_activity);
    }

    if (has_snap && pw.selector.tree_version.has_value() &&
        snap.meta.tree_version != *pw.selector.tree_version) {
        *out_resp = {make_err(pw.id, -32001,
                              "stale treeVersion: expected " + std::to_string(*pw.selector.tree_version) +
                                  ", current " + std::to_string(snap.meta.tree_version)),
                     -1};
        return true;
    }

    bool matched = prelim_ok && !snap_failed;
    if (matched && pw.wait_change) {
        const bool changed = (cur_frame_id != pw.base_frame_id) ||
                             (cur_tree_ver != pw.base_tree_version) ||
                             (cur_activity != pw.base_activity);
        if (!changed) matched = false;
    }
    if (matched && !pw.activity.empty()) {
        const bool act_hit = activity_matches(cur_activity, pw.activity, pw.selector.ignore_case);
        const bool act_want = (pw.gone && !pw.selector.has_criteria()) ? !act_hit : act_hit;
        if (!act_want) matched = false;
    }

    NodeMatchResult match;
    if (matched && pw.selector.has_criteria()) {
        if (!has_snap) {
            matched = false;
        } else {
            const int32_t fb_w = static_cast<int32_t>(snap.meta.buffer.width);
            const int32_t fb_h = static_cast<int32_t>(snap.meta.buffer.height);
            match = match_node(snap.nodes, pw.selector, fb_w, fb_h, MatchPreference::None, nullptr);
            matched = pw.gone ? (match.node == nullptr) : (match.node != nullptr);
        }
    }

    if (matched && pw.include_tree && !has_snap) {
        matched = false;
    }

    ++pw.eval_count;
    if (matched) {
        json::Value::Object res;
        res["matched"] = true;
        res["reason"] = pw.gone ? "gone" : (pw.wait_change && !pw.selector.has_criteria() && pw.activity.empty()
                                                ? "changed"
                                                : "matched");
        res["elapsedMs"] = static_cast<int64_t>(elapsed_now());
        res["frameId"] = cur_frame_id;
        res["treeVersion"] = cur_tree_ver;
        if (!cur_activity.empty()) res["activityName"] = cur_activity;
        if (match.node) {
            res["matchCount"] = static_cast<uint64_t>(match.match_count);
            res["node"] = runtime::node_to_json(*match.node, runtime::TreeJsonOptions{.compact = pw.compact});
        }
        if (pw.include_tree && has_snap) {
            const int32_t fb_w = static_cast<int32_t>(snap.meta.buffer.width);
            const int32_t fb_h = static_cast<int32_t>(snap.meta.buffer.height);
            auto indices = filter_tree_indices(snap.nodes, pw.compact, pw.interactive_only, fb_w, fb_h);
            res["tree"] = filtered_nodes_to_json(snap.nodes, indices,
                                                 runtime::TreeJsonOptions{.compact = pw.compact});
        }
        *out_resp = {make_ok(pw.id, json::Value(std::move(res))), -1};
        return true;
    }

    if (std::chrono::steady_clock::now() >= pw.deadline) {
        return finish_failed(snap_failed && pw.include_tree ? "timeout_waiting_tree" : "timeout",
                             cur_frame_id, cur_tree_ver, cur_activity);
    }
    return false;
}

bool ControlServer::handle_client(int client_fd, bool* out_mutated) {
    if (out_mutated) *out_mutated = false;
    std::string raw_req;
    int req_fd = -1;
    std::string err;
    if (!recv_frame(client_fd, &raw_req, &req_fd, &err)) {
        if (req_fd >= 0) ::close(req_fd);
        return true;
    }
    if (req_fd >= 0) ::close(req_fd);

    json::Value req;
    if (!json::parse(raw_req, req, &err)) {
        auto resp = make_err(json::Value(nullptr), -32700, "parse error: " + err);
        send_frame(client_fd, resp.dump(), -1, nullptr);
        return true;
    }

    const std::string method = req.get("method").as_string();
    if (method == "wait_for") {
        const json::Value id = req.has("id") ? req.get("id") : json::Value(1);
        const json::Value params = req.has("params") ? req.get("params") : json::Value(json::Value::Object{});

        if (pending_waits_.size() >= kMaxPendingWaits) {
            auto resp = make_err(id, -32002, "too many concurrent wait_for requests");
            send_frame(client_fd, resp.dump(), -1, nullptr);
            return true;
        }

        PendingWait pw;
        pw.client_fd = client_fd;
        pw.id = id;
        if (!parse_selector_params(params, &pw.selector, &err)) {
            auto resp = make_err(id, -32602, err);
            send_frame(client_fd, resp.dump(), -1, nullptr);
            return true;
        }
        pw.gone = params.get("gone").as_bool(false);
        pw.activity = params.has("activity") && params.get("activity").is_string()
                          ? params.get("activity").as_string()
                          : "";
        pw.wait_change = params.get("change").as_bool(false);
        pw.include_tree = params.get("includeTree").as_bool(false);
        pw.compact = params.get("compact").as_bool(false);
        pw.interactive_only = params.get("interactiveOnly").as_bool(false);

        if (!pw.selector.has_criteria() && pw.activity.empty() && !pw.wait_change) {
            auto resp = make_err(id, -32602,
                                 "wait_for requires a node selector, 'activity', or 'change: true'");
            send_frame(client_fd, resp.dump(), -1, nullptr);
            return true;
        }
        if (pw.gone && !pw.selector.has_criteria() && pw.activity.empty()) {
            auto resp = make_err(id, -32602,
                                 "wait_for with 'gone: true' requires a node selector or 'activity'");
            send_frame(client_fd, resp.dump(), -1, nullptr);
            return true;
        }

        int64_t timeout_raw = params.get("timeoutMs").as_int(5000);
        if (timeout_raw < 1 || timeout_raw > 600000) {
            auto resp = make_err(id, -32602, "'timeoutMs' must be between 1 and 600000");
            send_frame(client_fd, resp.dump(), -1, nullptr);
            return true;
        }
        int64_t interval_raw = params.get("intervalMs").as_int(100);
        if (interval_raw < 16 || interval_raw > 5000) {
            auto resp = make_err(id, -32602, "'intervalMs' must be between 16 and 5000");
            send_frame(client_fd, resp.dump(), -1, nullptr);
            return true;
        }

        pw.interval_ms = interval_raw;
        pw.start_tp = std::chrono::steady_clock::now();
        pw.deadline = pw.start_tp + std::chrono::milliseconds(timeout_raw);

        json::Value base_status = backend_.status_json();
        pw.base_frame_id = params.has("sinceFrameId")
                               ? static_cast<uint64_t>(params.get("sinceFrameId").as_int(0))
                               : static_cast<uint64_t>(base_status.get("frameId").as_int(0));
        pw.base_tree_version = params.has("sinceTreeVersion")
                                   ? static_cast<uint64_t>(params.get("sinceTreeVersion").as_int(0))
                                   : static_cast<uint64_t>(base_status.get("treeVersion").as_int(0));
        pw.base_activity = base_status.get("activityName").as_string();

        RpcResponse immediate;
        if (evaluate_wait(pw, &immediate)) {
            send_frame(client_fd, immediate.payload.dump(), immediate.attached_fd, nullptr);
            return true;
        }

        const auto after = std::chrono::steady_clock::now();
        pw.next_poll_tp = std::min(pw.deadline, after + std::chrono::milliseconds(pw.interval_ms));
        pending_waits_.push_back(std::move(pw));
        return false;  // Keep socket open and service incrementally from serve_loop().
    }

    if (out_mutated && is_mutating_method(method)) {
        *out_mutated = true;
    }
    RpcResponse resp = dispatch(req);
    send_frame(client_fd, resp.payload.dump(), resp.attached_fd, nullptr);
    return true;
}

RpcResponse ControlServer::dispatch(const json::Value& req) {
    const json::Value id = req.has("id") ? req.get("id") : json::Value(1);
    const std::string method = req.get("method").as_string();
    const json::Value params = req.has("params") ? req.get("params") : json::Value(json::Value::Object{});

    if (method == "compat") {
        json::Value report;
        std::string reason;
        if (!backend_.compatibility_report(&report, &reason)) {
            return {make_err(id, -32000, reason), -1};
        }
        return {make_ok(id, std::move(report)), -1};
    }
    if (method == "status") {
        return {make_ok(id, backend_.status_json()), -1};
    }

    if (method == "frame_stats") {
        const bool reset = params.get("reset").as_bool(false);
        const bool include_samples = params.get("includeSamples").as_bool(false);
        return {make_ok(id, backend_.frame_stats_json(reset, include_samples)), -1};
    }

    if (method == "tree" || method == "snapshot") {
        const bool include_image = (method == "snapshot") && params.get("includeImage").as_bool(true);
        const bool unmerged = params.get("unmerged").as_bool(false);
        const bool compact = params.get("compact").as_bool(false);
        const bool interactive_only = params.get("interactiveOnly").as_bool(false);
        const bool annotate = params.get("annotate").as_bool(false);

        runtime::SnapshotResult snap;
        std::string err;
        if (backend_.snapshot(&snap, &err, include_image, unmerged) != ARTLET_OK) {
            return {make_err(id, -32000, err), -1};
        }

        const int32_t fb_w = static_cast<int32_t>(snap.meta.buffer.width);
        const int32_t fb_h = static_cast<int32_t>(snap.meta.buffer.height);
        int32_t top_window_index = 0;
        for (const auto& n : snap.nodes) {
            if (n.window_index > top_window_index) top_window_index = n.window_index;
        }

        std::vector<SomAnnotation> annotations;
        if (annotate) {
            annotations = select_som_nodes(snap.nodes, fb_w, fb_h);
        }
        auto indices = filter_tree_indices(snap.nodes, compact, interactive_only, fb_w, fb_h);

        json::Value::Object res;
        res["frameId"] = snap.meta.frame_id;
        res["treeVersion"] = snap.meta.tree_version;
        res["inputSequence"] = snap.meta.input_sequence;
        res["timestampNs"] = snap.meta.timestamp_ns;
        res["unmerged"] = unmerged;
        if (compact) res["compact"] = true;
        if (interactive_only) res["interactiveOnly"] = true;
        res["totalNodeCount"] = static_cast<uint64_t>(snap.nodes.size());
        res["nodeCount"] = static_cast<uint64_t>(indices.size());
        res["topWindowIndex"] = static_cast<int64_t>(top_window_index);
        res["tree"] = filtered_nodes_to_json(snap.nodes, indices,
                                             runtime::TreeJsonOptions{.compact = compact},
                                             annotate ? &annotations : nullptr);
        if (annotate) {
            res["annotations"] = annotations_to_json(snap.nodes, annotations);
        }

        int attach_fd = -1;
        pal::SharedMemory owned_shm;
        if (include_image && snap.shm_fd >= 0) {
            json::Value::Object img;
            img["width"] = snap.meta.buffer.width;
            img["height"] = snap.meta.buffer.height;
            img["stride"] = snap.meta.buffer.stride;
            img["format"] = "RGBA8888";
            img["byteSize"] = static_cast<uint64_t>(snap.meta.buffer.stride) * snap.meta.buffer.height;
            res["image"] = json::Value(std::move(img));
            owned_shm = std::move(snap.shm_owner);
            attach_fd = owned_shm.valid() ? owned_shm.fd() : snap.shm_fd;
        }
        return RpcResponse{make_ok(id, json::Value(std::move(res))), attach_fd, std::move(owned_shm)};
    }

    if (method == "tap") {
        NodeSelector sel;
        std::string err;
        if (!parse_selector_params(params, &sel, &err)) {
            return {make_err(id, -32602, err), -1};
        }
        uint64_t seq = 0;
        json::Value::Object res;
        artlet_status_t st = ARTLET_ERR_INVALID_ARG;
        if (sel.has_criteria()) {
            runtime::SnapshotResult snap;
            NodeMatchResult match;
            st = resolve_target_node(backend_, sel, MatchPreference::Click, &snap, &match, &err);
            if (st == ARTLET_OK) {
                st = backend_.tap(match.center_x, match.center_y, &seq, &err);
                if (st == ARTLET_OK) {
                    attach_matched_node(res, match);
                }
            }
        } else if (params.has("x") && params.has("y")) {
            const int32_t x = static_cast<int32_t>(params.get("x").as_int());
            const int32_t y = static_cast<int32_t>(params.get("y").as_int());
            st = backend_.tap(x, y, &seq, &err);
        } else {
            err = "tap requires ('x', 'y') or a node selector ('tag', 'nodeId', 'text', 'textContains', 'resourceId', 'desc', 'hint', 'role', 'ref')";
        }
        if (st != ARTLET_OK) {
            return {make_err(id, -32001, err), -1};
        }
        res["inputSequence"] = seq;
        if (!maybe_wait_idle_after_action(backend_, params, seq, &res, &err)) {
            return {make_err(id, -32002, err), -1};
        }
        return {make_ok(id, json::Value(std::move(res))), -1};
    }

    if (method == "touch") {
        const std::string action_str = params.get("action").as_string();
        runtime::TouchAction action = runtime::TouchAction::Cancel;
        if (action_str == "down") {
            action = runtime::TouchAction::Down;
        } else if (action_str == "move") {
            action = runtime::TouchAction::Move;
        } else if (action_str == "up") {
            action = runtime::TouchAction::Up;
        } else if (action_str == "cancel") {
            action = runtime::TouchAction::Cancel;
        } else {
            return {make_err(id, -32001, "touch requires action in {down, move, up, cancel}"), -1};
        }
        if (action != runtime::TouchAction::Cancel && (!params.has("x") || !params.has("y"))) {
            return {make_err(id, -32001, "touch " + action_str + " requires 'x' and 'y'"), -1};
        }
        int32_t x = static_cast<int32_t>(params.get("x").as_int(0));
        int32_t y = static_cast<int32_t>(params.get("y").as_int(0));
        uint64_t seq = 0;
        std::string err;
        if (backend_.touch(action, x, y, &seq, &err) != ARTLET_OK) {
            return {make_err(id, -32001, err), -1};
        }
        json::Value::Object res;
        res["inputSequence"] = seq;
        return {make_ok(id, json::Value(std::move(res))), -1};
    }

    if (method == "swipe") {
        if (!params.has("x1") || !params.has("y1") || !params.has("x2") || !params.has("y2")) {
            return {make_err(id, -32001, "swipe requires 'x1', 'y1', 'x2', 'y2'"), -1};
        }
        int32_t x1 = static_cast<int32_t>(params.get("x1").as_int());
        int32_t y1 = static_cast<int32_t>(params.get("y1").as_int());
        int32_t x2 = static_cast<int32_t>(params.get("x2").as_int());
        int32_t y2 = static_cast<int32_t>(params.get("y2").as_int());
        int32_t dur = static_cast<int32_t>(params.get("durationMs").as_int(300));
        uint64_t seq = 0;
        std::string err;
        if (backend_.swipe(x1, y1, x2, y2, dur, &seq, &err) != ARTLET_OK) {
            return {make_err(id, -32001, err), -1};
        }
        json::Value::Object res;
        res["inputSequence"] = seq;
        if (!maybe_wait_idle_after_action(backend_, params, seq, &res, &err)) {
            return {make_err(id, -32002, err), -1};
        }
        return {make_ok(id, json::Value(std::move(res))), -1};
    }

    if (method == "long_press") {
        NodeSelector sel;
        std::string err;
        if (!parse_selector_params(params, &sel, &err)) {
            return {make_err(id, -32602, err), -1};
        }
        int32_t dur = static_cast<int32_t>(params.get("durationMs").as_int(650));
        uint64_t seq = 0;
        json::Value::Object res;
        artlet_status_t st = ARTLET_ERR_INVALID_ARG;
        if (sel.has_criteria()) {
            runtime::SnapshotResult snap;
            NodeMatchResult match;
            st = resolve_target_node(backend_, sel, MatchPreference::LongClick, &snap, &match, &err);
            if (st == ARTLET_OK) {
                st = backend_.long_press(match.center_x, match.center_y, dur, &seq, &err);
                if (st == ARTLET_OK) {
                    attach_matched_node(res, match);
                }
            }
        } else if (params.has("x") && params.has("y")) {
            st = backend_.long_press(static_cast<int32_t>(params.get("x").as_int()),
                                     static_cast<int32_t>(params.get("y").as_int()),
                                     dur, &seq, &err);
        } else {
            err = "long_press requires either ('x', 'y') or a node selector";
        }
        if (st != ARTLET_OK) {
            return {make_err(id, -32001, err), -1};
        }
        res["inputSequence"] = seq;
        if (!maybe_wait_idle_after_action(backend_, params, seq, &res, &err)) {
            return {make_err(id, -32002, err), -1};
        }
        return {make_ok(id, json::Value(std::move(res))), -1};
    }

    if (method == "scroll") {
        NodeSelector sel;
        std::string err;
        if (!parse_selector_params(params, &sel, &err)) {
            return {make_err(id, -32602, err), -1};
        }
        std::string direction = params.get("direction").as_string("down");
        if (direction != "down" && direction != "up" && direction != "left" && direction != "right") {
            return {make_err(id, -32001,
                             "invalid scroll direction: " + direction + " (expected down|up|left|right)"),
                    -1};
        }
        int32_t distance = static_cast<int32_t>(params.get("distance").as_int(0));
        int32_t dur = static_cast<int32_t>(params.get("durationMs").as_int(320));
        uint64_t seq = 0;
        json::Value::Object res;
        artlet_status_t st = ARTLET_OK;
        if (!sel.has_criteria()) {
            st = backend_.scroll("", direction, distance, dur, &seq, &err);
        } else {
            runtime::SnapshotResult snap;
            NodeMatchResult match;
            st = resolve_target_node(backend_, sel, MatchPreference::Scroll, &snap, &match, &err);
            if (st == ARTLET_OK) {
                const int32_t fb_w = static_cast<int32_t>(snap.meta.buffer.width);
                const int32_t fb_h = static_cast<int32_t>(snap.meta.buffer.height);
                int32_t left = match.node->left;
                int32_t top = match.node->top;
                int32_t right = match.node->right;
                int32_t bottom = match.node->bottom;
                if (fb_w > 0 && fb_h > 0) {
                    left = std::clamp(left, 0, fb_w);
                    top = std::clamp(top, 0, fb_h);
                    right = std::clamp(right, 0, fb_w);
                    bottom = std::clamp(bottom, 0, fb_h);
                }
                int32_t x1 = 0, y1 = 0, x2 = 0, y2 = 0;
                if (!compute_scroll_swipe_in_rect(left, top, right, bottom, direction, distance,
                                                  &x1, &y1, &x2, &y2, &err)) {
                    st = ARTLET_ERR_INVALID_ARG;
                } else {
                    st = backend_.swipe(x1, y1, x2, y2, dur > 0 ? dur : 320, &seq, &err);
                    if (st == ARTLET_OK) {
                        attach_matched_node(res, match);
                    }
                }
            }
        }
        if (st != ARTLET_OK) {
            return {make_err(id, -32001, err), -1};
        }
        res["inputSequence"] = seq;
        if (!maybe_wait_idle_after_action(backend_, params, seq, &res, &err)) {
            return {make_err(id, -32002, err), -1};
        }
        return {make_ok(id, json::Value(std::move(res))), -1};
    }

    if (method == "key") {
        int32_t keycode = -1;
        std::string err;
        if (params.has("keycode")) {
            const auto& kv = params.get("keycode");
            if (kv.is_int()) {
                keycode = static_cast<int32_t>(kv.as_int());
            } else if (kv.is_string()) {
                if (!resolve_android_keycode(kv.as_string(), &keycode, &err)) {
                    return {make_err(id, -32602, err), -1};
                }
            } else {
                return {make_err(id, -32602, "'keycode' must be an integer or key name string"), -1};
            }
        } else if (params.has("key") && params.get("key").is_string()) {
            if (!resolve_android_keycode(params.get("key").as_string(), &keycode, &err)) {
                return {make_err(id, -32602, err), -1};
            }
        } else {
            return {make_err(id, -32001, "key requires 'keycode' or 'key'"), -1};
        }
        uint64_t seq = 0;
        artlet_status_t st = backend_.key(keycode, &seq, &err);
        if (st != ARTLET_OK) {
            return {make_err(id, -32001, err), -1};
        }
        json::Value::Object res;
        res["inputSequence"] = seq;
        res["keycode"] = static_cast<int64_t>(keycode);
        if (!maybe_wait_idle_after_action(backend_, params, seq, &res, &err)) {
            return {make_err(id, -32002, err), -1};
        }
        return {make_ok(id, json::Value(std::move(res))), -1};
    }

    if (method == "text") {
        NodeSelector sel;
        std::string err;
        if (params.has("selector") && params.get("selector").is_object()) {
            if (!parse_selector_params(params, &sel, &err)) {
                return {make_err(id, -32602, err), -1};
            }
        } else if (params.is_object()) {
            // Top-level 'text' is the payload string to inject, never a selector filter.
            json::Value::Object sel_obj = params.as_object();
            sel_obj.erase("text");
            if (!parse_selector_params(json::Value(std::move(sel_obj)), &sel, &err)) {
                return {make_err(id, -32602, err), -1};
            }
        }
        const bool clear = params.get("clear").as_bool(false) || params.get("replace").as_bool(false);
        const bool has_text = params.has("text") && params.get("text").is_string();
        const std::string text_val = has_text ? params.get("text").as_string() : "";
        bool has_ime_action = false;
        int32_t ime_action_id = 0;
        if (params.has("imeAction")) {
            const auto& iv = params.get("imeAction");
            if (iv.is_int()) {
                if (!resolve_ime_action(std::to_string(iv.as_int()), &ime_action_id, &err)) {
                    return {make_err(id, -32602, err), -1};
                }
                has_ime_action = true;
            } else if (iv.is_string() && !iv.as_string().empty()) {
                if (!resolve_ime_action(iv.as_string(), &ime_action_id, &err)) {
                    return {make_err(id, -32602, err), -1};
                }
                has_ime_action = true;
            } else {
                return {make_err(id, -32602, "'imeAction' must be an action name or integer 0..7"), -1};
            }
        } else if (params.get("submit").as_bool(false)) {
            has_ime_action = true;
            ime_action_id = 0;  // auto
        }

        if (!has_text && !clear && !has_ime_action) {
            return {make_err(id, -32001, "text requires 'text' (or 'clear'/'imeAction')"), -1};
        }

        uint64_t seq = 0;
        json::Value::Object res;
        FocusedEditorHandle editor_handle;
        bool has_editor_handle = false;
        if (sel.has_criteria()) {
            runtime::SnapshotResult snap;
            NodeMatchResult match;
            if (focus_target_editor(backend_, sel, &snap, &match, &editor_handle, &seq, &err) != ARTLET_OK) {
                return {make_err(id, -32001, err), -1};
            }
            has_editor_handle = true;
            attach_matched_node(res, match);
        }
        if (clear) {
            if (backend_.clear_text(&seq, &err) != ARTLET_OK) {
                return {make_err(id, -32001, err), -1};
            }
            res["cleared"] = true;
            if (has_editor_handle) {
                editor_handle.allow_text_drift = true;
                if ((!text_val.empty() || has_ime_action) &&
                    !verify_editor_still_focused(backend_, editor_handle, "after clear-text", &err)) {
                    return {make_err(id, -32001, err), -1};
                }
            }
        }
        if (!text_val.empty()) {
            if (backend_.text(text_val, &seq, &err) != ARTLET_OK) {
                return {make_err(id, -32001, err), -1};
            }
            if (has_editor_handle && has_ime_action) {
                editor_handle.allow_text_drift = true;
                if (!verify_editor_still_focused(backend_, editor_handle, "before ime-action", &err)) {
                    return {make_err(id, -32001, err), -1};
                }
            }
        }
        if (has_ime_action) {
            if (backend_.ime_action(ime_action_id, &seq, &err) != ARTLET_OK) {
                return {make_err(id, -32001, err), -1};
            }
            res["imeAction"] = ime_action_name(ime_action_id);
        }
        res["inputSequence"] = seq;
        if (!maybe_wait_idle_after_action(backend_, params, seq, &res, &err)) {
            return {make_err(id, -32002, err), -1};
        }
        return {make_ok(id, json::Value(std::move(res))), -1};
    }

    if (method == "clear_text") {
        NodeSelector sel;
        std::string err;
        if (!parse_selector_params(params, &sel, &err)) {
            return {make_err(id, -32602, err), -1};
        }
        uint64_t seq = 0;
        json::Value::Object res;
        if (sel.has_criteria()) {
            runtime::SnapshotResult snap;
            NodeMatchResult match;
            if (focus_target_editor(backend_, sel, &snap, &match, nullptr, &seq, &err) != ARTLET_OK) {
                return {make_err(id, -32001, err), -1};
            }
            attach_matched_node(res, match);
        }
        if (backend_.clear_text(&seq, &err) != ARTLET_OK) {
            return {make_err(id, -32001, err), -1};
        }
        res["cleared"] = true;
        res["inputSequence"] = seq;
        if (!maybe_wait_idle_after_action(backend_, params, seq, &res, &err)) {
            return {make_err(id, -32002, err), -1};
        }
        return {make_ok(id, json::Value(std::move(res))), -1};
    }

    if (method == "ime_action") {
        NodeSelector sel;
        std::string err;
        if (!parse_selector_params(params, &sel, &err)) {
            return {make_err(id, -32602, err), -1};
        }
        int32_t action_id = 0;  // auto
        if (params.has("action")) {
            const auto& av = params.get("action");
            if (av.is_int()) {
                if (!resolve_ime_action(std::to_string(av.as_int()), &action_id, &err)) {
                    return {make_err(id, -32602, err), -1};
                }
            } else if (av.is_string()) {
                if (!resolve_ime_action(av.as_string(), &action_id, &err)) {
                    return {make_err(id, -32602, err), -1};
                }
            } else {
                return {make_err(id, -32602, "'action' must be an action name or integer 0..7"), -1};
            }
        }
        uint64_t seq = 0;
        json::Value::Object res;
        if (sel.has_criteria()) {
            runtime::SnapshotResult snap;
            NodeMatchResult match;
            if (focus_target_editor(backend_, sel, &snap, &match, nullptr, &seq, &err) != ARTLET_OK) {
                return {make_err(id, -32001, err), -1};
            }
            attach_matched_node(res, match);
        }
        if (backend_.ime_action(action_id, &seq, &err) != ARTLET_OK) {
            return {make_err(id, -32001, err), -1};
        }
        res["action"] = ime_action_name(action_id);
        res["inputSequence"] = seq;
        if (!maybe_wait_idle_after_action(backend_, params, seq, &res, &err)) {
            return {make_err(id, -32002, err), -1};
        }
        return {make_ok(id, json::Value(std::move(res))), -1};
    }

    if (method == "advance_clock") {
        int64_t delta_ms = params.get("deltaMs").as_int(16);
        std::string err;
        if (backend_.advance_clock(delta_ms, &err) != ARTLET_OK) {
            return {make_err(id, -32003, err), -1};
        }
        json::Value::Object res;
        res["advancedMs"] = delta_ms;
        return {make_ok(id, json::Value(std::move(res))), -1};
    }

    if (method == "network") {
        int32_t online_mode = -1;
        if (params.has("online")) {
            if (!params.get("online").is_bool()) {
                return {make_err(id, -32602, "online must be a boolean"), -1};
            }
            online_mode = params.get("online").as_bool() ? 1 : 0;
        }
        int32_t latency_ms = -1;
        if (params.has("latencyMs")) {
            const auto& value = params.get("latencyMs");
            if (!value.is_int() || value.as_int() < 0 || value.as_int() > 30000) {
                return {make_err(id, -32602, "latencyMs must be an integer from 0 to 30000"), -1};
            }
            latency_ms = static_cast<int32_t>(value.as_int());
        }
        runtime::NetworkState state;
        std::string err;
        if (backend_.configure_network(online_mode, latency_ms, &state, &err) != ARTLET_OK) {
            return {make_err(id, -32004, err), -1};
        }
        json::Value::Object res;
        res["online"] = state.online;
        res["latencyMs"] = static_cast<int64_t>(state.latency_ms);
        res["transport"] = state.transport;
        return {make_ok(id, json::Value(std::move(res))), -1};
    }

    if (method == "picker") {
        const std::string action = params.has("action") && params.get("action").is_string()
                ? params.get("action").as_string() : "";
        if (action == "clear") {
            vfs::documents::clear();
            json::Value::Object res;
            res["action"] = "clear";
            return {make_ok(id, json::Value(std::move(res))), -1};
        }
        if (action == "cancel" || action == "set") {
            std::string entry;
            if (action == "cancel") {
                entry = "CANCEL";
            } else {
                if (!params.has("paths") || !params.get("paths").is_array()
                        || params.get("paths").as_array().empty()) {
                    return {make_err(id, -32602, "picker set requires non-empty 'paths' array"), -1};
                }
                const auto& arr = params.get("paths").as_array();
                for (size_t i = 0; i < arr.size(); ++i) {
                    if (!arr[i].is_string() || arr[i].as_string().empty()) {
                        return {make_err(id, -32602, "picker paths must be non-empty strings"), -1};
                    }
                    if (i > 0) entry.push_back('|');
                    entry += arr[i].as_string();
                }
            }
            vfs::documents::enqueue(entry);
            json::Value::Object res;
            res["action"] = action;
            res["queued"] = entry;
            return {make_ok(id, json::Value(std::move(res))), -1};
        }
        return {make_err(id, -32602, "picker action must be 'set', 'cancel', or 'clear'"), -1};
    }

    if (method == "device_reload") {
        std::string summary;
        std::string err;
        if (backend_.reload_device_config(&summary, &err) != ARTLET_OK) {
            return {make_err(id, -32004, err), -1};
        }
        json::Value::Object res;
        res["reloaded"] = true;
        res["summary"] = summary;
        return {make_ok(id, json::Value(std::move(res))), -1};
    }

    if (method == "camera_status") {
        return {make_ok(id, runtime::art::camera::CameraIngestService::instance().status_json()), -1};
    }

    if (method == "resize") {
        if (!params.has("width") || !params.has("height")) {
            return {make_err(id, -32602, "resize requires 'width' and 'height'"), -1};
        }
        const auto& wv = params.get("width");
        const auto& hv = params.get("height");
        if (!wv.is_int() || !hv.is_int() || wv.as_int() < 240 || wv.as_int() > 4096 ||
            hv.as_int() < 240 || hv.as_int() > 4096) {
            return {make_err(id, -32602, "width and height must be integers from 240 to 4096"), -1};
        }
        uint32_t dpi = 0;
        if (params.has("dpi")) {
            const auto& dv = params.get("dpi");
            if (!dv.is_int() || dv.as_int() < 120 || dv.as_int() > 640) {
                return {make_err(id, -32602, "dpi must be an integer from 120 to 640"), -1};
            }
            dpi = static_cast<uint32_t>(dv.as_int());
        }
        runtime::DisplayResizeResult r;
        std::string err;
        if (backend_.resize_display(static_cast<uint32_t>(wv.as_int()),
                                    static_cast<uint32_t>(hv.as_int()),
                                    dpi,
                                    /*interactive=*/false,
                                    &r,
                                    &err) != ARTLET_OK) {
            return {make_err(id, -32005, err), -1};
        }
        json::Value::Object res;
        res["width"] = static_cast<uint64_t>(r.width);
        res["height"] = static_cast<uint64_t>(r.height);
        res["dpi"] = static_cast<uint64_t>(r.dpi);
        res["windowMode"] = r.freeform ? "freeform" : "fixed";
        res["handlesResizeInPlace"] = r.handles_resize_in_place;
        res["mode"] = r.mode;
        res["inputSequence"] = r.input_sequence;
        return {make_ok(id, json::Value(std::move(res))), -1};
    }

    if (method == "wait_idle") {
        artlet_idle_mode_t mode = parse_idle_mode(params.get("mode").as_string("ui"));
        uint64_t after_input = static_cast<uint64_t>(params.get("afterInput").as_int(0));
        uint32_t timeout_ms = static_cast<uint32_t>(params.get("timeoutMs").as_int(2000));
        artlet_idle_report_t report{};
        std::string err;
        if (backend_.wait_idle(mode, after_input, timeout_ms, &report, &err) != ARTLET_OK) {
            return {make_err(id, -32002, err), -1};
        }
        json::Value::Object res;
        res["idle"] = (report.is_idle != 0);
        res["lastCommittedFrame"] = report.last_committed_frame;
        res["lastInputSequence"] = report.last_input_sequence;
        res["reason"] = report.reason ? report.reason : "ok";
        return {make_ok(id, json::Value(std::move(res))), -1};
    }

    if (method == "stop") {
        stop_requested_.store(true, std::memory_order_release);
        json::Value::Object res;
        res["stopping"] = true;
        return {make_ok(id, json::Value(std::move(res))), -1};
    }

    return {make_err(id, -32601, "unknown method: " + method), -1};
}

bool send_rpc(const std::filesystem::path& socket_path,
              const std::string& method,
              const json::Value& params,
              RpcResponse* out_response,
              std::string* error) {
    struct sockaddr_un addr {};
    const std::string path_str = socket_path.string();
    if (path_str.size() >= sizeof(addr.sun_path)) {
        if (error) *error = "Unix socket path too long: " + path_str;
        return false;
    }

    int fd = create_socket();
    if (fd < 0) {
        if (error) *error = std::string("socket failed: ") + std::strerror(errno);
        return false;
    }

    addr.sun_family = AF_UNIX;
    std::strncpy(addr.sun_path, path_str.c_str(), sizeof(addr.sun_path) - 1);

    if (::connect(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) != 0) {
        if (error) *error = std::string("connect(") + path_str + ") failed: " + std::strerror(errno);
        ::close(fd);
        return false;
    }

    json::Value::Object req;
    req["jsonrpc"] = "2.0";
    req["id"] = 1;
    req["method"] = method;
    req["params"] = params;

    if (!send_frame(fd, json::Value(std::move(req)).dump(), -1, error)) {
        ::close(fd);
        return false;
    }

    std::string raw_resp;
    int received_fd = -1;
    if (!recv_frame(fd, &raw_resp, &received_fd, error)) {
        ::close(fd);
        return false;
    }
    ::close(fd);

    json::Value parsed;
    if (!json::parse(raw_resp, parsed, error)) {
        if (received_fd >= 0) ::close(received_fd);
        return false;
    }

    if (out_response) {
        out_response->payload = std::move(parsed);
        out_response->attached_fd = received_fd;
    } else if (received_fd >= 0) {
        ::close(received_fd);
    }
    return true;
}

}  // namespace artlet::agent
