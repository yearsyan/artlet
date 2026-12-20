#include "guest/abi/arm64_stat.hpp"
#include "guest/abi/bionic_files.hpp"
#include "guest/abi/bionic_walk.hpp"
#include "guest/libdl.hpp"

#include <algorithm>
#include <cstring>
#include <memory>
#include <utility>

namespace artlet::guest::walk {
namespace {
enum Option {
    follow_roots = 1,
    logical = 2,
    no_chdir = 4,
    no_stat = 8,
    physical = 16,
    see_dot = 32,
    xdev = 64,
    names_only = 0x1000
};
enum Kind : uint16_t {
    directory = 1,
    cycle,
    other,
    unreadable,
    dot,
    postorder,
    failed,
    regular,
    initial,
    no_info,
    not_requested,
    symlink,
    dangling
};
enum Instruction : uint16_t {
    again = 1,
    follow,
    normal,
    skip
};

struct Node {
    TreeEntry entry{};
    std::string path;
    struct stat st {};
    AArch64Stat arm{};
};
struct Level {
    Node* parent = nullptr;
    std::vector<std::unique_ptr<Node>> nodes;
    size_t next = 0;
    bool names = false;
    TreeEntry* first() const { return nodes.empty() ? nullptr : &nodes.front()->entry; }
};
struct Header {
    TreeEntry *current, *children, **array;
    uint64_t device;
    char* path;
    int root_fd;
    size_t capacity;
    int items;
    uintptr_t compare;
    int options;
};
static_assert(sizeof(Header) == 80 && offsetof(Header, compare) == 64);
}  // namespace

struct Tree {
    Header header{};
    Invoke invoke = nullptr;
    dl::Lease lease;
    TreeEntry root_parent{}, start{};
    Node* current = nullptr;
    // Retain siblings and their application-owned fts_number/fts_pointer
    // only for active levels. Descent never depends on the process cwd.
    std::vector<Level> stack;
    std::unique_ptr<Level> cache;

    void inspect(Node& node, bool force_follow) const {
        auto& e = node.entry;
        e.cycle = nullptr;
        e.error = 0;
        e.metadata = nullptr;
        auto flags = header.options;
        bool follow_link =
            force_follow || (flags & logical) || (!e.level && (flags & follow_roots));
        auto path = node.path.c_str();
        if (node.path.size() >= 4096) {
            e.error = 36;  // ENAMETOOLONG
            e.info = no_info;
            return;
        }
        if (vfs::stat_at(AT_FDCWD, path, &node.st, follow_link ? 0 : AT_SYMLINK_NOFOLLOW)) {
            int why = files::linux_error(errno);
            if (follow_link && why == ENOENT &&
                !vfs::stat_at(AT_FDCWD, path, &node.st, AT_SYMLINK_NOFOLLOW) &&
                S_ISLNK(node.st.st_mode))
                e.info = dangling;
            else {
                e.error = why;
                e.info = no_info;
                return;
            }
        } else if (S_ISDIR(node.st.st_mode))
            e.info = directory;
        else if (S_ISLNK(node.st.st_mode))
            e.info = symlink;
        else if (S_ISREG(node.st.st_mode))
            e.info = regular;
        else
            e.info = other;
        e.ino = node.st.st_ino;
        e.dev = node.st.st_dev;
        e.links = uint32_t(node.st.st_nlink);
        if (!(flags & no_stat)) {
            if (invoke) {
                node.arm = arm64_stat(node.st);
                e.metadata = &node.arm;
            } else
                e.metadata = &node.st;
        } else if (e.info != directory && e.info != symlink && e.info != dangling)
            e.info = not_requested;
        if (e.info != directory) return;
        if (e.level && (!std::strcmp(e.name, ".") || !std::strcmp(e.name, ".."))) {
            e.info = dot;
            return;
        }
        for (auto* parent = e.parent; parent && parent->level >= 0; parent = parent->parent) {
            if (parent->dev == e.dev && parent->ino == e.ino) {
                e.cycle = parent;
                e.info = cycle;
                return;
            }
        }
    }

    int append(Level& level, std::string path, const std::string& name) {
        auto node = std::make_unique<Node>();
        auto& e = node->entry;
        if (name.size() >= sizeof(e.name)) return 36;
        node->path = std::move(path);
        e.parent = level.parent ? &level.parent->entry : &root_parent;
        e.level = e.parent->level + 1;
        e.instruction = normal;
        e.symfd = -1;
        e.path = e.access = node->path.data();
        e.length = node->path.size();
        e.namelen = name.size();
        std::memcpy(e.name, name.c_str(), name.size() + 1);
        if (level.names)
            e.info = not_requested;
        else
            inspect(*node, false);
        level.nodes.emplace_back(std::move(node));
        return 0;
    }

    void order(Level& level) const {
        if (header.compare) {
            std::sort(level.nodes.begin(), level.nodes.end(), [&](const auto& l, const auto& r) {
                const TreeEntry* a = &l->entry;
                const TreeEntry* b = &r->entry;
                using Compare = int (*)(const TreeEntry**, const TreeEntry**);
                int rc = invoke ? invoke(header.compare, uintptr_t(&a), uintptr_t(&b), 0, 0)
                                : reinterpret_cast<Compare>(header.compare)(&a, &b);
                return rc < 0;
            });
        }
        TreeEntry* prev = nullptr;
        for (auto& n : level.nodes) {
            if (prev) prev->link = &n->entry;
            prev = &n->entry;
        }
    }

    int children(bool names) {
        std::vector<std::string> list;
        if (int rc = read_names(current->path, header.options & see_dot, list)) return rc;
        auto level = std::make_unique<Level>();
        level->parent = current;
        level->names = names;
        for (const auto& name : list) {
            if (int rc = append(*level, join(current->path, name.c_str()), name)) return rc;
        }
        order(*level);
        header.children = level->first();
        cache = std::move(level);
        return 0;
    }

    TreeEntry* select(Node* node) {
        current = node;
        auto* e = header.current = node ? &node->entry : nullptr;
        header.path = e ? e->path : nullptr;
        header.capacity = e ? e->length + 1 : 0;
        if (e && !e->level) header.device = e->dev;
        return e;
    }

    TreeEntry* read() {
        header.children = nullptr;
        if (current) {
            auto& e = current->entry;
            auto action = std::exchange(e.instruction, normal);
            if (action == again ||
                (action == follow && (e.info == symlink || e.info == dangling))) {
                cache.reset();
                inspect(*current, action == follow);
                return select(current);
            }
            if (e.info == directory) {
                if (action == skip || ((header.options & xdev) && e.dev != header.device)) {
                    cache.reset();
                    e.info = postorder;
                    return &e;
                }
                if (!cache || cache->names) {
                    cache.reset();
                    if (int rc = children(false)) {
                        e.info = unreadable;
                        e.error = rc;
                        return &e;
                    }
                }
                stack.push_back(std::move(*cache));
                cache.reset();
                header.children = nullptr;
            }
        }
        while (!stack.empty()) {
            auto& level = stack.back();
            if (level.next == level.nodes.size()) {
                auto* parent = level.parent;
                stack.pop_back();
                if (parent) parent->entry.info = postorder;
                return select(parent);
            }
            Node* node = level.nodes[level.next++].get();
            auto action = std::exchange(node->entry.instruction, normal);
            if (action == skip) continue;
            if (action == follow || action == again) inspect(*node, action == follow);
            return select(node);
        }
        return select(nullptr);
    }
};

Tree* tree_open(Invoke invoke, char* const* paths, int options, uintptr_t compare, int& error) {
    if (!paths || !*paths || (options & ~0xff)) {
        error = EINVAL;
        return nullptr;
    }
    auto tree = std::make_unique<Tree>();
    tree->invoke = invoke;
    tree->header.compare = compare;
    if (compare) tree->lease = dl::retain(compare);
    tree->header.options = options | no_chdir;
    tree->header.root_fd = -1;
    tree->root_parent.level = -1;
    auto& roots = tree->stack.emplace_back();
    for (; *paths; ++paths) {
        std::string path = *paths;
        while (path.size() > 1 && path.back() == '/')
            path.pop_back();
        auto name = path == "/" ? path : path.substr(path.rfind('/') + 1);
        if ((error = tree->append(roots, std::move(path), name))) return nullptr;
    }
    tree->order(roots);
    tree->start.info = initial;
    tree->start.link = roots.first();
    tree->header.current = &tree->start;
    return tree.release();
}

TreeEntry* tree_read(Tree* tree, int& error) {
    if (!tree) {
        error = EINVAL;
        return nullptr;
    }
    return tree->read();
}

TreeEntry* tree_children(Tree* tree, int options, int& error) {
    if (!tree || (options && options != names_only)) {
        error = EINVAL;
        return nullptr;
    }
    if (tree->header.current == &tree->start) return tree->start.link;
    if (!tree->current || tree->current->entry.info != directory) return nullptr;
    tree->cache.reset();
    tree->header.children = nullptr;
    error = tree->children(options == names_only);
    return tree->header.children;
}

int tree_set(Tree* tree, TreeEntry* entry, int instruction) {
    if (!tree || !entry || instruction < 0 || instruction > skip) return -1;
    entry->instruction = uint16_t(instruction);
    return 0;
}

int tree_close(Tree* tree) {
    delete tree;
    return 0;
}
}  // namespace artlet::guest::walk
