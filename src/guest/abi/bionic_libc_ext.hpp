#pragma once

#include <cstdio>
#include <functional>
#include <string>

namespace artlet::guest {

// Configures Runtime Pack paths so Guest Bionic filesystem calls to Android system assets
// (e.g. /system/etc/fonts.xml, /system/fonts/*) map cleanly to the Runtime Pack.
void configure_bionic_runtime_pack_paths(const std::string& runtime_pack_lib64);

// Translates known Android /system/* paths to Runtime Pack paths; returns empty string if unchanged.
std::string translate_bionic_guest_path(const char* path);

// Maps Bionic __sF[0..2] stdin/stdout/stderr placeholders to host FILE* streams.
FILE* bionic_to_host_file(FILE* f);

// Returns pointer to Bionic __sF[0..2] placeholder table and stdin/stdout/stderr globals.
void* bionic_sF_table();
FILE** bionic_stdin_ptr();
FILE** bionic_stdout_ptr();
FILE** bionic_stderr_ptr();

extern "C" [[noreturn]] void bionic_assert2(const char* file, int line, const char* func, const char* expr);
[[noreturn]] inline void bionic_legacy_assert(const char* file, int line, const char* expr) {
    bionic_assert2(file, line, nullptr, expr);
}
extern "C" void bionic_arc4random_buf(void* buf, size_t nbytes);
extern "C" uint32_t bionic_arc4random();
extern "C" uint32_t bionic_arc4random_uniform(uint32_t upper_bound);

// Registers extended Bionic libc / POSIX / locale / wide-char / stdio / sysconf / syscall symbols.
void register_bionic_libc_ext_symbols(const std::function<void(const char*, void*)>& add);

}  // namespace artlet::guest
