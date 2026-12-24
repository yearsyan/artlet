#pragma once

#include <pthread.h>
#include <memory>

namespace artlet::guest {

// ----------------------------------------------------------------------------
// Address-keyed pthread_mutex_t registry (shared_ptr prevents lock/destroy UAF)
// ----------------------------------------------------------------------------

struct HostMutex {
    pthread_mutex_t native{};
    bool initialized = false;
    bool error_check = false;

    ~HostMutex() {
        if (initialized) {
            ::pthread_mutex_destroy(&native);
        }
    }
};

std::shared_ptr<HostMutex> get_or_create_host_mutex(void* guest_mutex);

extern "C" int bionic_pthread_mutexattr_init(long* attr);
extern "C" int bionic_pthread_mutexattr_destroy(long* attr);
extern "C" int bionic_pthread_mutexattr_settype(long* attr, int type);
extern "C" int bionic_pthread_mutexattr_gettype(const long* attr, int* type);
extern "C" int bionic_pthread_mutexattr_setpshared(long* attr, int pshared);
extern "C" int bionic_pthread_mutexattr_getpshared(const long* attr, int* pshared);
extern "C" int bionic_pthread_mutex_init(void* guest_mutex, const long* attr);
extern "C" int bionic_pthread_mutex_destroy(void* guest_mutex);
extern "C" int bionic_pthread_mutex_lock(void* guest_mutex);
extern "C" int bionic_pthread_mutex_trylock(void* guest_mutex);
extern "C" int bionic_pthread_mutex_unlock(void* guest_mutex);

}  // namespace artlet::guest
