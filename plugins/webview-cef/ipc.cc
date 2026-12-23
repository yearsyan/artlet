#include "wire.h"
#include <jni.h>

#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <memory>
#include <mutex>
#include <poll.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

extern char** environ;

namespace {
int channel(jlong handle) { return static_cast<int>(handle); }

std::mutex control_mutex;
int control = -1;
pid_t child = -1;
bool retired = false;

#if defined(__linux__)
// Chromium reinitializes Fontconfig in its subprocesses. Give the browser
// tree a private configuration for its lifetime, leaving XDG_DATA_HOME and
// the launcher's font configuration alone.
struct BrowserFonts {
    std::string file, setting;

    static std::string xml(const char* value) {
        std::string text;
        for (; *value; ++value) {
            if (*value == '&') text += "&amp;";
            else if (*value == '<') text += "&lt;";
            else if (*value == '>') text += "&gt;";
            else text += *value;
        }
        return text;
    }

    BrowserFonts() {
        const char* root = std::getenv("ANDROID_ROOT");
        const char* base = std::getenv("FONTCONFIG_FILE");
        if (!base || !*base) base = "/etc/fonts/fonts.conf";
        if (!root || *root != '/' || *base != '/' || access(base, R_OK)) return;
        std::string fonts = std::string(root) + "/fonts";
        if (access(fonts.c_str(), R_OK | X_OK)) return;
        std::string config = "<fontconfig><include>" + xml(base) + "</include><dir>"
                           + xml(fonts.c_str()) + "</dir></fontconfig>\n";
        char path[] = "/tmp/artlet-fonts-XXXXXX";
        int fd = mkostemp(path, O_CLOEXEC);
        if (fd < 0) return;
        ssize_t n;
        do { n = write(fd, config.data(), config.size()); } while (n < 0 && errno == EINTR);
        if (close(fd) || n != static_cast<ssize_t>(config.size())) {
            unlink(path);
            return;
        }
        file = path;
        setting = "FONTCONFIG_FILE=" + file;
    }
    ~BrowserFonts() { if (!file.empty()) unlink(file.c_str()); }
};
std::unique_ptr<BrowserFonts> fonts;
#endif

// The browser is a host program. Do not forward the ART pack's linker paths.
char** browser_env(std::vector<char*>& env) {
#if defined(__linux__)
    if (!fonts) fonts = std::make_unique<BrowserFonts>();
    if (!fonts->setting.empty()) env.push_back(fonts->setting.data());
#endif
    for (char** p = environ; *p; ++p) {
#if defined(__linux__)
        if (!fonts->setting.empty() && !strncmp(*p, "FONTCONFIG_FILE=", 16)) continue;
#endif
        if (strncmp(*p, "LD_", 3) && strncmp(*p, "DYLD_", 5)
                && strncmp(*p, "ARTLET_", 7) && strncmp(*p, "ANDROID_", 8)) {
            env.push_back(*p);
        }
    }
    env.push_back(nullptr);
    return env.data();
}
}  // namespace

static bool launch(JNIEnv* env, jstring path, jbyteArray profile, bool gesture) {
    int pair[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, pair)) return 0;
    fcntl(pair[0], F_SETFD, FD_CLOEXEC);
    fcntl(pair[1], F_SETFD, FD_CLOEXEC);
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawnattr_t attr;
    posix_spawnattr_init(&attr);
    sigset_t empty;
    sigemptyset(&empty);
    posix_spawnattr_setsigmask(&attr, &empty);
    short flags = POSIX_SPAWN_SETSIGMASK;
#if defined(__APPLE__)
    flags |= POSIX_SPAWN_CLOEXEC_DEFAULT;
    for (int i = 0; i < 3; ++i) posix_spawn_file_actions_addinherit_np(&actions, i);
#endif
    posix_spawnattr_setflags(&attr, flags);
    int rc = posix_spawn_file_actions_adddup2(&actions, pair[1], wire::kChildFd);
#if defined(__linux__)
    if (!rc) rc = posix_spawn_file_actions_addclosefrom_np(&actions, wire::kChildFd + 1);
#endif
    const char* program = env->GetStringUTFChars(path, nullptr);
    pid_t pid = -1;
    if (program && !rc) {
        char* args[] = {const_cast<char*>(program), nullptr};
        std::vector<char*> vars;
        rc = posix_spawn(&pid, program, &actions, &attr, args, browser_env(vars));
    }
    if (program) env->ReleaseStringUTFChars(path, program);
    posix_spawn_file_actions_destroy(&actions);
    posix_spawnattr_destroy(&attr);
    close(pair[1]);
    if (rc || pid <= 0) {
        close(pair[0]);
        return 0;
    }
    child = pid;
    control = pair[0];
    const char* diag = std::getenv("ARTLET_WEBVIEW_DIAGNOSTICS");
    if (diag && std::strcmp(diag, "1") == 0)
        std::fputs("[Artlet][CEF] browser process started\n", stderr);
    std::string directory(env->GetArrayLength(profile), 0);
    env->GetByteArrayRegion(profile, 0, directory.size(), reinterpret_cast<jbyte*>(directory.data()));
    unsigned char startup_flags = gesture ? 1u : 0u;
#if defined(__APPLE__)
    const char* mock_kc = std::getenv("ARTLET_WEBVIEW_MOCK_KEYCHAIN");
    const char* headless = std::getenv("ARTLET_HEADLESS");
    if ((mock_kc && std::strcmp(mock_kc, "1") == 0)
            || (headless && std::strcmp(headless, "1") == 0)) {
        startup_flags |= 2u;
    }
#endif
    directory.insert(directory.begin(), static_cast<char>(startup_flags));
    return wire::write(control, directory);
}

extern "C" JNIEXPORT jlong JNICALL
Java_dev_artlet_cef_Channel_start(JNIEnv* env, jclass, jstring path, jbyteArray profile, jboolean gesture) {
    std::lock_guard lock(control_mutex);
    if (retired || !profile) return 0;
    if (child > 0 && waitpid(child, nullptr, WNOHANG) == child) {
        close(control);
        control = -1;
        child = -1;
    }
    if (control < 0 && !launch(env, path, profile, gesture)) return 0;
    int sockets[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sockets)) return 0;
    fcntl(sockets[0], F_SETFD, FD_CLOEXEC);
    fcntl(sockets[1], F_SETFD, FD_CLOEXEC);
    bool sent = wire::endpoint(control, sockets[1]) >= 0;
    // Keep the peer alive until Darwin has installed the descriptor in
    // the browser. No view traffic can precede the handoff.
    pollfd ready{control, POLLIN, 0};
    char ack = 0;
    if (sent) {
        int rc;
        do { rc = poll(&ready, 1, 12000); } while (rc < 0 && errno == EINTR);
        sent = rc > 0 && wire::transfer(control, &ack, 1, false) && ack == 'V';
    }
    close(sockets[1]);
    if (!sent) {
        close(sockets[0]);
        return 0;
    }
    return sockets[0];
}

extern "C" JNIEXPORT jbyteArray JNICALL
Java_dev_artlet_cef_Channel_receive(JNIEnv* env, jclass, jlong handle) {
    std::string message;
    if (!wire::read(channel(handle), message)) return nullptr;
    jbyteArray result = env->NewByteArray(message.size());
    if (result) env->SetByteArrayRegion(result, 0, message.size(),
                                       reinterpret_cast<const jbyte*>(message.data()));
    return result;
}

extern "C" JNIEXPORT jboolean JNICALL
Java_dev_artlet_cef_Channel_send(JNIEnv* env, jclass, jlong handle, jbyteArray packet) {
    jsize size = env->GetArrayLength(packet);
    if (size <= 0 || static_cast<size_t>(size) > wire::kMaxPacket) return false;
    std::string data(size, 0);
    env->GetByteArrayRegion(packet, 0, size, reinterpret_cast<jbyte*>(data.data()));
    return wire::write(channel(handle), data);
}

extern "C" JNIEXPORT void JNICALL
Java_dev_artlet_cef_Channel_interrupt(JNIEnv*, jclass, jlong handle) {
    shutdown(channel(handle), SHUT_RDWR);
}

// Called on a worker only after both halves have stopped using the descriptor.
extern "C" JNIEXPORT void JNICALL
Java_dev_artlet_cef_Channel_release(JNIEnv*, jclass, jlong handle) {
    close(channel(handle));
}

// Closing the control socket requests an orderly profile flush, even if an
// Activity leaked a WebView. Never wait for the helper when closing one tab.
extern "C" JNIEXPORT void JNICALL
Java_dev_artlet_cef_Channel_shutdown(JNIEnv*, jclass) {
    std::lock_guard lock(control_mutex);
    retired = true;
#if defined(__linux__)
    // ART may exit without running C++ static destructors.
    auto cleanup = std::move(fonts);
#endif
    if (control < 0) return;
    close(control);
    control = -1;
    pid_t pid = child;
    child = -1;
    for (int i = 0; i < 100; ++i) {
        pid_t r = waitpid(pid, nullptr, WNOHANG);
        if (r == pid || (r < 0 && errno != EINTR)) return;
        usleep(50000);
    }
    kill(pid, SIGKILL);
    while (waitpid(pid, nullptr, 0) < 0 && errno == EINTR) {}
}
