#pragma once

#include <cstdint>

// Standalone ELF64 little-endian format definitions decoupled from host OS <elf.h> headers
// so GuestLoader remains portable across Linux, Windows, and macOS hosts.

namespace artlet::guest::elf {

constexpr uint8_t kElfMag0 = 0x7F;
constexpr uint8_t kElfMag1 = 'E';
constexpr uint8_t kElfMag2 = 'L';
constexpr uint8_t kElfMag3 = 'F';

constexpr uint8_t kElfClass64 = 2;
constexpr uint8_t kElfData2Lsb = 1;
constexpr uint8_t kEvCurrent = 1;

constexpr uint16_t kEtDyn = 3;
constexpr uint16_t kEmX86_64 = 62;
constexpr uint16_t kEmAArch64 = 183;

// Program header types
constexpr uint32_t kPtNull = 0;
constexpr uint32_t kPtLoad = 1;
constexpr uint32_t kPtDynamic = 2;
constexpr uint32_t kPtNote = 4;
constexpr uint32_t kPtPhdr = 6;
constexpr uint32_t kPtTls = 7;
constexpr uint32_t kPtGnuEhFrame = 0x6474e550u;
constexpr uint32_t kPtGnuRelro = 0x6474e552u;

// Program header flags
constexpr uint32_t kPfX = 1u << 0;
constexpr uint32_t kPfW = 1u << 1;
constexpr uint32_t kPfR = 1u << 2;

// Note types
constexpr uint32_t kNtGnuBuildId = 3;

// Dynamic tags
constexpr int64_t kDtNull = 0;
constexpr int64_t kDtNeeded = 1;
constexpr int64_t kDtPltRelSz = 2;
constexpr int64_t kDtHash = 4;
constexpr int64_t kDtStrTab = 5;
constexpr int64_t kDtSymTab = 6;
constexpr int64_t kDtRela = 7;
constexpr int64_t kDtRelaSz = 8;
constexpr int64_t kDtRelaEnt = 9;
constexpr int64_t kDtStrSz = 10;
constexpr int64_t kDtSymEnt = 11;
constexpr int64_t kDtInit = 12;
constexpr int64_t kDtFini = 13;
constexpr int64_t kDtSoname = 14;
constexpr int64_t kDtSymbolic = 16;
constexpr int64_t kDtPltRel = 20;
constexpr int64_t kDtJmpRel = 23;
constexpr int64_t kDtBindNow = 24;
constexpr int64_t kDtInitArray = 25;
constexpr int64_t kDtFiniArray = 26;
constexpr int64_t kDtInitArraySz = 27;
constexpr int64_t kDtFiniArraySz = 28;
constexpr int64_t kDtFlags = 30;
constexpr int64_t kDtRelrSz = 35;
constexpr int64_t kDtRelr = 36;
constexpr int64_t kDtRelrEnt = 37;
constexpr int64_t kDtAndroidRel = 0x6000000f;
constexpr int64_t kDtAndroidRelSz = 0x60000010;
constexpr int64_t kDtAndroidRela = 0x60000011;
constexpr int64_t kDtAndroidRelaSz = 0x60000012;
constexpr int64_t kDtAndroidRelr = 0x6fffe000;
constexpr int64_t kDtAndroidRelrSz = 0x6fffe001;
constexpr int64_t kDtAndroidRelrEnt = 0x6fffe003;
constexpr int64_t kDtGnuHash = 0x6ffffef5;
constexpr int64_t kDtVerSym = 0x6ffffff0;
constexpr int64_t kDtFlags1 = 0x6ffffffb;
constexpr int64_t kDtVerDef = 0x6ffffffc;
constexpr int64_t kDtVerDefNum = 0x6ffffffd;
constexpr int64_t kDtVerNeed = 0x6ffffffe;
constexpr int64_t kDtVerNeedNum = 0x6fffffff;

// DT_FLAGS / DT_FLAGS_1
constexpr uint64_t kDfSymbolic = 0x02;
constexpr uint64_t kDfStaticTls = 0x10;
constexpr uint64_t kDf1Global = 0x02;
constexpr uint64_t kDf1NoDelete = 0x08;

// Symbol binding & visibility
constexpr uint8_t kStbLocal = 0;
constexpr uint8_t kStbGlobal = 1;
constexpr uint8_t kStbWeak = 2;

constexpr uint8_t kSttNotype = 0;
constexpr uint8_t kSttObject = 1;
constexpr uint8_t kSttFunc = 2;
constexpr uint8_t kSttTls = 6;
constexpr uint8_t kSttGnuIfunc = 10;

constexpr uint8_t kStvDefault = 0;
constexpr uint8_t kStvInternal = 1;
constexpr uint8_t kStvHidden = 2;
constexpr uint8_t kStvProtected = 3;

constexpr uint16_t kShnUndef = 0;

// Symbol version flags
constexpr uint16_t kVerNdxLocal = 0;
constexpr uint16_t kVerNdxGlobal = 1;
constexpr uint16_t kVerNdxHiddenMask = 0x8000u;
constexpr uint16_t kVerNdxIndexMask = 0x7FFFu;

// x86_64 relocation types
constexpr uint32_t kRX86_64None = 0;
constexpr uint32_t kRX86_64_64 = 1;
constexpr uint32_t kRX86_64Copy = 5;
constexpr uint32_t kRX86_64GlobDat = 6;
constexpr uint32_t kRX86_64JumpSlot = 7;
constexpr uint32_t kRX86_64Relative = 8;
constexpr uint32_t kRX86_64DtpMod64 = 16;
constexpr uint32_t kRX86_64DtpOff64 = 17;
constexpr uint32_t kRX86_64TpOff64 = 18;
constexpr uint32_t kRX86_64IRelative = 37;

struct Elf64Ehdr {
    uint8_t e_ident[16];
    uint16_t e_type;
    uint16_t e_machine;
    uint32_t e_version;
    uint64_t e_entry;
    uint64_t e_phoff;
    uint64_t e_shoff;
    uint32_t e_flags;
    uint16_t e_ehsize;
    uint16_t e_phentsize;
    uint16_t e_phnum;
    uint16_t e_shentsize;
    uint16_t e_shnum;
    uint16_t e_shstrndx;
};

struct Elf64Phdr {
    uint32_t p_type;
    uint32_t p_flags;
    uint64_t p_offset;
    uint64_t p_vaddr;
    uint64_t p_paddr;
    uint64_t p_filesz;
    uint64_t p_memsz;
    uint64_t p_align;
};

struct Elf64Dyn {
    int64_t d_tag;
    union {
        uint64_t d_val;
        uint64_t d_ptr;
    } d_un;
};

struct Elf64Sym {
    uint32_t st_name;
    uint8_t st_info;
    uint8_t st_other;
    uint16_t st_shndx;
    uint64_t st_value;
    uint64_t st_size;
};

struct Elf64Rela {
    uint64_t r_offset;
    uint64_t r_info;
    int64_t r_addend;
};

struct Elf64Verdef {
    uint16_t vd_version;
    uint16_t vd_flags;
    uint16_t vd_ndx;
    uint16_t vd_cnt;
    uint32_t vd_hash;
    uint32_t vd_aux;
    uint32_t vd_next;
};

struct Elf64Verdaux {
    uint32_t vda_name;
    uint32_t vda_next;
};

struct Elf64Verneed {
    uint16_t vn_version;
    uint16_t vn_cnt;
    uint32_t vn_file;
    uint32_t vn_aux;
    uint32_t vn_next;
};

struct Elf64Vernaux {
    uint32_t vna_hash;
    uint16_t vna_flags;
    uint16_t vna_other;
    uint32_t vna_name;
    uint32_t vna_next;
};

struct Elf64Nhdr {
    uint32_t n_namesz;
    uint32_t n_descsz;
    uint32_t n_type;
};

inline uint8_t sym_bind(uint8_t st_info) {
    return st_info >> 4;
}

inline uint8_t sym_type(uint8_t st_info) {
    return st_info & 0x0Fu;
}

inline uint8_t sym_visibility(uint8_t st_other) {
    return st_other & 0x03u;
}

inline uint32_t rela_sym(uint64_t r_info) {
    return static_cast<uint32_t>(r_info >> 32);
}

inline uint32_t rela_type(uint64_t r_info) {
    return static_cast<uint32_t>(r_info & 0xFFFFFFFFu);
}

static_assert(sizeof(Elf64Ehdr) == 64);
static_assert(sizeof(Elf64Phdr) == 56);
static_assert(sizeof(Elf64Dyn) == 16);
static_assert(sizeof(Elf64Sym) == 24);
static_assert(sizeof(Elf64Rela) == 24);

}  // namespace artlet::guest::elf
