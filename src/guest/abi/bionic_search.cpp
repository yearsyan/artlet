#include "guest/abi/bionic_callbacks.hpp"

#include <cstddef>
#include <cstring>
#include <new>
#include <vector>

namespace artlet::guest::callbacks {
// A tsearch/tfind result may be dereferenced as a pointer to the user's key.
struct Node {
    const void* key;
    Node *left = nullptr, *right = nullptr;
};
static_assert(offsetof(Node, key) == 0);

namespace {
int compare(Invoke call, uintptr_t fn, const void* key, const void* value) {
    if (call) return call(fn, uintptr_t(key), uintptr_t(value), 0, 0);
    return reinterpret_cast<int (*)(const void*, const void*)>(fn)(key, value);
}
}  // namespace

void* linear(Invoke call,
             const void* key,
             void* base,
             size_t* count,
             size_t width,
             uintptr_t fn,
             bool insert) {
    if (!base || !count || !width || !fn || *count > SIZE_MAX / width) return nullptr;
    auto* element = static_cast<unsigned char*>(base);
    const size_t n = *count;
    for (size_t i = 0; i < n; ++i, element += width) {
        if (!compare(call, fn, key, element)) return element;
    }
    if (!insert || n == SIZE_MAX / width) return nullptr;
    std::memmove(element, key, width);
    ++*count;
    return element;
}

Node* lookup(Invoke call, const void* key, Node** root, uintptr_t fn, bool insert, int& error) {
    if (!root || !fn) return nullptr;
    while (*root) {
        auto* current = *root;
        int cmp = compare(call, fn, key, current->key);
        if (!cmp) return current;
        root = cmp < 0 ? &current->left : &current->right;
    }
    if (!insert) return nullptr;
    *root = new (std::nothrow) Node{key};
    if (!*root) error = ENOMEM;
    return *root;
}

void* erase(Invoke call, const void* key, Node** root, uintptr_t fn) {
    if (!root || !fn) return nullptr;
    Node* parent = nullptr;
    while (*root) {
        Node* node = *root;
        int cmp = compare(call, fn, key, node->key);
        if (!cmp) {
            // Splice the successor itself into place so pointers to every
            // surviving node still refer to the same key.
            if (!node->left)
                *root = node->right;
            else if (!node->right)
                *root = node->left;
            else {
                Node** link = &node->right;
                while ((*link)->left)
                    link = &(*link)->left;
                Node* successor = *link;
                *link = successor->right;
                successor->left = node->left;
                successor->right = node->right;
                *root = successor;
            }
            delete node;
            // The return value for deletion of the root is unspecified.
            return parent ? static_cast<void*>(parent) : static_cast<void*>(root);
        }
        parent = node;
        root = cmp < 0 ? &node->left : &node->right;
    }
    return nullptr;
}

void visit(Invoke call, const Node* root, uintptr_t fn) {
    if (!root || !fn) return;
    enum Stage {
        preorder,
        postorder,
        endorder,
        leaf
    };
    struct Frame {
        const Node* node;
        Stage stage;
    };
    std::vector<Frame> stack{{root, preorder}};
    // OpenBSD/Bionic uses an unbalanced tree. Avoid recursion for sorted keys.
    while (!stack.empty()) {
        auto [node, stage] = stack.back();
        if (!node->left && !node->right) stage = leaf;
        int depth = int(stack.size() - 1);
        if (call)
            call(fn, uintptr_t(node), stage, depth, 0);
        else
            reinterpret_cast<void (*)(const void*, int, int)>(fn)(node, stage, depth);
        if (stage == preorder) {
            stack.back().stage = postorder;
            if (node->left) stack.push_back({node->left, preorder});
        } else if (stage == postorder) {
            stack.back().stage = endorder;
            if (node->right) stack.push_back({node->right, preorder});
        } else
            stack.pop_back();
    }
}

void destroy(Invoke call, Node* root, uintptr_t fn) {
    // Rotate left children up until we can discard the leftmost node. No
    // auxiliary allocations are required during teardown.
    while (root) {
        if (root->left) {
            Node* left = root->left;
            root->left = left->right;
            left->right = root;
            root = left;
            continue;
        }
        Node* next = root->right;
        if (fn) {
            if (call)
                call(fn, uintptr_t(root->key), 0, 0, 0);
            else
                reinterpret_cast<void (*)(void*)>(fn)(const_cast<void*>(root->key));
        }
        delete root;
        root = next;
    }
}
}  // namespace artlet::guest::callbacks
