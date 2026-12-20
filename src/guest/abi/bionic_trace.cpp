#include "guest/abi/bionic_trace.hpp"

#include "guest/libdl.hpp"
#include "platform/resource_limits.hpp"

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <pthread.h>
#include <string>

namespace artlet::guest::trace {
namespace {
struct Frame {
    uintptr_t parent;
    uintptr_t link;
};

std::string line(void* address, Lookup lookup) {
    auto pc = reinterpret_cast<uintptr_t>(address);
    auto owner = dl::retain(pc);
    Dl_info info{};
    char suffix[96];
    std::string result;
    if (lookup(address, &info)) {
        if (info.dli_fname) result = info.dli_fname;
        result += '(';
        if (info.dli_sname) result += info.dli_sname;
        auto base = info.dli_saddr ? info.dli_saddr : info.dli_fbase;
        std::snprintf(suffix, sizeof(suffix), "+0x%zx) ", size_t(pc - uintptr_t(base)));
        result += suffix;
    }
    std::snprintf(suffix, sizeof(suffix), "[%p]", address);
    return result + suffix;
}
}  // namespace

int capture(void** buffer, int count, Stack stack, Lookup lookup) {
    if (!buffer || count <= 0) return 0;
    int n = 0;
    while (n < count) {
        // Bionic reports the call site rather than the return address.
        if (stack.lr < stack.call_bytes) break;
        auto* pc = reinterpret_cast<void*>(stack.lr - stack.call_bytes);
        Dl_info info{};
        if (!lookup(pc, &info)) break;
        buffer[n++] = pc;
        if (n == count || stack.fp < stack.sp || stack.fp > stack.top ||
            stack.top - stack.fp < sizeof(Frame) || stack.fp % alignof(Frame))
            break;
        Frame frame;
        std::memcpy(&frame, reinterpret_cast<const void*>(stack.fp), sizeof(frame));
        stack.sp = stack.fp + sizeof(frame);
        stack.fp = frame.parent;
        stack.lr = frame.link;
    }
    return n;
}

#ifdef __linux__
// The entry wrapper supplies its own frame so the saved RBP and IP
// describe the immediate Guest caller.
int native_capture(void** buffer, int count, Lookup lookup, const void* current) {
    if (!buffer || count <= 0) return 0;
    pthread_attr_t attr;
    if (pthread_getattr_np(pthread_self(), &attr)) return 0;
    void* base = nullptr;
    size_t size = 0;
    int rc = pthread_attr_getstack(&attr, &base, &size);
    pthread_attr_destroy(&attr);
    if (rc) return 0;
    Frame frame;
    std::memcpy(&frame, current, sizeof(frame));
    return capture(
        buffer, count,
        {uintptr_t(current) + sizeof(frame), uintptr_t(base) + size, frame.parent, frame.link, 1},
        lookup);
}
#endif

char** symbols(void* const* buffer, int count, Lookup lookup) {
    if (!buffer || count <= 0) return nullptr;
    std::string names;
    for (int i = 0; i < count; ++i) {
        names += line(buffer[i], lookup);
        names += '\0';
    }
    size_t table = size_t(count) * sizeof(char*);
    if (names.size() > SIZE_MAX - table) return nullptr;
    auto** result = static_cast<char**>(std::malloc(table + names.size()));
    if (!result) return nullptr;
    auto* p = reinterpret_cast<char*>(result + count);
    std::memcpy(p, names.data(), names.size());
    for (int i = 0; i < count; ++i) {
        result[i] = p;
        p += std::strlen(p) + 1;
    }
    return result;
}

void print(void* const* buffer, int count, int fd, Lookup lookup) {
    if (!buffer || fd < 0) return;
    for (int i = 0; i < count; ++i) {
        auto text = line(buffer[i], lookup);
        text += '\n';
        for (size_t offset = 0; offset < text.size();) {
            auto rc = resource_limits::write(fd, text.data() + offset, text.size() - offset);
            if (rc < 0 && errno == EINTR) continue;
            if (rc <= 0) return;
            offset += size_t(rc);
        }
    }
}
// Only invoked from a synchronous guest abort / assertion, not a signal handler.
void report(void* const* buffer, int count, Lookup lookup) {
    for (int i = 0; i < count; ++i) {
        auto text = line(buffer[i], lookup);
        std::fprintf(stderr, "[Artlet][Guest] #%02d %s\n", i, text.c_str());
    }
}
}  // namespace artlet::guest::trace
