// Map an Android DSO without running constructors, resolving imports, or
// invoking guest code. Compare undefined symbols with the actual bridge.
#include "guest/elf/aarch64_image.hpp"
#include "guest/elf/apk_elf_source.hpp"
#include "guest/rewriter/loader.hpp"

#include <mach/mach.h>
#include <algorithm>
#include <cstdio>
#include <set>

using namespace artlet::guest;

static bool check_protections(const GuestModule& mod) {
    for (const auto& r : mod.load_ranges) {
        auto addr = mach_vm_address_t(r.start);
        while (addr < r.end) {
            vm_size_t size = 0;
            vm_region_basic_info_data_64_t info{};
            mach_msg_type_number_t cnt = VM_REGION_BASIC_INFO_COUNT_64;
            mach_port_t object = MACH_PORT_NULL;
            vm_address_t start = addr;
            auto rc = vm_region_64(mach_task_self(), &start, &size, VM_REGION_BASIC_INFO_64,
                                   reinterpret_cast<vm_region_info_t>(&info), &cnt, &object);
            if (object) mach_port_deallocate(mach_task_self(), object);
            if (rc != KERN_SUCCESS || start > addr || !size || (info.protection & VM_PROT_EXECUTE) ||
                ((r.elf_flags & elf::kPfX) && (info.protection & VM_PROT_WRITE))) return false;
            addr = start + size;
        }
    }
    return true;
}

static bool inspect(const char* spec, std::string& err) {
    elf::ElfSourceBlob blob;
    GuestModule m;
    m.canonical_id = spec;
    if (!elf::read_elf_source(spec, &blob, &err, elf::kEmAArch64) ||
        !elf::map_a64_image(blob, &m, &err) ||
        !elf::parse_a64_dynamic(&m, &err) ||
        !elf::protect_a64_image(&m, &err)) return false;
    if (!check_protections(m)) {
        err = "unexpected VM protection on mapped ELF";
        return false;
    }
    std::set<std::string> required, weak, missing;
    for (size_t i = 1; i < m.sym_count_hint; ++i) {
        const auto& s = m.symtab[i];
        if (s.st_shndx != elf::kShnUndef || !s.st_name || s.st_name >= m.strsz) continue;
        auto* name = m.strtab + s.st_name;
        if (elf::sym_bind(s.st_info) == elf::kStbWeak) { weak.emplace(name); continue; }
        required.emplace(name);
        if (!a64::Loader::instance().provides_import(name)) missing.emplace(name);
    }
    uint64_t alignment = 0;
    for (const auto& p : m.phdrs) if (p.p_type == elf::kPtLoad)
        alignment = std::max(alignment, p.p_align);
    std::printf("%s align=%llu NX=yes required=%zu weak=%zu absent_from_bridge=%zu\n",
                spec, alignment, required.size(), weak.size(), missing.size());
    for (const auto& name : missing) std::printf("  %s\n", name.c_str());
    return true;
}

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr, "Usage: artlet_a64_inspect <elf-or-stored-apk-entry> ...\n");
        return 2;
    }
    int rc = 0;
    for (int i = 1; i < argc; ++i) {
        std::string error;
        if (!inspect(argv[i], error)) {
            std::fprintf(stderr, "%s: %s\n", argv[i], error.c_str());
            rc = 1;
        }
    }
    return rc;
}
