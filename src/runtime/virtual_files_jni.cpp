#include "runtime/virtual_files_jni.hpp"

#include "guest/proc_maps.hpp"
#include "runtime/os_jni.hpp"
#include "platform/app_paths.hpp"
#include "platform/file_policy.hpp"
#include "platform/virtual_files.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <fcntl.h>
#include <limits.h>
#include <sys/stat.h>
#include <type_traits>
#include <unistd.h>
#include <vector>

namespace artlet::runtime::art {
namespace {
using vfs::Source;
namespace policy = vfs::policy;
std::string plugin_root;

std::string string(JNIEnv* env, jstring value) {
    if (!value) return {};
    const char* s = env->GetStringUTFChars(value, nullptr);
    if (!s) return {};
    std::string result(s);
    env->ReleaseStringUTFChars(value, s);
    return result;
}

JNINativeMethod method(const char* name, const char* sig, void* fn) {
    return {const_cast<char*>(name), const_cast<char*>(sig), fn};
}

template <size_t N>
bool bind(JNIEnv* env, const char* name, const JNINativeMethod (&methods)[N]) {
    jclass type = env->FindClass(name);
    if (!type) return false;
    bool ok = env->RegisterNatives(type, methods, N) == JNI_OK;
    env->DeleteLocalRef(type);
    return ok;
}

jfieldID descriptor;
jfieldID file_path;
using vfs::paths::Intent;
jobjectArray (*original_list)(JNIEnv*, jobject, jobject);
jboolean (*original_permission)(JNIEnv*, jobject, jobject, jint, jboolean, jboolean);
jboolean (*original_time)(JNIEnv*, jobject, jobject, jlong);
jboolean (*original_readonly)(JNIEnv*, jobject, jobject);
jlong (*original_space)(JNIEnv*, jobject, jobject, jint);

std::string file_name(JNIEnv* env, jobject file) {
    auto value = static_cast<jstring>(env->GetObjectField(file, file_path));
    auto name = string(env, value);
    env->DeleteLocalRef(value);
    return name;
}
jobject mapped_file(JNIEnv* env, jobject file, Intent intent) {
    auto path = file_name(env, file);
    auto host = vfs::paths::resolve(AT_FDCWD, path.c_str(), intent);
    if (host.empty()) return nullptr;
    if (host == path) return file;
    auto cls = env->FindClass("java/io/File");
    auto ctor = env->GetMethodID(cls, "<init>", "(Ljava/lang/String;)V");
    return env->NewObject(cls, ctor, env->NewStringUTF(host.c_str()));
}

// UnixFileSystem has its own JNI methods in addition to the Libcore.os routes.
jint attributes(JNIEnv* env, jobject, jstring value) {
    auto path = string(env, value);
    struct stat st{};
    if (vfs::stat_at(AT_FDCWD, path.c_str(), &st, 0, Source::JavaFile)) return 0;
    return 1 | (S_ISDIR(st.st_mode) ? 4 : S_ISREG(st.st_mode) ? 2 : 0);
}
jlong modified(JNIEnv* env, jobject, jobject file) {
    struct stat st{};
    if (vfs::stat_at(AT_FDCWD, file_name(env, file).c_str(), &st, 0, Source::JavaFile)) return 0;
#ifdef __APPLE__
    auto time = st.st_mtimespec;
#else
    auto time = st.st_mtim;
#endif
    return jlong(time.tv_sec) * 1000 + time.tv_nsec / 1000000;
}
jboolean make_dir(JNIEnv* env, jobject, jobject file) {
    return vfs::paths::mkdir(file_name(env, file).c_str(), 0777) == 0;
}
jboolean exclusive(JNIEnv* env, jobject, jstring value) {
    auto path = string(env, value);
    int fd = vfs::open_at(AT_FDCWD, path.c_str(), O_WRONLY | O_CLOEXEC | O_CREAT | O_EXCL, 0666,
                          Source::JavaFile);
    if (fd >= 0) {
        close(fd);
        return true;
    }
    if (errno != EEXIST) env->ThrowNew(env->FindClass("java/io/IOException"), strerror(errno));
    return false;
}
jstring canonical(JNIEnv* env, jobject, jstring value, jboolean) {
    auto path = vfs::paths::canonical_name(string(env, value).c_str());
    return env->NewStringUTF(path.c_str());
}
jboolean
permission(JNIEnv* env, jobject self, jobject file, jint mode, jboolean enabled, jboolean owner) {
    auto target = mapped_file(env, file, Intent::Mutate);
    return target && original_permission(env, self, target, mode, enabled, owner);
}
jboolean set_time(JNIEnv* env, jobject self, jobject file, jlong value) {
    auto target = mapped_file(env, file, Intent::Mutate);
    return target && original_time(env, self, target, value);
}
jboolean readonly(JNIEnv* env, jobject self, jobject file) {
    auto target = mapped_file(env, file, Intent::Mutate);
    return target && original_readonly(env, self, target);
}
jlong space(JNIEnv* env, jobject self, jobject file, jint type) {
    auto target = mapped_file(env, file, Intent::Read);
    return target ? original_space(env, self, target, type) : 0;
}
jlong name_max(JNIEnv* env, jobject, jstring) {
    return NAME_MAX;
}

jobjectArray list(JNIEnv* env, jobject self, jobject file) {
    auto path = file_name(env, file);
    if (!vfs::managed(path)) {
        auto target = mapped_file(env, file, Intent::Read);
        return target ? original_list(env, self, target) : nullptr;
    }
    vfs::Node node;
    if (vfs::lookup(path, node, true, Source::JavaFile, "list") || !S_ISDIR(node.mode))
        return nullptr;
    auto result =
        env->NewObjectArray(node.children.size(), env->FindClass("java/lang/String"), nullptr);
    if (!result) return nullptr;
    int i = 0;
    for (auto& item : node.children) {
        auto key = env->NewStringUTF(item.name.c_str());
        if (!key) return nullptr;
        env->SetObjectArrayElement(result, i++, key);
        env->DeleteLocalRef(key);
    }
    return result;
}

// android.os.Process uses these readers directly, bypassing java.io.File.
bool proc_data(JNIEnv* env, jstring value, vfs::Node& node) {
    auto path = string(env, value);
    return (path == "/proc" || path.starts_with("/proc/")) &&
           !vfs::lookup(path, node, true, Source::JavaFile, "readProc");
}

void read_lines(JNIEnv* env, jclass, jstring path, jobjectArray labels, jlongArray out) {
    if (!labels || !out || env->GetArrayLength(labels) > env->GetArrayLength(out)) {
        env->ThrowNew(env->FindClass("java/lang/IllegalArgumentException"),
                      "Invalid process fields");
        return;
    }
    vfs::Node node;
    if (!proc_data(env, path, node)) return;
    for (jsize i = 0; i < env->GetArrayLength(labels); ++i) {
        auto value = static_cast<jstring>(env->GetObjectArrayElement(labels, i));
        auto key = string(env, value);
        env->DeleteLocalRef(value);
        if (key.empty()) continue;
        size_t pos = node.data.starts_with(key) ? 0 : node.data.find("\n" + key);
        if (pos == std::string::npos) continue;
        if (node.data[pos] == '\n') ++pos;
        jlong number = strtoll(node.data.c_str() + pos + key.size(), nullptr, 10);
        env->SetLongArrayRegion(out, i, 1, &number);
    }
}

jintArray get_pids(JNIEnv* env, jclass, jstring path, jintArray old) {
    vfs::Node node;
    if (!proc_data(env, path, node) || !S_ISDIR(node.mode)) return nullptr;
    std::vector<jint> pids;
    for (auto& entry : node.children) {
        char* end = nullptr;
        long pid = strtol(entry.name.c_str(), &end, 10);
        if (!*end && pid > 0 && pid <= INT_MAX) pids.push_back(jint(pid));
    }
    std::sort(pids.begin(), pids.end());
    auto count = old ? env->GetArrayLength(old) : 0;
    if (size_t(count) < pids.size() || !old) old = env->NewIntArray(pids.size());
    if (!old) return nullptr;
    pids.resize(env->GetArrayLength(old), -1);
    if (!pids.empty()) env->SetIntArrayRegion(old, 0, pids.size(), pids.data());
    return old;
}

// android.os.Process.PROC_* field flags. Output indices advance only for
// fields marked for collection, across all three output arrays.
jboolean parse_fields(JNIEnv* env,
                      const std::string& data,
                      jintArray format,
                      jobjectArray strings,
                      jlongArray longs,
                      jfloatArray floats) {
    size_t pos = 0;
    jsize index = 0;
    for (jsize f = 0; f < env->GetArrayLength(format); ++f) {
        if (pos >= data.size()) return false;
        jint flags = 0;
        env->GetIntArrayRegion(format, f, 1, &flags);
        char term = char(flags & 0xff);
        char close = 0;
        if ((flags & 0x200) && data[pos] == '(') close = ')';
        if ((flags & 0x400) && data[pos] == '"') close = '"';
        if (close) ++pos;
        size_t start = pos;
        while (pos < data.size() && data[pos] != (close ? close : term))
            ++pos;
        auto field = data.substr(start, pos - start);
        if (close)
            while (pos < data.size() && data[pos] != term)
                ++pos;
        if (pos < data.size()) ++pos;
        if (flags & 0x100)
            while (pos < data.size() && data[pos] == term)
                ++pos;
        if (!(flags & 0x7000)) continue;
        if ((flags & 0x1000) && strings && index < env->GetArrayLength(strings)) {
            // parseProcLine accepts arbitrary bytes, not necessarily modified UTF-8.
            auto bytes = env->NewByteArray(field.size());
            if (!bytes) return false;
            env->SetByteArrayRegion(bytes, 0, field.size(),
                                    reinterpret_cast<const jbyte*>(field.data()));
            auto type = env->FindClass("java/lang/String");
            auto ctor = env->GetMethodID(type, "<init>", "([B)V");
            auto text = env->NewObject(type, ctor, bytes);
            env->DeleteLocalRef(type);
            env->DeleteLocalRef(bytes);
            if (!text) return false;
            env->SetObjectArrayElement(strings, index, text);
            env->DeleteLocalRef(text);
            if (env->ExceptionCheck()) return false;
        }
        if ((flags & 0x2000) && longs && index < env->GetArrayLength(longs)) {
            jlong value = (flags & 0x800) ? field.c_str()[0] : strtoll(field.c_str(), nullptr, 10);
            env->SetLongArrayRegion(longs, index, 1, &value);
        }
        if ((flags & 0x4000) && floats && index < env->GetArrayLength(floats)) {
            jfloat value = strtof(field.c_str(), nullptr);
            env->SetFloatArrayRegion(floats, index, 1, &value);
        }
        ++index;
    }
    return true;
}

jboolean read_proc(JNIEnv* env,
                   jclass,
                   jstring path,
                   jintArray format,
                   jobjectArray strings,
                   jlongArray longs,
                   jfloatArray floats) {
    vfs::Node node;
    if (!format || !proc_data(env, path, node) || !S_ISREG(node.mode)) return false;
    return parse_fields(env, node.data, format, strings, longs, floats);
}

jboolean parse_line(JNIEnv* env,
                    jclass,
                    jbyteArray input,
                    jint start,
                    jint end,
                    jintArray format,
                    jobjectArray strings,
                    jlongArray longs,
                    jfloatArray floats) {
    if (!input || !format || start < 0 || end < start || end > env->GetArrayLength(input))
        return false;
    std::string data(end - start, '\0');
    env->GetByteArrayRegion(input, start, end - start, reinterpret_cast<jbyte*>(data.data()));
    return !env->ExceptionCheck() && parse_fields(env, data, format, strings, longs, floats);
}

#ifdef __linux__
void start_watching(
    JNIEnv* env, jobject, jint queue, jobjectArray paths, jint mask, jintArray ids) {
    jsize count = std::min(env->GetArrayLength(paths), env->GetArrayLength(ids));
    for (jsize i = 0; i < count; ++i) {
        auto path = static_cast<jstring>(env->GetObjectArrayElement(paths, i));
        jint id = path ? vfs::paths::watch(queue, string(env, path).c_str(), mask) : -1;
        if (path) env->DeleteLocalRef(path);
        env->SetIntArrayRegion(ids, i, 1, &id);
        if (env->ExceptionCheck()) return;
    }
}
#endif

void configure(JNIEnv* env,
               jclass,
               jstring pkg,
               jstring apk,
               jstring data,
               jstring pack,
               jstring catalog,
               jint uid,
               jstring abi,
               jstring properties,
               jboolean report) {
    auto root = string(env, pack);
    auto process = string(env, pkg);
    if (!vfs::paths::install(process, string(env, apk), string(env, data), root,
                             string(env, catalog), plugin_root, static_cast<unsigned>(uid))) {
        env->ThrowNew(env->FindClass("java/lang/IllegalStateException"),
                      "Invalid or duplicate filesystem mounts");
        return;
    }
    guest::procfs::configure(process, string(env, apk), string(env, data), root);
    vfs::configure({process, unsigned(uid), string(env, abi), string(env, properties)}, report);
#ifdef __linux__
    const JNINativeMethod watches[] = {
        method("startWatching", "(I[Ljava/lang/String;I[I)V",
               reinterpret_cast<void*>(&start_watching)),
    };
    if (!bind(env, "android/os/FileObserver$ObserverThread", watches)) return;
#endif
    auto lib = root + "/lib64/libopenjdk.so";
    void* handle = dlopen(lib.c_str(), RTLD_NOW | RTLD_NOLOAD);
    bool nio = handle && register_nio_paths(env, handle);
    if (handle && nio) {
        auto load = [handle](const char* name, auto& fn) {
            fn = reinterpret_cast<std::remove_reference_t<decltype(fn)>>(dlsym(handle, name));
        };
        load("Java_java_io_UnixFileSystem_list0", original_list);
        load("Java_java_io_UnixFileSystem_setPermission0", original_permission);
        load("Java_java_io_UnixFileSystem_setLastModifiedTime0", original_time);
        load("Java_java_io_UnixFileSystem_setReadOnly0", original_readonly);
        load("Java_java_io_UnixFileSystem_getSpace0", original_space);
        dlclose(handle);  // ART owns the runtime library for the lifetime of this VM.
    }
    jclass type = nio ? env->FindClass("java/io/File") : nullptr;
    if (type) file_path = env->GetFieldID(type, "path", "Ljava/lang/String;");
    const JNINativeMethod hooks[] = {
        method("getBooleanAttributes0", "(Ljava/lang/String;)I",
               reinterpret_cast<void*>(&attributes)),
        method("canonicalize0", "(Ljava/lang/String;Z)Ljava/lang/String;",
               reinterpret_cast<void*>(&canonical)),
        method("createFileExclusively0", "(Ljava/lang/String;)Z",
               reinterpret_cast<void*>(&exclusive)),
        method("createDirectory0", "(Ljava/io/File;)Z", reinterpret_cast<void*>(&make_dir)),
        method("getLastModifiedTime0", "(Ljava/io/File;)J", reinterpret_cast<void*>(&modified)),
        method("setLastModifiedTime0", "(Ljava/io/File;J)Z", reinterpret_cast<void*>(&set_time)),
        method("setReadOnly0", "(Ljava/io/File;)Z", reinterpret_cast<void*>(&readonly)),
        method("setPermission0", "(Ljava/io/File;IZZ)Z", reinterpret_cast<void*>(&permission)),
        method("getSpace0", "(Ljava/io/File;I)J", reinterpret_cast<void*>(&space)),
        method("getNameMax0", "(Ljava/lang/String;)J", reinterpret_cast<void*>(&name_max)),
        method("list0", "(Ljava/io/File;)[Ljava/lang/String;", reinterpret_cast<void*>(&list)),
    };
    if (!nio || !original_permission || !original_time || !original_readonly || !original_space ||
        !original_list || !file_path || !bind(env, "java/io/UnixFileSystem", hooks)) {
        if (!env->ExceptionCheck())
            env->ThrowNew(env->FindClass("java/lang/UnsatisfiedLinkError"),
                          "Cannot bind runtime java.io.File operations");
    }
}

// Never expose a guest-callable enter/leave pair or an arbitrary Java callback.
// The receiver is final and the root comes from the immutable launch configuration.
jboolean discover_plugins(JNIEnv* env, jobject loader) {
    auto type = env->GetObjectClass(loader);
    auto method = type ? env->GetMethodID(type, "discover", "(Ljava/lang/String;)V") : nullptr;
    if (!method) return JNI_FALSE;
    return vfs::paths::discover_webview_plugins([&](const std::string& root) {
        auto path = env->NewStringUTF(root.c_str());
        if (path) env->CallNonvirtualVoidMethod(loader, type, method, path);
    });
}

void throw_io_error(JNIEnv* env, const char* msg) {
    jclass cls = env->FindClass("java/io/IOException");
    if (cls) {
        env->ThrowNew(cls, msg);
        env->DeleteLocalRef(cls);
    }
}

int open_private_subdir(int parent_fd, const char* name, bool create, bool require_0700) {
    if (create && ::mkdirat(parent_fd, name, 0700) != 0 && errno != EEXIST) {
        return -1;
    }
    int fd = ::openat(parent_fd, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return -1;
    struct stat st{};
    if (::fstat(fd, &st) != 0 || !S_ISDIR(st.st_mode)) {
        ::close(fd);
        errno = ENOTDIR;
        return -1;
    }
    if (require_0700 && (st.st_mode & 0777) != 0700) {
        ::close(fd);
        errno = EACCES;
        return -1;
    }
    return fd;
}

int open_host_secure_dir(bool create) {
    const std::string container = vfs::paths::container_root();
    const std::string secure_path = vfs::paths::host_secure_dir();
    const std::string prefix = container + "/host/secure/";
    if (container.empty() || secure_path.size() <= prefix.size() ||
        !secure_path.starts_with(prefix)) {
        errno = EACCES;
        return -1;
    }
    const std::string leaf = secure_path.substr(prefix.size());
    if (leaf.empty() || leaf == "." || leaf == ".." || leaf.find('/') != std::string::npos) {
        errno = EINVAL;
        return -1;
    }
    int root_fd = ::open(container.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (root_fd < 0) return -1;
    int host_fd = open_private_subdir(root_fd, "host", create, false);
    ::close(root_fd);
    if (host_fd < 0) return -1;
    int sec_fd = open_private_subdir(host_fd, "secure", create, true);
    ::close(host_fd);
    if (sec_fd < 0) return -1;
    int leaf_fd = open_private_subdir(sec_fd, leaf.c_str(), create, true);
    ::close(sec_fd);
    return leaf_fd;
}

bool write_atomic_0600(int dir_fd, const char* target_name, const char* tmp_prefix,
                       const uint8_t* data, size_t len, bool do_fsync) {
    static std::atomic<uint64_t> seq{0};
    const long pid = static_cast<long>(::getpid());
    char tmp_name[128];
    int fd = -1;
    for (int attempt = 0; attempt < 32; ++attempt) {
        std::snprintf(tmp_name, sizeof(tmp_name), "%s%ld-%llu.tmp", tmp_prefix, pid,
                      static_cast<unsigned long long>(seq.fetch_add(1, std::memory_order_relaxed)));
        fd = ::openat(dir_fd, tmp_name, O_CREAT | O_EXCL | O_WRONLY | O_NOFOLLOW | O_CLOEXEC, 0600);
        if (fd >= 0 || errno != EEXIST) break;
    }
    if (fd < 0) return false;
    bool ok = (::fchmod(fd, 0600) == 0);
    size_t written = 0;
    while (ok && written < len) {
        ssize_t n = ::write(fd, data + written, len - written);
        if (n < 0) {
            if (errno == EINTR) continue;
            ok = false;
            break;
        }
        written += static_cast<size_t>(n);
    }
    if (ok && do_fsync) {
        ok = (::fsync(fd) == 0);
    }
    int saved_err = errno;
    if (::close(fd) != 0 && ok) {
        ok = false;
        saved_err = errno;
    }
    if (!ok) {
        ::unlinkat(dir_fd, tmp_name, 0);
        errno = saved_err;
        return false;
    }
    if (::renameat(dir_fd, tmp_name, dir_fd, target_name) != 0) {
        saved_err = errno;
        ::unlinkat(dir_fd, tmp_name, 0);
        errno = saved_err;
        return false;
    }
    return true;
}

const char* secret_store_filename(jint store_id) {
    if (store_id == 0) return "keys.bin";
    if (store_id == 1) return "cookies.bin";
    return nullptr;
}

jbyteArray read_host_store(JNIEnv* env, jclass, jint store_id) {
    constexpr size_t kMaxStoreBytes = 16u * 1024u * 1024u + 29u;
    const char* name = secret_store_filename(store_id);
    if (!name) {
        throw_io_error(env, "Invalid secret store id");
        return nullptr;
    }
    int dir_fd = open_host_secure_dir(/*create=*/false);
    if (dir_fd < 0) {
        if (errno == ENOENT) return nullptr;
        throw_io_error(env, "Private storage directory unavailable");
        return nullptr;
    }
    int fd = ::openat(dir_fd, name, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    int open_err = errno;
    ::close(dir_fd);
    if (fd < 0) {
        if (open_err == ENOENT) return nullptr;
        throw_io_error(env, "Cannot open private state file");
        return nullptr;
    }
    struct stat st{};
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_nlink != 1 ||
        st.st_size < 0 || static_cast<size_t>(st.st_size) > kMaxStoreBytes) {
        ::close(fd);
        throw_io_error(env, "Invalid private state file");
        return nullptr;
    }
    const size_t total = static_cast<size_t>(st.st_size);
    std::vector<uint8_t> buf(total);
    size_t pos = 0;
    while (pos < total) {
        ssize_t n = ::read(fd, buf.data() + pos, total - pos);
        if (n < 0) {
            if (errno == EINTR) continue;
            ::close(fd);
            throw_io_error(env, "Failed reading private state file");
            return nullptr;
        }
        if (n == 0) break;
        pos += static_cast<size_t>(n);
    }
    ::close(fd);
    jbyteArray out = env->NewByteArray(static_cast<jsize>(pos));
    if (out && pos > 0) {
        env->SetByteArrayRegion(out, 0, static_cast<jsize>(pos),
                                reinterpret_cast<const jbyte*>(buf.data()));
    }
    return out;
}

void write_host_store(JNIEnv* env, jclass, jint store_id, jbyteArray data) {
    constexpr size_t kMaxStoreBytes = 16u * 1024u * 1024u + 29u;
    const char* name = secret_store_filename(store_id);
    if (!name) {
        throw_io_error(env, "Invalid secret store id");
        return;
    }
    if (!data) {
        int dir_fd = open_host_secure_dir(/*create=*/false);
        if (dir_fd >= 0) {
            ::unlinkat(dir_fd, name, 0);
            ::close(dir_fd);
        }
        return;
    }
    const jsize len = env->GetArrayLength(data);
    if (len < 0 || static_cast<size_t>(len) > kMaxStoreBytes) {
        throw_io_error(env, "App state size limit exceeded");
        return;
    }
    std::vector<uint8_t> buf(static_cast<size_t>(len));
    if (len > 0) {
        env->GetByteArrayRegion(data, 0, len, reinterpret_cast<jbyte*>(buf.data()));
        if (env->ExceptionCheck()) return;
    }
    int dir_fd = open_host_secure_dir(/*create=*/true);
    if (dir_fd < 0) {
        throw_io_error(env, "Cannot prepare private storage directory");
        return;
    }
    bool ok = write_atomic_0600(dir_fd, name, ".write-", buf.data(), buf.size(), /*do_fsync=*/true);
    ::close(dir_fd);
    if (!ok) {
        throw_io_error(env, "Cannot persist private state file");
    }
}

jboolean write_host_report(JNIEnv* env, jclass, jstring json_str) {
    const std::string container = vfs::paths::container_root();
    if (container.empty()) return JNI_FALSE;
    if (!json_str) {
        throw_io_error(env, "Null compatibility report");
        return JNI_TRUE;
    }
    const std::string bytes = string(env, json_str);
    int dir_fd = ::open(container.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dir_fd < 0) {
        throw_io_error(env, "Cannot open container directory for report");
        return JNI_TRUE;
    }
    bool ok = write_atomic_0600(dir_fd, "artlet-compat.json", ".artlet-compat-",
                                reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size(),
                                /*do_fsync=*/false);
    ::close(dir_fd);
    if (!ok) {
        throw_io_error(env, "Cannot write artlet-compat.json");
    }
    return JNI_TRUE;
}

void process_name(JNIEnv* env, jclass, jstring name) {
    vfs::set_process_name(string(env, name));
}

jboolean managed(JNIEnv* env, jclass, jstring path) {
    return vfs::managed(string(env, path));
}

void error(JNIEnv* env, const char* op, const std::string& path, int code) {
    if (code == ENOENT) {
        auto log = env->FindClass("dev/artlet/services/TelemetryLog");
        auto hit =
            log ? env->GetStaticMethodID(log, "missingFile", "(Ljava/lang/String;)V") : nullptr;
        if (hit) {
            auto key = vfs::missing_key(Source::Java, op, path);
            env->CallStaticVoidMethod(log, hit, env->NewStringUTF(key.c_str()));
        }
        if (env->ExceptionCheck()) env->ExceptionClear();  // Preserve the original errno.
    }
#if defined(__APPLE__)
    if (code == ELOOP)
        code = 40;
    else if (code == ENAMETOOLONG)
        code = 36;
#endif
    throw_os_error(env, op, code);
}

void create_symlink(JNIEnv* env, jclass, jstring target, jstring link) {
    auto text = string(env, target);
    auto path = string(env, link);
    if (vfs::paths::symlink(text.c_str(), path.c_str())) error(env, "symlink", path, errno);
}

jstring resolve_path(JNIEnv* env, jclass, jstring value, jboolean write, jboolean no_follow) {
    auto path = string(env, value);
    auto intent = write ? vfs::paths::Intent::Mutate : vfs::paths::Intent::Read;
    auto host = vfs::paths::resolve(AT_FDCWD, path.c_str(), intent, false,
                                    no_follow ? AT_SYMLINK_NOFOLLOW : 0);
    if (host.empty()) {
        error(env, "resolve", path, errno);
        return nullptr;
    }
    return host == path ? value : env->NewStringUTF(host.c_str());
}

jobject open_virtual(JNIEnv* env, jclass, jstring value, jint flags) {
    auto path = string(env, value);
    // libcore's boot classes pass Linux constants on both hosts.
    int host = (flags & 3) | O_CLOEXEC;
    if (flags & 64) host |= O_CREAT;
    if (flags & 128) host |= O_EXCL;
    if (flags & 512) host |= O_TRUNC;
    if (flags & 65536) host |= O_DIRECTORY;
    if (flags & 131072) host |= O_NOFOLLOW;
    auto type = env->FindClass("java/io/FileDescriptor");
    auto ctor = type ? env->GetMethodID(type, "<init>", "(I)V") : nullptr;
    if (!ctor) return nullptr;
    int fd = vfs::open_at(AT_FDCWD, path.c_str(), host, 0, Source::Java);
    if (fd < 0) {
        error(env, "open", path, errno);
        return nullptr;
    }
    auto result = env->NewObject(type, ctor, fd);
    if (!result) close(fd);
    return result;
}

jboolean access_virtual(JNIEnv* env, jclass, jstring value, jint mode) {
    auto path = string(env, value);
    if (!vfs::access_at(AT_FDCWD, path.c_str(), mode, 0, Source::Java)) return true;
    error(env, "access", path, errno);
    return false;
}

jobject stat_result(JNIEnv* env, const struct stat& st) {
    auto type = env->FindClass("android/system/StructStat");
    auto ctor = type ? env->GetMethodID(type, "<init>", "(JJIJIIJJJJJJJ)V") : nullptr;
    if (!ctor) return nullptr;
    return env->NewObject(type, ctor, jlong(st.st_dev), jlong(st.st_ino), jint(st.st_mode),
                          jlong(st.st_nlink), jint(st.st_uid), jint(st.st_gid), jlong(st.st_rdev),
                          jlong(st.st_size), jlong(st.st_atime), jlong(st.st_mtime),
                          jlong(st.st_ctime), jlong(st.st_blksize), jlong(st.st_blocks));
}

jobject stat_virtual(JNIEnv* env, jclass, jstring value, jboolean no_follow) {
    auto path = string(env, value);
    struct stat st{};
    if (vfs::stat_at(AT_FDCWD, path.c_str(), &st, no_follow ? AT_SYMLINK_NOFOLLOW : 0,
                     Source::Java)) {
        error(env, no_follow ? "lstat" : "stat", path, errno);
        return nullptr;
    }
    return stat_result(env, st);
}

jobject descriptor_stat(JNIEnv* env, jclass, jobject object) {
    struct stat st{};
    int fd = env->GetIntField(object, descriptor);
    if (fstat(fd, &st) || !vfs::virtual_stat(fd, &st)) return nullptr;
    return stat_result(env, st);
}

jstring readlink_virtual(JNIEnv* env, jclass, jstring value) {
    auto path = string(env, value);
    char data[PATH_MAX]{};
    if (vfs::readlink_at(AT_FDCWD, path.c_str(), data, sizeof(data) - 1, Source::Java) < 0) {
        error(env, "readlink", path, errno);
        return nullptr;
    }
    return env->NewStringUTF(data);
}

jobjectArray file_misses(JNIEnv* env, jclass) {
    auto rows = vfs::misses();
    auto result = env->NewObjectArray(rows.size(), env->FindClass("java/lang/String"), nullptr);
    if (!result) return nullptr;
    int i = 0;
    for (auto& [key, count] : rows) {
        auto row = env->NewStringUTF((std::to_string(count) + " " + key).c_str());
        if (!row) return nullptr;
        env->SetObjectArrayElement(result, i++, row);
        env->DeleteLocalRef(row);
    }
    return result;
}

// SELinux API of the guest, independent of the host kernel. Labels are
// derived from the virtual namespace, never written to host xattrs.
jboolean enforcing(JNIEnv*, jclass) {
    return JNI_TRUE;
}
jstring context(JNIEnv* env, jclass) {
    return env->NewStringUTF(policy::domain);
}
jstring pid_context(JNIEnv* env, jclass cls, jint pid) {
    return pid == getpid() ? context(env, cls) : nullptr;
}

jstring label(JNIEnv* env, const std::string& path) {
    auto text = policy::label(path);
    return text.empty() ? nullptr : env->NewStringUTF(text.data());
}

jstring lookup_label(JNIEnv* env, jclass, jstring path) {
    return label(env, vfs::guest_name(string(env, path)));
}

jstring file_context(JNIEnv* env, jclass, jstring value) {
    auto path = string(env, value);
    auto target = vfs::guest_name(path);
    if (target.empty() || vfs::access_at(AT_FDCWD, path.c_str(), F_OK, 0)) return nullptr;
    return label(env, target);
}

jstring fd_context(JNIEnv* env, jclass, jobject fd) {
    if (!fd) return nullptr;
    return label(env, vfs::detail::descriptor_name(env->GetIntField(fd, descriptor)));
}
jstring peer_context(JNIEnv*, jclass, jobject) {
    return nullptr;
}
jboolean set_context(JNIEnv*, jclass, jstring, jstring) {
    return JNI_FALSE;
}
jboolean create_context(JNIEnv*, jclass, jstring value) {
    return value == nullptr;
}
jboolean restore(JNIEnv* env, jclass, jstring value, jint) {
    auto path = string(env, value);
    return policy::label(vfs::guest_name(path)) == "u:object_r:app_data_file:s0" &&
           !vfs::access_at(AT_FDCWD, path.c_str(), F_OK, 0);
}
jint genfs_version(JNIEnv*, jclass) {
    return 0;
}

jboolean check(JNIEnv* env, jclass, jstring src, jstring dst, jstring cls, jstring perm) {
    return policy::allows(string(env, src), string(env, dst), string(env, cls), string(env, perm));
}

bool install(JNIEnv* env) {
    jclass type = env->FindClass("java/io/FileDescriptor");
    descriptor = type ? env->GetFieldID(type, "descriptor", "I") : nullptr;
    if (!descriptor) return false;
#define NATIVE(name, sig, fn) method(name, sig, reinterpret_cast<void*>(&fn))
    const JNINativeMethod selinux[] = {
        NATIVE("isSELinuxEnabled", "()Z", enforcing),
        NATIVE("isSELinuxEnforced", "()Z", enforcing),
        NATIVE("getContext", "()Ljava/lang/String;", context),
        NATIVE("getPidContext", "(I)Ljava/lang/String;", pid_context),
        NATIVE("getFileContext", "(Ljava/lang/String;)Ljava/lang/String;", file_context),
        NATIVE("getFileContext", "(Ljava/io/FileDescriptor;)Ljava/lang/String;", fd_context),
        NATIVE("getPeerContext", "(Ljava/io/FileDescriptor;)Ljava/lang/String;", peer_context),
        NATIVE("fileSelabelLookup", "(Ljava/lang/String;)Ljava/lang/String;", lookup_label),
        NATIVE("checkSELinuxAccess",
               "(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;)Z",
               check),
        NATIVE("setFileContext", "(Ljava/lang/String;Ljava/lang/String;)Z", set_context),
        NATIVE("setFSCreateContext", "(Ljava/lang/String;)Z", create_context),
        NATIVE("native_restorecon", "(Ljava/lang/String;I)Z", restore),
        NATIVE("getGenfsLabelsVersion", "()I", genfs_version),
    };
    if (!bind(env, "android/os/SELinux", selinux)) return false;
    const JNINativeMethod proc[] = {
        method("readProcLines", "(Ljava/lang/String;[Ljava/lang/String;[J)V",
               reinterpret_cast<void*>(&read_lines)),
        method("readProcFile", "(Ljava/lang/String;[I[Ljava/lang/String;[J[F)Z",
               reinterpret_cast<void*>(&read_proc)),
        method("parseProcLine", "([BII[I[Ljava/lang/String;[J[F)Z",
               reinterpret_cast<void*>(&parse_line)),
        method("setArgV0Native", "(Ljava/lang/String;)V", reinterpret_cast<void*>(&process_name)),
        method("getPids", "(Ljava/lang/String;[I)[I", reinterpret_cast<void*>(&get_pids)),
    };
    if (!bind(env, "android/os/Process", proc)) return false;
    if (!register_debug_process(env) || !register_shared_memory(env)) return false;
    const JNINativeMethod webview[] = {
        NATIVE("discoverTrusted", "()Z", discover_plugins),
    };
    if (!bind(env, "dev/artlet/webview/WebEngineLoader", webview)) return false;
    const JNINativeMethod secrets[] = {
        NATIVE("readHostStore", "(I)[B", read_host_store),
        NATIVE("writeHostStore", "(I[B)V", write_host_store),
    };
    if (!bind(env, "dev/artlet/security/AppSecrets", secrets)) return false;
    const JNINativeMethod compat_report[] = {
        NATIVE("writeHostReport", "(Ljava/lang/String;)Z", write_host_report),
    };
    if (!bind(env, "dev/artlet/services/CompatibilityReport", compat_report)) return false;
    const JNINativeMethod files[] = {
        NATIVE("resolvePath", "(Ljava/lang/String;ZZ)Ljava/lang/String;", resolve_path),
        NATIVE("createSymlink", "(Ljava/lang/String;Ljava/lang/String;)V", create_symlink),
        NATIVE("configure",
               "(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;Ljava/"
               "lang/String;ILjava/lang/String;Ljava/lang/String;Z)V",
               configure),
        NATIVE("setProcessName", "(Ljava/lang/String;)V", process_name),
        NATIVE("isVirtual", "(Ljava/lang/String;)Z", managed),
        NATIVE("openVirtual", "(Ljava/lang/String;I)Ljava/io/FileDescriptor;", open_virtual),
        NATIVE("accessVirtual", "(Ljava/lang/String;I)Z", access_virtual),
        NATIVE("statVirtual", "(Ljava/lang/String;Z)Landroid/system/StructStat;", stat_virtual),
        NATIVE("descriptorStat", "(Ljava/io/FileDescriptor;)Landroid/system/StructStat;",
               descriptor_stat),
        NATIVE("readlinkVirtual", "(Ljava/lang/String;)Ljava/lang/String;", readlink_virtual),
        NATIVE("fileMisses", "()[Ljava/lang/String;", file_misses),
    };
#undef NATIVE
    return bind(env, "dev/artlet/services/HostProcfs", files);
}
}  // namespace

void throw_os_error(JNIEnv* env, const char* op, int code) {
    auto type = env->FindClass("android/system/ErrnoException");
    if (!type) return;
    auto ctor = env->GetMethodID(type, "<init>", "(Ljava/lang/String;I)V");
    if (!ctor) return;
    auto exc = env->NewObject(type, ctor, env->NewStringUTF(op), code);
    if (exc) env->Throw(static_cast<jthrowable>(exc));
}

bool register_virtual_files(JNIEnv* env, const std::string& plugins, std::string* message) {
    plugin_root = plugins;
    if (install(env)) return true;
    if (env->ExceptionCheck()) {
        env->ExceptionDescribe();
        env->ExceptionClear();
    }
    if (message) *message = "failed to bind Android OS and virtual filesystem JNI";
    return false;
}
}  // namespace artlet::runtime::art
