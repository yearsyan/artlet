#pragma once

#include <cerrno>
#include <cstddef>
#include <cstdint>

namespace artlet::guest::charset {
uintptr_t open(const char* to, const char* from);
int close(uintptr_t handle);
size_t convert(uintptr_t handle, char** in, size_t* left, char** out, size_t* space, int& error);

template <auto SetError, class Add>
void install(Add add) {
    auto reg = [&](const char* key, auto fn) {
        add(key, reinterpret_cast<void*>(fn));
    };
    reg(
        "iconv_open", +[](const char* to, const char* from) {
            auto handle = open(to, from);
            if (handle == UINTPTR_MAX) SetError(EINVAL);
            return handle;
        });
    reg(
        "iconv_close", +[](uintptr_t handle) {
            if (close(handle)) {
                SetError(EBADF);
                return -1;
            }
            return 0;
        });
    reg(
        "iconv", +[](uintptr_t handle, char** in, size_t* left, char** out, size_t* space) {
            int error = 0;
            size_t count = convert(handle, in, left, out, space, error);
            if (error) SetError(error);
            return count;
        });
}
}  // namespace artlet::guest::charset
