#include <atomic>
#include <cstdint>

extern "C" {

// Compiled with -march=armv8.1-a to emit real ARMv8.1 LSE instructions (LDADD/LDCLR/LDEOR/LDSET/SWP/CAS/CASP)
__attribute__((visibility("default")))
int test_lse_all_ops(uint64_t* cell64, uint32_t* cell32, __uint128_t* cell128) {
    *cell64 = 100;
    uint64_t old1 = __atomic_fetch_add(cell64, 25, __ATOMIC_ACQ_REL);   // LDADDAL -> 100, now 125
    uint64_t old2 = __atomic_fetch_or(cell64, 0x100, __ATOMIC_ACQ_REL); // LDSETAL -> 125, now 0x17D (381)
    uint64_t old3 = __atomic_fetch_and(cell64, ~0x5ull, __ATOMIC_ACQ_REL); // LDCLRAL -> 381, now 376
    uint64_t old4 = __atomic_fetch_xor(cell64, 0x3, __ATOMIC_ACQ_REL);  // LDEORAL -> 376, now 379
    uint64_t old5 = __atomic_exchange_n(cell64, 999, __ATOMIC_ACQ_REL); // SWPAL -> 379, now 999

    if (old1 != 100 || old2 != 125 || old3 != 381 || old4 != 376 || old5 != 379 || *cell64 != 999) {
        return -1;
    }

    *cell32 = 42;
    uint32_t exp32 = 42;
    bool ok32 = __atomic_compare_exchange_n(cell32, &exp32, 84, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
    if (!ok32 || *cell32 != 84) return -2;

    uint32_t wrong32 = 10;
    bool fail32 = __atomic_compare_exchange_n(cell32, &wrong32, 100, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
    if (fail32 || wrong32 != 84 || *cell32 != 84) return -3;

    // 128-bit CASP
    __uint128_t init128 = (static_cast<__uint128_t>(0x1122334455667788ull) << 64) | 0xAABBCCDDEEFF0011ull;
    __uint128_t next128 = (static_cast<__uint128_t>(0x9988776655443322ull) << 64) | 0x1122334455667788ull;
    *cell128 = init128;
    __uint128_t exp128 = init128;
    bool ok128 = __atomic_compare_exchange_n(cell128, &exp128, next128, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
    if (!ok128 || *cell128 != next128) return -4;

    return 1;
}

}  // extern "C"
