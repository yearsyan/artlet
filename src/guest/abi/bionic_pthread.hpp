#pragma once

#include <functional>

namespace artlet::guest {

// Registers all Bionic-compatible pthread_* symbols into GuestAbi's export map.
void register_bionic_pthread_symbols(const std::function<void(const char*, void*)>& add);

}  // namespace artlet::guest
