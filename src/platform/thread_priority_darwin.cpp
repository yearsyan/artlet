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
    uint64_t id = 0;
    if (tid < 0 || pthread_threadid_np(nullptr, &id) != 0 || id > INT32_MAX) return ESRCH;
    if (tid == 0) tid = static_cast<int>(id);
    self = tid == static_cast<int>(id);
    if (self || live_thread(tid)) return 0;

    // Distinguish a process outside the guest from a missing or exited thread.
    proc_bsdshortinfo info{};
    errno = 0;
    if (proc_pidinfo(tid, PROC_PIDT_SHORTBSDINFO, 0, &info, sizeof(info)) > 0
            || errno == EPERM || errno == EACCES) return EPERM;
    return ESRCH;
}

void update_self_qos(int nice) {
    // QoS has fewer levels than Android nice and may be locked by a host
    // scheduling policy. Keep the exact guest value even when a hint is refused.
    struct Original {
        qos_class_t qos = QOS_CLASS_UNSPECIFIED;
        int relative = 0;
        bool changed = false;
    };
    thread_local Original original;
    if (nice == 0) {
        if (original.changed && pthread_set_qos_class_self_np(original.qos, original.relative) == 0)
            original.changed = false;
        return;
    }
    if (!original.changed &&
            (pthread_get_qos_class_np(pthread_self(), &original.qos, &original.relative) != 0
             || original.qos == QOS_CLASS_UNSPECIFIED)) return;
    const auto qos = nice < -4 ? QOS_CLASS_USER_INTERACTIVE :
                     nice < 0 ? QOS_CLASS_USER_INITIATED :
                     nice >= 10 ? QOS_CLASS_BACKGROUND : QOS_CLASS_UTILITY;
    if (pthread_set_qos_class_self_np(qos, 0) == 0) original.changed = true;
}

}  // namespace artlet::threads::detail
