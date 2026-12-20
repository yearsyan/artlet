#include "runtime/os_jni.hpp"

#include "guest/abi/guest_process.hpp"
#include "platform/process_metrics.hpp"
#include "platform/thread_scheduling.hpp"
#include "platform/virtual_files.hpp"

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <ctime>
#include <string_view>
#include <thread>
#include <unistd.h>
#include <vector>

#if defined(__APPLE__)
#include <malloc/malloc.h>
#else
#include <malloc.h>
#include <sched.h>
#endif

namespace artlet::runtime::art {
namespace {

struct Heap {
    jlong allocated, free;
};

Heap heap() {
#ifdef __APPLE__
    malloc_statistics_t s{};
    malloc_zone_statistics(nullptr, &s);
    return {jlong(s.size_in_use), jlong(s.size_allocated - s.size_in_use)};
#else
#if __GLIBC_PREREQ(2, 33)
    auto s = mallinfo2();
#else
    auto s = mallinfo();
#endif
    return {jlong(s.uordblks) + jlong(s.hblkhd), jlong(s.fordblks)};
#endif
}

jlong heap_size(JNIEnv*, jclass) {
    auto h = heap();
    return h.allocated + h.free;
}
jlong heap_allocated(JNIEnv*, jclass) {
    return heap().allocated;
}
jlong heap_free(JNIEnv*, jclass) {
    return heap().free;
}

void copy_longs(JNIEnv* env, jlongArray out, std::initializer_list<jlong> values) {
    if (out)
        env->SetLongArrayRegion(out, 0, std::min<jsize>(values.size(), env->GetArrayLength(out)),
                                values.begin());
}

jlong debug_pss(JNIEnv* env, jclass, jint pid, jlongArray detail, jlongArray graphics) {
    if (pid != getpid()) return 0;
    auto r = metrics::resident(true);
    copy_longs(env, detail, {r.private_clean + r.private_dirty, r.swap_pss, r.rss});
    copy_longs(env, graphics, {0, 0, 0, 0});
    return r.pss + r.swap_pss;
}

jlong self_pss(JNIEnv* env, jclass cls) {
    return debug_pss(env, cls, getpid(), nullptr, nullptr);
}
jlong debug_rss(JNIEnv* env, jclass, jint pid, jlongArray graphics) {
    if (pid != getpid()) return 0;
    copy_longs(env, graphics, {0, 0, 0, 0});
    return metrics::resident().rss;
}
jlong self_rss(JNIEnv*, jclass) {
    return metrics::resident().rss;
}

jboolean memory_info(JNIEnv* env, jclass, jint pid, jobject out) {
    if (!out) {
        env->ThrowNew(env->FindClass("java/lang/NullPointerException"), "memoryInfo");
        return false;
    }
    if (pid != getpid()) return false;
    auto r = metrics::resident(true);
    // Populate an empty snapshot, then use MemoryInfo.set to clear stale subcategories
    // when the caller reuses its output. Rollups do not distinguish ART from malloc.
    auto type = env->FindClass("android/os/Debug$MemoryInfo");
    if (!type) return false;
    auto init = env->GetMethodID(type, "<init>", "()V");
    if (!init) return false;
    auto snapshot = env->NewObject(type, init);
    if (!snapshot) return false;
    auto put = [&](const char* name, int64_t value) {
        if (env->ExceptionCheck()) return;
        auto field = env->GetFieldID(type, name, "I");
        if (field) env->SetIntField(snapshot, field, std::min<int64_t>(value, INT32_MAX));
    };
    put("otherPss", r.pss);
    put("otherRss", r.rss);
    put("otherPrivateDirty", r.private_dirty);
    put("otherPrivateClean", r.private_clean);
    put("otherSharedDirty", r.shared_dirty);
    put("otherSharedClean", r.shared_clean);
    put("otherSwappedOut", r.swap);
    put("otherSwappedOutPss", r.swap_pss);
    if (env->ExceptionCheck()) return false;
    auto flag = env->GetFieldID(type, "hasSwappedOutPss", "Z");
    if (!flag) return false;
    env->SetBooleanField(snapshot, flag, r.has_swap_pss);
    auto set = env->GetMethodID(type, "set", "(Landroid/os/Debug$MemoryInfo;)V");
    if (set) env->CallNonvirtualVoidMethod(out, type, set, snapshot);
    return !env->ExceptionCheck();
}

void self_info(JNIEnv* env, jclass cls, jobject out) {
    memory_info(env, cls, getpid(), out);
}

void mem_info(JNIEnv* env, jclass, jlongArray out) {
    if (!out) {
        env->ThrowNew(env->FindClass("java/lang/NullPointerException"), "memInfo");
        return;
    }
    auto kb = metrics::memory().kb;
    jlong values[std::tuple_size_v<decltype(kb)>];
    std::copy(kb.begin(), kb.end(), values);
    env->SetLongArrayRegion(out, 0, std::min<jsize>(env->GetArrayLength(out), kb.size()), values);
}

jlong total_memory(JNIEnv*, jclass) {
    return metrics::memory().kb[0] * 1024;
}
jlong free_memory(JNIEnv*, jclass) {
    return metrics::memory().kb[1] * 1024;
}
jlong available_memory(JNIEnv*, jclass) {
    return metrics::memory().kb[19] * 1024;
}

jlong cpu_time(JNIEnv*, jclass) {
    timespec ts{};
    if (clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &ts)) return -1;
    return ts.tv_sec * 1000LL + ts.tv_nsec / 1000000;
}

jlong process_pss(JNIEnv*, jclass, jint pid) {
    if (pid != getpid()) return -1;
    auto pss = metrics::resident(true).pss;
    return pss ? pss * 1024 : -1;
}

jlongArray process_rss(JNIEnv* env, jclass, jint pid) {
    auto out = env->NewLongArray(5);
    if (out && pid == getpid()) {
        auto r = metrics::resident();
        copy_longs(env, out, {r.rss, r.file, r.anon, r.swap, r.shmem});
    }
    return out;
}

int number(std::string_view s) {
    int n = -1;
    auto [end, ec] = std::from_chars(s.data(), s.data() + s.size(), n);
    return ec == std::errc{} && end == s.data() + s.size() && n >= 0 ? n : -1;
}

std::string string(JNIEnv* env, jstring value) {
    auto chars = env->GetStringUTFChars(value, nullptr);
    if (!chars) return {};
    std::string s(chars);
    env->ReleaseStringUTFChars(value, chars);
    return s;
}

template<bool Group>
jint account(JNIEnv* env, jclass, jstring arg) {
    if (!arg) {
        env->ThrowNew(env->FindClass("java/lang/NullPointerException"), "name");
        return -1;
    }
    auto name = string(env, arg);
    if (name.empty()) return -1;
    if (int n = number(name); n >= 0) return n;
    return guest::process::account_id(name, Group);
}

jintArray commands(JNIEnv* env, jclass, jobjectArray args) {
    vfs::Node node;
    if (!args || vfs::lookup("/proc/self/cmdline", node, true, vfs::Source::Java, "readProc"))
        return nullptr;
    for (jsize i = 0; i < env->GetArrayLength(args); ++i) {
        auto item = static_cast<jstring>(env->GetObjectArrayElement(args, i));
        if (!item) continue;
        bool match = string(env, item) == node.data.c_str();
        env->DeleteLocalRef(item);
        if (env->ExceptionCheck()) return nullptr;
        if (match) {
            auto result = env->NewIntArray(1);
            jint pid = getpid();
            if (result) env->SetIntArrayRegion(result, 0, 1, &pid);
            return result;
        }
    }
    return nullptr;
}

bool own_thread(jint tid) {
    if (tid == 0 || tid == getpid()) return true;
    if (tid < 0) return false;
    vfs::Node node;
    return !vfs::lookup("/proc/self/task/" + std::to_string(tid), node, false, vfs::Source::Java,
                        "stat");
}

bool check_thread(JNIEnv* env, jint tid) {
    if (own_thread(tid)) return true;
    env->ThrowNew(env->FindClass("java/lang/IllegalArgumentException"), "Unknown guest thread");
    return false;
}

jlongArray affinity(JNIEnv* env, jclass, jint tid) {
    if (!check_thread(env, tid)) return nullptr;
    threads::CpuMask mask;
    if (threads::get_affinity(tid, mask)) {
        env->ThrowNew(env->FindClass("java/lang/IllegalArgumentException"), "No affinity");
        return nullptr;
    }
    std::vector<jlong> values(mask.begin(), mask.end());
    auto out = env->NewLongArray(values.size());
    if (out) env->SetLongArrayRegion(out, 0, values.size(), values.data());
    return out;
}

jint scheduler(JNIEnv* env, jclass, jint tid) {
    if (!check_thread(env, tid)) return -1;
    int policy = 0;
    return threads::scheduler(tid, policy) ? -1 : policy;
}

void set_scheduler(JNIEnv* env, jclass, jint tid, jint policy, jint priority) {
    const int error = threads::set_scheduler(tid, policy, priority);
    if (!error) return;
    if (error == ESRCH || error == EINVAL)
        env->ThrowNew(env->FindClass("java/lang/IllegalArgumentException"), "Invalid thread or scheduler parameter");
    else
        env->ThrowNew(env->FindClass("java/lang/SecurityException"), "Scheduler policy not permitted");
}

jint group(JNIEnv* env, jclass, jint tid) {
    return check_thread(env, tid) ? 1 : -1;  // foreground
}

jintArray exclusive(JNIEnv* env, jclass) {
    return env->NewIntArray(0);
}

void check_signal(JNIEnv* env, jclass, jint pid, jint tid, jint signal) {
    if (pid <= 0 || tid <= 0 || signal < 0 || signal > 64)
        env->ThrowNew(env->FindClass("java/lang/IllegalArgumentException"),
                      "Invalid signal target");
    else if (pid != getpid() || !own_thread(tid))
        env->ThrowNew(env->FindClass("java/util/NoSuchElementException"), "No such guest task");
    else if (signal != 0)
        env->ThrowNew(env->FindClass("java/lang/SecurityException"), "Restricted guest signal");
}

void check_pid(JNIEnv* env, jclass cls, jint pid, jint signal) {
    check_signal(env, cls, pid, pid, signal);
}

jint pidfd(JNIEnv* env, jclass, jint, jint) {
    throw_os_error(env, "pidfd_open", 38);  // guest ENOSYS
    return -1;
}

jint identity(JNIEnv* env, jclass, jint id) {
    if (id < 0) env->ThrowNew(env->FindClass("java/lang/IllegalArgumentException"), "negative id");
    return EPERM;
}

// Privileged Android kernel operations cannot target desktop processes.
template <class... Args>
void denied(JNIEnv* env, jclass, Args...) {
    env->ThrowNew(env->FindClass("java/lang/SecurityException"),
                  "No guest cgroup or scheduler control");
}

template <class... Args>
jint no_group(JNIEnv*, jclass, Args...) {
    return -EPERM;
}
template <class... Args>
jboolean unavailable(JNIEnv*, jclass, Args...) {
    return JNI_FALSE;
}

jlong no_counter(JNIEnv*, jclass) {
    return -1;
}
jint no_binder(JNIEnv*, jclass) {
    return 0;
}
void dump(JNIEnv* env, jclass, jobject) {
    env->ThrowNew(env->FindClass("java/lang/UnsupportedOperationException"),
                  "No guest heap dumper");
}
jstring unreachable(JNIEnv* env, jclass, jint, jboolean) {
    return env->NewStringUTF("Unreachable memory detection unavailable");
}

}  // namespace

bool register_debug_process(JNIEnv* env) {
#define OS_METHOD(name, sig, ...)                                                                  \
    { const_cast<char*>(name), const_cast<char*>(sig), reinterpret_cast<void*>(&__VA_ARGS__) }
    const JNINativeMethod debug[] = {
        OS_METHOD("getNativeHeapSize", "()J", heap_size),
        OS_METHOD("getNativeHeapAllocatedSize", "()J", heap_allocated),
        OS_METHOD("getNativeHeapFreeSize", "()J", heap_free),
        OS_METHOD("getMemoryInfo", "(Landroid/os/Debug$MemoryInfo;)V", self_info),
        OS_METHOD("getMemoryInfo", "(ILandroid/os/Debug$MemoryInfo;)Z", memory_info),
        OS_METHOD("getPss", "()J", self_pss),
        OS_METHOD("getPss", "(I[J[J)J", debug_pss),
        OS_METHOD("getRss", "()J", self_rss),
        OS_METHOD("getRss", "(I[J)J", debug_rss),
        OS_METHOD("getMemInfo", "([J)V", mem_info),
        OS_METHOD("dumpNativeHeap", "(Ljava/io/FileDescriptor;)V", dump),
        OS_METHOD("dumpNativeMallocInfo", "(Ljava/io/FileDescriptor;)V", dump),
        OS_METHOD("getBinderSentTransactions", "()I", no_binder),
        OS_METHOD("getBinderReceivedTransactions", "()I", no_binder),
        OS_METHOD("getBinderLocalObjectCount", "()I", no_binder),
        OS_METHOD("getBinderProxyObjectCount", "()I", no_binder),
        OS_METHOD("getBinderDeathObjectCount", "()I", no_binder),
        OS_METHOD("dumpJavaBacktraceToFileTimeout", "(ILjava/lang/String;I)Z",
                  unavailable<jint, jstring, jint>),
        OS_METHOD("dumpNativeBacktraceToFileTimeout", "(ILjava/lang/String;I)Z",
                  unavailable<jint, jstring, jint>),
        OS_METHOD("getUnreachableMemory", "(IZ)Ljava/lang/String;", unreachable),
        OS_METHOD("getZramFreeKb", "()J", no_counter),
        OS_METHOD("getDmabufTotalExportedKb", "()J", no_counter),
        OS_METHOD("getGpuPrivateMemoryKb", "()J", no_counter),
        OS_METHOD("getDmabufHeapTotalExportedKb", "()J", no_counter),
        OS_METHOD("getDmabufUserspaceKb", "()J", no_counter),
        OS_METHOD("getDmabufMappedSizeKb", "()J", no_counter),
        OS_METHOD("getDmabufHeapPoolsSizeKb", "()J", no_counter),
        OS_METHOD("getGpuTotalUsageKb", "()J", no_counter),
        OS_METHOD("isVmapStack", "()Z", unavailable<>),
        OS_METHOD("logAllocatorStats", "()Z", unavailable<>),
        OS_METHOD("getKernelCmaUsageKb", "()J", no_counter),
    };
    const JNINativeMethod process[] = {
        OS_METHOD("getUidForName", "(Ljava/lang/String;)I", account<false>),
        OS_METHOD("getGidForName", "(Ljava/lang/String;)I", account<true>),
        OS_METHOD("getThreadScheduler", "(I)I", scheduler),
        OS_METHOD("setThreadScheduler", "(III)V", set_scheduler),
        OS_METHOD("setThreadGroup", "(II)V", denied<jint, jint>),
        OS_METHOD("setThreadGroupAndCpuset", "(II)V", denied<jint, jint>),
        OS_METHOD("nativeSetProcessGroup", "(II)V", denied<jint, jint>),
        OS_METHOD("nativeSetProcessGroup", "(III)V", denied<jint, jint, jint>),
        OS_METHOD("getProcessGroup", "(I)I", group),
        OS_METHOD("createProcessGroup", "(II)I", no_group<jint, jint>),
        OS_METHOD("createProcessGroup", "(III)I", no_group<jint, jint, jint>),
        OS_METHOD("getExclusiveCores", "()[I", exclusive),
        OS_METHOD("getSchedAffinity", "(I)[J", affinity),
        OS_METHOD("setUid", "(I)I", identity),
        OS_METHOD("setGid", "(I)I", identity),
        OS_METHOD("sendSignalThrows", "(II)V", check_pid),
        OS_METHOD("sendTgSignalThrows", "(III)V", check_signal),
        OS_METHOD("setProcessFrozen", "(IIZ)V", denied<jint, jint, jboolean>),
        OS_METHOD("isProcessFrozen", "(II)Z", unavailable<jint, jint>),
        OS_METHOD("getFreeMemory", "()J", available_memory),
        OS_METHOD("getMemAvailable", "()J", available_memory),
        OS_METHOD("getMemFree", "()J", free_memory),
        OS_METHOD("getTotalMemory", "()J", total_memory),
        OS_METHOD("getElapsedCpuTime", "()J", cpu_time),
        OS_METHOD("getPss", "(I)J", process_pss),
        OS_METHOD("getRss", "(I)[J", process_rss),
        OS_METHOD("getPidsForCommands", "([Ljava/lang/String;)[I", commands),
        OS_METHOD("killProcessGroup", "(II)Z", unavailable<jint, jint>),
        OS_METHOD("sendSignalToProcessGroup", "(III)Z", unavailable<jint, jint, jint>),
        OS_METHOD("removeAllProcessGroups", "()V", denied<>),
        OS_METHOD("nativePidFdOpen", "(II)I", pidfd),
        OS_METHOD("freezeCgroupUid", "(IZ)V", denied<jint, jboolean>),
    };
#undef OS_METHOD
    auto d = env->FindClass("android/os/Debug");
    if (!d || env->RegisterNatives(d, debug, std::size(debug)) != JNI_OK) return false;
    auto p = env->FindClass("android/os/Process");
    return p && env->RegisterNatives(p, process, std::size(process)) == JNI_OK;
}
}  // namespace artlet::runtime::art
