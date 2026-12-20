// SPDX-License-Identifier: Apache-2.0
// Native Darwin declaration adapter for AOSP's <byteswap.h> uses. Not a
// replacement system libc and not a guest-address or guest-ABI interface.
#pragma once
#ifndef __APPLE__
#error "This byte-swap header is only for the native Apple build"
#endif
#include <stdint.h>
static inline uint16_t bswap_16(uint16_t x) { return __builtin_bswap16(x); }
static inline uint32_t bswap_32(uint32_t x) { return __builtin_bswap32(x); }
static inline uint64_t bswap_64(uint64_t x) { return __builtin_bswap64(x); }
