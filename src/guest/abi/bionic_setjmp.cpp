#include "guest/abi/bionic_setjmp.hpp"

extern "C" {
int artlet_bionic_setjmp(void* env);
int artlet_bionic__setjmp(void* env);
int artlet_bionic_sigsetjmp(void* env, int savesigs);
[[noreturn]] void artlet_bionic_longjmp(void* env, int val);
[[noreturn]] void artlet_bionic__longjmp(void* env, int val);
[[noreturn]] void artlet_bionic_siglongjmp(void* env, int val);
}

namespace artlet::guest {

void register_bionic_setjmp_symbols(const std::function<void(const char*, void*)>& add) {
    auto reg = [&](const char* name, auto ptr) {
        add(name, reinterpret_cast<void*>(ptr));
    };
    reg("setjmp", &artlet_bionic_setjmp);
    reg("_setjmp", &artlet_bionic__setjmp);
    reg("sigsetjmp", &artlet_bionic_sigsetjmp);
    reg("longjmp", &artlet_bionic_longjmp);
    reg("_longjmp", &artlet_bionic__longjmp);
    reg("siglongjmp", &artlet_bionic_siglongjmp);
}

}  // namespace artlet::guest
