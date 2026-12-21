#include "platform/thread_scheduling.hpp"

#include <libproc.h>
#include <pthread.h>
#include <pthread/qos.h>
#include <unistd.h>

#include <cerrno>
#include <cstdint>

namespace artlet::threads::detail {

bool live_thread(int tid) {
    proc_threadinfo info{};
    return proc_pidinfo(getpid(), PROC_PIDTHREADID64INFO, tid, &info, sizeof(info)) == sizeof(info)
            && info.pth_run_state != TH_STATE_HALTED;
}

int resolve(int& tid, bool& self) {
    if (tid < 0) return ESRCH;
    thread_local int cached_self_tid = -1;
    if (cached_self_tid < 0) {
        uint64_t id = 0;
        if (pthread_threadid_np(nullptr, &id) != 0 || id > INT32_MAX) return ESRCH;
        cached_self_tid = static_cast<int>(id);
    }
    if (tid == 0) {
        tid = cached_self_tid;
        self = true;
        return 0;
    }
    if (tid == cached_self_tid) {
        self = true;
        return 0;
    }
    self = false;
    if (live_thread(tid)) return 0;

    // Distinguish a process outside the guest from a missing or exited thread.
    proc_bsdshortinfo info{};
    errno = 0;
    if (proc_pidinfo(tid, PROC_PIDT_SHORTBSDINFO, 0, &info, sizeof(info)) > 0
            || errno == EPERM || errno == EACCES) return EPERM;
    return ESRCH;
}

void update_self_qos(int nice) {
    // QoS has fewer levels than Android nice and may be locked by a host
    // scheduling policy. Keep the exact guest value even when a hint is refused,
    // and deduplicate identical successful QoS transitions to avoid kernel traps.
    struct ThreadQosState {
        qos_class_t original_class = QOS_CLASS_UNSPECIFIED;
        int original_relative = 0;
        qos_class_t applied_class = QOS_CLASS_UNSPECIFIED;
        int applied_relative = 0;
        bool original_valid = false;
        bool changed = false;
        bool applied_valid = false;
    };
    thread_local ThreadQosState st;
    if (nice == 0) {
        if (!st.changed) return;
        if (pthread_set_qos_class_self_np(st.original_class, st.original_relative) == 0) {
            st.changed = false;
            st.applied_valid = false;
            st.original_valid = false;
        }
        return;
    }
    if (!st.original_valid) {
        if (pthread_get_qos_class_np(pthread_self(), &st.original_class, &st.original_relative) != 0
                || st.original_class == QOS_CLASS_UNSPECIFIED) {
            return;
        }
        st.original_valid = true;
    }
    const auto qos = nice < -4 ? QOS_CLASS_USER_INTERACTIVE :
                     nice < 0 ? QOS_CLASS_USER_INITIATED :
                     nice >= 10 ? QOS_CLASS_BACKGROUND : QOS_CLASS_UTILITY;
    if (st.applied_valid && st.applied_class == qos && st.applied_relative == 0) {
        return;
    }
    if (pthread_set_qos_class_self_np(qos, 0) == 0) {
        st.changed = true;
        st.applied_class = qos;
        st.applied_relative = 0;
        st.applied_valid = true;
    }
}

}  // namespace artlet::threads::detail
