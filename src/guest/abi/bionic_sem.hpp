#pragma once

#include <functional>

namespace artlet::guest {

// Guest sem_t occupies 16 bytes even when the host has a different layout.
// Named mappings and caller-owned semaphores share the same wait/post core.
void register_bionic_sem_symbols(const std::function<void(const char*, void*)>& add);

}  // namespace artlet::guest
