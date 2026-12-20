#include "guest/guest_module.hpp"
#include "platform/startup_trace.hpp"

#include <cstring>
#include <cstdio>
#include <sstream>

namespace artlet::guest {
namespace {
std::string bytes_to_hex(const uint8_t* data, size_t len) {
    static const char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(len * 2);
    for (size_t i = 0; i < len; ++i) {
        out.push_back(kHex[data[i] >> 4]);
        out.push_back(kHex[data[i] & 0x0Fu]);
    }
    return out;
}

std::string ptr_to_hex(uintptr_t v) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "0x%llx", static_cast<unsigned long long>(v));
    return buf;
}

std::string json_escape(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (char c : s) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default: out.push_back(c); break;
        }
    }
    return out;
}

}  // namespace

bool extract_gnu_build_id(const std::vector<uint8_t>& blob,
                          const elf::Elf64Phdr& ph,
                          std::string* out_hex) {
    if (ph.p_offset > blob.size() || ph.p_filesz > blob.size() - ph.p_offset) {
        return false;
    }
    const uint8_t* p = blob.data() + ph.p_offset;
    const uint8_t* end = p + ph.p_filesz;
    while (static_cast<size_t>(end - p) >= sizeof(elf::Elf64Nhdr)) {
        elf::Elf64Nhdr nh{};
        std::memcpy(&nh, p, sizeof(nh));
        p += sizeof(nh);
        size_t name_aligned = (size_t(nh.n_namesz) + 3) & ~size_t{3};
        size_t desc_aligned = (size_t(nh.n_descsz) + 3) & ~size_t{3};
        if (name_aligned > static_cast<size_t>(end - p)) break;
        const uint8_t* name_ptr = p;
        p += name_aligned;
        if (desc_aligned > static_cast<size_t>(end - p)) break;
        const uint8_t* desc_ptr = p;
        p += desc_aligned;

        if (nh.n_type == elf::kNtGnuBuildId && nh.n_namesz == 4 &&
            std::memcmp(name_ptr, "GNU\0", 4) == 0 && nh.n_descsz > 0 && nh.n_descsz <= 64) {
            *out_hex = bytes_to_hex(desc_ptr, nh.n_descsz);
            return true;
        }
    }
    return false;
}

std::string module_telemetry(const std::vector<std::shared_ptr<GuestModule>>& modules,
                             const char* abi, const std::string& detail) {
    std::ostringstream oss;
    oss << "[";
    for (size_t i = 0; i < modules.size(); ++i) {
        const auto& m = modules[i];
        uintptr_t text_start = 0;
        for (const auto& r : m->load_ranges) {
            if ((r.elf_flags & elf::kPfX) != 0) {
                text_start = r.start;
                break;
            }
        }
        const std::string bias_hex = ptr_to_hex(m->load_bias);
        const std::string gdb_cmd = "add-symbol-file " + m->display_name() + " -o " + bias_hex;
        if (i > 0) oss << ",";
        oss << "{\"library\":\"" << json_escape(m->display_name()) << "\""
            << ",\"canonicalId\":\"" << json_escape(m->canonical_id) << "\""
            << ",\"abi\":\"" << abi << "\""
            << ",\"source\":\"" << json_escape(m->source_kind) << "\""
            << ",\"buildId\":\"" << json_escape(m->build_id) << "\""
            << ",\"loadBias\":\"" << bias_hex << "\""
            << ",\"mapStart\":\"" << ptr_to_hex(m->map_start) << "\""
            << ",\"mapEnd\":\"" << ptr_to_hex(m->map_end) << "\""
            << ",\"textStart\":\"" << ptr_to_hex(text_start) << "\""
            << ",\"gdbCommand\":\"" << json_escape(gdb_cmd) << "\""
            << ",\"tlsModuleId\":" << m->tls_module_id
            << ",\"hasPtTls\":" << (m->has_pt_tls ? "true" : "false")
            << ",\"hasAndroidPackedRela\":" << (m->has_android_packed_rela ? "true" : "false")
            << ",\"goRuntime\":" << (m->is_go_runtime ? "true" : "false")
            << ",\"relocationsApplied\":" << m->relocations_applied
            << ",\"jniOnLoad\":\"" << (m->has_jni_onload ? "present" : "absent") << "\""
            << ",\"ready\":" << (m->state == ModuleState::Ready ? "true" : "false")
            << detail << "}";
    }
    oss << "]";
    return oss.str();
}


uint32_t elf_gnu_hash(const char* name) {
    uint32_t h = 5381u;
    for (const auto* p = reinterpret_cast<const unsigned char*>(name); *p != 0; ++p) {
        h = (h << 5) + h + *p;
    }
    return h;
}

uint32_t elf_sysv_hash(const char* name) {
    uint32_t h = 0;
    for (const auto* p = reinterpret_cast<const unsigned char*>(name); *p != 0; ++p) {
        h = (h << 4) + *p;
        uint32_t g = h & 0xF0000000u;
        if (g != 0) {
            h ^= g >> 24;
        }
        h &= ~g;
    }
    return h;
}

bool GuestModule::contains_address(uintptr_t addr) const {
    for (const auto& r : load_ranges) {
        if (addr >= r.start && addr < r.end) {
            return true;
        }
    }
    return false;
}

std::string GuestModule::display_name() const {
    if (!soname.empty()) {
        return soname;
    }
    size_t slash = canonical_id.rfind('/');
    return slash == std::string::npos ? canonical_id : canonical_id.substr(slash + 1);
}

const char* GuestModule::required_version_for_sym(uint32_t sym_index) const {
    if (!versym || !verneed || verneed_num == 0 || !strtab) {
        return nullptr;
    }
    uint16_t raw = versym[sym_index];
    uint16_t ndx = raw & elf::kVerNdxIndexMask;
    if (ndx <= elf::kVerNdxGlobal) {
        return nullptr;
    }
    const uint8_t* vn_ptr = verneed;
    for (uint32_t i = 0; i < verneed_num; ++i) {
        const auto* vn = reinterpret_cast<const elf::Elf64Verneed*>(vn_ptr);
        const uint8_t* aux_ptr = vn_ptr + vn->vn_aux;
        for (uint16_t j = 0; j < vn->vn_cnt; ++j) {
            const auto* aux = reinterpret_cast<const elf::Elf64Vernaux*>(aux_ptr);
            if ((aux->vna_other & elf::kVerNdxIndexMask) == ndx) {
                if (aux->vna_name < strsz) {
                    return strtab + aux->vna_name;
                }
                return nullptr;
            }
            if (aux->vna_next == 0) break;
            aux_ptr += aux->vna_next;
        }
        if (vn->vn_next == 0) break;
        vn_ptr += vn->vn_next;
    }
    return nullptr;
}

const char* GuestModule::defined_version_for_sym(uint32_t sym_index) const {
    if (!versym || !verdef || verdef_num == 0 || !strtab) {
        return nullptr;
    }
    uint16_t raw = versym[sym_index];
    uint16_t ndx = raw & elf::kVerNdxIndexMask;
    if (ndx <= elf::kVerNdxGlobal) {
        return nullptr;
    }
    const uint8_t* vd_ptr = verdef;
    for (uint32_t i = 0; i < verdef_num; ++i) {
        const auto* vd = reinterpret_cast<const elf::Elf64Verdef*>(vd_ptr);
        if ((vd->vd_ndx & elf::kVerNdxIndexMask) == ndx) {
            const auto* aux = reinterpret_cast<const elf::Elf64Verdaux*>(vd_ptr + vd->vd_aux);
            if (aux->vda_name < strsz) {
                return strtab + aux->vda_name;
            }
            return nullptr;
        }
        if (vd->vd_next == 0) break;
        vd_ptr += vd->vd_next;
    }
    return nullptr;
}

namespace {

bool check_symbol_candidate(const GuestModule& mod,
                            uint32_t sym_idx,
                            const char* name,
                            const char* wanted_version,
                            bool exact_version,
                            SymbolLookupResult* out) {
    const elf::Elf64Sym& sym = mod.symtab[sym_idx];
    if (sym.st_shndx == elf::kShnUndef) {
        return false;
    }
    uint8_t bind = elf::sym_bind(sym.st_info);
    if (bind != elf::kStbGlobal && bind != elf::kStbWeak) {
        return false;
    }
    uint8_t vis = elf::sym_visibility(sym.st_other);
    if (vis == elf::kStvHidden || vis == elf::kStvInternal) {
        return false;
    }
    if (sym.st_name >= mod.strsz) {
        return false;
    }
    if (std::strcmp(mod.strtab + sym.st_name, name) != 0) {
        return false;
    }

    // Check ELF symbol version compatibility.
    if (exact_version && wanted_version && (!*wanted_version || !mod.versym)) return false;
    if (mod.versym) {
        uint16_t raw = mod.versym[sym_idx];
        uint16_t ndx = raw & elf::kVerNdxIndexMask;
        if (ndx == elf::kVerNdxLocal) {
            return false;
        }
        bool is_hidden_ver = (raw & elf::kVerNdxHiddenMask) != 0;
        if (wanted_version && wanted_version[0] != '\0') {
            if (exact_version && ndx <= elf::kVerNdxGlobal) return false;
            if (ndx > elf::kVerNdxGlobal) {
                const char* def_ver = mod.defined_version_for_sym(sym_idx);
                if (!def_ver || std::strcmp(def_ver, wanted_version) != 0) {
                    return false;
                }
            }
        } else if (is_hidden_ver) {
            return false;
        }
    }

    // A dynamic symbol lookup is observable even in a stripped AOT engine.
    // This is a snapshot resolution milestone, not Dart isolate readiness.
    if (startup::enabled() && std::strcmp(name, "_kDartIsolateSnapshotInstructions") == 0) {
        startup::dart_snapshot(mod.load_bias + sym.st_value, sym.st_size);
    }
    out->found = true;
    out->address = mod.load_bias + sym.st_value;
    out->raw_value = sym.st_value;
    out->sym_type = elf::sym_type(sym.st_info);
    out->is_weak = (bind == elf::kStbWeak);
    out->is_protected = (vis == elf::kStvProtected);
    return true;
}

}  // namespace

SymbolLookupResult GuestModule::lookup_defined_symbol(const char* name,
                                                      const char* wanted_version,
                                                      bool exact_version) const {
    SymbolLookupResult result{};
    if (!name || name[0] == '\0' || !symtab || !strtab) {
        return result;
    }

    // Prefer GNU hash table when present.
    if (gnu_hash) {
        const uint32_t nbuckets = gnu_hash[0];
        const uint32_t symoffset = gnu_hash[1];
        const uint32_t bloom_size = gnu_hash[2];
        const uint32_t bloom_shift = gnu_hash[3];
        if (nbuckets > 0 && bloom_size > 0) {
            const auto* bloom = reinterpret_cast<const uint64_t*>(gnu_hash + 4);
            const uint32_t* buckets = reinterpret_cast<const uint32_t*>(bloom + bloom_size);
            const uint32_t* chain = buckets + nbuckets;

            const uint32_t h = elf_gnu_hash(name);
            const uint64_t word = bloom[(h / 64u) % bloom_size];
            const uint64_t mask = (1ull << (h % 64u)) | (1ull << ((h >> bloom_shift) % 64u));
            if ((word & mask) != mask) {
                return result;
            }
            uint32_t idx = buckets[h % nbuckets];
            if (idx < symoffset) {
                return result;
            }
            while (idx < sym_count_hint) {
                const uint32_t ch = chain[idx - symoffset];
                if (((ch ^ h) >> 1) == 0) {
                    if (check_symbol_candidate(*this, idx, name, wanted_version, exact_version, &result)) {
                        return result;
                    }
                }
                if ((ch & 1u) != 0) {
                    break;
                }
                ++idx;
            }
            return result;
        }
    }

    // Fallback to SysV hash table.
    if (sysv_hash) {
        const uint32_t nbuckets = sysv_hash[0];
        const uint32_t nchains = sysv_hash[1];
        if (nbuckets > 0 && nchains > 0) {
            const uint32_t* buckets = sysv_hash + 2;
            const uint32_t* chains = buckets + nbuckets;
            const uint32_t h = elf_sysv_hash(name);
            uint32_t idx = buckets[h % nbuckets];
            uint32_t guard = 0;
            while (idx != 0 && idx < nchains && guard++ < nchains) {
                if (check_symbol_candidate(*this, idx, name, wanted_version, exact_version, &result)) {
                    return result;
                }
                idx = chains[idx];
            }
        }
    }

    return result;
}

SymbolizeResult GuestModule::symbolize(uintptr_t pc) const {
    SymbolizeResult res{};
    if (!contains_address(pc)) {
        return res;
    }
    res.found = true;
    res.module_name = display_name();
    res.canonical_id = canonical_id;
    res.build_id = build_id;
    res.module_offset = pc - load_bias;

    if (!symtab || !strtab || sym_count_hint == 0) {
        return res;
    }

    uintptr_t best_dist = UINTPTR_MAX;
    for (size_t i = 0; i < sym_count_hint; ++i) {
        const elf::Elf64Sym& sym = symtab[i];
        if (sym.st_shndx == elf::kShnUndef || sym.st_name >= strsz) {
            continue;
        }
        uintptr_t addr = load_bias + sym.st_value;
        if (addr <= pc) {
            uintptr_t dist = pc - addr;
            if ((sym.st_size == 0 || dist < sym.st_size) && dist < best_dist) {
                best_dist = dist;
                res.symbol_name = strtab + sym.st_name;
                res.symbol_offset = dist;
            }
        }
    }
    return res;
}

}  // namespace artlet::guest
