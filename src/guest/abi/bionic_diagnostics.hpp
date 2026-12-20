#pragma once

#include <cstdint>
#include <cstdio>
#include <functional>

namespace artlet::guest::diagnostics {

using Register = std::function<void(const char*, void*)>;
void install(const Register& add, const Register& data);
int set_host_error(int error);
void install_terminal(const Register& add);
void install_session(const Register& add);
int terminal_ioctl(int fd, unsigned request, void* arg);
void configure_timezones(const char* pack_lib64);
void install_timezones(const Register& add);

const char* program_name();
const char* error_text(int code);
void native_error(int status, int code, const char* fmt, ...);
void native_error_at_line(
    int status, int code, const char* file, unsigned line, const char* fmt, ...);

// Match bionic's recursive stderr lock. A guest program-name hook may itself
// use stdio. Test suppression before evaluating the guest format string.
struct StderrLock {
    StderrLock() { flockfile(stderr); }
    ~StderrLock() { funlockfile(stderr); }
};
bool begin(const char* file, unsigned line, uintptr_t& hook);
template <class Invoke, class Print>
bool report(int code, const char* file, unsigned line, Invoke invoke, Print print) {
    StderrLock lock;
    uintptr_t hook = 0;
    if (!begin(file, line, hook)) return false;
    if (hook) {
        if (!invoke(hook)) return false;
    } else {
        std::fflush(stdout);
        std::fprintf(stderr, "%s:", program_name());
    }
    if (file)
        std::fprintf(stderr, "%s:%u: ", file, line);
    else
        std::fputc(' ', stderr);
    print();
    if (code) std::fprintf(stderr, ": %s", error_text(code));
    std::fputc('\n', stderr);
    std::fflush(stderr);
    return true;
}
}  // namespace artlet::guest::diagnostics
