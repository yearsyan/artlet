#pragma once

#include <functional>

namespace artlet::guest {

// Registers Bionic 88-byte x86_64 jmp_buf / sigjmp_buf APIs (setjmp, longjmp,
// _setjmp, _longjmp, sigsetjmp, siglongjmp).
// Bionic jmp_buf is 88 bytes (11 qwords) vs glibc's 200 bytes; calling glibc setjmp
// directly would corrupt 112 bytes past guest jmp_buf (e.g. libjpeg/libpng/Dart/Skia).
void register_bionic_setjmp_symbols(const std::function<void(const char*, void*)>& add);

}  // namespace artlet::guest
