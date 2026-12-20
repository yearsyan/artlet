// SPDX-License-Identifier: Apache-2.0
// NDK storage_manager.cpp and obb.cpp over Artlet's per-app read-only volumes.
#include "guest/ndk/ndk_apis.hpp"
#include "platform/obb.hpp"

#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <set>
#include <thread>

namespace artlet::guest {
namespace {
namespace obb = artlet::vfs::obb;
using Callback = void (*)(const char*, int32_t, void*);
struct Job {
    std::string name;
    bool mount, keyed;
    Callback done;
    void* data;
};

struct Queue {
    std::mutex mu;
    std::condition_variable cv;
    std::deque<Job> jobs;
    bool closed = false;

    void run() {
        std::unique_lock guard(mu);
        for (;;) {
            cv.wait(guard, [&] { return closed || !jobs.empty(); });
            if (jobs.empty()) return;
            auto job = std::move(jobs.front());
            jobs.pop_front();
            guard.unlock();
            int status = job.mount ? obb::mount(job.name, job.keyed) : obb::unmount(job.name);
            if (job.done) job.done(job.name.c_str(), status, job.data);
            guard.lock();
        }
    }
};

struct Storage {
    std::shared_ptr<Queue> q = std::make_shared<Queue>();
    std::thread worker;
    std::set<std::string> returned_paths;
    void post(Job job) {
        std::lock_guard guard(q->mu);
        if (!worker.joinable()) worker = std::thread([queue = q] { queue->run(); });
        q->jobs.push_back(std::move(job));
        q->cv.notify_one();
    }
    ~Storage() {
        if (!worker.joinable()) return;
        {
            std::lock_guard guard(q->mu);
            q->closed = true;
            q->cv.notify_one();
        }
        // The app can release the manager from inside its own callback.
        if (worker.get_id() == std::this_thread::get_id()) worker.detach();
        else worker.join();
    }
};
}  // namespace

void register_ndk_storage_symbols(const std::function<void(const char*, void*)>& add) {
    auto reg = [&](const char* name, auto fn) { add(name, reinterpret_cast<void*>(+fn)); };
    reg("AObbScanner_getObbInfo", [](const char* name) {
        auto info = obb::scan(name);
        return info ? new obb::Info(std::move(*info)) : nullptr;
    });
    reg("AObbInfo_getPackageName", [](obb::Info* info) { return info ? info->package.c_str() : nullptr; });
    reg("AObbInfo_getVersion", [](obb::Info* info) { return info ? info->version : -1; });
    reg("AObbInfo_getFlags", [](obb::Info* info) { return info ? info->flags : 0; });
    reg("AObbInfo_delete", [](obb::Info* info) { delete info; });
    reg("AStorageManager_new", [] { return new Storage; });
    reg("AStorageManager_delete", [](Storage* mgr) { delete mgr; });
    reg("AStorageManager_mountObb", [](Storage* mgr, const char* path, const char* key,
                                       Callback cb, void* context) {
        if (mgr && path) mgr->post({path, true, key && *key, cb, context});
    });
    reg("AStorageManager_unmountObb", [](Storage* mgr, const char* path, int, Callback cb, void* context) {
        if (mgr && path) mgr->post({path, false, false, cb, context});
    });
    reg("AStorageManager_isObbMounted", [](Storage* mgr, const char* path) {
        return int(mgr && path && !obb::mounted(path).empty());
    });
    reg("AStorageManager_getMountedObbPath", [](Storage* mgr, const char* path) -> const char* {
        if (!mgr || !path) return nullptr;
        auto result = obb::mounted(path);
        if (result.empty()) return nullptr;
        std::lock_guard guard(mgr->q->mu);
        return mgr->returned_paths.insert(std::move(result)).first->c_str();
    });
}
}  // namespace artlet::guest
