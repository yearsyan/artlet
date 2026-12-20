#include "platform/app_paths.hpp"
#include "runtime/virtual_files_jni.hpp"

#include <cerrno>
#include <cstring>
#include <dlfcn.h>
#include <limits.h>
#include <sstream>
#include <sys/time.h>
#include <unistd.h>

namespace artlet::runtime::art {
namespace {
using vfs::Source;
namespace paths = vfs::paths;
// Android's NIO provider sends addresses of NUL-terminated NativeBuffers,
// independent of Libcore.os. Never forward the unchecked buffers to the host.
const char* name(jlong address) {
    return reinterpret_cast<const char*>(address);
}
void failure(JNIEnv* env, int code = errno) {
    auto cls = env->FindClass("sun/nio/fs/UnixException");
    auto ctor = env->GetMethodID(cls, "<init>", "(I)V");
    auto ex = env->NewObject(cls, ctor, code);
    if (ex) env->Throw(static_cast<jthrowable>(ex));
}
jbyteArray bytes(JNIEnv* env, const char* data, jsize n) {
    auto result = env->NewByteArray(n);
    if (result) env->SetByteArrayRegion(result, 0, n, reinterpret_cast<const jbyte*>(data));
    return result;
}
jint open_at(JNIEnv* env, jclass, jint dir, jlong p, jint flags, jint mode) {
    int fd = vfs::open_at(dir, name(p), flags | O_CLOEXEC, mode, Source::JavaFile);
    if (fd < 0) failure(env);
    return fd;
}
jint open_file(JNIEnv* env, jclass c, jlong p, jint flags, jint mode) {
    return open_at(env, c, AT_FDCWD, p, flags, mode);
}
jlong stream(JNIEnv* env, jclass, jlong p, jlong m) {
    auto fp = vfs::open_file(name(p), name(m));
    if (!fp) failure(env);
    return reinterpret_cast<jlong>(fp);
}
jlong directory(JNIEnv* env, jclass, jlong p) {
    auto d = vfs::open_dir(name(p));
    if (!d) failure(env);
    return reinterpret_cast<jlong>(d);
}
void unlink_at(JNIEnv* env, jclass, jint base, jlong p, jint flags) {
    if (paths::unlinkat(base, name(p), flags)) failure(env);
}
void remove_file(JNIEnv* env, jclass c, jlong p) {
    unlink_at(env, c, AT_FDCWD, p, 0);
}
void remove_dir(JNIEnv* env, jclass c, jlong p) {
    unlink_at(env, c, AT_FDCWD, p, AT_REMOVEDIR);
}
void rename_at(JNIEnv* env, jclass, jint a, jlong from, jint b, jlong to) {
    if (paths::renameat(a, name(from), b, name(to))) failure(env);
}
void move(JNIEnv* env, jclass c, jlong from, jlong to) {
    rename_at(env, c, AT_FDCWD, from, AT_FDCWD, to);
}
void make_dir(JNIEnv* env, jclass, jlong p, jint mode) {
    if (paths::mkdir(name(p), mode)) failure(env);
}
void permission(JNIEnv* env, jclass, jlong p, jint mode) {
    if (paths::chmod(name(p), mode)) failure(env);
}
void set_time(JNIEnv* env, jclass, jlong p, jlong atime, jlong mtime) {
    auto file = paths::resolve(AT_FDCWD, name(p), paths::Intent::Mutate);
    timeval times[] = {{time_t(atime / 1000000), suseconds_t(atime % 1000000)},
                       {time_t(mtime / 1000000), suseconds_t(mtime % 1000000)}};
    if (file.empty() || ::utimes(file.c_str(), times)) failure(env);
}
void deny_link(JNIEnv* env, jclass, jlong, jlong) {
    failure(env, EACCES);
}
void make_symlink(JNIEnv* env, jclass, jlong target, jlong link) {
    if (paths::symlink(name(target), name(link))) failure(env);
}
void deny_node(JNIEnv* env, jclass, jlong, jint, jlong) {
    failure(env, EACCES);
}
void deny_owner(JNIEnv* env, jclass, jlong, jint, jint) {
    failure(env, EACCES);
}
jbyteArray link_target(JNIEnv* env, jclass, jlong p) {
    char buf[PATH_MAX];
    auto n = vfs::readlink_at(AT_FDCWD, name(p), buf, sizeof(buf), Source::JavaFile);
    if (n < 0) {
        failure(env);
        return nullptr;
    }
    return bytes(env, buf, n);
}
jbyteArray real_path(JNIEnv* env, jclass, jlong p) {
    if (vfs::access_at(AT_FDCWD, name(p), F_OK, 0, Source::JavaFile)) {
        failure(env);
        return nullptr;
    }
    auto path = *name(p) == '/' ? paths::canonical_name(name(p)) : paths::resolve(AT_FDCWD, name(p));
    return bytes(env, path.c_str(), path.size());
}
jbyteArray cwd(JNIEnv* env, jclass) {
    char buf[PATH_MAX];
    if (!paths::getcwd(buf, sizeof(buf))) {
        failure(env);
        return nullptr;
    }
    return bytes(env, buf, strlen(buf));
}
void check(JNIEnv* env, jclass, jlong p, jint mode) {
    if (vfs::access_at(AT_FDCWD, name(p), mode, 0, Source::JavaFile)) failure(env);
}
jboolean exists(JNIEnv*, jclass, jlong p) {
    return !vfs::access_at(AT_FDCWD, name(p), F_OK, 0, Source::JavaFile);
}
jint mode(JNIEnv*, jclass, jlong p) {
    struct stat st{};
    return vfs::stat_at(AT_FDCWD, name(p), &st, 0, Source::JavaFile) ? 0 : st.st_mode;
}

void attributes(JNIEnv* env, jobject out, const struct stat& st) {
    auto cls = env->GetObjectClass(out);
    auto integer = [&](const char* field, jint value) {
        env->SetIntField(out, env->GetFieldID(cls, field, "I"), value);
    };
    auto number = [&](const char* field, jlong value) {
        env->SetLongField(out, env->GetFieldID(cls, field, "J"), value);
    };
    integer("st_mode", st.st_mode);
    integer("st_nlink", st.st_nlink);
    integer("st_uid", st.st_uid);
    integer("st_gid", st.st_gid);
    number("st_ino", st.st_ino);
    number("st_dev", st.st_dev);
    number("st_rdev", st.st_rdev);
    number("st_size", st.st_size);
#ifdef __APPLE__
    auto a = st.st_atimespec, m = st.st_mtimespec, c = st.st_ctimespec;
    number("st_birthtime_sec", st.st_birthtimespec.tv_sec);
#else
    auto a = st.st_atim, m = st.st_mtim, c = st.st_ctim;
#endif
    number("st_atime_sec", a.tv_sec);
    number("st_atime_nsec", a.tv_nsec);
    number("st_mtime_sec", m.tv_sec);
    number("st_mtime_nsec", m.tv_nsec);
    number("st_ctime_sec", c.tv_sec);
    number("st_ctime_nsec", c.tv_nsec);
}
void stat_at(JNIEnv* env, jclass, jint base, jlong p, jint flags, jobject out) {
    struct stat st{};
    if (vfs::stat_at(base, name(p), &st, flags, Source::JavaFile))
        failure(env);
    else
        attributes(env, out, st);
}
void stat_file(JNIEnv* env, jclass c, jlong p, jobject out) {
    stat_at(env, c, AT_FDCWD, p, 0, out);
}
void stat_link(JNIEnv* env, jclass c, jlong p, jobject out) {
    stat_at(env, c, AT_FDCWD, p, AT_SYMLINK_NOFOLLOW, out);
}
void stat_descriptor(JNIEnv* env, jclass, jint fd, jobject out) {
    struct stat st{};
    if (vfs::stat_fd(fd, &st))
        failure(env);
    else
        attributes(env, out, st);
}
void (*original_statvfs)(JNIEnv*, jclass, jlong, jobject);
void stat_store(JNIEnv* env, jclass c, jlong p, jobject out) {
    auto file = paths::resolve(AT_FDCWD, name(p));
    if (file.empty()) {
        failure(env);
        return;
    }
    original_statvfs(env, c, reinterpret_cast<jlong>(file.c_str()), out);
}
jlong path_conf(JNIEnv* env, jclass, jlong p, jint key) {
    auto file = paths::resolve(AT_FDCWD, name(p));
    if (file.empty()) {
        failure(env);
        return -1;
    }
    errno = 0;
    auto result = ::pathconf(file.c_str(), key);
    if (result < 0 && errno) failure(env);
    return result;
}
#ifdef __APPLE__
// Darwin's libopenjdk has an unsupported stub here. All mount entry
// conversion is done below, so no Linux mntent field cache is required.
void init_mounts(JNIEnv*, jclass) {}
#endif

// The Darwin runtime has no getmntent. Both hosts consume the same fixed,
// whitespace-separated fields produced by the virtual mount table.
jint mount_entry(JNIEnv* env, jclass, jlong handle, jobject entry, jlong, jint) {
    char line[1024];
    if (!fgets(line, sizeof(line), reinterpret_cast<FILE*>(handle))) return -1;
    auto cls = env->GetObjectClass(entry);
    std::istringstream input(line);
    for (auto field : {"name", "dir", "fstype", "opts"}) {
        std::string value;
        if (!(input >> value)) return -1;
        auto data = bytes(env, value.data(), value.size());
        if (!data) return -1;
        env->SetObjectField(entry, env->GetFieldID(cls, field, "[B"), data);
        env->DeleteLocalRef(data);
    }
    return 0;
}

void end_mounts(JNIEnv*, jclass, jlong handle) {
    fclose(reinterpret_cast<FILE*>(handle));
}
}  // namespace
bool register_nio_paths(JNIEnv* env, void* handle) {
    original_statvfs = reinterpret_cast<decltype(original_statvfs)>(
        dlsym(handle, "Java_sun_nio_fs_UnixNativeDispatcher_statvfs0"));
    auto type = env->FindClass("sun/nio/fs/UnixNativeDispatcher");
    if (!type || !original_statvfs) return false;
#define NIO(key, sig, fn)                                                                          \
    { const_cast<char*>(key), const_cast<char*>(sig), reinterpret_cast<void*>(&fn) }
    const JNINativeMethod methods[] = {
        NIO("getcwd", "()[B", cwd),
        NIO("open0", "(JII)I", open_file),
        NIO("openat0", "(IJII)I", open_at),
        NIO("fopen0", "(JJ)J", stream),
        NIO("opendir0", "(J)J", directory),
        NIO("link0", "(JJ)V", deny_link),
        NIO("symlink0", "(JJ)V", make_symlink),
        NIO("mknod0", "(JIJ)V", deny_node),
        NIO("chown0", "(JII)V", deny_owner),
        NIO("lchown0", "(JII)V", deny_owner),
        NIO("unlink0", "(J)V", remove_file),
        NIO("unlinkat0", "(IJI)V", unlink_at),
        NIO("rename0", "(JJ)V", move),
        NIO("renameat0", "(IJIJ)V", rename_at),
        NIO("mkdir0", "(JI)V", make_dir),
        NIO("rmdir0", "(J)V", remove_dir),
        NIO("chmod0", "(JI)V", permission),
        NIO("utimes0", "(JJJ)V", set_time),
        NIO("readlink0", "(J)[B", link_target),
        NIO("realpath0", "(J)[B", real_path),
        NIO("access0", "(JI)V", check),
        NIO("exists0", "(J)Z", exists),
        NIO("stat1", "(J)I", mode),
        NIO("stat0", "(JLsun/nio/fs/UnixFileAttributes;)V", stat_file),
        NIO("lstat0", "(JLsun/nio/fs/UnixFileAttributes;)V", stat_link),
        NIO("fstat", "(ILsun/nio/fs/UnixFileAttributes;)V", stat_descriptor),
        NIO("fstatat0", "(IJILsun/nio/fs/UnixFileAttributes;)V", stat_at),
        NIO("statvfs0", "(JLsun/nio/fs/UnixFileStoreAttributes;)V", stat_store),
        NIO("pathconf0", "(JI)J", path_conf)};
    // FileSystems.getFileStores() has its own path reader for /proc/mounts.
    const JNINativeMethod mounts[] = {
#ifdef __APPLE__
        NIO("init", "()V", init_mounts),
#endif
        NIO("setmntent0", "(JJ)J", stream),
        NIO("getmntent0", "(JLsun/nio/fs/UnixMountEntry;JI)I", mount_entry),
        NIO("endmntent", "(J)V", end_mounts),
    };
#undef NIO
    if (env->RegisterNatives(type, methods, std::size(methods)) != JNI_OK) return false;
    auto linux_dispatcher = env->FindClass("sun/nio/fs/LinuxNativeDispatcher");
    return linux_dispatcher && env->RegisterNatives(linux_dispatcher, mounts, std::size(mounts)) == JNI_OK;
}
}  // namespace artlet::runtime::art
