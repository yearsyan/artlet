/*
 * Copyright (C) 2008 The Android Open Source Project
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 *  * Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 *  * Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in
 *    the documentation and/or other materials provided with the
 *    distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
 * "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
 * LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS
 * FOR A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE
 * COPYRIGHT OWNER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT,
 * INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING,
 * BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS
 * OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED
 * AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY,
 * OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT
 * OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF
 * SUCH DAMAGE.
 */

#include "guest/abi/bionic_diagnostics.hpp"
#include "guest/abi/bionic_files.hpp"
#ifdef __APPLE__
#include "guest/rewriter/imports.hpp"
#endif

#include <algorithm>
#include <cerrno>
#include <cstdarg>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <iterator>
#include <mutex>
#include <string>

namespace artlet::guest::diagnostics {
namespace {
// Bionic LP64 signal numbers. Slot zero and all realtime slots are null.
// Host <signal.h> constants are not usable here on Darwin.
constexpr int kRtMin = 42;
constexpr int kRtMax = 64;
const char* const names[kRtMax + 1] = {
    nullptr, "HUP",  "INT",  "QUIT", "ILL",    "TRAP",   "ABRT",  "BUS",  "FPE",  "KILL", "USR1",
    "SEGV",  "USR2", "PIPE", "ALRM", "TERM",   "STKFLT", "CHLD",  "CONT", "STOP", "TSTP", "TTIN",
    "TTOU",  "URG",  "XCPU", "XFSZ", "VTALRM", "PROF",   "WINCH", "IO",   "PWR",  "SYS"};
const char* const descriptions[kRtMax + 1] = {nullptr,
                                              "Hangup",
                                              "Interrupt",
                                              "Quit",
                                              "Illegal instruction",
                                              "Trap",
                                              "Aborted",
                                              "Bus error",
                                              "Floating point exception",
                                              "Killed",
                                              "User signal 1",
                                              "Segmentation fault",
                                              "User signal 2",
                                              "Broken pipe",
                                              "Alarm clock",
                                              "Terminated",
                                              "Stack fault",
                                              "Child exited",
                                              "Continue",
                                              "Stopped (signal)",
                                              "Stopped",
                                              "Stopped (tty input)",
                                              "Stopped (tty output)",
                                              "Urgent I/O condition",
                                              "CPU time limit exceeded",
                                              "File size limit exceeded",
                                              "Virtual timer expired",
                                              "Profiling timer expired",
                                              "Window size changed",
                                              "I/O possible",
                                              "Power failure",
                                              "Bad system call"};
char* describe(int sig) {
    if (sig > 0 && sig <= kRtMax && descriptions[sig]) return const_cast<char*>(descriptions[sig]);
    thread_local char text[64];
    if (sig >= kRtMin && sig <= kRtMax)
        std::snprintf(text, sizeof(text), "Real-time signal %d", sig - kRtMin);
    else
        std::snprintf(text, sizeof(text), "Unknown signal %d", sig);
    return text;
}
void print_signal(int sig, const char* prefix) {
    std::fprintf(stderr, "%s%s%s\n", prefix ? prefix : "", prefix && *prefix ? ": " : "",
                 describe(sig));
}

const char* progname = "app_process64";
unsigned message_count = 0;
int one_per_line = 0;
uintptr_t print_progname = 0;
void set_program_name(const char* name) {
    if (!name) return;
    const char* slash = std::strrchr(name, '/');
    progname = slash ? slash + 1 : name;
}

// Keep writable ELF objects separate from the host libc's own variables.
// Conversion and abbreviation data both come from the process timezone.
struct Zone {
    std::mutex mutex;
    std::string tz;
    bool explicit_tz = false;
    long west = 0;
    int dst = 0;
    std::string storage[2];
    char* labels[2]{};

    void refresh(bool force) {
        std::lock_guard lock(mutex);
        const char* value = std::getenv("TZ");
        if (!force && explicit_tz == (value != nullptr) && (!value || tz == value)) return;
        const int saved = errno;
        ::tzset();
        explicit_tz = value != nullptr;
        tz = value ? value : "";
        west = ::timezone;
        dst = ::daylight != 0;
        for (int i = 0; i < 2; ++i) {
            // Android tzcode uses a three-space placeholder for a missing DST name.
            const char* abbreviation = (i == 1 && !dst) ? "   " : ::tzname[i];
            storage[i] = abbreviation ? abbreviation : "";
            labels[i] = storage[i].data();
        }
        errno = saved;
    }
};
Zone zone;
void native_report(
    int status, int code, const char* file, unsigned line, const char* fmt, va_list args) {
    const bool emitted = report(
        code, file, line,
        [](uintptr_t pc) {
            reinterpret_cast<void (*)()>(pc)();
            return true;
        },
        [&] {
            if (fmt) std::vfprintf(stderr, fmt, args);
        });
    if (status && emitted) std::exit(status);
}
}  // namespace

const char* program_name() {
    return progname ? progname : "";
}

namespace {
struct ErrorEntry {
    const char* name;
    const char* text;
};
constexpr ErrorEntry errors[] = {
#include "guest/abi/bionic_error_table.inc"
};
const char* error_name(int code) {
    return unsigned(code) < std::size(errors) ? errors[code].name : nullptr;
}
int copy_error(int code, char* buf, size_t len) {
    if (!buf || !len) return ERANGE;
    const char* msg = error_text(code);
    const size_t size = std::strlen(msg);
    const size_t copied = std::min(size, len - 1);
    std::memcpy(buf, msg, copied);
    buf[copied] = 0;
    return copied == size ? 0 : ERANGE;
}
}  // namespace
const char* error_text(int code) {
    if (unsigned(code) < std::size(errors) && errors[code].text) return errors[code].text;
    thread_local char text[64];
    std::snprintf(text, sizeof(text), "Unknown error %d", code);
    return text;
}

bool begin(const char* file, unsigned line, uintptr_t& hook) {
    if (file && one_per_line) {
        static std::string previous;
        static unsigned previous_line;
        static bool have_previous;
        if (have_previous && previous_line == line && previous == file) return false;
        previous = file;
        previous_line = line;
        have_previous = true;
    }
    ++message_count;
    hook = print_progname;
    return true;
}
void native_error(int status, int code, const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    native_report(status, code, nullptr, 0, fmt, ap);
    va_end(ap);
}
void native_error_at_line(
    int status, int code, const char* file, unsigned line, const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    native_report(status, code, file, line, fmt, ap);
    va_end(ap);
}

int set_host_error(int error) {
    int code = files::linux_error(error);
#ifdef __APPLE__
    a64::guest_errno = code;
#else
    errno = code;
#endif
    return code;
}

void install(const Register& add, const Register& data) {
    install_terminal(add);
    install_timezones(add);
    auto reg = [&](const char* name, auto fn) {
        add(name, reinterpret_cast<void*>(fn));
    };
    // Android has no message catalogs. catgets returns the caller's fallback.
    reg("catopen", +[](const char*, int) { return UINTPTR_MAX; });
    reg("catgets", +[](uintptr_t, int, int, const char* fallback) { return fallback; });
    reg("catclose", +[](uintptr_t) { set_host_error(EBADF); return -1; });
    data("sys_signame", const_cast<const char**>(names));
    data("sys_siglist", const_cast<const char**>(descriptions));
    reg("__libc_current_sigrtmin", +[] { return kRtMin; });
    reg("__libc_current_sigrtmax", +[] { return kRtMax; });
    reg("strsignal", &describe);
    reg("psignal", &print_signal);
    reg(
        "psiginfo", +[](const int* info, const char* prefix) {
            if (info) print_signal(*info, prefix);
        });
    reg("strerror", &error_text);
    reg("strerror_l", +[](int code, void*) { return error_text(code); });
    reg("strerrorname_np", &error_name);
    reg("strerror_r", &copy_error);
    reg(
        "__gnu_strerror_r", +[](int code, char* buf, size_t len) {
            copy_error(code, buf, len);
            return buf;
        });
    data("__progname", &progname);
    reg("getprogname", &program_name);
    reg("setprogname", &set_program_name);
    data("error_message_count", &message_count);
    data("error_one_per_line", &one_per_line);
    data("error_print_progname", &print_progname);

    zone.refresh(true);
    data("tzname", zone.labels);
    data("timezone", &zone.west);
    data("daylight", &zone.dst);
    reg("tzset", +[] { zone.refresh(true); });
    reg(
        "localtime", +[](const time_t* t) {
            zone.refresh(false);
            return ::localtime(t);
        });
    reg(
        "localtime_r", +[](const time_t* t, tm* result) {
            zone.refresh(false);
            return ::localtime_r(t, result);
        });
    reg(
        "mktime", +[](tm* t) {
            zone.refresh(false);
            return ::mktime(t);
        });
    reg(
        "ctime", +[](const time_t* t) {
            zone.refresh(false);
            return ::ctime(t);
        });
    reg(
        "ctime_r", +[](const time_t* t, char* out) {
            zone.refresh(false);
            return ::ctime_r(t, out);
        });
}
}  // namespace artlet::guest::diagnostics
