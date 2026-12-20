#include "guest/libdl.hpp"

#include "guest/abi/guest_tls.hpp"
#include "guest/proc_maps.hpp"

#include <algorithm>
#include <sys/mman.h>

namespace artlet::guest {

void GuestModule::record_provider(const GuestModule* provider) {
    if (!provider || provider == this) return;
    if (std::find(providers.begin(), providers.end(), provider) == providers.end())
        providers.push_back(provider);
}

namespace dl {
namespace {
// Only the process-lifetime loaders register here. The native TLS and
// pthread bridges are shared and may receive a PC from either backend.
struct Loaders {
    std::mutex mu;
    std::vector<State*> states;
};
Loaders& loaders() {
    static auto* instance = new Loaders;
    return *instance;
}
}  // namespace

void State::set_reclaimer(std::function<void()> callback) {
    auto& all = loaders();
    std::lock_guard lock(all.mu);
    reclaim_ = std::move(callback);
    all.states.push_back(this);
}

State::Guard::Guard(State& owner) : owner_(owner) {
    std::lock_guard lock(owner_.mu_);
    ++owner_.readers_;
}

State::Guard::~Guard() {
    {
        std::lock_guard lock(owner_.mu_);
        if (--owner_.readers_ || !owner_.pending_) return;
    }
    owner_.drain();
}

void State::initialized(GuestModule& m) {
    std::lock_guard lock(mu_);
    m.init_order = ++initialized_;
}

const GuestModule* State::owner_locked(uintptr_t address) const {
    if (!address) return nullptr;
    for (const auto& [m, image] : images_)
        if (!image.retiring && m->contains_address(address)) return m;
    return nullptr;
}

Lease retain(uintptr_t pc, uintptr_t dso) {
    auto& all = loaders();
    std::lock_guard guard(all.mu);
    for (auto* state : all.states) {
        std::lock_guard lock(state->mu_);
        // A TLS object and its destructor need not be in the same DSO.
        auto* owner = state->owner_locked(dso);
        auto* callback = state->owner_locked(pc);
        if (!owner && !callback) continue;
        if (owner == callback) callback = nullptr;
        auto hold = [&](const GuestModule*& m) {
            if (!m) return;
            auto& image = state->images_.at(m);
            if (image.resident) m = nullptr;
            else ++image.references;
        };
        hold(owner);
        hold(callback);
        if (!owner && !callback) return {};
        return Lease(state, [owner, callback](State* s) { s->release(owner, callback); });
    }
    return {};
}

void pin_address(uintptr_t pc) {
    auto& all = loaders();
    std::lock_guard guard(all.mu);
    for (auto* state : all.states) {
        std::lock_guard lock(state->mu_);
        if (auto* m = state->owner_locked(pc)) {
            state->images_.at(m).resident = true;
            return;
        }
    }
}

// Mark live images from handles, thread leases, permanent roots and loads
// not yet handed to ART/dlopen. Graph traversal also handles dependency
// cycles and providers selected by symbol interposition.
void State::refresh_locked(uintptr_t caller) {
    Scope queue;
    for (auto& [m, image] : images_) {
        image.marked = !image.managed || image.references || image.resident;
        if (image.marked && !image.retiring) queue.push_back(m);
    }
    auto visit = [&](const GuestModule* m) {
        auto it = images_.find(m);
        if (it != images_.end() && !it->second.marked && !it->second.retiring) {
            it->second.marked = true;
            queue.push_back(m);
        }
    };
    size_t index = 0;
    auto trace = [&] {
        while (index < queue.size()) {
            auto* m = queue[index++];
            for (const auto& dep : m->dependencies) visit(dep.get());
            for (auto* provider : m->providers) visit(provider);
        }
    };
    trace();
    // Do not unmap the return PC of dlclose itself. Native calls have no
    // general return boundary at which we could safely release this pin.
    if (auto* self = owner_locked(caller); self && !images_.at(self).marked) {
        images_.at(self).resident = true;
        visit(self);
        trace();
    }
    for (auto& [m, image] : images_) {
        if (image.retiring) continue;
        if (image.visible != image.marked) {
            image.visible = image.marked;
            if (image.visible) ++adds_;
            else { ++subs_; image.exported = false; }
        }
        if (!image.visible) pending_ = true;
    }
}

bool State::close(void* token, uintptr_t caller) {
    {
        std::lock_guard lock(mu_);
        auto it = handles_.find(uintptr_t(token));
        if (it == handles_.end()) return false;
        if (--it->second.refs) return true;
        const auto target = it->second.handle.target;
        handles_.erase(it);
        auto image = images_.find(reinterpret_cast<const GuestModule*>(target));
        if (image == images_.end()) return true;  // virtual library or main program
        --image->second.references;
        refresh_locked(caller);
    }
    drain();
    return true;
}

void State::release(const GuestModule* owner, const GuestModule* callback) {
    {
        std::lock_guard lock(mu_);
        if (owner) --images_.at(owner).references;
        if (callback) --images_.at(callback).references;
        refresh_locked();
    }
    drain();
}

// A finalizer may dlopen or dlclose. Queue nested retirements and drain
// them only after the current group's finalizers and invalidations finish.
void State::drain() {
    std::unique_lock lock(mu_);
    while (pending_ && !draining_ && !readers_ && reclaim_) {
        draining_ = true;
        pending_ = false;
        lock.unlock();
        reclaim_();
        lock.lock();
        draining_ = false;
    }
}

Modules State::take_retired(Modules& modules) {
    std::lock_guard lock(mu_);
    if (readers_) { pending_ = true; return {}; }
    refresh_locked();
    pending_ = false;
    Modules retiring;
    std::erase_if(modules, [&](const auto& m) {
        auto it = images_.find(m.get());
        if (it == images_.end() || it->second.visible || it->second.retiring) return false;
        it->second.retiring = true;
        retiring.push_back(m);
        return true;
    });
    std::sort(retiring.begin(), retiring.end(), [](const auto& a, const auto& b) {
        return a->init_order > b->init_order;
    });
    return retiring;
}

void State::forget(const GuestModule& module) {
    std::lock_guard lock(mu_);
    for (const auto& seg : module.load_ranges)
        if (seg.elf_flags & elf::kPfX) text_.erase(seg.start);
    images_.erase(&module);
}

bool run_fini(const GuestModule& m, const std::function<bool(uintptr_t)>& invoke) {
    if (!m.constructors_done) return true;
    auto run = [&](uintptr_t pc) { return !pc || pc == UINTPTR_MAX || invoke(pc); };
    for (size_t i = m.fini_array_count; i > 0; --i)
        if (!run(m.fini_array[i - 1])) return false;
    return run(m.fini_func);
}

void release_image(GuestModule& m) {
    if (m.tls_module_id) {
        GuestTlsRegistry::instance().unregister_module(m.tls_module_id);
        m.tls_module_id = 0;
    }
    m.dependencies.clear();
    m.providers.clear();
    std::lock_guard lock(procfs::mapping_mutex());
    if (m.memory.size()) procfs::unmapped(m.memory.base(), m.memory.size());
    // Caller-owned reservations revert to anonymous PROT_NONE. Ordinary
    // images (including any file-backed RELRO pages) are unmapped.
    m.memory.release();
}

}  // namespace dl
}  // namespace artlet::guest
