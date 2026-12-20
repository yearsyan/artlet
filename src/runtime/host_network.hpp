#pragma once
#include <cstddef>
#include <cstdint>
#include <jni.h>

// Shared by NetworkUtils, TrafficStats and libandroid. Errors are negative
// Android errno values, translated to the caller's convention at the boundary.
namespace artlet::connectivity {
void initialize(JNIEnv* env);
int check(uint64_t handle, bool lookup = false);
int bind(uint64_t handle, bool dns);
uint64_t bound(bool dns);
int socket_network(uint64_t handle, int fd);
int tag_socket(int fd, uint32_t tag, uint32_t uid, bool remove);
int query(uint64_t handle, const char* name, int cls, int type, uint32_t flags);
int send_query(uint64_t handle, const uint8_t* message, size_t size, uint32_t flags);
int result(int fd, int* rcode, uint8_t* buffer, size_t capacity);
void cancel(int fd);
}  // namespace artlet::connectivity
