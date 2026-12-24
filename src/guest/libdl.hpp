#pragma once

#include "guest/elf/apk_elf_source.hpp"
#include "guest/guest_module.hpp"
#include "guest/linker_namespace.hpp"

#include <functional>
#include <map>
#include <mutex>
#include <string_view>
#include <unordered_map>

namespace artlet::guest::dl {

// LP64 Bionic ABI, independent of the host's dlfcn.h constants.
constexpr int no_load = 0x4, global = 0x100, nodelete = 0x1000;
struct ExtInfo {
    static constexpr uint64_t reserve = 0x1, hint = 0x2, write_relro = 0x4, use_relro = 0x8;
    static constexpr uint64_t use_fd = 0x10, with_offset = 0x20, force_load = 0x40;
    static constexpr uint64_t use_ns = 0x200, recursive = 0x400;
    static constexpr uint64_t placement = reserve | hint | write_relro | use_relro | recursive;
    static constexpr uint64_t valid = placement | use_fd | with_offset | force_load | use_ns;
    uint64_t flags;
    void* reserved_addr;
    size_t reserved_size;
    int relro_fd;
    int library_fd;
    int64_t library_fd_offset;
    void* library_namespace;
};
static_assert(sizeof(ExtInfo) == 48 && offsetof(ExtInfo, library_fd_offset) == 32);

struct LoadPlan {
    uintptr_t cursor = 0;
    size_t remaining = 0;
    bool mandatory = false, recursive = false, write_relro = false;
    int fd = -1;
    LoadPlan() = default;
    ~LoadPlan();
    LoadPlan(const LoadPlan&) = delete;
    LoadPlan& operator=(const LoadPlan&) = delete;
    bool configure(const ExtInfo& ext, std::string& error);
    bool finish(const Modules& batch, std::string* error);
    void publish() const;
private:
    struct Mapping { void* start; size_t length; off_t offset; };
    std::vector<Mapping> mappings;
};

bool reserve_image(LoadPlan* plan, size_t size, size_t alignment,
                   pal::GuestMemoryRegion* out, std::string* error);

struct Request {
    elf::ElfSourceBlob image;
    std::shared_ptr<LoadPlan> plan;
    uintptr_t ns = 0;
    bool force = false;
    bool only_loaded = false;
    bool prepare(const char* name, int flags, const ExtInfo* ext, uint16_t machine, std::string& error);
    bool from_fd() const { return !image.canonical_id.empty(); }
    std::string key(const char* name) const { return from_fd() ? image.canonical_id : name; }
    bool read(const std::string& spec, elf::ElfSourceBlob& blob, std::string* error, uint16_t machine);
    Request dependency() const {
        Request child;
        child.ns = ns;
        if (plan && plan->recursive) child.plan = plan;
        return child;
    }
};

struct Handle {
    uintptr_t target = 0;  // module pointer or backend-specific system library ID
    std::string library;
    uintptr_t ns = 0;
};

using Scope = std::vector<const GuestModule*>;

// Resolve a named native method in the ART library handle's local load group.
SymbolLookupResult lookup_art_symbol(const GuestModule& module, const char* name);

// A thread entry or TLS destructor can outlive the caller's dlopen handle.
// Persistent JNI and host callback trampolines require a process lifetime pin.
using Lease = std::shared_ptr<void>;
Lease retain(uintptr_t pc, uintptr_t dso = 0);
void pin_address(uintptr_t pc);

// Each handle generation tracks its own reference count. Images may also
// be reachable through other libraries, ART or outstanding thread work.
class State {
public:
    void* acquire(uintptr_t target, std::string library = {}, uintptr_t ns = 0);
    uintptr_t caller_namespace(uintptr_t pc) const;
    void* open(const GuestModule& module, int flags);
    // JNI residency alone must not export symbols to subsequent loads.
    void pin(const GuestModule& module, bool global_scope = false);
    bool visible(const GuestModule& module, bool global_only = false) const;
    Scope relocation_scope(const GuestModule& requester,
                           const std::vector<std::shared_ptr<GuestModule>>& modules) const;
    Modules default_scope(const Modules& modules, uintptr_t ns, uintptr_t caller, bool next) const;
    std::pair<uint64_t, uint64_t> counts() const;
    bool resolve(void* token, Handle& result) const;
    bool close(void* token, uintptr_t caller = 0);

    // Keep raw ELF metadata live while loading, looking up symbols or
    // calling a dl_iterate_phdr visitor. Never hold mu_ across guest calls.
    class Guard {
        State& owner_;
    public:
        explicit Guard(State& owner);
        ~Guard();
        Guard(const Guard&) = delete;
        Guard& operator=(const Guard&) = delete;
    };
    void set_reclaimer(std::function<void()> callback);
    void initialized(GuestModule& module);
    Modules take_retired(Modules& modules);
    void forget(const GuestModule& module);

    // Publish after relocation and before constructors. The sparse index uses
    // exact guest ranges, even on hosts where adjacent images share a CFI page.
    void publish(GuestModule& module, const std::shared_ptr<GuestModule>& group_root = {});
    void add_exec_range(const GuestModule& module, uintptr_t start, uintptr_t end);
    void remove_exec_range(uintptr_t start, uintptr_t end);
    size_t shadow_size() const;
    uintptr_t check_for(uintptr_t pc) const;
    [[noreturn]] static void invalid_target();

private:
    mutable std::mutex mu_;
    struct Entry {
        Handle handle;
        size_t refs;
    };
    struct Image {
        std::weak_ptr<GuestModule> group_root;
        size_t references = 0;
        bool resident = false;
        bool exported = false;
        bool visible = true;
        bool managed = false;
        bool retiring = false;
        bool marked = false;
    };
    friend Lease retain(uintptr_t, uintptr_t);
    friend void pin_address(uintptr_t);
    const GuestModule* owner_locked(uintptr_t address) const;
    void release(const GuestModule* owner, const GuestModule* callback);
    void refresh_locked(uintptr_t caller = 0);
    void drain();
    std::function<void()> reclaim_;
    size_t readers_ = 0;
    uint64_t initialized_ = 0;
    bool pending_ = false, draining_ = false;
    std::unordered_map<const GuestModule*, Image> images_;
    uint64_t adds_ = 0, subs_ = 0;
    void* acquire_locked(uintptr_t target, std::string library, uintptr_t ns = 0);
    void expose(const GuestModule& module, int flags, Entry* entry);
    std::map<uintptr_t, Entry> handles_;
    uintptr_t next_ = 0x10001;
    struct Range { uintptr_t end; const GuestModule* owner; };
    std::map<uintptr_t, Range> text_;
    bool instrumented_ = false;
};

// Destructors run while the entire group, its TLS and CFI are still intact.
bool run_fini(const GuestModule& module, const std::function<bool(uintptr_t)>& invoke);
void release_image(GuestModule& module);

bool matches_version(std::string_view library, const char* symbol, const char* version, bool arm64);
bool prepare_image(GuestModule& module, std::string* error);
bool enumerable(const GuestModule& module);

}  // namespace artlet::guest::dl
