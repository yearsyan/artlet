// Copyright 2024 The Android Open Source Project
// SPDX-License-Identifier: Apache-2.0
// Port of surface_control_input_receiver.cpp. AOSP owns the Looper,
// Choreographer and input event objects. A per-window host route replaces
// the WMS InputChannel grant and forwards events to the requested looper.
#include "guest/ndk/ndk_apis.hpp"
#include "graphics/host_surface_registry.hpp"

#include <atomic>
#include <deque>
#include <fcntl.h>
#include <jni.h>
#include <memory>
#include <mutex>
#include <sys/socket.h>
#include <unordered_map>
#include <unistd.h>

namespace artlet::guest {
namespace {
using Id = uintptr_t;
using Graph = gfx::HostSurfaceRegistry;
using Callback = bool (*)(void*, void*);
struct Callbacks {
    void* context;
    Callback motion = nullptr, key = nullptr;
};
using Listener = std::shared_ptr<Callbacks>;
template<typename Fn> Fn api(const char* name) {
    return reinterpret_cast<Fn>(ndk_android_symbol(name));
}
JavaVM* vm = nullptr;
jclass token_type;
jmethodID make_token, local_motion, recycle;
jfieldID token_id;

struct Env {
    JNIEnv* env = nullptr;
    bool attached = false;
    Env() {
        if (vm && vm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6) == JNI_EDETACHED)
            attached = vm->AttachCurrentThread(reinterpret_cast<void**>(&env), nullptr) == JNI_OK;
    }
    ~Env() { if (attached) vm->DetachCurrentThread(); }
};

struct Token {
    std::atomic<int> refs{1};
    jobject object;
    Id id;
};
Token* from_java(JNIEnv* env, jobject obj) {
    if (!obj || !env->IsInstanceOf(obj, token_type)) return nullptr;
    auto ref = env->NewGlobalRef(obj);
    if (!ref) return nullptr;
    return new Token{1, ref, Id(env->GetLongField(obj, token_id))};
}
void release_token(Token* token) {
    if (token && --token->refs == 0) {
        Env scope;
        if (scope.env) scope.env->DeleteGlobalRef(token->object);
        delete token;
    }
}
struct Event {
    void* input;
    bool key;
    bool move;
};
void discard(void* event) {
    api<void (*)(void*)>("AInputEvent_release")(event);
}

struct Receiver {
    Id root, surface;
    Token* token = nullptr;
    std::weak_ptr<Callbacks> callbacks;
    void* looper = nullptr;
    void* choreographer = nullptr;
    int channel[2]{-1, -1};
    bool pending = false;
    std::deque<Event> events;

    ~Receiver() {
        for (auto& event : events) discard(event.input);
        if (channel[0] >= 0) close(channel[0]);
        if (channel[1] >= 0) close(channel[1]);
        if (looper) api<void (*)(void*)>("ALooper_release")(looper);
        if (surface) Graph::instance().release_surface_control(surface);
        release_token(token);
    }
};
struct Window { Id host, captured = 0, focus = 0; };
std::mutex mu;
Id next_id = 1;
std::unordered_map<Id, Window> windows;
std::unordered_map<Id, std::shared_ptr<Receiver>> receivers;

std::shared_ptr<Receiver> lookup(Id id) {
    auto it = receivers.find(id);
    return it == receivers.end() ? nullptr : it->second;
}

// The callback owns its AInputEvent. Never call guest code while holding
// the routing lock: release() inside a callback is legal.
void drain(Id id, bool vsync) {
    std::unique_lock guard(mu);
    auto r = lookup(id);
    if (!r) return;
    if (vsync) r->pending = false;
    while (!r->events.empty() && receivers.contains(id)) {
        if (!windows.contains(r->root)) return;
        if (r->choreographer && !vsync && r->events.front().move &&
            r->events.back().move) {
            if (r->pending) return;
            r->pending = true;
            guard.unlock();
            using Post = void (*)(void*, void (*)(int64_t, void*), void*);
            api<Post>("AChoreographer_postFrameCallback64")(r->choreographer,
                [](int64_t, void* data) { drain(Id(data), true); }, reinterpret_cast<void*>(id));
            return;
        }
        auto event = r->events.front();
        r->events.pop_front();
        auto listener = r->callbacks.lock();
        auto callback = listener ? (event.key ? listener->key : listener->motion) : nullptr;
        guard.unlock();
        if (callback) callback(listener->context, event.input);
        else discard(event.input);
        guard.lock();
    }
}

int ready(int fd, int, void* data) {
    char buf[32];
    while (recv(fd, buf, sizeof(buf), MSG_DONTWAIT) > 0) {}
    drain(Id(data), false);
    std::lock_guard guard(mu);
    return receivers.contains(Id(data)) ? 1 : 0;
}

Id create(void* looper, void* choreographer, Token* host, Id surface, const Listener* callbacks) {
    if (!looper || !host || !surface || !callbacks ||
        !ndk_android_symbol("ALooper_addFd") || !ndk_android_symbol("AInputEvent_release"))
        return 0;
    Env scope;
    if (!scope.env) return 0;
    auto java = scope.env->NewObject(token_type, make_token);
    if (!java) return 0;
    auto r = std::make_shared<Receiver>();
    r->token = from_java(scope.env, java);
    scope.env->DeleteLocalRef(java);
    if (!r->token) return 0;
    r->callbacks = *callbacks;
    r->surface = Graph::instance().copy_surface_control(surface);
    if (!r->surface || socketpair(AF_UNIX, SOCK_STREAM, 0, r->channel)) return 0;
    for (int fd : r->channel)
        if (fcntl(fd, F_SETFD, FD_CLOEXEC) || fcntl(fd, F_SETFL, O_NONBLOCK)) return 0;
    r->choreographer = choreographer;
    r->looper = looper;
    api<void (*)(void*)>("ALooper_acquire")(looper);
    std::lock_guard guard(mu);
    for (auto& [root, window] : windows) if (window.host == host->id) r->root = root;
    for (auto& [id, parent] : receivers) if (parent->token->id == host->id) r->root = parent->root;
    if (!r->root || !windows.contains(r->root)) return 0;
    Id id = next_id++;
    using Add = int (*)(void*, int, int, int, int (*)(int, int, void*), void*);
    if (api<Add>("ALooper_addFd")(looper, r->channel[0], -2, 1, ready,
                                  reinterpret_cast<void*>(id)) != 1) return 0;
    receivers.emplace(id, std::move(r));
    return id;
}

void release(Id id) {
    std::unique_lock guard(mu);
    auto node = receivers.extract(id);
    if (!node) return;
    auto& r = node.mapped();
    if (auto it = windows.find(r->root); it != windows.end()) {
        if (it->second.captured == id) it->second.captured = 0;
        if (it->second.focus == id) it->second.focus = 0;
    }
    guard.unlock();
    api<int (*)(void*, int)>("ALooper_removeFd")(r->looper, r->channel[0]);
}

jboolean dispatch(JNIEnv* env, jclass cls, jlong root, jobject event, jint action, jfloat x, jfloat y) {
    const bool key = action < 0;
    const bool continuation = action == 1 || action == 2 || action == 3 || action == 5 || action == 6;
    std::unique_lock guard(mu);
    auto it = windows.find(root);
    if (it == windows.end() || receivers.empty()) return JNI_FALSE;
    auto& window = it->second;
    if (action == 0) window.captured = 0;
    Id target = 0;
    Graph::InputTarget best{};
    for (auto& [id, r] : receivers) {
        auto listener = r->callbacks.lock();
        if (r->root != Id(root) || !listener || !(key ? listener->key : listener->motion)) continue;
        if (continuation && window.captured != id) continue;
        Graph::InputTarget t;
        if (!Graph::instance().input_target(root, r->surface, x, y, !key && !continuation, &t)) continue;
        if (!target || (key && id == window.focus) ||
            std::tie(t.z, t.order, id) > std::tie(best.z, best.order, target)) {
            target = id;
            best = t;
        }
        if (key && target == window.focus) break;
    }
    if (action == 1 || action == 3) window.captured = 0;
    if (!target) return JNI_FALSE;
    if (action == 0) window.captured = window.focus = target;
    auto r = lookup(target);
    guard.unlock();
    using Convert = void* (*)(JNIEnv*, jobject);
    void* copy;
    if (key) copy = api<Convert>("AKeyEvent_fromJava")(env, event);
    else {
        auto local = env->CallStaticObjectMethod(cls, local_motion, event, best.x, best.y, best.sx, best.sy);
        if (!local || env->ExceptionCheck()) return JNI_FALSE;
        copy = api<Convert>("AMotionEvent_fromJava")(env, local);
        env->CallVoidMethod(local, recycle);
        env->DeleteLocalRef(local);
    }
    if (!copy) return JNI_FALSE;
    guard.lock();
    if (!receivers.contains(target)) { discard(copy); return JNI_FALSE; }
    if (r->events.empty() && send(r->channel[1], "x", 1, MSG_NOSIGNAL) != 1) {
        discard(copy);
        return JNI_FALSE;
    }
    r->events.push_back({copy, key, action == 2});
    // A non-MOVE flushes pending batched moves before the gesture ends.
    if (action != 2 && r->pending) (void)send(r->channel[1], "x", 1, MSG_NOSIGNAL);
    return JNI_TRUE;
}

void attach(JNIEnv* env, jclass, jlong root, jobject token) {
    auto id = env->GetLongField(token, token_id);
    std::lock_guard guard(mu);
    windows[root] = {Id(id)};
}
void detach(JNIEnv*, jclass, jlong root) {
    std::lock_guard guard(mu);
    windows.erase(root);
}
jboolean has_channels(JNIEnv*, jclass) {
#ifdef __APPLE__
    return JNI_FALSE;
#else
    return JNI_TRUE;
#endif
}
}  // namespace

bool install_input_receivers(JNIEnv* env) {
    env->GetJavaVM(&vm);
    auto cls = env->FindClass("dev/artlet/window/HostInputReceiver");
    if (!cls) return false;
    token_type = static_cast<jclass>(env->NewGlobalRef(env->FindClass("android/window/InputTransferToken")));
    token_id = env->GetFieldID(token_type, "mNativeObject", "J");
    make_token = env->GetMethodID(token_type, "<init>", "()V");
    local_motion = env->GetStaticMethodID(cls, "localMotion",
            "(Landroid/view/MotionEvent;FFFF)Landroid/view/MotionEvent;");
    recycle = env->GetMethodID(env->FindClass("android/view/MotionEvent"), "recycle", "()V");
    if (env->ExceptionCheck()) return false;
    auto method = [](const char* n, const char* sig, auto fn) {
        return JNINativeMethod{const_cast<char*>(n), const_cast<char*>(sig), reinterpret_cast<void*>(fn)};
    };
    const JNINativeMethod methods[] = {
        method("nativeHasChannels", "()Z", has_channels),
        method("nativeAttach", "(JLjava/lang/Object;)V", attach),
        method("nativeDetach", "(J)V", detach),
        method("nativeDispatch", "(JLandroid/view/InputEvent;IFF)Z", dispatch),
    };
    return env->RegisterNatives(cls, methods, std::size(methods)) == 0;
}

void register_ndk_input_receiver_symbols(const std::function<void(const char*, void*)>& add) {
    auto reg = [&](const char* name, auto fn) { add(name, reinterpret_cast<void*>(+fn)); };
    reg("AInputTransferToken_fromJava", from_java);
    reg("AInputTransferToken_toJava", [](JNIEnv* env, Token* token) -> jobject {
        return token ? env->NewLocalRef(token->object) : nullptr;
    });
    reg("AInputTransferToken_release", release_token);
    reg("AInputReceiverCallbacks_create", [](void* ctx) {
        return new Listener(std::make_shared<Callbacks>(Callbacks{ctx}));
    });
    reg("AInputReceiverCallbacks_release", [](Listener* cb) { delete cb; });
    reg("AInputReceiverCallbacks_setMotionEventCallback", [](Listener* cb, Callback fn) {
        std::lock_guard guard(mu);
        (*cb)->motion = fn;
    });
    reg("AInputReceiverCallbacks_setKeyEventCallback", [](Listener* cb, Callback fn) {
        std::lock_guard guard(mu);
        (*cb)->key = fn;
    });
    reg("AInputReceiver_createUnbatchedInputReceiver", [](void* loop, Token* token, Id sc, Listener* cb) {
        return create(loop, nullptr, token, sc, cb);
    });
    reg("AInputReceiver_createBatchedInputReceiver", [](void* choreo, Token* token, Id sc, Listener* cb) {
        auto current = api<void* (*)()>("ALooper_forThread");
        return choreo && current ? create(current(), choreo, token, sc, cb) : Id(0);
    });
    reg("AInputReceiver_getInputTransferToken", [](Id id) -> Token* {
        std::lock_guard guard(mu);
        auto r = lookup(id);
        if (!r) return nullptr;
        ++r->token->refs;
        return r->token;
    });
    reg("AInputReceiver_release", release);
}
}  // namespace artlet::guest
