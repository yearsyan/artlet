#pragma once

#include <cstdint>
#include <stdexcept>
#include <string>

struct ArtletBaseError : public std::runtime_error {
    int code;
    ArtletBaseError(const std::string& msg, int c) : std::runtime_error(msg), code(c) {}
    virtual int kind() const { return 1; }
};

struct ArtletDerivedError : public ArtletBaseError {
    int detail;
    ArtletDerivedError(const std::string& msg, int c, int d) : ArtletBaseError(msg, c), detail(d) {}
    int kind() const override { return 2; }
};

extern "C" {
__attribute__((visibility("default"))) void base_throw_derived(int code, int detail);
__attribute__((visibility("default"))) int base_tls_inc(int delta);
__attribute__((visibility("default"))) int base_get_ctor_order();
}
