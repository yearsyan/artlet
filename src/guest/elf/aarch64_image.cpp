#include "guest/elf/aarch64_image.hpp"
#include "guest/elf/apk_elf_source.hpp"
#include "guest/libdl.hpp"
#include "guest/elf/elf_android_packed.hpp"
#include "platform/pal.hpp"

#include <algorithm>
#include <cstring>


namespace artlet::guest::elf {
namespace {
size_t align_down(size_t v, size_t a) { return v & ~(a - 1); }
size_t align_up(size_t v, size_t a) { return (v + a - 1) & ~(a - 1); }

size_t available(const GuestModule& mod, uintptr_t addr, uint32_t flags = 0) {
    for (const auto& r : mod.load_ranges) {
        if (addr >= r.start && addr < r.end && (r.elf_flags & flags) == flags)
            return r.end - addr;
    }
    return 0;
}

template<typename T>
bool valid(const GuestModule& m, const T* table, size_t size) {
    const auto addr = reinterpret_cast<uintptr_t>(table);
    return !size || (addr % alignof(T) == 0 && size % sizeof(T) == 0 &&
                      available(m, addr) >= size);
}

bool invalid(const GuestModule& m, std::string* error, const char* why) {
    if (error) *error = m.display_name() + ": " + why;
    return false;
}

// Some old Android linkers use a large maximum page size for PT_LOAD
// congruence, but a 4K common page size for RELRO. We copy PT_LOAD into
// anonymous memory, so only the *contents* need their original alignment.
// Don't relax the load bias if a section or TLS really needs that alignment.
bool can_slide(const ElfSourceBlob& blob, const Elf64Ehdr& eh, const Elf64Phdr& tls,
               size_t shift) {
    if (tls.p_align && shift % tls.p_align) return false;
    struct Section {
        uint32_t name, type;
        uint64_t flags, addr, offset, size;
        uint32_t link, info;
        uint64_t alignment, entsize;
    };
    constexpr uint64_t alloc = 2; // SHF_ALLOC
    if (!eh.e_shnum) return !eh.e_shoff;
    if (eh.e_shentsize != sizeof(Section) || eh.e_shoff > blob.size() ||
        eh.e_shnum > (blob.size() - eh.e_shoff) / sizeof(Section)) return false;
    std::vector<Section> sections(eh.e_shnum);
    if (!blob.read_at(sections.data(), eh.e_shoff, sections.size() * sizeof(Section)))
        return false;
    for (const auto& s : sections)
        if ((s.flags & alloc) && s.alignment && shift % s.alignment) return false;
    return true;
}

bool valid_versions(const GuestModule& mod) {
    auto need = reinterpret_cast<uintptr_t>(mod.verneed);
    for (uint32_t i = 0; i < mod.verneed_num; ++i) {
        auto* v = reinterpret_cast<const Elf64Verneed*>(need);
        if (!valid(mod, v, sizeof(*v))) return false;
        auto aux = need + v->vn_aux;
        for (unsigned j = 0; j < v->vn_cnt; ++j) {
            auto* a = reinterpret_cast<const Elf64Vernaux*>(aux);
            if (!valid(mod, a, sizeof(*a)) || a->vna_name >= mod.strsz) return false;
            if (j + 1 < v->vn_cnt && a->vna_next < sizeof(*a)) return false;
            aux += a->vna_next;
        }
        if (i + 1 < mod.verneed_num && v->vn_next < sizeof(*v)) return false;
        need += v->vn_next;
    }
    auto def = reinterpret_cast<uintptr_t>(mod.verdef);
    for (uint32_t i = 0; i < mod.verdef_num; ++i) {
        auto* v = reinterpret_cast<const Elf64Verdef*>(def);
        if (!valid(mod, v, sizeof(*v))) return false;
        auto* a = reinterpret_cast<const Elf64Verdaux*>(def + v->vd_aux);
        if (!valid(mod, a, sizeof(*a)) || a->vda_name >= mod.strsz) return false;
        if (i + 1 < mod.verdef_num && v->vd_next < sizeof(*v)) return false;
        def += v->vd_next;
    }
    return true;
}

size_t compute_sym_count(const GuestModule& mod) {
    size_t count = 0;
    if (auto* hash = mod.sysv_hash) {
        if (!valid(mod, hash, 8) || !hash[0] || !valid(mod, hash, 4 * (2ull + hash[0] + hash[1])))
            return 0;
        count = hash[1];
    }
    if (auto* hash = mod.gnu_hash) {
        if (!valid(mod, hash, 16) || (reinterpret_cast<uintptr_t>(hash) & 7)) return 0;
        const size_t n = hash[0], base = hash[1], bloom = hash[2];
        if (!n || !bloom || hash[3] >= 32 || !valid(mod, hash, 16 + 8*bloom + 4*n))
            return 0;
        const auto* buckets = hash + 4 + 2*bloom;
        const size_t last = *std::max_element(buckets, buckets + n);
        size_t end = base;
        if (last) {
            if (last < base) return 0;
            auto* chains = buckets + n;
            size_t cap = available(mod, reinterpret_cast<uintptr_t>(chains)) / sizeof(uint32_t);
            end = last;
            do {
                if (end - base >= cap) return 0;
            } while (!(chains[end++ - base] & 1));
        }
        if (count && end > count) return 0;
        if (!count) count = end;
    }
    return count;
}

// Post-link ELF tools can append undefined import entries to .dynsym without
// growing DT_HASH/DT_GNU_HASH. Extend sym_count_hint to cover relocation symbol
// indices that still lie within the mapped symtab (and versym, if present).
void extend_sym_count_from_relas(GuestModule* mod, const Elf64Rela* table, size_t count) {
    if (!mod || !table || count == 0 || !mod->symtab) return;
    const auto symtab_addr = reinterpret_cast<uintptr_t>(mod->symtab);
    if (symtab_addr % alignof(Elf64Sym) != 0) return;
    size_t cap = available(*mod, symtab_addr) / sizeof(Elf64Sym);
    if (mod->versym) {
        const auto versym_addr = reinterpret_cast<uintptr_t>(mod->versym);
        if (versym_addr % alignof(uint16_t) != 0) return;
        cap = std::min(cap, available(*mod, versym_addr) / sizeof(uint16_t));
    }
    size_t needed = mod->sym_count_hint;
    for (size_t i = 0; i < count; ++i) {
        const uint32_t type = rela_type(table[i].r_info);
        if (type == kRAArch64None || type == kRAArch64Relative || type == kRAArch64IRelative) {
            continue;
        }
        const uint32_t sym = rela_sym(table[i].r_info);
        if (sym == 0) continue;
        const size_t req = static_cast<size_t>(sym) + 1;
        if (req > needed && req <= cap) {
            needed = req;
        }
    }
    mod->sym_count_hint = needed;
}

} // namespace

bool map_a64_image(const ElfSourceBlob& blob, GuestModule* mod, std::string* error,
                   dl::LoadPlan* plan) {
    Elf64Ehdr eh{};
    if (!blob.read_at(&eh, 0, sizeof(eh))) return invalid(*mod, error, "truncated ELF header");
    if (eh.e_machine != kEmAArch64 || eh.e_phentsize != sizeof(Elf64Phdr) ||
        eh.e_phoff > blob.size() || eh.e_phnum > (blob.size() - eh.e_phoff) / sizeof(Elf64Phdr))
        return invalid(*mod, error, "invalid AArch64 ELF program headers");
    mod->phnum = eh.e_phnum;
    mod->phdrs.resize(eh.e_phnum);
    if (!blob.read_at(mod->phdrs.data(), eh.e_phoff, mod->phdrs.size() * sizeof(Elf64Phdr)))
        return invalid(*mod, error, "truncated AArch64 program headers");

    const size_t ps = pal::page_size();
    uint64_t min_v = UINT64_MAX;
    uint64_t max_v = 0;
    size_t max_align = 4096;
    uint64_t first_write = UINT64_MAX;
    size_t load_count = 0;
    elf::Elf64Phdr tls_phdr{};

    for (const auto& ph : mod->phdrs) {
        if (ph.p_type == elf::kPtNote) {
            if (ph.p_offset <= blob.bytes.size() && ph.p_filesz <= blob.bytes.size() - ph.p_offset) {
                extract_gnu_build_id(blob.bytes, ph, &mod->build_id);
            } else if (ph.p_offset <= blob.size() && ph.p_filesz <= blob.size() - ph.p_offset) {
                std::vector<uint8_t> notes(ph.p_filesz);
                if (!blob.read_at(notes.data(), ph.p_offset, notes.size()))
                    return invalid(*mod, error, "truncated AArch64 notes");
                auto local = ph;
                local.p_offset = 0;
                extract_gnu_build_id(notes, local, &mod->build_id);
            }
        } else if (ph.p_type == elf::kPtTls) {
            if (ph.p_filesz > ph.p_memsz || ph.p_offset > blob.size() ||
                ph.p_filesz > blob.size() - ph.p_offset) {
                if (error) *error = "Invalid AArch64 PT_TLS";
                return false;
            }
            mod->has_pt_tls = true;
            tls_phdr = ph;
        } else if (ph.p_type == elf::kPtGnuRelro) {
            mod->has_relro = true;
            mod->relro_vaddr = static_cast<uintptr_t>(ph.p_vaddr);
            mod->relro_memsz = static_cast<size_t>(ph.p_memsz);
        } else if (ph.p_type == elf::kPtLoad && ph.p_memsz > 0) {
            if (ph.p_filesz > ph.p_memsz || ph.p_offset > blob.size() ||
                ph.p_filesz > blob.size() - ph.p_offset) {
                if (error) *error = "Invalid AArch64 PT_LOAD";
                return false;
            }
            if (ph.p_vaddr > UINT64_MAX - ps || ph.p_memsz > UINT64_MAX - ps - ph.p_vaddr ||
                (ph.p_flags & (kPfW | kPfX)) == (kPfW | kPfX) ||
                ph.p_align > (64u << 20) || (ph.p_align & (ph.p_align - 1)))
                return invalid(*mod, error, "unsupported AArch64 PT_LOAD layout");
            if (ph.p_flags & kPfW) first_write = std::min(first_write, ph.p_vaddr);
            ++load_count;
            uint64_t s = align_down(static_cast<size_t>(ph.p_vaddr), ps);
            uint64_t e = align_up(static_cast<size_t>(ph.p_vaddr + ph.p_memsz), ps);
            if (s < min_v) min_v = s;
            if (e > max_v) max_v = e;
            max_align = std::max(max_align, static_cast<size_t>(ph.p_align));
        }
    }

    if (load_count == 0 || min_v >= max_v) {
        if (error) *error = "AArch64 ELF has no PT_LOAD segments";
        return false;
    }

    min_v = align_down(min_v, max_align);
    if (max_v - min_v > (1ull << 34) ||
        (mod->has_relro && (mod->relro_vaddr < min_v || mod->relro_vaddr > max_v ||
                            mod->relro_memsz > max_v - mod->relro_vaddr)))
        return invalid(*mod, error, "invalid AArch64 image span or RELRO");
    // Keep the reservation aligned and slide the entire image in guest
    // pages. Guest PCs and all ADRP deltas retain their low 12 bits.
    size_t shift = 0;
    if (ps > 4096 && first_write != UINT64_MAX) {
        const bool relro = mod->has_relro && mod->relro_memsz;
        const size_t split = relro ? align_up(mod->relro_vaddr + mod->relro_memsz, 4096)
                                   : align_down(first_write, 4096);
        const size_t delta = align_up(split, ps) - split;
        if (max_align < ps && delta % max_align == 0) {
            shift = delta;
        } else if (delta && relro) {
            // Only relax p_align when writable bytes actually share the
            // last RELRO page. protect_a64_image still checks every page.
            for (const auto& ph : mod->phdrs) {
                if (ph.p_type == kPtLoad && (ph.p_flags & kPfW) && ph.p_memsz &&
                    ph.p_vaddr < split + delta && ph.p_vaddr + ph.p_memsz > split) {
                    if (!can_slide(blob, eh, tls_phdr, delta))
                        return invalid(*mod, error, "RELRO split conflicts with data alignment");
                    shift = delta;
                    break;
                }
            }
        }
    }
    if (!dl::reserve_image(plan, align_up(max_v - min_v + shift, ps), std::max(max_align, ps),
                           &mod->memory, error)) {
        return false;
    }
    mod->map_start = reinterpret_cast<uintptr_t>(mod->memory.base());
    mod->map_end = mod->map_start + mod->memory.size();
    mod->load_bias = mod->map_start + shift - static_cast<uintptr_t>(min_v);

    for (const auto& ph : mod->phdrs) {
        if (ph.p_type != elf::kPtLoad || ph.p_memsz == 0) continue;
        size_t s_off = align_down(static_cast<size_t>(ph.p_vaddr - min_v + shift), ps);
        size_t e_off = align_up(static_cast<size_t>((ph.p_vaddr - min_v + shift) + ph.p_memsz), ps);
        if (!mod->memory.make_writable(s_off, e_off - s_off, error)) return false;

        uint8_t* dst = reinterpret_cast<uint8_t*>(mod->load_bias + ph.p_vaddr);
        if (ph.p_filesz && !blob.read_at(dst, ph.p_offset, ph.p_filesz))
            return invalid(*mod, error, "truncated AArch64 PT_LOAD");
        // The remainder of the anonymous reservation is already zero-filled.
        mod->load_ranges.push_back(LoadRange{
            static_cast<uintptr_t>(mod->load_bias + ph.p_vaddr),
            static_cast<uintptr_t>(mod->load_bias + ph.p_vaddr + ph.p_memsz),
            ph.p_flags,
            s_off,
            e_off - s_off,
        });

        if (eh.e_phoff >= ph.p_offset &&
            eh.e_phoff + static_cast<uint64_t>(eh.e_phnum) * sizeof(elf::Elf64Phdr) <=
                ph.p_offset + ph.p_filesz) {
            mod->mapped_phdrs = reinterpret_cast<const elf::Elf64Phdr*>(
                mod->load_bias + ph.p_vaddr + (eh.e_phoff - ph.p_offset));
        }
    }

    if (mod->has_pt_tls) {
        mod->tls_filesz = static_cast<size_t>(tls_phdr.p_filesz);
        mod->tls_memsz = static_cast<size_t>(tls_phdr.p_memsz);
        mod->tls_align = tls_phdr.p_align > 0 ? static_cast<size_t>(tls_phdr.p_align) : 1;
        if (mod->tls_filesz > 0) {
            mod->tls_image = reinterpret_cast<const void*>(mod->load_bias + tls_phdr.p_vaddr);
        }
    }

    for (const auto& ph : mod->phdrs) {
        if (ph.p_type == elf::kPtDynamic) {
            mod->dynamic = reinterpret_cast<const elf::Elf64Dyn*>(mod->load_bias + ph.p_vaddr);
            mod->dynamic_count = static_cast<size_t>(ph.p_memsz / sizeof(elf::Elf64Dyn));
        } else if (ph.p_type == elf::kPtGnuEhFrame) {
            mod->eh_frame_hdr = static_cast<uintptr_t>(mod->load_bias + ph.p_vaddr);
        }
    }
    return true;
}

bool parse_a64_dynamic(GuestModule* mod, std::string* error) {
    if (!mod->dynamic || mod->dynamic_count == 0 ||
        !valid(*mod, mod->dynamic, mod->dynamic_count * sizeof(Elf64Dyn))) {
        if (error) *error = mod->display_name() + ": missing PT_DYNAMIC";
        return false;
    }
    std::vector<uint64_t> needed;
    uint64_t soname_off = UINT64_MAX;
    size_t rela_sz = 0, jmprel_sz = 0, relr_sz = 0, init_sz = 0, fini_sz = 0;

    for (size_t i = 0; i < mod->dynamic_count; ++i) {
        const auto& d = mod->dynamic[i];
        if (d.d_tag == elf::kDtNull) break;
        if ((d.d_tag == kDtRelaEnt && d.d_un.d_val != sizeof(Elf64Rela)) ||
            (d.d_tag == kDtSymEnt && d.d_un.d_val != sizeof(Elf64Sym)) ||
            (d.d_tag == kDtRelrEnt && d.d_un.d_val != sizeof(uint64_t)))
            return invalid(*mod, error, "invalid AArch64 dynamic entry size");
        switch (d.d_tag) {
            case elf::kDtNeeded: needed.push_back(d.d_un.d_val); break;
            case elf::kDtSoname: soname_off = d.d_un.d_val; break;
            case elf::kDtStrTab: mod->strtab = reinterpret_cast<const char*>(mod->load_bias + d.d_un.d_ptr); break;
            case elf::kDtStrSz: mod->strsz = static_cast<size_t>(d.d_un.d_val); break;
            case elf::kDtSymTab: mod->symtab = reinterpret_cast<const elf::Elf64Sym*>(mod->load_bias + d.d_un.d_ptr); break;
            case elf::kDtGnuHash: mod->gnu_hash = reinterpret_cast<const uint32_t*>(mod->load_bias + d.d_un.d_ptr); break;
            case elf::kDtHash: mod->sysv_hash = reinterpret_cast<const uint32_t*>(mod->load_bias + d.d_un.d_ptr); break;
            case elf::kDtVerSym: mod->versym = reinterpret_cast<const uint16_t*>(mod->load_bias + d.d_un.d_ptr); break;
            case elf::kDtVerDef: mod->verdef = reinterpret_cast<const uint8_t*>(mod->load_bias + d.d_un.d_ptr); break;
            case elf::kDtVerDefNum: mod->verdef_num = static_cast<uint32_t>(d.d_un.d_val); break;
            case elf::kDtVerNeed: mod->verneed = reinterpret_cast<const uint8_t*>(mod->load_bias + d.d_un.d_ptr); break;
            case elf::kDtVerNeedNum: mod->verneed_num = static_cast<uint32_t>(d.d_un.d_val); break;
            case elf::kDtRela: mod->rela = reinterpret_cast<const elf::Elf64Rela*>(mod->load_bias + d.d_un.d_ptr); break;
            case elf::kDtRelaSz: rela_sz = static_cast<size_t>(d.d_un.d_val); break;
            case elf::kDtJmpRel: mod->jmprel = reinterpret_cast<const elf::Elf64Rela*>(mod->load_bias + d.d_un.d_ptr); break;
            case elf::kDtPltRelSz: jmprel_sz = static_cast<size_t>(d.d_un.d_val); break;
            case elf::kDtRelr:
            case elf::kDtAndroidRelr: mod->relr = reinterpret_cast<const uint64_t*>(mod->load_bias + d.d_un.d_ptr); break;
            case elf::kDtRelrSz:
            case elf::kDtAndroidRelrSz: relr_sz = static_cast<size_t>(d.d_un.d_val); break;
            case elf::kDtAndroidRela:
                mod->android_packed_rela = reinterpret_cast<const uint8_t*>(mod->load_bias + d.d_un.d_ptr);
                mod->has_android_packed_rela = true;
                break;
            case elf::kDtAndroidRelaSz: mod->android_packed_rela_sz = static_cast<size_t>(d.d_un.d_val); break;
            case elf::kDtInit: mod->init_func = static_cast<uintptr_t>(mod->load_bias + d.d_un.d_ptr); break;
            case elf::kDtInitArray: mod->init_array = reinterpret_cast<const uintptr_t*>(mod->load_bias + d.d_un.d_ptr); break;
            case elf::kDtInitArraySz: init_sz = static_cast<size_t>(d.d_un.d_val); break;
            case elf::kDtFini: mod->fini_func = static_cast<uintptr_t>(mod->load_bias + d.d_un.d_ptr); break;
            case elf::kDtFiniArray: mod->fini_array = reinterpret_cast<const uintptr_t*>(mod->load_bias + d.d_un.d_ptr); break;
            case elf::kDtFiniArraySz: fini_sz = static_cast<size_t>(d.d_un.d_val); break;
            case elf::kDtSymbolic: mod->has_symbolic = true; break;
            case elf::kDtFlags:
                mod->dt_flags = d.d_un.d_val;
                if ((mod->dt_flags & elf::kDfSymbolic) != 0) mod->has_symbolic = true;
                break;
            case elf::kDtFlags1: mod->dt_flags_1 = d.d_un.d_val; break;
            default: break;
        }
    }

    if (!mod->strtab || !mod->symtab) {
        if (error) *error = mod->display_name() + ": missing DT_STRTAB or DT_SYMTAB";
        return false;
    }
    mod->rela_count = rela_sz / sizeof(elf::Elf64Rela);
    mod->jmprel_count = jmprel_sz / sizeof(elf::Elf64Rela);
    mod->relr_count = relr_sz / sizeof(uint64_t);
    mod->init_array_count = init_sz / sizeof(uintptr_t);
    mod->fini_array_count = fini_sz / sizeof(uintptr_t);
    mod->sym_count_hint = compute_sym_count(*mod);
    if (!mod->strsz || !valid(*mod, mod->strtab, mod->strsz) || mod->strtab[mod->strsz - 1] ||
        !mod->sym_count_hint || !valid(*mod, mod->symtab, mod->sym_count_hint * sizeof(Elf64Sym)) ||
        (mod->versym && !valid(*mod, mod->versym, mod->sym_count_hint * sizeof(uint16_t))) ||
        !valid_versions(*mod) ||
        !valid(*mod, mod->rela, rela_sz) || !valid(*mod, mod->jmprel, jmprel_sz) ||
        !valid(*mod, mod->relr, relr_sz) || !valid(*mod, mod->init_array, init_sz) ||
        !valid(*mod, mod->fini_array, fini_sz) ||
        !valid(*mod, mod->android_packed_rela, mod->android_packed_rela_sz) ||
        (soname_off != UINT64_MAX && soname_off >= mod->strsz))
        return invalid(*mod, error, "invalid AArch64 dynamic tables");
    extend_sym_count_from_relas(mod, mod->rela, mod->rela_count);
    extend_sym_count_from_relas(mod, mod->jmprel, mod->jmprel_count);
    if (soname_off != UINT64_MAX) mod->soname = mod->strtab + soname_off;
    for (uint64_t off : needed) {
        if (off >= mod->strsz) return invalid(*mod, error, "invalid DT_NEEDED");
        mod->needed_sonames.emplace_back(mod->strtab + off);
    }
    return true;
}

bool relocate_a64(GuestModule* mod, const ResolveA64& resolve, const TlsDescA64& tls,
                  std::string* error) {
    // 1. RELR compressed relative relocations
    if (mod->relr && mod->relr_count > 0) {
        uintptr_t where = 0;
        auto apply = [&](uintptr_t target) {
            if ((target & 7) || available(*mod, target, kPfW) < 8)
                return invalid(*mod, error, "invalid AArch64 RELR target");
            *reinterpret_cast<uint64_t*>(target) += mod->load_bias;
            ++mod->relocations_applied;
            return true;
        };
        for (size_t i = 0; i < mod->relr_count; ++i) {
            uint64_t entry = mod->relr[i];
            if ((entry & 1) == 0) {
                where = mod->load_bias + entry;
                if (!apply(where)) return false;
                where += 8;
            } else {
                if (!where) return invalid(*mod, error, "missing RELR base");
                for (int bit = 1; bit < 64; ++bit) {
                    if ((entry & (1ull << bit)) && !apply(where + 8 * (bit - 1))) return false;
                }
                where += 63 * 8;
            }
        }
    }

    auto resolve_sym = [&](uint32_t sym_idx, A64Symbol* out) -> bool {
        *out = A64Symbol{};
        if (sym_idx == 0) {
            out->defining_module = mod;
            return true;
        }
        if (sym_idx >= mod->sym_count_hint || mod->symtab[sym_idx].st_name >= mod->strsz)
            return invalid(*mod, error, "invalid AArch64 relocation symbol");
        const auto& sym = mod->symtab[sym_idx];
        const bool is_weak = elf::sym_bind(sym.st_info) == elf::kStbWeak;
        if (sym.st_shndx != elf::kShnUndef && elf::sym_bind(sym.st_info) == elf::kStbLocal) {
            out->address = mod->load_bias + sym.st_value;
            out->raw_value = sym.st_value;
            out->sym_type = elf::sym_type(sym.st_info);
            out->defining_module = mod;
            out->is_defined = true;
            return true;
        }
        const char* name = mod->strtab + sym.st_name;
        const char* ver = mod->required_version_for_sym(sym_idx);
        out->sym_type = elf::sym_type(sym.st_info);
        return resolve(name, ver, is_weak, out);
    };

    auto process_table = [&](const elf::Elf64Rela* table, size_t count) -> bool {
        for (size_t i = 0; i < count; ++i) {
            const auto& rel = table[i];
            const uint32_t type = elf::rela_type(rel.r_info);
            const uint32_t sym_idx = elf::rela_sym(rel.r_info);
            const uintptr_t target = mod->load_bias + static_cast<uintptr_t>(rel.r_offset);
            if (type == kRAArch64None) continue;
            if (target < mod->load_bias || (type != kRAArch64Relative && (target & 7)) ||
                available(*mod, target, kPfW) < (type == kRAArch64TlsDesc ? 16u : 8u)) {
                if (error) *error = mod->display_name() + ": relocation outside mapped segments";
                return false;
            }
            auto* slot = reinterpret_cast<uint64_t*>(target);

            switch (type) {
                case kRAArch64Relative: {
                    // Packed data may contain a pointer at a non-aligned offset.
                    const uint64_t value = mod->load_bias + uint64_t(rel.r_addend);
                    std::memcpy(reinterpret_cast<void*>(target), &value, sizeof(value));
                    ++mod->relocations_applied;
                    break;
                }
                case kRAArch64Abs64:
                case kRAArch64GlobDat:
                case kRAArch64JumpSlot: {
                    A64Symbol r{};
                    if (!resolve_sym(sym_idx, &r)) return false;
                    if (r.is_defined && r.sym_type == elf::kSttGnuIfunc) {
                        mod->pending_ifuncs.push_back(PendingIfunc{
                            slot, static_cast<uintptr_t>(r.address), rel.r_addend});
                    } else {
                        *slot = static_cast<uint64_t>(static_cast<int64_t>(r.address) + rel.r_addend);
                    }
                    ++mod->relocations_applied;
                    break;
                }
                case kRAArch64IRelative:
                    mod->pending_ifuncs.push_back(PendingIfunc{
                        slot,
                        static_cast<uintptr_t>(static_cast<int64_t>(mod->load_bias) + rel.r_addend),
                        0});
                    ++mod->relocations_applied;
                    break;
                case kRAArch64TlsDtpMod64: {
                    if (sym_idx == 0) {
                        *slot = mod->tls_module_id;
                    } else {
                        A64Symbol r{};
                        if (!resolve_sym(sym_idx, &r)) return false;
                        *slot = (r.is_defined && r.defining_module) ? r.defining_module->tls_module_id : 0;
                    }
                    ++mod->relocations_applied;
                    break;
                }
                case kRAArch64TlsDtpRel64: {
                    if (sym_idx == 0) {
                        *slot = static_cast<uint64_t>(rel.r_addend);
                    } else {
                        A64Symbol r{};
                        if (!resolve_sym(sym_idx, &r)) return false;
                        *slot = static_cast<uint64_t>(static_cast<int64_t>(r.raw_value) + rel.r_addend);
                    }
                    ++mod->relocations_applied;
                    break;
                }
                case kRAArch64TlsDesc: {
                    uint64_t mod_id = 0;
                    uint64_t tls_off = 0;
                    if (sym_idx == 0) {
                        mod_id = mod->tls_module_id;
                        tls_off = static_cast<uint64_t>(rel.r_addend);
                    } else {
                        A64Symbol r{};
                        if (!resolve_sym(sym_idx, &r)) return false;
                        if (r.is_defined && r.defining_module) {
                            mod_id = r.defining_module->tls_module_id;
                            tls_off = static_cast<uint64_t>(
                                static_cast<int64_t>(r.raw_value) + rel.r_addend);
                        }
                    }
                    if (!tls(slot, mod_id, tls_off)) return false;
                    ++mod->relocations_applied;
                    break;
                }
                default:
                    if (error) {
                        *error = mod->display_name() + ": unsupported AArch64 relocation type " +
                                 std::to_string(type);
                    }
                    return false;
            }
        }
        return true;
    };

    if (mod->has_android_packed_rela && mod->android_packed_rela && mod->android_packed_rela_sz >= 4) {
        std::vector<elf::Elf64Rela> decoded;
        if (!elf::decode_android_packed_rela(mod->android_packed_rela, mod->android_packed_rela_sz,
                                             &decoded, error)) {
            return false;
        }
        if (!decoded.empty()) {
            extend_sym_count_from_relas(mod, decoded.data(), decoded.size());
            if (!process_table(decoded.data(), decoded.size())) return false;
        }
    }
    if (mod->rela && mod->rela_count > 0 && !process_table(mod->rela, mod->rela_count)) return false;
    if (mod->jmprel && mod->jmprel_count > 0 && !process_table(mod->jmprel, mod->jmprel_count)) return false;
    return true;
}

bool protect_a64_image(GuestModule* mod, std::string* error) {
    const size_t ps = pal::page_size();
    const uintptr_t ro_begin = mod->load_bias + mod->relro_vaddr;
    const uintptr_t ro_end = ro_begin + mod->relro_memsz;
    // Plan permissions before applying them. A 4K text and RELRO segment
    // can share a 16K page, but immutable code must never alias writable data.
    enum Page : uint8_t { Empty, ReadOnly, Writable };
    std::vector<Page> pages(mod->memory.size() / ps);
    for (const auto& r : mod->load_ranges) {
        for (uintptr_t p = align_down(r.start, ps); p < r.end; p += ps) {
            bool in_relro = mod->has_relro && mod->relro_memsz &&
                std::max(p, r.start) >= align_down(ro_begin, 4096) &&
                std::min(p + ps, r.end) <= align_up(ro_end, 4096);
            if ((r.elf_flags & kPfW) && mod->has_relro && mod->relro_memsz && !in_relro &&
                std::max(p, r.start) < ro_end && std::min(p + ps, r.end) > ro_begin)
                return invalid(*mod, error, "RELRO and writable data share one host page");
            auto desired = (r.elf_flags & kPfW) && !in_relro ? Writable : ReadOnly;
            auto& page = pages[(p - mod->map_start) / ps];
            if (page != Empty && page != desired)
                return invalid(*mod, error, "incompatible PT_LOAD permissions on one host page");
            page = desired;
        }
    }
    for (size_t i = 0; i < pages.size();) {
        size_t end = i + 1;
        while (end < pages.size() && pages[end] == pages[i]) ++end;
        if (pages[i] == ReadOnly &&
            !mod->memory.protect(i * ps, (end - i) * ps, pal::MemProt::Read, error)) return false;
        i = end;
    }
    return true;
}

} // namespace artlet::guest::elf
