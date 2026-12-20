#include "guest/linker_namespace.hpp"
#include "guest/libdl.hpp"
#include "platform/app_paths.hpp"

#include <algorithm>
#include <fcntl.h>
#include <filesystem>
#include <mutex>
#include <unordered_set>

namespace artlet::guest::dl {
namespace {
namespace fs = std::filesystem;
constexpr uint64_t isolated = 1, shared = 2, exempt = 0x08000000, anonymous = 0x10000000;
constexpr uintptr_t default_token = 0x4e530000, vendor_id = 1;

struct Link {
    uintptr_t target;
    std::unordered_set<std::string> names;
};

struct Namespace {
    bool isolated = false;
    bool use_defaults = false;
    std::vector<std::string> search, permitted;
    std::vector<Link> links;
    std::map<uintptr_t, uint64_t> inherited;
};

struct Registry {
    std::mutex mutex;
    std::map<uintptr_t, Namespace> entries{{0, {}}};
    uint64_t serial = 0;
    uintptr_t anon = 0;
    Registry() {
        auto& vendor = entries[vendor_id];
        vendor.isolated = true;
        vendor.search = {"/vendor/lib64", "/odm/lib64"};
    }
};

Registry& registry() {
    static auto* value = new Registry;
    return *value;
}

void* token(uintptr_t id) { return reinterpret_cast<void*>(default_token + id); }

bool decode(Registry& r, void* handle, uintptr_t* out) {
    const uintptr_t id = uintptr_t(handle) - default_token;
    if (!r.entries.contains(id)) return false;
    *out = id;
    return true;
}

std::vector<std::string> split(const char* text) {
    std::vector<std::string> out;
    std::string_view rest = text ? text : "";
    while (!rest.empty()) {
        const auto colon = rest.find(':');
        if (colon) out.emplace_back(rest.substr(0, colon));
        if (colon == rest.npos) break;
        rest.remove_prefix(colon + 1);
    }
    return out;
}

std::string canonical(const std::string& path) {
    auto member = path.find("!/");
    auto disk = path.substr(0, member);
    if (disk.empty() || disk[0] != '/') return {};
    auto mapped = vfs::paths::resolve(AT_FDCWD, disk.c_str());
    if (mapped.empty()) return {};
    std::error_code ec;
    auto real = fs::weakly_canonical(mapped, ec);
    if (ec) return {};
    if (member == path.npos) return real.string();
    auto inner = fs::path(path.substr(member + 2));
    if (inner.is_absolute() || inner.lexically_normal() != inner ||
        (!inner.empty() && *inner.begin() == "..")) return {};
    return real.string() + "!/" + inner.string();
}

bool allowed(const Namespace& space, const std::string& path) {
    if (!space.isolated) return true;
    auto real = canonical(path);
    if (real.empty()) return false;
    for (const auto& dir : space.search) {
        auto base = canonical(dir);
        if (!base.empty() && fs::path(real).parent_path() == fs::path(base)) return true;
    }
    for (const auto& dir : space.permitted) {
        auto base = canonical(dir);
        if (!base.empty() && (real == base || real.starts_with(base + "/") ||
                              real.starts_with(base + "!/"))) return true;
    }
    return false;
}

bool inherited(const Namespace& space, const GuestModule& m) {
    auto it = space.inherited.find(m.namespace_id);
    return it != space.inherited.end() && m.namespace_serial && m.namespace_serial <= it->second;
}

bool matches(const GuestModule& m, const std::string& name) {
    if (name == m.canonical_id || name == m.guest_path) return true;
    return name.find('/') == name.npos &&
           (name == m.soname || name == fs::path(m.canonical_id).filename());
}
}  // namespace

bool namespace_id(void* handle, uintptr_t* result) {
    auto& r = registry();
    std::lock_guard lock(r.mutex);
    return decode(r, handle, result);
}

void* exported_namespace(const char* name) {
    if (!name) return nullptr;
    const std::string_view key(name);
    if (key == "default") return token(0);
    if (key == "vendor" || key == "sphal") return token(vendor_id);
    return nullptr;
}

void* create_namespace(const char* name, const char* ld_path, const char* default_path,
                       uint64_t type, const char* permitted, void* parent, uintptr_t caller) {
    if (!name || !*name || (type & ~(isolated | shared | exempt | anonymous))) return nullptr;
    auto& r = registry();
    std::lock_guard lock(r.mutex);
    if (parent && !decode(r, parent, &caller)) return nullptr;
    if (!r.entries.contains(caller) || ((type & anonymous) && r.anon)) return nullptr;
    Namespace ns;
    ns.isolated = type & isolated;
    ns.search = split(ld_path);
    for (auto& dir : split(default_path)) ns.search.push_back(std::move(dir));
    ns.permitted = split(permitted);
    if (type & shared) {
        const auto& old = r.entries.at(caller);
        ns.search.insert(ns.search.end(), old.search.begin(), old.search.end());
        ns.permitted.insert(ns.permitted.end(), old.permitted.begin(), old.permitted.end());
        ns.inherited = old.inherited;
        ns.inherited[caller] = r.serial;
        ns.use_defaults = !caller || old.use_defaults;
        ns.links = old.links;
    }
    const auto id = r.entries.size();
    r.entries.emplace(id, std::move(ns));
    if (type & anonymous) r.anon = id;
    return token(id);
}

static bool valid_names(const std::vector<std::string>& names) {
    if (names.empty()) return false;
    for (const auto& name : names)
        if (name.find('/') != name.npos || name == "." || name == "..") return false;
    return true;
}

bool link_namespaces(void* from, void* to, const char* sonames) {
    auto names = split(sonames);
    if (!valid_names(names)) return false;
    auto& r = registry();
    std::lock_guard lock(r.mutex);
    uintptr_t src, dst = 0;
    if (!decode(r, from, &src) || (to && !decode(r, to, &dst)) || src == dst) return false;
    r.entries.at(src).links.push_back({dst, {names.begin(), names.end()}});
    return true;
}

bool init_anonymous_namespace(const char* sonames, const char* paths) {
    auto names = split(sonames);
    if (!valid_names(names)) return false;
    auto* ns = create_namespace("anonymous", nullptr, paths, isolated | anonymous, nullptr, nullptr);
    return ns && link_namespaces(ns, nullptr, sonames);
}

uintptr_t anonymous_namespace() {
    auto& r = registry();
    std::lock_guard lock(r.mutex);
    return r.anon;
}

void stamp_namespace(GuestModule& module) {
    auto& r = registry();
    std::lock_guard lock(r.mutex);
    module.namespace_serial = ++r.serial;
}

bool in_namespace(uintptr_t ns, const GuestModule& m) {
    if (m.namespace_id == ns) return true;
    auto& r = registry();
    std::lock_guard lock(r.mutex);
    const auto& space = r.entries.at(ns);
    if (inherited(space, m)) return true;
    for (const auto& link : space.links)
        if (link.target == m.namespace_id && link.names.contains(m.soname)) return true;
    return false;
}

std::shared_ptr<GuestModule> find_module(const Modules& modules, uintptr_t ns, const std::string& name) {
    for (const auto& m : modules)
        if (m->namespace_id == ns && m->state != ModuleState::Failed && matches(*m, name)) return m;
    return {};
}

bool locate(Request& req, const std::string& name, const std::string& caller_dir,
            const std::vector<std::string>& defaults, const Modules& modules, uint16_t machine,
            std::string& path, std::shared_ptr<GuestModule>& loaded, std::string* error) {
    if (name.empty()) return false;
    const bool explicit_path = name.find('/') != name.npos;
    auto attempt = [&](uintptr_t id) {
        Namespace space;
        {
            auto& r = registry();
            std::lock_guard lock(r.mutex);
            space = r.entries.at(id);
        }
        if (req.from_fd() && !allowed(space, req.image.container_path)) return false;
        if (!req.force) {
            loaded = find_module(modules, id, name);
            if (loaded) return true;
            for (const auto& m : modules)
                if (inherited(space, *m) && matches(*m, name)) { loaded = m; return true; }
        }
        if (req.from_fd()) { path = name; return !req.only_loaded; }
        auto probe = [&](const std::string& candidate) {
            if (!allowed(space, candidate)) return false;
            if (!req.force) {
                auto real = canonical(candidate);
                if (!real.empty() && (loaded = find_module(modules, id, real))) return true;
            }
            if (req.only_loaded || !elf::probe_elf_supported(candidate, machine)) return false;
            path = candidate;
            return true;
        };
        if (explicit_path) return probe(name);
        if (id == req.ns && !caller_dir.empty() && probe(caller_dir + "/" + name)) return true;
        for (const auto& dir : space.search)
            if (probe(dir + "/" + name)) return true;
        if (!id || space.use_defaults)
            for (const auto& dir : defaults)
                if (!dir.empty() && probe(dir + "/" + name)) return true;
        return false;
    };
    if (attempt(req.ns)) return true;
    // Links are directed, SONAME-filtered and non-transitive. Dependencies
    // of a linked library are resolved in its defining namespace.
    if (!explicit_path && !req.from_fd()) {
        std::vector<Link> links;
        {
            auto& r = registry();
            std::lock_guard lock(r.mutex);
            links = r.entries.at(req.ns).links;
        }
        for (const auto& link : links) {
            if (link.names.contains(name) && attempt(link.target)) {
                req.ns = link.target;
                return true;
            }
        }
    }
    if (error) *error = req.only_loaded ? "RTLD_NOLOAD: module not loaded" :
                        "library not found or not accessible in linker namespace: " + name;
    return false;
}

}  // namespace artlet::guest::dl
