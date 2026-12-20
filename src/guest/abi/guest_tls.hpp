#pragma once

#include <pthread.h>

#include <cstddef>
#include <cstdint>

namespace artlet::guest {

struct GuestTlsIndex {
    uint64_t ti_module;
    uint64_t ti_offset;
};

struct GuestTlsDescriptor {
    const void* init_image = nullptr;
    size_t filesz = 0;
    size_t memsz = 0;
    size_t align = 1;
};

// Dynamic ELF TLS (PT_TLS + GD/LD __tls_get_addr), __cxa_thread_atexit_impl, and early-reserved
// glibc specific_1stblock pthread_key for unmodified Android Go c-shared runtime compatibility.
class GuestTlsRegistry {
public:
    static GuestTlsRegistry& instance();

    // Assigns a 1-based TLS module ID for a Guest module with PT_TLS.
    uint64_t register_module(const void* init_image, size_t filesz, size_t memsz, size_t align);

    // Retire the descriptor on unload or failed load. IDs are never reused.
    void unregister_module(uint64_t module_id);

    // Allocates (lazily on first access per thread) and returns the address of
    // (tls_block[module_id] + offset) on the calling thread.
    void* get_tls_addr(uint64_t module_id, uint64_t offset);

    // Returns already-allocated TLS block base for the calling thread (or nullptr if untouched),
    // suitable for dl_phdr_info::dlpi_tls_data without triggering lazy allocation.
    void* peek_tls_block(uint64_t module_id) const;

    // Registers a thread-local C++ destructor (__cxa_thread_atexit_impl).
    using InvokeDtor = void (*)(uintptr_t, uintptr_t);
    int register_thread_atexit(uintptr_t pc, uintptr_t obj, uintptr_t dso, InvokeDtor invoke);
    // Finalize C++ objects before pthread cleanup, keeping TLS blocks alive.
    void run_thread_atexit();

    // Early-reserved low-index (<32) glibc pthread_key_t for Go runtime inittls dynamic probe.
    bool reserve_go_tls_key_early();
    bool go_tls_is_ready() const;
    pthread_key_t go_tls_reserved_key() const;
    size_t go_tls_verified_offset() const;
    bool try_claim_go_tls_key(pthread_key_t* out_key);

private:
    GuestTlsRegistry();
};

extern "C" void* bionic_tls_get_addr(const GuestTlsIndex* idx);
extern "C" int bionic_cxa_thread_atexit_impl(void (*dtor)(void*), void* obj, void* dso_handle);

}  // namespace artlet::guest
