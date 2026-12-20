#pragma once

#include <functional>
#include <string>

namespace artlet::guest {

// Configures Runtime Pack lib64 directory used to lazily bind ART's libsigchain.so.
void configure_bionic_signal_chain(const std::string& runtime_pack_lib64);

// Registers all Bionic-compatible signal / sigaction / sigprocmask / sigset symbols.
void register_bionic_signal_symbols(const std::function<void(const char*, void*)>& add);

}  // namespace artlet::guest
