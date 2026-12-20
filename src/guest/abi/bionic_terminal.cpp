#include "guest/abi/bionic_diagnostics.hpp"
#include "platform/guest_session.hpp"

#include <cerrno>
#include <cstring>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>

namespace artlet::guest::diagnostics {
namespace {
// Linux kernel ABI used by both LP64 Bionic targets. glibc appends
// extra control characters and separate speeds, Darwin uses 64-bit flags.
struct Attributes {
    uint32_t input, output, control, local;
    uint8_t line, cc[19];
};
static_assert(sizeof(Attributes) == 36);
static_assert(sizeof(winsize) == 8);
constexpr uint32_t baud_mask = 0x100f;
constexpr int timeout_index = 5, minimum_index = 6;

int checked(int rc) {
    if (rc < 0) set_host_error(errno);
    return rc;
}

int fail(int e) {
    set_host_error(e);
    return -1;
}

uint32_t speed(const Attributes* a) {
    return a->control & baud_mask;
}

int set_speed(Attributes* a, uint32_t code) {
    if (code & ~baud_mask) return fail(EINVAL);
    a->control = (a->control & ~baud_mask) | code;
    return 0;
}

void make_raw(Attributes* a) {
    // IGNBRK BRKINT PARMRK ISTRIP INLCR IGNCR ICRNL IXON
    a->input &= ~0x5ebU;
    a->output &= ~1U;                            // OPOST
    a->local &= ~0x804bU;                        // ISIG ICANON ECHO ECHONL IEXTEN
    a->control = (a->control & ~0x130U) | 0x30;  // CS8, no parity
    a->cc[minimum_index] = 1;
    a->cc[timeout_index] = 0;
}

#ifdef __APPLE__
struct Flag {
    uint32_t guest;
    tcflag_t host;
};
constexpr Flag inputs[] = {{1, IGNBRK},       {2, BRKINT},    {4, IGNPAR},    {8, PARMRK},
                           {16, INPCK},       {32, ISTRIP},   {64, INLCR},    {128, IGNCR},
                           {256, ICRNL},      {0x400, IXON},  {0x800, IXANY}, {0x1000, IXOFF},
                           {0x2000, IMAXBEL}, {0x4000, IUTF8}};
constexpr Flag outputs[] = {{1, OPOST},   {4, ONLCR},  {8, OCRNL},  {16, ONOCR},
                            {32, ONLRET}, {64, OFILL}, {128, OFDEL}};
constexpr Flag controls[] = {{64, CSTOPB},  {128, CREAD},   {256, PARENB},         {512, PARODD},
                             {1024, HUPCL}, {2048, CLOCAL}, {0x80000000U, CRTSCTS}};
constexpr Flag locals[] = {{1, ISIG},        {2, ICANON},      {8, ECHO},         {16, ECHOE},
                           {32, ECHOK},      {64, ECHONL},     {128, NOFLSH},     {256, TOSTOP},
                           {512, ECHOCTL},   {1024, ECHOPRT},  {2048, ECHOKE},    {4096, FLUSHO},
                           {0x4000, PENDIN}, {0x8000, IEXTEN}, {0x10000, EXTPROC}};
constexpr tcflag_t widths[] = {CS5, CS6, CS7, CS8};
constexpr int chars[] = {VINTR, VQUIT, VERASE, VKILL,    VEOF,     VTIME,   VMIN,   -1,   VSTART,
                         VSTOP, VSUSP, VEOL,   VREPRINT, VDISCARD, VWERASE, VLNEXT, VEOL2};
constexpr speed_t rates[] = {
    0,      50,     75,      110,     134,     150,     200,     300,     600,     1200,   1800,
    2400,   4800,   9600,    19200,   38400,   0,       57600,   115200,  230400,  460800, 500000,
    576000, 921600, 1000000, 1152000, 1500000, 2000000, 2500000, 3000000, 3500000, 4000000};

uint32_t decode(tcflag_t value, const auto& flags) {
    uint32_t out = 0;
    for (auto f : flags)
        if ((value & f.host) == f.host) out |= f.guest;
    return out;
}

void encode(tcflag_t& value, uint32_t bits, const auto& flags) {
    for (auto f : flags) {
        value &= ~f.host;
        if (bits & f.guest) value |= f.host;
    }
}

uint32_t baud(speed_t rate) {
    for (unsigned i = 0; i < std::size(rates); ++i)
        if (rates[i] == rate) return i < 16 ? i : 0x1000 | (i - 16);
    return 0x1000;  // BOTHER: preserve an existing nonstandard host speed.
}
#endif

int get_attributes(int fd, Attributes* out) {
    fd = session::descriptor(fd);
    if (!out) return fail(EFAULT);
#ifdef __APPLE__
    termios t{};
    if (::tcgetattr(fd, &t)) return checked(-1);
    *out = {};
    out->input = decode(t.c_iflag, inputs);
    out->output = decode(t.c_oflag, outputs);
    out->local = decode(t.c_lflag, locals);
    out->control = decode(t.c_cflag, controls) | baud(::cfgetospeed(&t));
    for (unsigned i = 0; i < 4; ++i)
        if ((t.c_cflag & CSIZE) == widths[i]) out->control |= i << 4;
    for (unsigned i = 0; i < std::size(chars); ++i) {
        if (chars[i] < 0) continue;
        auto c = t.c_cc[chars[i]];
        if (i != timeout_index && i != minimum_index && c == _POSIX_VDISABLE) c = 0;
        out->cc[i] = c;
    }
    return 0;
#else
    return checked(::ioctl(fd, TCGETS, out));
#endif
}

int set_attributes(int fd, unsigned action, const Attributes* in) {
    fd = session::descriptor(fd);
    if (action > 2) return fail(EINVAL);
    if (!in) return fail(EFAULT);
#ifdef __APPLE__
    termios t{};
    if (::tcgetattr(fd, &t)) return checked(-1);
    encode(t.c_iflag, in->input, inputs);
    encode(t.c_oflag, in->output, outputs);
    encode(t.c_lflag, in->local, locals);
    encode(t.c_cflag, in->control, controls);
    t.c_cflag = (t.c_cflag & ~tcflag_t(CSIZE)) | widths[(in->control >> 4) & 3];
    for (unsigned i = 0; i < std::size(chars); ++i) {
        if (chars[i] < 0) continue;
        auto c = in->cc[i];
        if (i != timeout_index && i != minimum_index && !c) c = _POSIX_VDISABLE;
        t.c_cc[chars[i]] = c;
    }
    auto code = speed(in);
    if (code != baud(::cfgetospeed(&t))) {
        if (code == 0x1000) return fail(EINVAL);
        if (::cfsetspeed(&t, rates[code < 16 ? code : 16 + (code & 15)])) return checked(-1);
    }
    constexpr int actions[] = {TCSANOW, TCSADRAIN, TCSAFLUSH};
    return checked(::tcsetattr(fd, actions[action], &t));
#else
    return checked(::ioctl(fd, TCSETS + action, in));
#endif
}

int tty_name(int fd, char* buffer, size_t n) {
    if (!buffer) return set_host_error(EINVAL);
    auto name = session::terminal_name(fd);
    if (name.empty()) {
        if (!::isatty(session::descriptor(fd))) return set_host_error(errno);
        name = "/dev/tty";
    }
    if (n <= name.size()) return set_host_error(ERANGE);
    std::memcpy(buffer, name.c_str(), name.size() + 1);
    return 0;
}
}  // namespace

int terminal_ioctl(int fd, unsigned request, void* arg) {
    if (session::control_request(request)) return checked(session::control(fd, request, arg));
    if (request == 0x5413 || request == 0x5414)
        return checked(::ioctl(session::descriptor(fd), request == 0x5413 ? TIOCGWINSZ : TIOCSWINSZ, arg));
    if (request == 0x5401) return get_attributes(fd, static_cast<Attributes*>(arg));
    if (request >= 0x5402 && request <= 0x5404)
        return set_attributes(fd, request - 0x5402, static_cast<Attributes*>(arg));
    return fail(ENOTTY);
}

void install_terminal(const Register& add) {
    install_session(add);
    auto reg = [&](const char* name, auto fn) {
        add(name, reinterpret_cast<void*>(fn));
    };
    reg("cfgetispeed", &speed);
    reg("cfgetospeed", &speed);
    reg("cfsetispeed", &set_speed);
    reg("cfsetospeed", &set_speed);
    reg("cfsetspeed", &set_speed);
    reg("cfmakeraw", &make_raw);
    reg("tcgetattr", &get_attributes);
    reg("tcsetattr", &set_attributes);
    reg("tcdrain", +[](int fd) { return checked(::tcdrain(session::descriptor(fd))); });
    reg("tcsendbreak", +[](int fd, int duration) { return checked(::tcsendbreak(session::descriptor(fd), duration)); });
    reg(
        "tcflow", +[](int fd, unsigned action) {
            constexpr int actions[] = {TCOOFF, TCOON, TCIOFF, TCION};
            return action < 4 ? checked(::tcflow(session::descriptor(fd), actions[action])) : fail(EINVAL);
        });
    reg(
        "tcflush", +[](int fd, unsigned queue) {
            constexpr int queues[] = {TCIFLUSH, TCOFLUSH, TCIOFLUSH};
            return queue < 3 ? checked(::tcflush(session::descriptor(fd), queues[queue])) : fail(EINVAL);
        });
    reg("tcgetwinsize", +[](int fd, winsize* w) { return checked(::ioctl(session::descriptor(fd), TIOCGWINSZ, w)); });
    reg(
        "tcsetwinsize",
        +[](int fd, const winsize* w) { return checked(::ioctl(session::descriptor(fd), TIOCSWINSZ, w)); });
    reg("ttyname_r", &tty_name);
    reg(
        "ttyname", +[](int fd) -> char* {
            thread_local char buffer[32];
            return tty_name(fd, buffer, sizeof(buffer)) ? nullptr : buffer;
        });
}
}  // namespace artlet::guest::diagnostics
