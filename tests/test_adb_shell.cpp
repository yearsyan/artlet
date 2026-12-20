#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

#include "adb/adb_device_server.hpp"
#include "adb/h264_ipcm.hpp"
#include "media/video_codec.hpp"
#include "agent/control_server.hpp"
#include "fake_backend.hpp"
#include "graphics/frame_commit_hub.hpp"
#include "guest/elf/elf_format.hpp"
#include "platform/app_paths.hpp"
#include "shell/shell_host.hpp"
#include "shell/virtual_fs.hpp"
#include "shell/virtual_shell.hpp"

#include <sys/wait.h>
#include <thread>

#define ARTLET_CHECK(cond)                                                              \
    do {                                                                                  \
        if (!(cond)) {                                                                    \
            std::cerr << "CHECK FAILED at " << __FILE__ << ":" << __LINE__ << ": " #cond \
                      << "\n";                                                            \
            std::exit(1);                                                                 \
        }                                                                                 \
    } while (0)

namespace {

namespace fs = std::filesystem;

constexpr uint32_t kAdbCnxn = 0x4e584e43u;
constexpr uint32_t kAdbOpen = 0x4e45504fu;
constexpr uint32_t kAdbOkay = 0x59414b4fu;
constexpr uint32_t kAdbClse = 0x45534c43u;
constexpr uint32_t kAdbWrte = 0x45545257u;

struct AdbHdr {
    uint32_t command;
    uint32_t arg0;
    uint32_t arg1;
    uint32_t data_length;
    uint32_t data_check;
    uint32_t magic;
};

uint32_t checksum(const uint8_t* p, size_t n) {
    uint32_t s = 0;
    for (size_t i = 0; i < n; ++i) s += p[i];
    return s;
}

bool send_all(int fd, const void* d, size_t n) {
    const auto* p = static_cast<const uint8_t*>(d);
    size_t off = 0;
    while (off < n) {
        ssize_t r = ::send(fd, p + off, n - off, 0);
        if (r <= 0) return false;
        off += static_cast<size_t>(r);
    }
    return true;
}

bool recv_all(int fd, void* d, size_t n) {
    auto* p = static_cast<uint8_t*>(d);
    size_t off = 0;
    while (off < n) {
        ssize_t r = ::recv(fd, p + off, n - off, 0);
        if (r <= 0) return false;
        off += static_cast<size_t>(r);
    }
    return true;
}

bool send_pkt(int fd, uint32_t cmd, uint32_t a0, uint32_t a1, const void* data, size_t len) {
    AdbHdr h{cmd, a0, a1, static_cast<uint32_t>(len),
             data ? checksum(static_cast<const uint8_t*>(data), len) : 0u,
             cmd ^ 0xFFFFFFFFu};
    return send_all(fd, &h, sizeof(h)) && (len == 0 || send_all(fd, data, len));
}

bool recv_pkt(int fd, AdbHdr* hdr, std::vector<uint8_t>* body) {
    if (!recv_all(fd, hdr, sizeof(*hdr))) return false;
    body->resize(hdr->data_length);
    return hdr->data_length == 0 || recv_all(fd, body->data(), body->size());
}

void put_u32(std::vector<uint8_t>& v, uint32_t x) {
    v.push_back(static_cast<uint8_t>(x & 0xFFu));
    v.push_back(static_cast<uint8_t>((x >> 8) & 0xFFu));
    v.push_back(static_cast<uint8_t>((x >> 16) & 0xFFu));
    v.push_back(static_cast<uint8_t>((x >> 24) & 0xFFu));
}

uint32_t get_u32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

struct CmdResult {
    int exit_code = 0;
    std::string out;
    std::string err;
};

CmdResult run_cmd(artlet::shell::VirtualShellEngine& eng,
                  const artlet::shell::CallerIdentity& who,
                  const std::string& line) {
    CmdResult res;
    artlet::shell::ShellStreams s;
    s.write_stdout = [&](const char* d, size_t n) { res.out.append(d, n); };
    s.write_stderr = [&](const char* d, size_t n) { res.err.append(d, n); };
    res.exit_code = eng.execute(line, who, s);
    return res;
}

void test_vfs_and_shell_permissions() {
    using namespace artlet::shell;

    const fs::path base = fs::temp_directory_path() /
                          ("artlet-shell-test-" + std::to_string(static_cast<long>(::getpid())));
    fs::remove_all(base);
    fs::create_directories(base);

    // Plant a simulated control socket file to verify VFS hides & protects it.
    {
        std::ofstream ofs(base / "artlet.sock");
        ofs << "secret-socket";
    }

    artlet::tests::FakeBackend backend;
    artlet_runtime_config_t cfg{};
    cfg.api_version = ARTLET_RUNTIME_API_VERSION;
    cfg.display_width = 360;
    cfg.display_height = 640;
    cfg.display_dpi = 240;
    std::string err;
    ARTLET_CHECK(backend.start(cfg, &err) == ARTLET_OK);

    bool stop_called = false;
    ShellEnvConfig env;
    env.data_dir = base;
    env.package_name = "dev.artlet.fake";
    env.logical_uid = 10042;
    env.backend = &backend;
    env.on_stop_requested = [&]() { stop_called = true; };

    VirtualShellEngine eng(env);

    // 1. Lazy guarantee: constructing engine creates ZERO subdirectories on disk.
    ARTLET_CHECK(!fs::exists(base / "sdcard"));
    ARTLET_CHECK(!fs::exists(base / "tmp"));

    const auto app_id = CallerIdentity::app(10042, "dev.artlet.fake");
    const auto adb_id = CallerIdentity::adb_shell("dev.artlet.fake");

    // 2. App caller identity, public props, denied privileged commands, no sh -c escalation.
    {
        auto r = run_cmd(eng, app_id, "id");
        ARTLET_CHECK(r.exit_code == 0 && r.out.find("uid=10042(u0_a42)") != std::string::npos);

        r = run_cmd(eng, app_id, "getprop ro.build.version.sdk");
        ARTLET_CHECK(r.exit_code == 0 && r.out == "37\n");

        r = run_cmd(eng, app_id, "setprop debug.evil 1");
        ARTLET_CHECK(r.exit_code == 126);

        r = run_cmd(eng, app_id, "sh -c 'input tap 10 20'");
        ARTLET_CHECK(r.exit_code == 126);

        r = run_cmd(eng, app_id, "screencap -p /sdcard/x.png");
        ARTLET_CHECK(r.exit_code == 126);

        r = run_cmd(eng, app_id, "which su");
        ARTLET_CHECK(r.exit_code == 1 && r.out.empty());

        r = run_cmd(eng, app_id, "which getprop");
        ARTLET_CHECK(r.exit_code == 0 && r.out == "/system/bin/getprop\n");

        r = run_cmd(eng, app_id, "cat /proc/version");
        ARTLET_CHECK(r.exit_code != 0 && r.out.empty());
        ARTLET_CHECK(run_cmd(eng, app_id, "ip addr show").exit_code == 1);
        ARTLET_CHECK(run_cmd(eng, app_id, "ifconfig").exit_code == 1);
        ARTLET_CHECK(run_cmd(eng, app_id, "toybox id -u").out == "10042\n");
        ARTLET_CHECK(run_cmd(eng, app_id, "toybox cat /sys/fs/selinux/enforce").exit_code != 0);
        ARTLET_CHECK(run_cmd(eng, app_id, "toybox sh -c id").exit_code == 127);
        ARTLET_CHECK(run_cmd(eng, app_id, "ls /system/bin").exit_code != 0);
        ARTLET_CHECK(run_cmd(eng, app_id, "which cd").exit_code != 0);
        ARTLET_CHECK(run_cmd(eng, adb_id, "getenforce").out == "Enforcing\n");
        ARTLET_CHECK(run_cmd(eng, adb_id, "cat /sys/fs/selinux/enforce").out == "1");
        r = run_cmd(eng, adb_id, "cat /proc/version");
        ARTLET_CHECK(r.exit_code == 0 && r.out.find("android17-artlet") != std::string::npos);

        // App cannot access /data/local/tmp or escape sandbox or read artlet.sock.
        r = run_cmd(eng, app_id, "echo hi > /data/local/tmp/nope.txt");
        ARTLET_CHECK(r.exit_code != 0);
        ARTLET_CHECK(!fs::exists(base / "tmp"));

        r = run_cmd(eng, app_id, "cat /sdcard/../../../etc/passwd");
        ARTLET_CHECK(r.exit_code != 0);

        r = run_cmd(eng, app_id, "cat /data/data/dev.artlet.fake/artlet.sock");
        ARTLET_CHECK(r.exit_code != 0);

        r = run_cmd(eng, app_id, "ls /data/data/dev.artlet.fake");
        ARTLET_CHECK(r.exit_code == 0 && r.out.find("artlet.sock") == std::string::npos);

        // App CAN use pipes, redirects, and its own /sdcard sandbox.
        r = run_cmd(eng, app_id,
                    "printf 'alpha\\nbeta\\ngamma\\n' > /sdcard/items.txt && "
                    "cat /sdcard/items.txt | grep beta | wc -l");
        ARTLET_CHECK(r.exit_code == 0 && r.out == "1\n");
    }

    // 3. Logcat UID isolation.
    {
        eng.logs().append({1, 10042, 100, 'I', "AppTag", "hello from app"});
        eng.logs().append({2, 2000, 101, 'W', "SysTag", "secret system log"});

        auto r_app = run_cmd(eng, app_id, "logcat -d");
        ARTLET_CHECK(r_app.exit_code == 0);
        ARTLET_CHECK(r_app.out.find("hello from app") != std::string::npos);
        ARTLET_CHECK(r_app.out.find("secret system log") == std::string::npos);
        ARTLET_CHECK(run_cmd(eng, app_id, "logcat -c").exit_code == 126);

        auto r_adb = run_cmd(eng, adb_id, "logcat -d");
        ARTLET_CHECK(r_adb.exit_code == 0);
        ARTLET_CHECK(r_adb.out.find("hello from app") != std::string::npos);
        ARTLET_CHECK(r_adb.out.find("secret system log") != std::string::npos);
        ARTLET_CHECK(run_cmd(eng, adb_id, "logcat -c").exit_code == 0);
    }

    // 4. AdbShell privileged commands (props, input, screencap, uiautomator, wm, svc, dumpsys, am).
    {
        auto r = run_cmd(eng, adb_id, "id");
        ARTLET_CHECK(r.exit_code == 0 && r.out.find("uid=2000(shell)") != std::string::npos);

        r = run_cmd(eng, adb_id, "setprop debug.artlet.tag ok && getprop debug.artlet.tag");
        ARTLET_CHECK(r.exit_code == 0 && r.out == "ok\n");

        r = run_cmd(eng, adb_id, "input tap 120 200");
        ARTLET_CHECK(r.exit_code == 0);

        r = run_cmd(eng, adb_id, "screencap -p /data/local/tmp/shot.png");
        ARTLET_CHECK(r.exit_code == 0);
        std::string png;
        ARTLET_CHECK(eng.vfs().read_file("/data/local/tmp/shot.png", "/", adb_id, &png) == VfsStatus::Ok);
        ARTLET_CHECK(png.size() > 32 && static_cast<uint8_t>(png[0]) == 137 && png.substr(1, 3) == "PNG");

        r = run_cmd(eng, adb_id, "uiautomator dump /sdcard/ui.xml");
        ARTLET_CHECK(r.exit_code == 0 && r.out.find("/sdcard/ui.xml") != std::string::npos);
        std::string xml;
        ARTLET_CHECK(eng.vfs().read_file("/sdcard/ui.xml", "/", adb_id, &xml) == VfsStatus::Ok);
        ARTLET_CHECK(xml.find("<hierarchy rotation=\"0\">") != std::string::npos);

        r = run_cmd(eng, adb_id, "wm size");
        ARTLET_CHECK(r.exit_code == 0 && r.out.find("360x640") != std::string::npos);

        r = run_cmd(eng, adb_id, "dumpsys activity activities");
        ARTLET_CHECK(r.exit_code == 0 && r.out.find("mResumedActivity") != std::string::npos);

        r = run_cmd(eng, adb_id, "svc wifi disable && ping 8.8.8.8");
        ARTLET_CHECK(r.exit_code != 0);
        r = run_cmd(eng, adb_id, "svc wifi enable && ping 8.8.8.8");
        ARTLET_CHECK(r.exit_code == 0 && r.out.find("1 received") != std::string::npos);

        r = run_cmd(eng, adb_id, "am force-stop dev.artlet.fake");
        ARTLET_CHECK(r.exit_code == 0 && stop_called);
    }

    // 5. Interactive VirtualShellSession.
    {
        VirtualShellSession sess(eng, adb_id, false);
        std::string out;
        ShellStreams s;
        s.write_stdout = [&](const char* d, size_t n) { out.append(d, n); };
        int ec = -1;
        const std::string script = "cd /sdcard\npwd\nexit 7\n";
        bool alive = sess.feed_input(script.data(), script.size(), s, &ec);
        ARTLET_CHECK(!alive && ec == 7);
        ARTLET_CHECK(out.find("/sdcard\n") != std::string::npos);
    }

    backend.stop();
    fs::remove_all(base);
    std::cout << "[PASS] test_vfs_and_shell_permissions\n";
}

void test_adb_wire_protocol_and_sync() {
    using namespace artlet::adb;

    const fs::path base = fs::temp_directory_path() /
                          ("artlet-adb-test-" + std::to_string(static_cast<long>(::getpid())));
    fs::remove_all(base);
    fs::create_directories(base);

    artlet::tests::FakeBackend backend;
    artlet_runtime_config_t cfg{};
    cfg.api_version = ARTLET_RUNTIME_API_VERSION;
    cfg.display_width = 160;
    cfg.display_height = 120;
    cfg.display_dpi = 160;
    std::string err;
    ARTLET_CHECK(backend.start(cfg, &err) == ARTLET_OK);

    AdbServerConfig adb_cfg;
    adb_cfg.port = 0;  // Auto loopback port
    adb_cfg.notify_local_adb_server = false;
    adb_cfg.shell_env.data_dir = base;
    adb_cfg.shell_env.package_name = "dev.artlet.fake";
    adb_cfg.shell_env.backend = &backend;

    AdbDeviceServer adb_srv;
    ARTLET_CHECK(adb_srv.start(adb_cfg, &err));
    const uint16_t port = adb_srv.bound_port();
    ARTLET_CHECK(port > 0);

    // Poll adb_srv inside ControlServer's existing thread (zero extra idle thread).
    artlet::agent::ControlServer ctl(base / "artlet.sock", backend);
    ctl.set_aux_listener(adb_srv.listen_fd(), [&]() { adb_srv.on_listen_readable(); });
    ARTLET_CHECK(ctl.start(&err));

    // Connect raw TCP ADB client.
    int sock = ::socket(AF_INET, SOCK_STREAM, 0);
    ARTLET_CHECK(sock >= 0);
    struct sockaddr_in addr {};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(port);
    ARTLET_CHECK(::connect(sock, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) == 0);

    // 1. CNXN handshake.
    const std::string host_banner = "host::features=shell_v2,cmd,fixed_push_mkdir";
    ARTLET_CHECK(send_pkt(sock, kAdbCnxn, 0x01000001u, 1048576u,
                          host_banner.data(), host_banner.size()));
    AdbHdr h{};
    std::vector<uint8_t> body;
    ARTLET_CHECK(recv_pkt(sock, &h, &body));
    ARTLET_CHECK(h.command == kAdbCnxn);
    std::string dev_banner(reinterpret_cast<const char*>(body.data()), body.size());
    ARTLET_CHECK(dev_banner.find("device::") == 0);
    ARTLET_CHECK(dev_banner.find("shell_v2") != std::string::npos);

    // 2. shell,v2 non-interactive command with exit code check.
    {
        const uint32_t host_id = 10;
        const std::string dest = "shell,v2,raw:getprop ro.build.version.sdk";
        ARTLET_CHECK(send_pkt(sock, kAdbOpen, host_id, 0, dest.data(), dest.size() + 1));
        ARTLET_CHECK(recv_pkt(sock, &h, &body));
        ARTLET_CHECK(h.command == kAdbOkay && h.arg1 == host_id);
        const uint32_t dev_id = h.arg0;

        std::string stdout_acc;
        int exit_code = -1;
        while (true) {
            ARTLET_CHECK(recv_pkt(sock, &h, &body));
            if (h.command == kAdbWrte) {
                ARTLET_CHECK(send_pkt(sock, kAdbOkay, host_id, dev_id, nullptr, 0));
                size_t off = 0;
                while (off + 5 <= body.size()) {
                    uint8_t pid = body[off];
                    uint32_t plen = get_u32(body.data() + off + 1);
                    off += 5;
                    ARTLET_CHECK(off + plen <= body.size());
                    if (pid == 1) stdout_acc.append(reinterpret_cast<const char*>(body.data() + off), plen);
                    else if (pid == 3 && plen == 1) exit_code = body[off];
                    off += plen;
                }
            } else if (h.command == kAdbClse) {
                ARTLET_CHECK(send_pkt(sock, kAdbClse, host_id, dev_id, nullptr, 0));
                break;
            }
        }
        ARTLET_CHECK(stdout_acc == "37\n");
        ARTLET_CHECK(exit_code == 0);
    }

    // 3. exec:screencap -p binary PNG stream.
    {
        const uint32_t host_id = 11;
        const std::string dest = "exec:screencap -p";
        ARTLET_CHECK(send_pkt(sock, kAdbOpen, host_id, 0, dest.data(), dest.size() + 1));
        ARTLET_CHECK(recv_pkt(sock, &h, &body));
        ARTLET_CHECK(h.command == kAdbOkay && h.arg1 == host_id);
        const uint32_t dev_id = h.arg0;

        std::vector<uint8_t> png;
        while (true) {
            ARTLET_CHECK(recv_pkt(sock, &h, &body));
            if (h.command == kAdbWrte) {
                ARTLET_CHECK(send_pkt(sock, kAdbOkay, host_id, dev_id, nullptr, 0));
                png.insert(png.end(), body.begin(), body.end());
            } else if (h.command == kAdbClse) {
                ARTLET_CHECK(send_pkt(sock, kAdbClse, host_id, dev_id, nullptr, 0));
                break;
            }
        }
        ARTLET_CHECK(png.size() > 64 && png[0] == 137 && png[1] == 'P' && png[2] == 'N' && png[3] == 'G');
    }

    // 4. sync: SEND (100 KiB multi-chunk) + STAT + RECV roundtrip.
    {
        const uint32_t host_id = 12;
        const std::string dest = "sync:";
        ARTLET_CHECK(send_pkt(sock, kAdbOpen, host_id, 0, dest.data(), dest.size() + 1));
        ARTLET_CHECK(recv_pkt(sock, &h, &body));
        ARTLET_CHECK(h.command == kAdbOkay && h.arg1 == host_id);
        const uint32_t dev_id = h.arg0;

        auto write_sync = [&](const std::vector<uint8_t>& buf) {
            ARTLET_CHECK(send_pkt(sock, kAdbWrte, host_id, dev_id, buf.data(), buf.size()));
            AdbHdr ah{};
            std::vector<uint8_t> ab;
            ARTLET_CHECK(recv_pkt(sock, &ah, &ab));
            ARTLET_CHECK(ah.command == kAdbOkay);
        };
        std::vector<uint8_t> rx_buf;
        auto read_sync = [&](size_t need) {
            while (rx_buf.size() < need) {
                AdbHdr rh{};
                std::vector<uint8_t> rb;
                ARTLET_CHECK(recv_pkt(sock, &rh, &rb));
                ARTLET_CHECK(rh.command == kAdbWrte);
                ARTLET_CHECK(send_pkt(sock, kAdbOkay, host_id, dev_id, nullptr, 0));
                rx_buf.insert(rx_buf.end(), rb.begin(), rb.end());
            }
            std::vector<uint8_t> out(rx_buf.begin(), rx_buf.begin() + static_cast<std::ptrdiff_t>(need));
            rx_buf.erase(rx_buf.begin(), rx_buf.begin() + static_cast<std::ptrdiff_t>(need));
            return out;
        };

        std::vector<uint8_t> payload(100u * 1024u);
        for (size_t i = 0; i < payload.size(); ++i) payload[i] = static_cast<uint8_t>((i * 37u + 13u) & 0xFFu);

        const std::string send_spec = "/data/local/tmp/sub/big.bin,33188";
        std::vector<uint8_t> req;
        req.insert(req.end(), {'S', 'E', 'N', 'D'});
        put_u32(req, static_cast<uint32_t>(send_spec.size()));
        req.insert(req.end(), send_spec.begin(), send_spec.end());
        write_sync(req);

        for (size_t off = 0; off < payload.size(); off += 32768u) {
            size_t chunk = std::min<size_t>(32768u, payload.size() - off);
            std::vector<uint8_t> dp;
            dp.insert(dp.end(), {'D', 'A', 'T', 'A'});
            put_u32(dp, static_cast<uint32_t>(chunk));
            dp.insert(dp.end(), payload.begin() + static_cast<std::ptrdiff_t>(off),
                      payload.begin() + static_cast<std::ptrdiff_t>(off + chunk));
            write_sync(dp);
        }
        std::vector<uint8_t> done;
        done.insert(done.end(), {'D', 'O', 'N', 'E'});
        put_u32(done, 1700000000u);
        write_sync(done);

        auto ack = read_sync(8);
        ARTLET_CHECK(std::memcmp(ack.data(), "OKAY", 4) == 0);

        // STAT the uploaded file.
        const std::string rpath = "/data/local/tmp/sub/big.bin";
        std::vector<uint8_t> sreq;
        sreq.insert(sreq.end(), {'S', 'T', 'A', 'T'});
        put_u32(sreq, static_cast<uint32_t>(rpath.size()));
        sreq.insert(sreq.end(), rpath.begin(), rpath.end());
        write_sync(sreq);
        auto sresp = read_sync(16);
        ARTLET_CHECK(std::memcmp(sresp.data(), "STAT", 4) == 0);
        ARTLET_CHECK(get_u32(sresp.data() + 8) == payload.size());

        // RECV and compare byte-for-byte.
        std::vector<uint8_t> rreq;
        rreq.insert(rreq.end(), {'R', 'E', 'C', 'V'});
        put_u32(rreq, static_cast<uint32_t>(rpath.size()));
        rreq.insert(rreq.end(), rpath.begin(), rpath.end());
        write_sync(rreq);
        std::vector<uint8_t> got;
        while (true) {
            auto ch = read_sync(8);
            if (std::memcmp(ch.data(), "DONE", 4) == 0) break;
            ARTLET_CHECK(std::memcmp(ch.data(), "DATA", 4) == 0);
            uint32_t clen = get_u32(ch.data() + 4);
            auto cd = read_sync(clen);
            got.insert(got.end(), cd.begin(), cd.end());
        }
        ARTLET_CHECK(got == payload);

        std::vector<uint8_t> qreq;
        qreq.insert(qreq.end(), {'Q', 'U', 'I', 'T'});
        put_u32(qreq, 0u);
        write_sync(qreq);
        ARTLET_CHECK(recv_pkt(sock, &h, &body));
        ARTLET_CHECK(h.command == kAdbClse);
        ARTLET_CHECK(send_pkt(sock, kAdbClse, host_id, dev_id, nullptr, 0));
    }

    // 5. Unsupported service rejected cleanly with CLSE(0, host_id).
    {
        const uint32_t host_id = 13;
        const std::string dest = "unknown-svc:foo";
        ARTLET_CHECK(send_pkt(sock, kAdbOpen, host_id, 0, dest.data(), dest.size() + 1));
        ARTLET_CHECK(recv_pkt(sock, &h, &body));
        ARTLET_CHECK(h.command == kAdbClse && h.arg0 == 0 && h.arg1 == host_id);
    }

    ::close(sock);
    ctl.stop();
    adb_srv.stop();
    backend.stop();
    fs::remove_all(base);
    std::cout << "[PASS] test_adb_wire_protocol_and_sync\n";
}

void test_h264_ipcm_encoder() {
    using namespace artlet::adb;

    // 1. SPS + PPS generation (exact multiple-of-16 and cropped 540x960).
    for (auto [w, h] : std::vector<std::pair<uint32_t, uint32_t>>{{320, 240}, {540, 960}}) {
        std::vector<uint8_t> cfg;
        ARTLET_CHECK(H264IpcmEncoder::encode_sps_pps(w, h, &cfg));
        ARTLET_CHECK(cfg.size() >= 20u);
        ARTLET_CHECK(cfg[0] == 0x00 && cfg[1] == 0x00 && cfg[2] == 0x00 && cfg[3] == 0x01 && cfg[4] == 0x67);
        bool found_pps = false;
        for (size_t i = 5; i + 4 < cfg.size(); ++i) {
            if (cfg[i] == 0x00 && cfg[i + 1] == 0x00 && cfg[i + 2] == 0x00 &&
                cfg[i + 3] == 0x01 && cfg[i + 4] == 0x68) {
                found_pps = true;
                break;
            }
        }
        ARTLET_CHECK(found_pps);
    }

    // 2. IDR I_PCM frame encoding (all-black, gradient, and downscaled) with zero unescaped 00 00 00/01/02.
    auto check_no_spurious_startcode = [](const std::vector<uint8_t>& nal) {
        ARTLET_CHECK(nal.size() > 64);
        ARTLET_CHECK(nal[0] == 0x00 && nal[1] == 0x00 && nal[2] == 0x00 && nal[3] == 0x01 && nal[4] == 0x65);
        for (size_t i = 5; i + 2 < nal.size(); ++i) {
            if (nal[i] == 0x00 && nal[i + 1] == 0x00 && nal[i + 2] <= 0x02) {
                return false;
            }
        }
        return true;
    };

    std::vector<uint8_t> black(64u * 64u * 4u, 0u);
    std::vector<uint8_t> idr;
    ARTLET_CHECK(H264IpcmEncoder::encode_idr_rgba(black.data(), 64, 64, 64 * 4, 64, 64, 0, &idr));
    ARTLET_CHECK(check_no_spurious_startcode(idr));

    std::vector<uint8_t> grad(120u * 200u * 4u, 255u);
    for (uint32_t y = 0; y < 200; ++y) {
        for (uint32_t x = 0; x < 120; ++x) {
            size_t o = (static_cast<size_t>(y) * 120u + x) * 4u;
            grad[o + 0] = static_cast<uint8_t>((x * 2u) & 0xFFu);
            grad[o + 1] = static_cast<uint8_t>(y & 0xFFu);
            grad[o + 2] = static_cast<uint8_t>(((x + y) * 3u) & 0xFFu);
        }
    }
    ARTLET_CHECK(H264IpcmEncoder::encode_idr_rgba(grad.data(), 120, 200, 120 * 4, 64, 112, 1, &idr));
    ARTLET_CHECK(check_no_spurious_startcode(idr));

    // 3. Fast-path 1:1 exact multiple-of-16 encoding + prefix_bytes=12 zero-copy framing parity.
    std::vector<uint8_t> full_mb(64u * 64u * 4u, 255u);
    for (uint32_t y = 0; y < 64; ++y) {
        for (uint32_t x = 0; x < 64; ++x) {
            size_t o = (static_cast<size_t>(y) * 64u + x) * 4u;
            full_mb[o + 0] = static_cast<uint8_t>((x * 4u) & 0xFFu);
            full_mb[o + 1] = static_cast<uint8_t>((y * 4u) & 0xFFu);
            full_mb[o + 2] = static_cast<uint8_t>(((x ^ y) * 3u) & 0xFFu);
        }
    }
    std::vector<uint8_t> idr_plain;
    std::vector<uint8_t> idr_prefixed;
    ARTLET_CHECK(H264IpcmEncoder::encode_idr_rgba(full_mb.data(), 64, 64, 64 * 4, 64, 64, 2, &idr_plain, 0));
    ARTLET_CHECK(H264IpcmEncoder::encode_idr_rgba(full_mb.data(), 64, 64, 64 * 4, 64, 64, 2, &idr_prefixed, 12));
    ARTLET_CHECK(check_no_spurious_startcode(idr_plain));
    ARTLET_CHECK(idr_prefixed.size() == idr_plain.size() + 12u);
    ARTLET_CHECK(std::memcmp(idr_prefixed.data() + 12u, idr_plain.data(), idr_plain.size()) == 0);

    std::cout << "[PASS] test_h264_ipcm_encoder\n";
}

void test_adb_reverse_localabstract_and_scrcpy() {
    namespace fs = std::filesystem;
    const fs::path base =
        fs::temp_directory_path() / ("artlet-scrcpy-test-" + std::to_string(static_cast<int>(::getpid())));
    fs::remove_all(base);
    fs::create_directories(base);

    artlet::tests::FakeBackend backend;
    artlet_runtime_config_t cfg{};
    cfg.api_version = ARTLET_RUNTIME_API_VERSION;
    cfg.display_width = 160;
    cfg.display_height = 240;
    cfg.display_dpi = 160;
    std::string err;
    ARTLET_CHECK(backend.start(cfg, &err) == ARTLET_OK);

    artlet::adb::AdbServerConfig acfg;
    acfg.port = 0;
    acfg.notify_local_adb_server = false;
    acfg.shell_env.data_dir = base;
    acfg.shell_env.package_name = "dev.artlet.test";
    acfg.shell_env.backend = &backend;

    artlet::adb::AdbDeviceServer adb_srv;
    ARTLET_CHECK(adb_srv.start(acfg, &err));

    // App role MUST be denied from invoking app_process / scrcpy.Server.
    {
        auto& eng = adb_srv.shell_engine();
        std::string out_s, err_s;
        artlet::shell::ShellStreams st;
        st.write_stdout = [&](const char* d, size_t n) { out_s.append(d, n); };
        st.write_stderr = [&](const char* d, size_t n) { err_s.append(d, n); };
        int rc = eng.execute(
            "CLASSPATH=/data/local/tmp/scrcpy-server.jar app_process / com.genymobile.scrcpy.Server 3.1",
            artlet::shell::CallerIdentity::app(10000, "dev.artlet.test"), st);
        ARTLET_CHECK(rc == 126);
        ARTLET_CHECK(err_s.find("Permission denied") != std::string::npos);
    }

    artlet::agent::ControlServer ctl(base / "artlet.sock", backend);
    ctl.set_aux_listener(adb_srv.listen_fd(), [&]() { adb_srv.on_listen_readable(); });
    ARTLET_CHECK(ctl.start(&err));

    int sock = ::socket(AF_INET, SOCK_STREAM, 0);
    ARTLET_CHECK(sock >= 0);
    struct sockaddr_in addr {};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(adb_srv.bound_port());
    ARTLET_CHECK(::connect(sock, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) == 0);

    // CNXN handshake
    const std::string cnxn_host = "host::features=shell_v2,cmd";
    ARTLET_CHECK(send_pkt(sock, kAdbCnxn, 0x01000001u, 256u * 1024u, cnxn_host.data(), cnxn_host.size()));
    AdbHdr h{};
    std::vector<uint8_t> body;
    ARTLET_CHECK(recv_pkt(sock, &h, &body));
    ARTLET_CHECK(h.command == kAdbCnxn);

    auto run_simple_open = [&](uint32_t host_id, const std::string& dest) -> std::string {
        ARTLET_CHECK(send_pkt(sock, kAdbOpen, host_id, 0, dest.data(), dest.size() + 1));
        AdbHdr rh{};
        std::vector<uint8_t> rb;
        ARTLET_CHECK(recv_pkt(sock, &rh, &rb));
        ARTLET_CHECK(rh.command == kAdbOkay && rh.arg1 == host_id);
        const uint32_t dev_id = rh.arg0;
        std::string resp;
        while (true) {
            ARTLET_CHECK(recv_pkt(sock, &rh, &rb));
            if (rh.command == kAdbWrte && rh.arg1 == host_id) {
                ARTLET_CHECK(send_pkt(sock, kAdbOkay, host_id, dev_id, nullptr, 0));
                resp.append(reinterpret_cast<const char*>(rb.data()), rb.size());
            } else if (rh.command == kAdbClse && rh.arg1 == host_id) {
                ARTLET_CHECK(send_pkt(sock, kAdbClse, host_id, dev_id, nullptr, 0));
                break;
            }
        }
        return resp;
    };

    // 1. reverse:forward / list-forward / killforward roundtrip.
    ARTLET_CHECK(run_simple_open(20, "reverse:forward:localabstract:scrcpy_00001234;tcp:27183") == "OKAY");
    std::string listed = run_simple_open(21, "reverse:list-forward");
    ARTLET_CHECK(listed.find("localabstract:scrcpy_00001234") != std::string::npos);
    ARTLET_CHECK(listed.find("tcp:27183") != std::string::npos);
    ARTLET_CHECK(run_simple_open(22, "reverse:killforward:localabstract:scrcpy_00001234") == "OKAY");

    // 2. End-to-end forward-mode scrcpy 3.1 protocol session over multiplexed ADB streams.
    const uint32_t sh_host = 30;
    const uint32_t vid_host = 31;
    const uint32_t aud_host = 32;
    const uint32_t ctl_host = 33;
    uint32_t sh_dev = 0, vid_dev = 0, aud_dev = 0, ctl_dev = 0;

    std::unordered_map<uint32_t, std::vector<uint8_t>> rx_by_host;
    std::unordered_map<uint32_t, uint32_t> dev_by_host;
    std::unordered_map<uint32_t, bool> closed_by_host;

    auto pump_one = [&]() {
        AdbHdr rh{};
        std::vector<uint8_t> rb;
        ARTLET_CHECK(recv_pkt(sock, &rh, &rb));
        if (rh.command == kAdbOkay) {
            dev_by_host[rh.arg1] = rh.arg0;
        } else if (rh.command == kAdbWrte) {
            uint32_t did = rh.arg0;
            dev_by_host[rh.arg1] = did;
            ARTLET_CHECK(send_pkt(sock, kAdbOkay, rh.arg1, did, nullptr, 0));
            auto& q = rx_by_host[rh.arg1];
            q.insert(q.end(), rb.begin(), rb.end());
        } else if (rh.command == kAdbClse) {
            closed_by_host[rh.arg1] = true;
            if (rh.arg0 != 0) {
                ARTLET_CHECK(send_pkt(sock, kAdbClse, rh.arg1, rh.arg0, nullptr, 0));
            }
        }
    };

    auto open_stream_mux = [&](uint32_t hid, const std::string& dest) -> uint32_t {
        ARTLET_CHECK(send_pkt(sock, kAdbOpen, hid, 0, dest.data(), dest.size() + 1));
        while (dev_by_host.find(hid) == dev_by_host.end()) {
            ARTLET_CHECK(!closed_by_host[hid]);
            pump_one();
        }
        return dev_by_host[hid];
    };

    auto read_stream_exact = [&](uint32_t hid, size_t n) -> std::vector<uint8_t> {
        while (rx_by_host[hid].size() < n) {
            ARTLET_CHECK(!closed_by_host[hid]);
            pump_one();
        }
        auto& q = rx_by_host[hid];
        std::vector<uint8_t> out(q.begin(), q.begin() + static_cast<std::ptrdiff_t>(n));
        q.erase(q.begin(), q.begin() + static_cast<std::ptrdiff_t>(n));
        return out;
    };

    const std::string launch_cmd =
        "shell,v2,raw:CLASSPATH=/data/local/tmp/scrcpy-server.jar app_process / "
        "com.genymobile.scrcpy.Server 3.1 scid=0000abcd tunnel_forward=true "
        "video=true audio=true control=true";
    sh_dev = open_stream_mux(sh_host, launch_cmd);
    ARTLET_CHECK(sh_dev != 0);

    // Wait briefly until localabstract:scrcpy_0000abcd is registered.
    for (int i = 0; i < 40; ++i) {
        closed_by_host[vid_host] = false;
        dev_by_host.erase(vid_host);
        const std::string la = "localabstract:scrcpy_0000abcd";
        ARTLET_CHECK(send_pkt(sock, kAdbOpen, vid_host, 0, la.data(), la.size() + 1));
        while (dev_by_host.find(vid_host) == dev_by_host.end() && !closed_by_host[vid_host]) {
            pump_one();
        }
        if (dev_by_host.find(vid_host) != dev_by_host.end()) {
            vid_dev = dev_by_host[vid_host];
            break;
        }
        usleep(25000);
    }
    ARTLET_CHECK(vid_dev != 0);
    aud_dev = open_stream_mux(aud_host, "localabstract:scrcpy_0000abcd");
    ctl_dev = open_stream_mux(ctl_host, "localabstract:scrcpy_0000abcd");
    ARTLET_CHECK(aud_dev != 0 && ctl_dev != 0);

    // Video stream: 1-byte dummy + 64-byte device name + 12-byte codec meta + config + IDR!
    auto dummy = read_stream_exact(vid_host, 1);
    ARTLET_CHECK(dummy[0] == 0x00);
    auto dev_meta = read_stream_exact(vid_host, 64);
    ARTLET_CHECK(std::strncmp(reinterpret_cast<const char*>(dev_meta.data()), "Artlet", 6) == 0);
    auto vhdr = read_stream_exact(vid_host, 12);
    ARTLET_CHECK(vhdr[0] == 'h' && vhdr[1] == '2' && vhdr[2] == '6' && vhdr[3] == '4');
    uint32_t vw = (uint32_t(vhdr[4]) << 24) | (uint32_t(vhdr[5]) << 16) | (uint32_t(vhdr[6]) << 8) | vhdr[7];
    uint32_t vh = (uint32_t(vhdr[8]) << 24) | (uint32_t(vhdr[9]) << 16) | (uint32_t(vhdr[10]) << 8) | vhdr[11];
    ARTLET_CHECK(vw == 160 && vh == 240);

    // Config packet (bit 63 set) -> SPS/PPS
    auto cfg_hdr = read_stream_exact(vid_host, 12);
    ARTLET_CHECK((cfg_hdr[0] & 0x80u) != 0);
    uint32_t cfg_len = (uint32_t(cfg_hdr[8]) << 24) | (uint32_t(cfg_hdr[9]) << 16) |
                       (uint32_t(cfg_hdr[10]) << 8) | cfg_hdr[11];
    auto cfg_nal = read_stream_exact(vid_host, cfg_len);
    ARTLET_CHECK(cfg_nal.size() > 10 && (cfg_nal[4] & 31) == 7);

    // IDR packet may start with AUD and SEI before the first IDR slice.
    auto idr_hdr = read_stream_exact(vid_host, 12);
    ARTLET_CHECK((idr_hdr[0] & 0x40u) != 0);
    uint32_t idr_len = (uint32_t(idr_hdr[8]) << 24) | (uint32_t(idr_hdr[9]) << 16) |
                       (uint32_t(idr_hdr[10]) << 8) | idr_hdr[11];
    auto idr_nal = read_stream_exact(vid_host, idr_len);
    bool found_idr = false;
    for (size_t n = 3; n < idr_nal.size(); ++n) {
        if (!idr_nal[n-3] && !idr_nal[n-2] && idr_nal[n-1] == 1 && (idr_nal[n] & 31) == 5)
            found_idr = true;
    }
    ARTLET_CHECK(found_idr);
    if (artlet::media::hardware().avc_decode && artlet::media::hardware().avc_encode) {
        auto decoder = artlet::media::Decoder::open(false, cfg_nal);
        std::vector<artlet::media::Picture> frames;
        ARTLET_CHECK(decoder);
        ARTLET_CHECK(decoder->decode(idr_nal, 0, artlet::media::PixelFormat::Rgba, frames));
        ARTLET_CHECK(decoder->decode({}, 0, artlet::media::PixelFormat::Rgba, frames));
        ARTLET_CHECK(frames.size() == 1 && frames[0].width == 160 && frames[0].height == 240);
    }

    // Audio stream gracefully signals disabled (0x00000000).
    auto aud_meta = read_stream_exact(aud_host, 4);
    ARTLET_CHECK(aud_meta[0] == 0 && aud_meta[1] == 0 && aud_meta[2] == 0 && aud_meta[3] == 0);

    // Control stream: send high-rate touch burst (DOWN + 20x MOVE + UP) + SET_CLIPBOARD ACK check.
    {
        auto append_touch = [](std::vector<uint8_t>& out, uint8_t action, int32_t x, int32_t y) {
            out.push_back(2u);      // TYPE_INJECT_TOUCH_EVENT
            out.push_back(action);  // 0=DOWN, 1=UP, 2=MOVE
            for (int k = 0; k < 8; ++k) out.push_back(0u);  // pointer_id
            out.push_back(static_cast<uint8_t>((x >> 24) & 0xFF));
            out.push_back(static_cast<uint8_t>((x >> 16) & 0xFF));
            out.push_back(static_cast<uint8_t>((x >> 8) & 0xFF));
            out.push_back(static_cast<uint8_t>(x & 0xFF));
            out.push_back(static_cast<uint8_t>((y >> 24) & 0xFF));
            out.push_back(static_cast<uint8_t>((y >> 16) & 0xFF));
            out.push_back(static_cast<uint8_t>((y >> 8) & 0xFF));
            out.push_back(static_cast<uint8_t>(y & 0xFF));
            out.push_back(0u); out.push_back(160u);  // screen w=160
            out.push_back(0u); out.push_back(240u);  // screen h=240
            out.push_back(0xFFu); out.push_back(0xFFu);  // pressure
            for (int k = 0; k < 8; ++k) out.push_back(0u);  // action_button + buttons
        };
        std::vector<uint8_t> burst;
        append_touch(burst, 0u, 80, 120);
        for (int i = 0; i < 20; ++i) append_touch(burst, 2u, 80, 120 - i * 3);
        append_touch(burst, 1u, 80, 60);
        ARTLET_CHECK(send_pkt(sock, kAdbWrte, ctl_host, ctl_dev, burst.data(), burst.size()));
        // Drain OKAY for touch burst before sending clipboard check.
        pump_one();
    }
    {
        std::vector<uint8_t> msg;
        msg.push_back(9u);  // TYPE_SET_CLIPBOARD
        const uint8_t seq_bytes[8] = {0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88};
        msg.insert(msg.end(), seq_bytes, seq_bytes + 8);
        msg.push_back(0u);  // paste = false
        msg.push_back(0u); msg.push_back(0u); msg.push_back(0u); msg.push_back(5u);  // len = 5
        msg.insert(msg.end(), {'h', 'e', 'l', 'l', 'o'});
        ARTLET_CHECK(send_pkt(sock, kAdbWrte, ctl_host, ctl_dev, msg.data(), msg.size()));
        auto ack = read_stream_exact(ctl_host, 9);
        ARTLET_CHECK(ack[0] == 1u);  // DEVICE_MSG_TYPE_ACK_CLIPBOARD
        ARTLET_CHECK(std::memcmp(ack.data() + 1, seq_bytes, 8) == 0);
    }

    // Close streams and verify clean shutdown.
    ARTLET_CHECK(send_pkt(sock, kAdbClse, ctl_host, ctl_dev, nullptr, 0));
    ARTLET_CHECK(send_pkt(sock, kAdbClse, vid_host, vid_dev, nullptr, 0));
    ARTLET_CHECK(send_pkt(sock, kAdbClse, sh_host, sh_dev, nullptr, 0));

    ::close(sock);
    ctl.stop();
    adb_srv.stop();
    backend.stop();
    fs::remove_all(base);
    std::cout << "[PASS] test_adb_reverse_localabstract_and_scrcpy\n";
}

void test_phase2_app_shell_and_streaming_logcat() {
    using namespace artlet::shell;

    const fs::path base = fs::temp_directory_path() /
                          ("artlet-p2-shell-test-" + std::to_string(static_cast<long>(::getpid())));
    fs::remove_all(base);
    fs::create_directories(base);

    artlet::tests::FakeBackend backend;
    artlet_runtime_config_t cfg{};
    cfg.api_version = ARTLET_RUNTIME_API_VERSION;
    cfg.display_width = 360;
    cfg.display_height = 640;
    cfg.display_dpi = 240;
    std::string err;
    ARTLET_CHECK(backend.start(cfg, &err) == ARTLET_OK);

    auto& host = VirtualShellHost::instance();
    host.reset();
    ShellEnvConfig env;
    env.data_dir = base;
    env.package_name = "dev.artlet.fake";
    env.logical_uid = 10042;
    env.backend = &backend;
    host.configure(env);

    // Log capture starts disabled by default (zero overhead).
    ARTLET_CHECK(!host.log_capture_enabled());
    host.append_log({1, 10042, 10, 'I', "IgnoredTag", "dropped when capture disabled"});
    ARTLET_CHECK(host.log_buffer().snapshot(0).empty());

    // 1. NDK app_popen / app_pclose / app_system (CallerRole::App, zero fork).
    {
        FILE* fp = VirtualShellHost::app_popen("getprop ro.build.version.sdk", "r");
        ARTLET_CHECK(fp != nullptr);
        char buf[128] = {};
        size_t n = std::fread(buf, 1, sizeof(buf) - 1, fp);
        int wst = VirtualShellHost::app_pclose(fp);
        ARTLET_CHECK(WIFEXITED(wst) && WEXITSTATUS(wst) == 0);
        ARTLET_CHECK(std::string(buf, n) == "37\n");

        FILE* denied = VirtualShellHost::app_popen("setprop debug.x 1", "r");
        ARTLET_CHECK(denied != nullptr);
        int dwst = VirtualShellHost::app_pclose(denied);
        ARTLET_CHECK(WIFEXITED(dwst) && WEXITSTATUS(dwst) == 126);

        FILE* wp = VirtualShellHost::app_popen("cat > /sdcard/from_popen.txt", "w");
        ARTLET_CHECK(wp != nullptr);
        const char msg[] = "hello-via-popen\n";
        ARTLET_CHECK(std::fwrite(msg, 1, sizeof(msg) - 1, wp) == sizeof(msg) - 1);
        int wwst = VirtualShellHost::app_pclose(wp);
        ARTLET_CHECK(WIFEXITED(wwst) && WEXITSTATUS(wwst) == 0);
        std::string read_back;
        ARTLET_CHECK(host.engine().vfs().read_file(
                         "/sdcard/from_popen.txt", "/",
                         CallerIdentity::app(10042, "dev.artlet.fake"), &read_back) == VfsStatus::Ok);
        ARTLET_CHECK(read_back == "hello-via-popen\n");

        ARTLET_CHECK(VirtualShellHost::app_system(nullptr) == 1);
        int sst = VirtualShellHost::app_system("echo sys-ok > /sdcard/from_sys.txt");
        ARTLET_CHECK(WIFEXITED(sst) && WEXITSTATUS(sst) == 0);
        int dst = VirtualShellHost::app_system("input tap 1 2");
        ARTLET_CHECK(WIFEXITED(dst) && WEXITSTATUS(dst) == 126);
    }

    // 2. Java UNIXProcess sandbox hooks (direct exec, sh -c + redirectErr, stdin sh, destroy).
    auto drain_fd = [](int fd) -> std::string {
        std::string out;
        char b[512];
        while (true) {
            ssize_t n = ::read(fd, b, sizeof(b));
            if (n <= 0) break;
            out.append(b, static_cast<size_t>(n));
        }
        ::close(fd);
        return out;
    };
    {
        int fds[3] = {-1, -1, -1};
        int pid = host.spawn_java_process(
            {"/system/bin/getprop", "ro.build.version.sdk"}, {}, "", fds, false, &err);
        ARTLET_CHECK(pid >= 200000 && fds[0] >= 0 && fds[1] >= 0 && fds[2] >= 0);
        std::string out = drain_fd(fds[1]);
        std::string serr = drain_fd(fds[2]);
        ::close(fds[0]);
        ARTLET_CHECK(host.wait_java_process(pid) == 0);
        ARTLET_CHECK(out == "37\n" && serr.empty());

        int fds_b[3] = {-1, -1, -1};
        int pid_b = host.spawn_java_process(
            {"/system/bin/sh", "-c", "echo hi && input tap 1 2"}, {}, "", fds_b, true, &err);
        ARTLET_CHECK(pid_b >= 200000 && fds_b[1] >= 0 && fds_b[2] == -1);
        std::string out_b = drain_fd(fds_b[1]);
        ::close(fds_b[0]);
        ARTLET_CHECK(host.wait_java_process(pid_b) == 126);
        ARTLET_CHECK(out_b.find("hi\n") != std::string::npos);
        ARTLET_CHECK(out_b.find("Permission denied") != std::string::npos);

        int fds_c[3] = {-1, -1, -1};
        int pid_c = host.spawn_java_process({"/system/bin/sh"}, {}, "", fds_c, false, &err);
        ARTLET_CHECK(pid_c >= 200000);
        const char script[] = "id\nexit 5\n";
        ARTLET_CHECK(::write(fds_c[0], script, sizeof(script) - 1) ==
                     static_cast<ssize_t>(sizeof(script) - 1));
        ::close(fds_c[0]);
        std::string out_c = drain_fd(fds_c[1]);
        ::close(fds_c[2]);
        ARTLET_CHECK(host.wait_java_process(pid_c) == 5);
        ARTLET_CHECK(out_c.find("uid=10042(u0_a42)") != std::string::npos);
        ARTLET_CHECK(out_c.find("artlet:") == std::string::npos);

        int fds_d[3] = {-1, -1, -1};
        int pid_d = host.spawn_java_process({"sleep", "10"}, {}, "", fds_d, false, &err);
        ARTLET_CHECK(pid_d >= 200000);
        host.destroy_java_process(pid_d);
        ::close(fds_d[0]);
        ::close(fds_d[1]);
        ::close(fds_d[2]);
        ARTLET_CHECK(host.wait_java_process(pid_d) == 130);
    }

    // 3. Live streaming logcat (tails new entries in real time until cancelled).
    {
        host.enable_log_capture(true);
        std::atomic<bool> cancel{false};
        std::mutex out_mu;
        std::string streamed;
        std::thread reader([&]() {
            ShellStreams s;
            s.cancelled = &cancel;
            s.write_stdout = [&](const char* d, size_t n) {
                std::lock_guard<std::mutex> lock(out_mu);
                streamed.append(d, n);
            };
            (void)host.engine().execute("logcat -s LiveTag", CallerIdentity::adb_shell(), s);
        });
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        host.append_log({100, 10042, 42, 'I', "LiveTag", "realtime-event-1"});
        host.append_log({101, 10042, 42, 'I', "OtherTag", "filtered-out"});
        for (int i = 0; i < 40; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(15));
            std::lock_guard<std::mutex> lock(out_mu);
            if (streamed.find("realtime-event-1") != std::string::npos) break;
        }
        cancel.store(true, std::memory_order_release);
        host.log_buffer().notify_all();
        reader.join();
        ARTLET_CHECK(streamed.find("I/LiveTag") != std::string::npos);
        ARTLET_CHECK(streamed.find("realtime-event-1") != std::string::npos);
        ARTLET_CHECK(streamed.find("filtered-out") == std::string::npos);
    }

    host.reset();
    backend.stop();
    fs::remove_all(base);
    std::cout << "[PASS] test_phase2_app_shell_and_streaming_logcat\n";
}

void test_adb_delayed_ack_and_frame_hub() {
    // 1. FrameCommitHub multi-subscriber fan-out and clean unsubscribe.
    {
        class ListenerTestBackend final : public artlet::runtime::IRuntimeBackend {
        public:
            std::string name() const override { return "listener-test"; }
            artlet_status_t start(const artlet_runtime_config_t&, std::string*) override { return ARTLET_OK; }
            void stop() override {}
            artlet_status_t tap(int32_t, int32_t, uint64_t*, std::string*) override { return ARTLET_OK; }
            artlet_status_t tap_tag(const std::string&, uint64_t*, std::string*) override { return ARTLET_OK; }
            artlet_status_t touch(artlet::runtime::TouchAction, int32_t, int32_t, uint64_t*, std::string*) override {
                return ARTLET_OK;
            }
            artlet_status_t swipe(int32_t, int32_t, int32_t, int32_t, int32_t, uint64_t*, std::string*) override {
                return ARTLET_OK;
            }
            artlet_status_t long_press(int32_t, int32_t, int32_t, uint64_t*, std::string*) override {
                return ARTLET_OK;
            }
            artlet_status_t long_press_tag(const std::string&, int32_t, uint64_t*, std::string*) override {
                return ARTLET_OK;
            }
            artlet_status_t scroll(const std::string&, const std::string&, int32_t, int32_t, uint64_t*,
                                   std::string*) override {
                return ARTLET_OK;
            }
            artlet_status_t key(int32_t, uint64_t*, std::string*) override { return ARTLET_OK; }
            artlet_status_t text(const std::string&, uint64_t*, std::string*) override { return ARTLET_OK; }
            artlet_status_t advance_clock(int64_t, std::string*) override { return ARTLET_OK; }
            artlet_status_t configure_network(int32_t, int32_t, artlet::runtime::NetworkState*,
                                              std::string*) override {
                return ARTLET_OK;
            }
            artlet_status_t dump_tree(bool, std::vector<artlet::runtime::UiNode>*, std::string*) override {
                return ARTLET_OK;
            }
            artlet_status_t wait_idle(artlet_idle_mode_t, uint64_t, uint32_t, artlet_idle_report_t*,
                                      std::string*) override {
                return ARTLET_OK;
            }
            artlet_status_t snapshot(artlet::runtime::SnapshotResult*, std::string*, bool, bool) override {
                return ARTLET_OK;
            }
            bool copy_frame_if_newer(uint64_t, uint64_t*, uint32_t*, uint32_t*, uint32_t*,
                                     std::vector<uint8_t>*, artlet::gfx::SharedFrame*) const override {
                return false;
            }
            artlet::json::Value status_json() const override { return artlet::json::Value(artlet::json::Value::Object{}); }
            void set_frame_commit_listener(FrameCommitListener listener) override {
                std::lock_guard<std::mutex> lock(lmu_);
                listener_ = std::move(listener);
                ++set_calls_;
            }
            void emit_commit(uint64_t fid) {
                std::lock_guard<std::mutex> lock(lmu_);
                if (listener_) listener_(fid);
            }
            bool has_listener() {
                std::lock_guard<std::mutex> lock(lmu_);
                return static_cast<bool>(listener_);
            }
            int set_calls() {
                std::lock_guard<std::mutex> lock(lmu_);
                return set_calls_;
            }

        private:
            std::mutex lmu_;
            FrameCommitListener listener_;
            int set_calls_ = 0;
        };

        ListenerTestBackend tb;
        std::atomic<uint64_t> got_a{0};
        std::atomic<uint64_t> got_b{0};
        {
            auto sub_a = artlet::gfx::FrameCommitHub::instance().subscribe(
                tb, [&](uint64_t fid) { got_a.store(fid); });
            ARTLET_CHECK(tb.has_listener());
            ARTLET_CHECK(tb.set_calls() == 1);
            {
                auto sub_b = artlet::gfx::FrameCommitHub::instance().subscribe(
                    tb, [&](uint64_t fid) { got_b.store(fid); });
                // Second subscriber shares the single backend listener without overwriting.
                ARTLET_CHECK(tb.set_calls() == 1);
                tb.emit_commit(42);
                ARTLET_CHECK(got_a.load() == 42 && got_b.load() == 42);
            }
            // After sub_b unsubscribes, sub_a still receives commits.
            ARTLET_CHECK(tb.has_listener());
            tb.emit_commit(43);
            ARTLET_CHECK(got_a.load() == 43 && got_b.load() == 42);
        }
        // After all subscribers unsubscribe, backend listener is cleared cleanly.
        ARTLET_CHECK(!tb.has_listener());
    }

    // 2. ADB 1 MiB max_payload, checksum skip (v0x01000001), and delayed_ack pipelining.
    const fs::path base = fs::temp_directory_path() /
                          ("artlet-dack-test-" + std::to_string(static_cast<long>(::getpid())));
    fs::remove_all(base);
    fs::create_directories(base);

    artlet::tests::FakeBackend backend;
    artlet_runtime_config_t cfg{};
    cfg.api_version = ARTLET_RUNTIME_API_VERSION;
    cfg.display_width = 160;
    cfg.display_height = 240;
    cfg.display_dpi = 160;
    std::string err;
    ARTLET_CHECK(backend.start(cfg, &err) == ARTLET_OK);

    artlet::adb::AdbServerConfig acfg;
    acfg.port = 0;
    acfg.notify_local_adb_server = false;
    acfg.shell_env.data_dir = base;
    acfg.shell_env.package_name = "dev.artlet.test";
    acfg.shell_env.backend = &backend;

    artlet::adb::AdbDeviceServer adb_srv;
    ARTLET_CHECK(adb_srv.start(acfg, &err));

    // Register localabstract:bulk that immediately blasts 2.5 MiB on connect.
    const size_t kBulkBytes = 2u * 1024u * 1024u + 512u * 1024u;
    std::vector<uint8_t> bulk_pattern(kBulkBytes);
    for (size_t i = 0; i < kBulkBytes; ++i) {
        bulk_pattern[i] = static_cast<uint8_t>((i * 131u + 17u) & 0xFFu);
    }
    std::thread bulk_writer;
    adb_srv.register_localabstract_listener(
        "bulk", [&](std::shared_ptr<artlet::adb::AdbStream> s) {
            if (bulk_writer.joinable()) bulk_writer.join();
            bulk_writer = std::thread([s = std::move(s), &bulk_pattern]() {
                (void)s->write_all(bulk_pattern.data(), bulk_pattern.size());
                s->close();
            });
        });

    artlet::agent::ControlServer ctl(base / "artlet.sock", backend);
    ctl.set_aux_listener(adb_srv.listen_fd(), [&]() { adb_srv.on_listen_readable(); });
    ARTLET_CHECK(ctl.start(&err));

    int sock = ::socket(AF_INET, SOCK_STREAM, 0);
    ARTLET_CHECK(sock >= 0);
    struct sockaddr_in addr {};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(adb_srv.bound_port());
    ARTLET_CHECK(::connect(sock, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) == 0);

    // Negotiate 1 MiB max_payload + delayed_ack.
    const std::string cnxn_host = "host::features=shell_v2,cmd,delayed_ack";
    ARTLET_CHECK(send_pkt(sock, kAdbCnxn, 0x01000001u, 1024u * 1024u, cnxn_host.data(), cnxn_host.size()));
    AdbHdr h{};
    std::vector<uint8_t> body;
    ARTLET_CHECK(recv_pkt(sock, &h, &body));
    ARTLET_CHECK(h.command == kAdbCnxn);
    ARTLET_CHECK(h.arg0 == 0x01000001u);
    ARTLET_CHECK(h.arg1 == 1024u * 1024u);
    std::string dev_banner(reinterpret_cast<const char*>(body.data()), body.size());
    ARTLET_CHECK(dev_banner.find("delayed_ack") != std::string::npos);

    // Case A: 32 MiB initial send credit -> all 3 chunks (1 MiB + 1 MiB + 0.5 MiB) arrive
    // pipelined with ZERO intermediate A_OKAY packets and data_check == 0!
    {
        const uint32_t host_id = 40;
        const uint32_t init_credit = 32u * 1024u * 1024u;
        const std::string dest = "localabstract:bulk";
        ARTLET_CHECK(send_pkt(sock, kAdbOpen, host_id, init_credit, dest.data(), dest.size() + 1));
        ARTLET_CHECK(recv_pkt(sock, &h, &body));
        ARTLET_CHECK(h.command == kAdbOkay && h.arg1 == host_id);
        ARTLET_CHECK(body.size() == 4u);
        const uint32_t dev_credit = get_u32(body.data());
        ARTLET_CHECK(dev_credit == 32u * 1024u * 1024u);

        std::vector<uint8_t> received;
        received.reserve(kBulkBytes);
        int wrte_chunks = 0;
        while (true) {
            ARTLET_CHECK(recv_pkt(sock, &h, &body));
            if (h.command == kAdbWrte && h.arg1 == host_id) {
                ARTLET_CHECK(h.data_check == 0u);  // A_VERSION_SKIP_CHECKSUM
                ++wrte_chunks;
                received.insert(received.end(), body.begin(), body.end());
            } else if (h.command == kAdbClse && h.arg1 == host_id) {
                ARTLET_CHECK(send_pkt(sock, kAdbClse, host_id, h.arg0, nullptr, 0));
                break;
            }
        }
        ARTLET_CHECK(wrte_chunks == 3);  // 1 MiB + 1 MiB + 512 KiB
        ARTLET_CHECK(received == bulk_pattern);
    }

    // Case B: Tight 1 MiB credit -> device pauses after chunk 1 until host sends 4-byte A_OKAY credit.
    {
        const uint32_t host_id = 41;
        const uint32_t tight_credit = 1024u * 1024u;
        const std::string dest = "localabstract:bulk";
        ARTLET_CHECK(send_pkt(sock, kAdbOpen, host_id, tight_credit, dest.data(), dest.size() + 1));
        ARTLET_CHECK(recv_pkt(sock, &h, &body));
        ARTLET_CHECK(h.command == kAdbOkay && h.arg1 == host_id && body.size() == 4u);
        const uint32_t dev_id = h.arg0;

        std::vector<uint8_t> received;
        received.reserve(kBulkBytes);
        while (true) {
            ARTLET_CHECK(recv_pkt(sock, &h, &body));
            if (h.command == kAdbWrte && h.arg1 == host_id) {
                received.insert(received.end(), body.begin(), body.end());
                std::vector<uint8_t> ack;
                put_u32(ack, static_cast<uint32_t>(body.size()));
                ARTLET_CHECK(send_pkt(sock, kAdbOkay, host_id, dev_id, ack.data(), ack.size()));
            } else if (h.command == kAdbClse && h.arg1 == host_id) {
                ARTLET_CHECK(send_pkt(sock, kAdbClse, host_id, h.arg0, nullptr, 0));
                break;
            }
        }
        ARTLET_CHECK(received == bulk_pattern);
    }

    if (bulk_writer.joinable()) bulk_writer.join();
    ::close(sock);
    ctl.stop();
    adb_srv.stop();
    backend.stop();
    fs::remove_all(base);
    std::cout << "[PASS] test_adb_delayed_ack_and_frame_hub\n";
}

// Installing the process-wide application mounts is deliberately one-shot.
void test_app_files() {
    using namespace artlet;
    namespace paths = vfs::paths;
    namespace elf = guest::elf;
    char temp[] = "/tmp/artlet-files-XXXXXX";
    ARTLET_CHECK(mkdtemp(temp));
    auto base = fs::canonical(temp);
    auto plugins = base / "plugins";
    auto engine = plugins / "webview-probe";
    auto jar = engine / "engine.jar";
    fs::create_directories(engine);
    fs::create_directory(base / "data");
    fs::create_directory(base / "pack");
    std::ofstream(base / "base.apk") << "apk";
    std::ofstream(jar) << "probe";
    std::ofstream(plugins / "sibling") << "private";
    fs::create_symlink(plugins / "sibling", engine / "link");
    ARTLET_CHECK(paths::install("app.test", base / "base.apk", base / "data", base / "pack",
                                {}, plugins));
    auto can_read = [](const fs::path& file) {
        int fd = paths::open_host(AT_FDCWD, file.c_str(), O_RDONLY, 0);
        if (fd < 0) return false;
        close(fd);
        return true;
    };
    ARTLET_CHECK(!can_read(jar));
    ARTLET_CHECK(paths::discover_webview_plugins([&](const std::string& root) {
        ARTLET_CHECK(root == plugins && can_read(jar));
        ARTLET_CHECK(!can_read(plugins / "sibling") && !can_read(engine / "link"));
        ARTLET_CHECK(!can_read(engine / ".." / "sibling"));
        ARTLET_CHECK(paths::open_host(AT_FDCWD, jar.c_str(), O_WRONLY, 0) == -1);
        std::thread other([&] { ARTLET_CHECK(!can_read(jar)); });
        other.join();
        ARTLET_CHECK(!paths::discover_webview_plugins([](const auto&) {}));
    }));
    ARTLET_CHECK(!can_read(jar));

    for (auto abi : {"arm64-v8a", "x86_64"}) {
        vfs::configure({"app.test", 10001, abi, {}}, false);
        for (auto cmd : {"/system/bin/ls", "/system/bin/cat", "/system/bin/sh"}) {
            int fd = vfs::open_at(AT_FDCWD, cmd, O_RDONLY, 0);
            ARTLET_CHECK(fd >= 0);
            elf::Elf64Ehdr h{};
            ARTLET_CHECK(pread(fd, &h, sizeof(h), 0) == sizeof(h));
            ARTLET_CHECK(!memcmp(h.e_ident, "\177ELF\2\1\1", 7));
            ARTLET_CHECK(h.e_machine == (abi[0] == 'a' ? elf::kEmAArch64 : elf::kEmX86_64));
            elf::Elf64Phdr ph{};
            ARTLET_CHECK(pread(fd, &ph, sizeof(ph), h.e_phoff) == sizeof(ph));
            ARTLET_CHECK(h.e_entry == 0 && h.e_phnum == 1 && ph.p_type == elf::kPtNote);
            struct stat st{}, fst{};
            ARTLET_CHECK(vfs::stat_at(AT_FDCWD, cmd, &st, 0) == 0 && vfs::stat_fd(fd, &fst) == 0);
            ARTLET_CHECK(st.st_size == fst.st_size && uint64_t(st.st_size) == ph.p_offset + ph.p_filesz);
            ARTLET_CHECK(st.st_mode == fst.st_mode && (st.st_mode & 0777) == 0555);
            close(fd);
        }
    }
    vfs::shutdown();
    fs::remove_all(base);
    std::cout << "[PASS] test_app_files\n";
}

}  // namespace

int main() {
    test_vfs_and_shell_permissions();
    test_adb_wire_protocol_and_sync();
    test_h264_ipcm_encoder();
    test_adb_reverse_localabstract_and_scrcpy();
    test_phase2_app_shell_and_streaming_logcat();
    test_adb_delayed_ack_and_frame_hub();
    test_app_files();
    std::cout << "All Artlet ADB & VirtualShell tests passed!\n";
    return 0;
}
