#pragma once

#include "guest/abi/bionic_getopt.hpp"
#include <cerrno>
#include <cstddef>
#include <cstdint>

namespace artlet::guest::callbacks {
// An empty bridge selects native x86_64. ARM64 callbacks always re-enter
// their guest engine, including when invoked from another libc callback.
using Invoke = int (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t);

struct Cleanup;
void push(Invoke, Cleanup*, uintptr_t routine, uintptr_t argument);
void pop(Cleanup*, int execute);
void drain_cleanups();
void finish_native_routine();
int on_quick_exit(Invoke, uintptr_t);
[[noreturn]] void quick_exit(int status);
void on_thread_exit(Invoke, uintptr_t);
void begin_thread(bool engine_teardown = false);
void finish_engine_thread();

struct Node;
void* linear(Invoke, const void*, void*, size_t*, size_t, uintptr_t, bool insert);
Node* lookup(Invoke, const void*, Node**, uintptr_t, bool insert, int& error);
void* erase(Invoke, const void*, Node**, uintptr_t);
void visit(Invoke, const Node*, uintptr_t);
void destroy(Invoke, Node*, uintptr_t);

template <auto SetError, Invoke Call = nullptr>
struct Api {
    template <class Add, class Data>
    static void install(Add add, Data data) {
        options::install(add, data);
        auto reg = [&](const char* name, auto fn) {
            add(name, reinterpret_cast<void*>(fn));
        };
        reg(
            "__pthread_cleanup_push",
            +[](Cleanup* frame, uintptr_t fn, uintptr_t arg) { push(Call, frame, fn, arg); });
        reg("__pthread_cleanup_pop", &pop);
        reg(
            "__libc_register_thread_exit_callback",
            +[](uintptr_t fn) { on_thread_exit(Call, fn); });
        reg(
            "at_quick_exit", +[](uintptr_t fn) {
                int rc = on_quick_exit(Call, fn);
                if (rc) SetError(rc);
                return rc ? -1 : 0;
            });
        reg("quick_exit", &callbacks::quick_exit);
        reg(
            "lfind", +[](const void* key, void* base, size_t* n, size_t width, uintptr_t fn) {
                return linear(Call, key, base, n, width, fn, false);
            });
        reg(
            "lsearch", +[](const void* key, void* base, size_t* n, size_t width, uintptr_t fn) {
                return linear(Call, key, base, n, width, fn, true);
            });
        reg(
            "tfind", +[](const void* key, Node** root, uintptr_t fn) {
                int error = 0;
                return lookup(Call, key, root, fn, false, error);
            });
        reg(
            "tsearch", +[](const void* key, Node** root, uintptr_t fn) {
                int error = 0;
                auto* node = lookup(Call, key, root, fn, true, error);
                if (error) SetError(error);
                return node;
            });
        reg(
            "tdelete",
            +[](const void* key, Node** root, uintptr_t fn) { return erase(Call, key, root, fn); });
        reg("twalk", +[](const Node* root, uintptr_t fn) { visit(Call, root, fn); });
        reg("tdestroy", +[](Node* root, uintptr_t fn) { destroy(Call, root, fn); });
    }
};
}  // namespace artlet::guest::callbacks
