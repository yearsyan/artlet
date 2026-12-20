#include "graphics/hardware_buffer.hpp"

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

namespace hb = artlet::gfx::ahb;

#define CHECK(expr) do { if (!(expr)) { \
    std::fprintf(stderr, "buffer test failed at %d: %s\n", __LINE__, #expr); \
    std::abort(); \
} } while (0)

static constexpr uint64_t read_usage = 3, write_usage = 0x30;

static void child(int socket) {
    hb::Buffer* b = nullptr;
    CHECK(!hb::recv_handle(socket, &b));
    hb::Desc desc{};
    hb::describe(b, &desc);
    CHECK(desc.width == 15 && desc.height == 8 && desc.stride == 15);
    uint64_t id;
    CHECK(!hb::get_id(b, &id));
    void* data = nullptr;
    CHECK(!hb::lock(b, read_usage | write_usage, -1, nullptr, &data));
    auto* values = static_cast<uint64_t*>(data);
    CHECK(values[0] == id);
    values[1] = id + 1;
    CHECK(!hb::unlock(b, nullptr));
    hb::release(b);
    close(socket);
}

int main() {
    int sockets[2];
    CHECK(!socketpair(AF_UNIX, SOCK_STREAM, 0, sockets));
    // Allocate after fork so the receiver cannot inherit the mapping or its fd.
    auto pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        close(sockets[0]);
        child(sockets[1]);
        _exit(0);
    }
    close(sockets[1]);
    hb::Desc d{15, 8, 1, 1, read_usage | write_usage, 54321, 0, 0};
    hb::Buffer* b = nullptr;
    CHECK(hb::supported(&d) && !hb::allocate(&d, &b));
    CHECK(hb::size(b) == 480);
    uint64_t id;
    CHECK(!hb::get_id(b, &id));
    void* data = nullptr;
    hb::Rect bad{0, 0, 16, 8};
    CHECK(hb::lock(b, write_usage, -1, &bad, &data) == -EINVAL);
    int fence[2];
    CHECK(!pipe(fence) && write(fence[1], "!", 1) == 1);
    CHECK(!hb::lock(b, write_usage, fence[0], nullptr, &data));
    CHECK(fcntl(fence[0], F_GETFD) == -1 && errno == EBADF);
    close(fence[1]);
    auto* values = static_cast<uint64_t*>(data);
    values[0] = id;
    CHECK(!hb::unlock(b, nullptr));
    CHECK(!hb::send_handle(b, sockets[0]));
    close(sockets[0]);
    int status = 0;
    CHECK(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    CHECK(!hb::lock(b, read_usage, -1, nullptr, &data));
    CHECK(static_cast<uint64_t*>(data)[1] == id + 1);
    CHECK(!hb::lock(b, read_usage, -1, nullptr, &data));
    CHECK(hb::lock(b, write_usage, -1, nullptr, &data) == -EBUSY);
    CHECK(!hb::unlock(b, nullptr) && !hb::unlock(b, nullptr));
    CHECK(hb::unlock(b, nullptr) == -EINVAL);
    hb::release(b);
    d.width = d.height = UINT32_MAX;
    CHECK(!hb::supported(&d) && hb::allocate(&d, &b) == -EINVAL);
    CHECK(!socketpair(AF_UNIX, SOCK_STREAM, 0, sockets));
    CHECK(write(sockets[0], "bad", 3) == 3);
    close(sockets[0]);
    CHECK(hb::recv_handle(sockets[1], &b) < 0 && b == nullptr);
    close(sockets[1]);
    return 0;
}
