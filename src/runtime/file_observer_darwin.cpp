#include "platform/app_paths.hpp"
#include "runtime/file_observer_darwin.hpp"
#include "runtime/darwin_os.hpp"

#include <dirent.h>
#include <fcntl.h>
#include <sys/event.h>
#include <sys/param.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

namespace artlet::runtime::art {
namespace {

// android.os.FileObserver uses the Linux inotify ABI, including IN_ISDIR.
constexpr jint kModify = 0x002, kAttrib = 0x004;
constexpr jint kCloseWrite = 0x008, kCloseNoWrite = 0x010;
constexpr jint kMovedFrom = 0x040, kMovedTo = 0x080, kCreate = 0x100, kDelete = 0x200;
constexpr jint kDeleteSelf = 0x400, kMoveSelf = 0x800, kIsDir = 0x40000000;
constexpr size_t kChildFdLimit = 64;
constexpr auto kRescanInterval = std::chrono::milliseconds(200);
constexpr uint32_t kChanges = NOTE_WRITE | NOTE_EXTEND | NOTE_ATTRIB | NOTE_LINK;
constexpr uint32_t kLifetime = NOTE_DELETE | NOTE_RENAME | NOTE_REVOKE;

struct Fd {
    int value;
    explicit Fd(int fd) : value(fd) {}
    Fd(const Fd&) = delete;
    Fd(Fd&& other) noexcept : value(std::exchange(other.value, -1)) {}
    ~Fd() {
        if (value >= 0) ::close(value);
    }
};

using Identity = std::pair<dev_t, ino_t>;

struct File {
    Identity id;
    mode_t mode;
    uid_t uid;
    gid_t gid;
    off_t size;
    timespec modified;

    explicit File(const struct stat& s)
        : id(s.st_dev, s.st_ino), mode(s.st_mode), uid(s.st_uid), gid(s.st_gid), size(s.st_size),
          modified(s.st_mtimespec) {}
    bool directory() const { return S_ISDIR(mode); }
    bool changed(const File& old) const {
        return size != old.size || modified.tv_sec != old.modified.tv_sec ||
               modified.tv_nsec != old.modified.tv_nsec;
    }
    bool attributes_changed(const File& old) const {
        return mode != old.mode || uid != old.uid || gid != old.gid;
    }
};

using Snapshot = std::map<std::string, File>;
struct Watch {
    jint id;
    jint mask;
    Fd root;
    File file;
    Snapshot children;
    std::map<Identity, Fd> monitors;
    bool rescan = false;

    bool needs_snapshot() const {
        return file.directory() &&
               (mask & (kCreate | kDelete | kMovedFrom | kMovedTo | kModify | kAttrib));
    }
};

struct Event {
    jint id;
    jint mask;
    std::string name;  // Empty for events on the watched inode itself.
};
using Events = std::vector<Event>;

void emit(
    Events& batch, const Watch& watch, jint mask, const File& file, const std::string& name = {}) {
    if (watch.mask & mask) {
        batch.push_back({watch.id, mask | (file.directory() ? kIsDir : 0), name});
    }
}

bool subscribe(int queue, int fd, jint id, uint32_t flags) {
    struct kevent change;
    EV_SET(&change, fd, EVFILT_VNODE, EV_ADD | EV_CLEAR, flags, 0,
           reinterpret_cast<void*>(static_cast<uintptr_t>(id)));
    return kevent(queue, &change, 1, nullptr, 0, nullptr) == 0;
}

bool snapshot(int root, Snapshot& files) {
    // Open a fresh directory stream at the watched vnode, even after a MOVE_SELF.
    int fd = openat(root, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) return false;
    std::unique_ptr<DIR, decltype(&closedir)> dir(fdopendir(fd), closedir);
    if (!dir) {
        close(fd);
        return false;
    }
    for (;;) {
        errno = 0;
        auto* entry = readdir(dir.get());
        if (!entry) return errno == 0;
        std::string name(entry->d_name);
        if (name == "." || name == "..") continue;
        struct stat st{};
        if (fstatat(root, name.c_str(), &st, AT_SYMLINK_NOFOLLOW) == 0) {
            files.emplace(std::move(name), File(st));
        } else if (errno != ENOENT) {
            return false;  // Never publish mass deletions from a partial scan.
        }
    }
}

// Pair both ends of a rename before applying each observer's mask. A single
// rename may dirty two directories or atomically replace an existing file.
struct Names {
    struct Entry {
        const Watch& watch;
        std::string name;
        File file;
    };
    std::multimap<Identity, Entry> removed;
    std::vector<Entry> added;

    void dispatch(Events& batch) {
        for (const auto& [watch, name, file] : added) {
            auto from = removed.find(file.id);
            if (from == removed.end()) {
                emit(batch, watch, kCreate, file, name);
                if (S_ISREG(file.mode) && file.size > 0) emit(batch, watch, kModify, file, name);
            } else {
                emit(batch, from->second.watch, kMovedFrom, file, from->second.name);
                emit(batch, watch, kMovedTo, file, name);
                removed.erase(from);
            }
        }
        for (const auto& [id, entry] : removed) {
            if (!entry.watch.children.contains(entry.name)) {
                emit(batch, entry.watch, kDelete, entry.file, entry.name);
            }
        }
    }
};

struct Queue {
    Fd fd{kqueue()};
    jint next_id = 0;
    std::map<jint, Watch> watches;
    Events pending;
    std::chrono::steady_clock::time_point next_scan{};

    void update_mask(JNIEnv* env) const {
        jint mask = 0;
        for (const auto& [id, watch] : watches)
            mask |= watch.mask;
        set_file_observer_mask(env, mask);
    }

    bool signal(bool install = false) const {
        struct kevent change;
        EV_SET(&change, 1, EVFILT_USER, install ? EV_ADD | EV_CLEAR : 0, install ? 0 : NOTE_TRIGGER,
               0, nullptr);
        int rc;
        do {
            rc = kevent(fd.value, &change, 1, nullptr, 0, nullptr);
        } while (rc < 0 && errno == EINTR);
        return rc == 0;
    }

    // A directory vnode only signals changes to its list of names. Follow files
    // separately for MODIFY/ATTRIB and bound FD use for large cache directories.
    void monitor(Watch& watch) {
        if (!(watch.mask & (kModify | kAttrib))) return;
        size_t used = 0;
        for (const auto& [id, other] : watches)
            used += other.monitors.size();
        std::map<Identity, Fd> previous;
        previous.swap(watch.monitors);
        used -= previous.size();
        watch.rescan = false;
        for (const auto& [name, file] : watch.children) {
            if (!S_ISREG(file.mode) && !(file.directory() && (watch.mask & kAttrib))) continue;
            if (watch.monitors.contains(file.id)) continue;
            if (auto handle = previous.extract(file.id); !handle.empty()) {
                watch.monitors.insert(std::move(handle));
            } else {
                if (used + watch.monitors.size() >= kChildFdLimit) {
                    watch.rescan = true;
                    continue;
                }
                Fd child(
                    openat(watch.root.value, name.c_str(), O_EVTONLY | O_NOFOLLOW | O_CLOEXEC));
                struct stat st{};
                if (child.value < 0 ||
                    !subscribe(fd.value, child.value, watch.id,
                               file.directory() ? NOTE_ATTRIB : kChanges) ||
                    fstat(child.value, &st) || File(st).id != file.id) {
                    watch.rescan = true;
                    continue;
                }
                // Catch a write between taking the snapshot and arming EVFILT_VNODE.
                if (File(st).changed(file) || File(st).attributes_changed(file))
                    watch.rescan = true;
                watch.monitors.emplace(file.id, std::move(child));
            }
        }
    }

    jint add(const char* path, jint mask) {
        Fd root(open(path, O_EVTONLY | O_CLOEXEC));
        struct stat st{};
        if (root.value < 0 || fstat(root.value, &st) || next_id == INT32_MAX) return -1;
        jint id = ++next_id;
        if (!subscribe(fd.value, root.value, id, kChanges | kLifetime)) return -1;
        Watch watch{id, mask, std::move(root), File(st), {}, {}};
        if (watch.needs_snapshot() && !snapshot(watch.root.value, watch.children)) return -1;
        auto& inserted = watches.emplace(id, std::move(watch)).first->second;
        monitor(inserted);
        if (inserted.rescan) signal();
        return id;
    }

    void refresh(Watch& watch, Names& names, Events& batch) {
        struct stat root{};
        Snapshot now;
        if (fstat(watch.root.value, &root) || !snapshot(watch.root.value, now)) {
            watch.rescan = true;
            return;
        }
        watch.file = File(root);
        for (const auto& [name, old] : watch.children) {
            auto it = now.find(name);
            if (it == now.end() || it->second.id != old.id) {
                names.removed.emplace(old.id, Names::Entry{watch, name, old});
            }
        }
        for (const auto& [name, file] : now) {
            auto old = watch.children.find(name);
            if (old == watch.children.end() || old->second.id != file.id) {
                names.added.push_back({watch, name, file});
                continue;
            }
            if (S_ISREG(file.mode) && file.changed(old->second))
                emit(batch, watch, kModify, file, name);
            if (file.attributes_changed(old->second)) emit(batch, watch, kAttrib, file, name);
        }
        watch.children = std::move(now);
        watch.rescan = false;
        monitor(watch);
    }

    void collect(const struct kevent* changes, int count, Events& batch) {
        batch.swap(pending);
        std::map<jint, uint32_t> dirty;
        bool names_changed = false;
        for (int i = 0; i < count; ++i) {
            const auto& change = changes[i];
            if (change.filter != EVFILT_VNODE) continue;
            auto id = static_cast<jint>(reinterpret_cast<uintptr_t>(change.udata));
            auto it = watches.find(id);
            if (it == watches.end()) continue;  // stopWatching raced with kevent.
            auto& flags = dirty[id];
            if (change.ident == static_cast<uintptr_t>(it->second.root.value)) {
                flags |= change.fflags;
                if (it->second.file.directory() && (flags & NOTE_WRITE)) names_changed = true;
            }
        }
        auto now = std::chrono::steady_clock::now();
        for (const auto& [id, watch] : watches) {
            if (watch.rescan && now >= next_scan) dirty.try_emplace(id);
            // The second directory's notification may still be queued.
            if (names_changed && watch.needs_snapshot() && !dirty.contains(id)) {
                struct stat st{};
                if (!fstat(watch.root.value, &st) && File(st).changed(watch.file))
                    dirty.try_emplace(id);
            }
        }
        if (now >= next_scan) next_scan = now + kRescanInterval;
        Names names;
        for (const auto& [id, flags] : dirty) {
            auto& watch = watches.at(id);
            if (flags & NOTE_RENAME) emit(batch, watch, kMoveSelf, watch.file);
            if (flags & (NOTE_DELETE | NOTE_REVOKE)) {
                emit(batch, watch, kDeleteSelf, watch.file);
                watches.erase(id);
                continue;
            }
            if (flags & (NOTE_ATTRIB | NOTE_LINK)) emit(batch, watch, kAttrib, watch.file);
            if (watch.file.directory()) {
                if (watch.needs_snapshot()) refresh(watch, names, batch);
            } else if (flags & (NOTE_WRITE | NOTE_EXTEND)) {
                emit(batch, watch, kModify, watch.file);
            }
        }
        names.dispatch(batch);
    }
};

// Android has one ObserverThread per process. It owns the queue while blocked
// in kevent, so shutdown can detach it without closing a possibly reused FD.
std::mutex mutex;
std::shared_ptr<Queue> active;
jmethodID on_event;

jint init(JNIEnv*, jobject) {
    auto queue = std::make_shared<Queue>();
    if (queue->fd.value < 0 || !queue->signal(true)) return -1;
    std::lock_guard lock(mutex);
    active = queue;
    return queue->fd.value;
}

void start(JNIEnv* env, jobject, jint fd, jobjectArray paths, jint mask, jintArray ids) {
    jsize count = std::min(env->GetArrayLength(paths), env->GetArrayLength(ids));
    for (jsize i = 0; i < count; ++i) {
        auto path = static_cast<jstring>(env->GetObjectArrayElement(paths, i));
        if (!path) return;
        const char* name = env->GetStringUTFChars(path, nullptr);
        if (!name) return;
        jint id = -1;
        {
            std::lock_guard lock(mutex);
            auto file = vfs::paths::resolve(AT_FDCWD, name);
            if (!file.empty() && active && active->fd.value == fd)
                id = active->add(file.c_str(), mask);
        }
        env->ReleaseStringUTFChars(path, name);
        env->DeleteLocalRef(path);
        env->SetIntArrayRegion(ids, i, 1, &id);
        if (env->ExceptionCheck()) return;
    }
    std::lock_guard lock(mutex);
    if (active && active->fd.value == fd) active->update_mask(env);
}

void stop(JNIEnv* env, jobject, jint fd, jintArray ids) {
    std::vector<jint> values(env->GetArrayLength(ids));
    if (values.empty()) return;
    env->GetIntArrayRegion(ids, 0, values.size(), values.data());
    if (env->ExceptionCheck()) return;
    std::lock_guard lock(mutex);
    if (!active || active->fd.value != fd) return;
    for (auto id : values)
        active->watches.erase(id);
    active->update_mask(env);
}

void observe(JNIEnv* env, jobject self, jint fd) {
    std::shared_ptr<Queue> queue;
    for (;;) {
        bool timed = false;
        {
            std::lock_guard lock(mutex);
            if (!active || active->fd.value != fd) return;
            queue = active;
            for (const auto& [id, watch] : queue->watches)
                timed |= watch.rescan;
        }
        struct kevent changes[64];
        constexpr timespec interval{
            0, std::chrono::duration_cast<std::chrono::nanoseconds>(kRescanInterval).count()};
        int n = kevent(fd, nullptr, 0, changes, 64, timed ? &interval : nullptr);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) return;
        Events batch;
        {
            std::lock_guard lock(mutex);
            if (active != queue) return;
            auto before = queue->watches.size();
            queue->collect(changes, n, batch);
            if (before != queue->watches.size()) queue->update_mask(env);
        }
        // Callbacks can stop or replace their own watch.
        for (const auto& event : batch) {
            jstring path = event.name.empty() ? nullptr : env->NewStringUTF(event.name.c_str());
            if (!event.name.empty() && !path) return;
            env->CallVoidMethod(self, on_event, event.id, event.mask, path);
            if (path) env->DeleteLocalRef(path);
            if (env->ExceptionCheck()) {
                env->ExceptionDescribe();
                env->ExceptionClear();
            }
        }
    }
}

// A Java close may release and reuse the descriptor before it returns. Keep
// only the watch IDs and names on this thread until libcore confirms success.
thread_local Events closing;

void publish(Events& events) {
    if (!active || events.empty()) return;
    bool wake = active->pending.empty();
    for (auto& event : events) {
        if (active->pending.size() >= 16384) break;
        if (!active->pending.empty()) {
            const auto& last = active->pending.back();
            if (last.id == event.id && last.name == event.name && last.mask == event.mask) continue;
        }
        active->pending.push_back(std::move(event));
    }
    if (wake) active->signal();
}

}  // namespace

bool record_file_event(int fd, jint mask) {
    bool close = mask == (kCloseWrite | kCloseNoWrite);
    if (close) closing.clear();
    if (fd < 0) return false;
    struct stat st{};
    if (fstat(fd, &st) || (!S_ISREG(st.st_mode) && !S_ISDIR(st.st_mode))) return false;
    File file(st);
    if (close) {
        int flags = fcntl(fd, F_GETFL);
        if (flags < 0) return false;
        mask = (flags & O_ACCMODE) == O_RDONLY ? kCloseNoWrite : kCloseWrite;
    }

    // Match by inode. F_GETPATH also follows the current name of a renamed
    // file and resolves /var and /private/var to the same directory.
    char path[MAXPATHLEN];
    Identity parent{};
    std::string name;
    if (fcntl(fd, F_GETPATH, path) == 0) {
        std::string full(path);
        size_t slash = full.rfind('/');
        if (slash != std::string::npos && !stat(full.substr(0, slash ? slash : 1).c_str(), &st)) {
            parent = File(st).id;
            name = full.substr(slash + 1);
        }
    }
    Events events;
    std::lock_guard lock(mutex);
    if (!active) return false;
    for (auto& [id, watch] : active->watches) {
        if (!(watch.mask & mask)) continue;
        if (watch.file.id == file.id) {
            emit(events, watch, mask, file);
        } else if (!name.empty() && watch.file.id == parent) {
            auto current = watch.children.find(name);
            if (watch.needs_snapshot() &&
                (current == watch.children.end() || current->second.id != file.id)) {
                Names names;
                active->refresh(watch, names, events);
                names.dispatch(events);  // Deliver CREATE before OPEN.
            } else if (mask == kCloseWrite && (watch.mask & kModify) && S_ISREG(file.mode) &&
                       file.changed(current->second)) {
                // libcore may close before the child vnode notification is consumed.
                // Advance only the data fields so a pending ATTRIB is still delivered.
                current->second.modified = file.modified;
                current->second.size = file.size;
                emit(events, watch, kModify, file, name);
            }
            emit(events, watch, mask, file, name);
        }
    }
    if (events.empty()) return false;
    if (close)
        closing = std::move(events);
    else
        publish(events);
    return true;
}

void finish_file_close() {
    std::lock_guard lock(mutex);
    publish(closing);
    closing.clear();
}

bool wake_file_observer(int fd) {
    std::lock_guard lock(mutex);
    if (!active || (fd >= 0 && active->fd.value != fd) || !active->signal()) return false;
    active.reset();
    return true;
}

bool register_file_observer_natives(JNIEnv* env, std::string* error) {
    jclass cls = env->FindClass("android/os/FileObserver$ObserverThread");
    if (!cls) {
        env->ExceptionClear();  // Bare libcore runtime pack.
        return true;
    }
    on_event = env->GetMethodID(cls, "onEvent", "(IILjava/lang/String;)V");
    static const JNINativeMethod methods[] = {
        {const_cast<char*>("init"), const_cast<char*>("()I"), reinterpret_cast<void*>(&init)},
        {const_cast<char*>("observe"), const_cast<char*>("(I)V"),
         reinterpret_cast<void*>(&observe)},
        {const_cast<char*>("startWatching"), const_cast<char*>("(I[Ljava/lang/String;I[I)V"),
         reinterpret_cast<void*>(&start)},
        {const_cast<char*>("stopWatching"), const_cast<char*>("(I[I)V"),
         reinterpret_cast<void*>(&stop)},
    };
    bool ok = on_event && env->RegisterNatives(cls, methods, std::size(methods)) == JNI_OK;
    env->DeleteLocalRef(cls);
    if (!ok) {
        if (env->ExceptionCheck()) {
            env->ExceptionDescribe();
            env->ExceptionClear();
        }
        if (error) *error = "Cannot register macOS FileObserver";
    }
    return ok;
}

}  // namespace artlet::runtime::art
