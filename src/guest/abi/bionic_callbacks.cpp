#include "guest/abi/bionic_callbacks.hpp"
#include "guest/abi/guest_tls.hpp"
#include "guest/libdl.hpp"

#include <atomic>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <new>
#include <pthread.h>
#include <utility>
#include <vector>

namespace artlet::guest::callbacks {
// LP64 Bionic __pthread_cleanup_t, allocated by the guest's push macro.
struct Cleanup {
    Cleanup* previous;
    uintptr_t routine, argument;
};
static_assert(sizeof(Cleanup) == 24);

namespace {
struct Handler {
    Invoke call;
    uintptr_t pc;
    dl::Lease lease;

    void run() const {
        if (call)
            call(pc, 0, 0, 0, 0);
        else
            reinterpret_cast<void (*)()>(pc)();
    }
};

// Keep callback metadata outside guest memory. The caller's stack may have
// unwound by the time a thread entry function returns.
struct Entry {
    Entry* previous;
    Cleanup* frame;
    Handler handler;
    uintptr_t argument;
};
thread_local Entry* top = nullptr;
thread_local bool engine_thread = false;
std::atomic<bool> have_listeners{false};

struct Registry {
    std::mutex mutex;
    std::vector<Handler> quick, listeners;
};

Registry& registry() {
    // There is no unregister API. Keep the DSOs alive through host teardown.
    static auto* instance = new Registry;
    return *instance;
}

void notify() {
    auto& r = registry();
    std::vector<Handler> copy;
    {
        std::lock_guard lock(r.mutex);
        copy = r.listeners;
    }
    for (auto i = copy.rbegin(); i != copy.rend(); ++i)
        i->run();
}

pthread_key_t exit_key;
void native_exit(void* value) {
    // Let native pthread keys run first, including a destructor that sets a
    // new value. Linux and Darwin both provide four destructor passes.
    auto pass = reinterpret_cast<uintptr_t>(value);
    if (pass < 4 && !pthread_setspecific(exit_key, reinterpret_cast<void*>(pass + 1))) return;
    notify();
}
}  // namespace

void push(Invoke call, Cleanup* frame, uintptr_t routine, uintptr_t argument) {
    if (!frame) return;
    *frame = {top ? top->frame : nullptr, routine, argument};
    top = new Entry{top, frame, {call, routine, dl::retain(routine)}, argument};
}

void pop(Cleanup* frame, int execute) {
    if (!top || top->frame != frame) return;
    std::unique_ptr<Entry> entry(top);
    top = entry->previous;
    const auto& h = entry->handler;
    if (!execute || !h.pc) return;
    if (h.call)
        h.call(h.pc, entry->argument, 0, 0, 0);
    else
        reinterpret_cast<void (*)(void*)>(h.pc)(reinterpret_cast<void*>(entry->argument));
}

void drain_cleanups() {
    while (top)
        pop(top->frame, 1);
}

void finish_native_routine() {
    GuestTlsRegistry::instance().run_thread_atexit();
    drain_cleanups();
}

int on_quick_exit(Invoke call, uintptr_t pc) {
    if (!pc) return EINVAL;
    try {
        Handler h{call, pc, dl::retain(pc)};
        auto& r = registry();
        std::lock_guard lock(r.mutex);
        r.quick.push_back(std::move(h));
        return 0;
    } catch (const std::bad_alloc&) {
        return ENOMEM;
    }
}

[[noreturn]] void quick_exit(int status) {
    auto& r = registry();
    while (true) {
        Handler h{};
        {
            std::lock_guard lock(r.mutex);
            if (r.quick.empty()) break;
            h = std::move(r.quick.back());
            r.quick.pop_back();
        }
        // A callback may itself register another handler.
        h.run();
    }
    std::_Exit(status);
}

void on_thread_exit(Invoke call, uintptr_t pc) {
    if (!pc) return;
    Handler h{call, pc, dl::retain(pc)};
    auto& r = registry();
    std::lock_guard lock(r.mutex);
    r.listeners.push_back(std::move(h));
    have_listeners.store(true, std::memory_order_release);
}

void begin_thread(bool engine_teardown) {
    // Bionic requires registration before starting threads. Avoid installing
    // a teardown key for the common case with no listeners.
    if (!have_listeners.load(std::memory_order_acquire)) return;
    if (engine_teardown) {
        engine_thread = true;
        return;
    }
    static const int rc = pthread_key_create(&exit_key, native_exit);
    if (!rc) pthread_setspecific(exit_key, reinterpret_cast<void*>(1));
}

void finish_engine_thread() {
    if (std::exchange(engine_thread, false)) notify();
}
}  // namespace artlet::guest::callbacks
