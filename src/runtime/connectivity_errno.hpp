// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <cerrno>

namespace artlet::connectivity {

// TrafficStats and DnsResolver consume Android OsConstants, including negative
// return codes. Convert only at the Java boundary, after host syscalls finish.
inline int android_errno(int error) {
#if defined(__APPLE__)
    switch (error) {
        case EAGAIN: return 11;
        case ENOSYS: return 38;
        case ENOTSOCK: return 88;
        case EMSGSIZE: return 90;
        case ENOPROTOOPT: return 92;
        case EPROTONOSUPPORT: return 93;
        case ENOTSUP: return 95;
        case EAFNOSUPPORT: return 97;
        case EADDRINUSE: return 98;
        case EADDRNOTAVAIL: return 99;
        case ENETDOWN: return 100;
        case ENETUNREACH: return 101;
        case ECONNRESET: return 104;
        case ENOBUFS: return 105;
        case ETIMEDOUT: return 110;
        case ECONNREFUSED: return 111;
        case EHOSTUNREACH: return 113;
        case ECANCELED: return 125;
    }
#endif
    return error;
}

}  // namespace artlet::connectivity
