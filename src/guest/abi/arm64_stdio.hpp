#pragma once
#include "guest/abi/arm64_libm.hpp"
#include "guest/abi/bionic_stdio.hpp"
#include "guest/translate/aapcs64.hpp"

namespace artlet::guest::streams {
struct ArmArguments final : Arguments {
    translate::Aapcs64ArgCursor cursor;
    explicit ArmArguments(translate::Aapcs64ArgCursor args) : cursor(args) {}
    uint64_t word(bool pointer) override {
        return pointer ? uintptr_t(cursor.next_ptr()) : cursor.next_u64();
    }
    double number() override { return cursor.next_f64(); }
    long double extended() override {
        auto q = cursor.next_v128();
#if defined(__APPLE__)
        return libm_detail::f128_to_f64({q[0], q[1]});
#elif defined(__x86_64__)
        return static_cast<long double>(std::bit_cast<__float128>(q));
#else
        return std::bit_cast<long double>(q);
#endif
    }
};

struct FormatCall {
    Operation op;
    unsigned format_index;
    bool indirect;
    template <class Read, class Cursor, class File>
    int run(Read reg, Cursor cursor, File file) const {
        auto ptr = [&](unsigned i) {
            return reinterpret_cast<void*>(translate::strip_a64_tbi(reg(i)));
        };
        unsigned next = format_index + 1;
        ArmArguments args(indirect ? translate::Aapcs64ArgCursor(
                                         static_cast<translate::Aapcs64VaList*>(ptr(next)))
                                   : cursor(next));
        void* target = format_index ? ptr(0) : nullptr;
        if (op == Operation::FileScan || op == Operation::WideFileScan ||
            op == Operation::WideFilePrint)
            target = file(static_cast<FILE*>(target));
        return formatted(op, target, format_index == 2 ? reg(1) : 0, ptr(format_index), args);
    }
};

template <class Bind>
void install_formats(Bind bind) {
    using Op = Operation;
    auto reg = [&](const char* name, Op op, unsigned index) {
        bind(name, FormatCall{op, index, name[0] == 'v'});
    };
    reg("scanf", Op::Scan, 0);
    reg("vscanf", Op::Scan, 0);
    reg("fscanf", Op::FileScan, 1);
    reg("vfscanf", Op::FileScan, 1);
    reg("sscanf", Op::StringScan, 1);
    reg("vsscanf", Op::StringScan, 1);
    reg("wscanf", Op::WideScan, 0);
    reg("vwscanf", Op::WideScan, 0);
    reg("fwscanf", Op::WideFileScan, 1);
    reg("vfwscanf", Op::WideFileScan, 1);
    reg("swscanf", Op::WideStringScan, 1);
    reg("vswscanf", Op::WideStringScan, 1);
    reg("wprintf", Op::WidePrint, 0);
    reg("vwprintf", Op::WidePrint, 0);
    reg("fwprintf", Op::WideFilePrint, 1);
    reg("vfwprintf", Op::WideFilePrint, 1);
    reg("swprintf", Op::WideStringPrint, 2);
    reg("vswprintf", Op::WideStringPrint, 2);
}
}  // namespace artlet::guest::streams
