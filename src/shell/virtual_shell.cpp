#include "shell/builtins.hpp"
#include "platform/file_policy.hpp"
#include "platform/system_properties.hpp"
#include "shell/virtual_shell.hpp"

#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <iomanip>
#include <set>
#include <sstream>
#include <thread>

#include "graphics/framebuffer.hpp"
#include "runtime/backend.hpp"

namespace artlet::shell {
namespace {

constexpr int kMaxShellDepth = 8;

enum class TokenKind {
    Word,
    Pipe,       // |
    AndIf,      // &&
    Background, // &
    OrIf,       // ||
    Semi,       // ;
    RedirOut,   // >
    RedirApp,   // >>
    RedirIn,    // <
    RedirErr,   // 2>
    RedirErrApp,// 2>>
    ErrToOut,   // 2>&1
};

struct Token {
    TokenKind kind = TokenKind::Word;
    std::string text;
};

struct SimpleCommand {
    std::vector<std::string> argv;
    std::string stdin_file;
    std::string stdout_file;
    bool stdout_append = false;
    std::string stderr_file;
    bool stderr_append = false;
    bool stderr_to_stdout = false;
};

enum class ChainOp { None, And, Or, Semi };

struct Pipeline {
    std::vector<SimpleCommand> cmds;
    ChainOp next_op = ChainOp::None;
};

std::string lookup_var(const std::string& name,
                       const ShellSessionState& session,
                       const CallerIdentity& caller) {
    if (name == "?") return std::to_string(session.last_exit_code);
    if (name == "PWD") return session.cwd;
    if (name == "PATH") return "/system/bin:/vendor/bin";
    if (name == "EXTERNAL_STORAGE") return "/sdcard";
    if (name == "USER") return caller.user_name;
    if (name == "UID") return std::to_string(caller.uid);
    if (name == "HOME") {
        return caller.role == CallerRole::App && !caller.package_name.empty()
                   ? ("/data/data/" + caller.package_name)
                   : "/";
    }
    auto it = session.env.find(name);
    if (it != session.env.end()) return it->second;
    return {};
}

std::vector<Token> tokenize(const std::string& line,
                            const ShellSessionState& session,
                            const CallerIdentity& caller) {
    std::vector<Token> out;
    size_t i = 0;
    const size_t n = line.size();

    auto is_space = [](char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; };
    auto is_meta = [](char c) { return c == '|' || c == '&' || c == ';' || c == '<' || c == '>'; };

    while (i < n) {
        while (i < n && is_space(line[i])) ++i;
        if (i >= n) break;
        if (line[i] == '#') break;  // Comment to EOL

        // Special 2>&1 / 2>> / 2>
        if (line[i] == '2' && i + 1 < n && line[i + 1] == '>') {
            if (i + 3 < n && line[i + 2] == '&' && line[i + 3] == '1') {
                out.push_back({TokenKind::ErrToOut, "2>&1"});
                i += 4;
                continue;
            }
            if (i + 2 < n && line[i + 2] == '>') {
                out.push_back({TokenKind::RedirErrApp, "2>>"});
                i += 3;
                continue;
            }
            out.push_back({TokenKind::RedirErr, "2>"});
            i += 2;
            continue;
        }

        if (line[i] == '|') {
            if (i + 1 < n && line[i + 1] == '|') {
                out.push_back({TokenKind::OrIf, "||"});
                i += 2;
            } else {
                out.push_back({TokenKind::Pipe, "|"});
                ++i;
            }
            continue;
        }
        if (line[i] == '&') {
            ++i;
            if (i < n && line[i] == '&') {
                ++i;
                out.push_back({TokenKind::AndIf, "&&"});
            } else {
                out.push_back({TokenKind::Background, "&"});
            }
            continue;
        }
        if (line[i] == ';') {
            out.push_back({TokenKind::Semi, ";"});
            ++i;
            continue;
        }
        if (line[i] == '>') {
            if (i + 1 < n && line[i + 1] == '>') {
                out.push_back({TokenKind::RedirApp, ">>"});
                i += 2;
            } else {
                out.push_back({TokenKind::RedirOut, ">"});
                ++i;
            }
            continue;
        }
        if (line[i] == '<') {
            out.push_back({TokenKind::RedirIn, "<"});
            ++i;
            continue;
        }

        std::string word;
        bool in_single = false;
        bool in_double = false;
        while (i < n) {
            const char c = line[i];
            if (!in_single && !in_double && (is_space(c) || is_meta(c))) {
                break;
            }
            if (c == '\'' && !in_double) {
                in_single = !in_single;
                ++i;
                continue;
            }
            if (c == '"' && !in_single) {
                in_double = !in_double;
                ++i;
                continue;
            }
            if (c == '\\' && !in_single && i + 1 < n) {
                ++i;
                word.push_back(line[i++]);
                continue;
            }
            if (c == '$' && !in_single) {
                ++i;
                if (i < n && line[i] == '?') {
                    word += lookup_var("?", session, caller);
                    ++i;
                } else if (i < n && line[i] == '{') {
                    ++i;
                    size_t end = line.find('}', i);
                    if (end == std::string::npos) end = n;
                    word += lookup_var(line.substr(i, end - i), session, caller);
                    i = (end < n) ? (end + 1) : n;
                } else {
                    size_t start = i;
                    while (i < n && (std::isalnum(static_cast<unsigned char>(line[i])) || line[i] == '_')) {
                        ++i;
                    }
                    if (i > start) {
                        word += lookup_var(line.substr(start, i - start), session, caller);
                    } else {
                        word.push_back('$');
                    }
                }
                continue;
            }
            word.push_back(c);
            ++i;
        }
        out.push_back({TokenKind::Word, std::move(word)});
    }
    return out;
}

bool parse_pipelines(const std::vector<Token>& tokens,
                     std::vector<Pipeline>* out,
                     std::string* err) {
    out->clear();
    Pipeline cur_pipe;
    SimpleCommand cur_cmd;

    auto flush_cmd = [&]() {
        if (!cur_cmd.argv.empty() || !cur_cmd.stdout_file.empty() ||
            !cur_cmd.stdin_file.empty() || !cur_cmd.stderr_file.empty()) {
            cur_pipe.cmds.push_back(std::move(cur_cmd));
            cur_cmd = {};
        }
    };

    for (size_t i = 0; i < tokens.size(); ++i) {
        const auto& tk = tokens[i];
        switch (tk.kind) {
            case TokenKind::Background:
                if (err) *err = "background jobs are not supported";
                return false;
            case TokenKind::Word:
                cur_cmd.argv.push_back(tk.text);
                break;
            case TokenKind::Pipe:
                flush_cmd();
                if (cur_pipe.cmds.empty()) {
                    if (err) *err = "syntax error near '|'";
                    return false;
                }
                break;
            case TokenKind::AndIf:
            case TokenKind::OrIf:
            case TokenKind::Semi:
                flush_cmd();
                if (!cur_pipe.cmds.empty()) {
                    cur_pipe.next_op = (tk.kind == TokenKind::AndIf)
                                           ? ChainOp::And
                                           : (tk.kind == TokenKind::OrIf ? ChainOp::Or : ChainOp::Semi);
                    out->push_back(std::move(cur_pipe));
                    cur_pipe = {};
                }
                break;
            case TokenKind::RedirOut:
            case TokenKind::RedirApp:
                if (i + 1 >= tokens.size() || tokens[i + 1].kind != TokenKind::Word) {
                    if (err) *err = "syntax error: missing redirect target";
                    return false;
                }
                cur_cmd.stdout_file = tokens[++i].text;
                cur_cmd.stdout_append = (tk.kind == TokenKind::RedirApp);
                break;
            case TokenKind::RedirIn:
                if (i + 1 >= tokens.size() || tokens[i + 1].kind != TokenKind::Word) {
                    if (err) *err = "syntax error: missing input redirect target";
                    return false;
                }
                cur_cmd.stdin_file = tokens[++i].text;
                break;
            case TokenKind::RedirErr:
            case TokenKind::RedirErrApp:
                if (i + 1 >= tokens.size() || tokens[i + 1].kind != TokenKind::Word) {
                    if (err) *err = "syntax error: missing stderr redirect target";
                    return false;
                }
                cur_cmd.stderr_file = tokens[++i].text;
                cur_cmd.stderr_append = (tk.kind == TokenKind::RedirErrApp);
                break;
            case TokenKind::ErrToOut:
                cur_cmd.stderr_to_stdout = true;
                break;
        }
    }
    flush_cmd();
    if (!cur_pipe.cmds.empty()) {
        out->push_back(std::move(cur_pipe));
    }
    return true;
}

std::string basename_cmd(std::string_view raw) {
    size_t pos = raw.rfind('/');
    return std::string(pos == std::string_view::npos ? raw : raw.substr(pos + 1));
}

std::string xml_escape(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (char c : s) {
        switch (c) {
            case '&': out += "&amp;"; break;
            case '<': out += "&lt;"; break;
            case '>': out += "&gt;"; break;
            case '"': out += "&quot;"; break;
            case '\'': out += "&apos;"; break;
            default: out.push_back(c); break;
        }
    }
    return out;
}

int32_t parse_android_keycode(const std::string& tok) {
    char* end = nullptr;
    long val = std::strtol(tok.c_str(), &end, 10);
    if (end && *end == '\0' && !tok.empty()) {
        return static_cast<int32_t>(val);
    }
    struct KeyName {
        const char* name;
        int32_t code;
    };
    static constexpr KeyName kKeyMap[] = {
        {"KEYCODE_HOME", 3},          {"KEYCODE_BACK", 4},        {"KEYCODE_DPAD_UP", 19},
        {"KEYCODE_DPAD_DOWN", 20},    {"KEYCODE_DPAD_LEFT", 21},  {"KEYCODE_DPAD_RIGHT", 22},
        {"KEYCODE_DPAD_CENTER", 23},  {"KEYCODE_VOLUME_UP", 24},  {"KEYCODE_VOLUME_DOWN", 25},
        {"KEYCODE_POWER", 26},        {"KEYCODE_TAB", 61},        {"KEYCODE_SPACE", 62},
        {"KEYCODE_ENTER", 66},        {"KEYCODE_DEL", 67},        {"KEYCODE_MENU", 82},
        {"KEYCODE_SEARCH", 84},       {"KEYCODE_ESCAPE", 111},    {"KEYCODE_FORWARD_DEL", 112},
        {"KEYCODE_APP_SWITCH", 187},
    };
    for (const auto& k : kKeyMap) {
        if (tok == k.name) return k.code;
    }
    return -1;
}

std::string format_mode_string(uint32_t mode) {
    std::string s(10, '-');
    if (S_ISDIR(mode)) s[0] = 'd';
    else if (S_ISLNK(mode)) s[0] = 'l';
    if (mode & 0400u) s[1] = 'r';
    if (mode & 0200u) s[2] = 'w';
    if (mode & 0100u) s[3] = 'x';
    if (mode & 0040u) s[4] = 'r';
    if (mode & 0020u) s[5] = 'w';
    if (mode & 0010u) s[6] = 'x';
    if (mode & 0004u) s[7] = 'r';
    if (mode & 0002u) s[8] = 'w';
    if (mode & 0001u) s[9] = 'x';
    return s;
}

std::vector<std::string> split_lines(const std::string& text) {
    std::vector<std::string> lines;
    size_t pos = 0;
    while (pos < text.size()) {
        size_t nl = text.find('\n', pos);
        if (nl == std::string::npos) {
            lines.push_back(text.substr(pos));
            break;
        }
        lines.push_back(text.substr(pos, nl - pos));
        pos = nl + 1;
    }
    return lines;
}

void log_shell_denied(const CallerIdentity& caller, const std::string& cmd) {
    std::fprintf(stderr, "[Artlet][SHELL_DENIED][%s] %s\n", caller.role_tag(), cmd.c_str());
}

void log_shell_unsupported(const CallerIdentity& caller, const std::string& cmd) {
    std::fprintf(stderr, "[Artlet][SHELL_UNSUPPORTED][%s] %s\n", caller.role_tag(), cmd.c_str());
}

}  // namespace

// ---- LogRingBuffer ----

void LogRingBuffer::append(Entry entry) {
    {
        std::lock_guard<std::mutex> lock(mu_);
        entry.seq = next_seq_++;
        if (entries_.size() >= kMaxEntries) {
            entries_.pop_front();
        }
        entries_.push_back(std::move(entry));
    }
    cv_.notify_all();
}

std::vector<LogRingBuffer::Entry> LogRingBuffer::snapshot(uint32_t filter_uid_only,
                                                          size_t max_lines) const {
    std::lock_guard<std::mutex> lock(mu_);
    std::vector<Entry> out;
    out.reserve(entries_.size());
    for (const auto& e : entries_) {
        if (filter_uid_only != 0 && e.uid != filter_uid_only) continue;
        out.push_back(e);
    }
    if (max_lines > 0 && out.size() > max_lines) {
        out.erase(out.begin(), out.end() - static_cast<std::ptrdiff_t>(max_lines));
    }
    return out;
}

void LogRingBuffer::wait_after(uint64_t after_seq,
                               uint32_t filter_uid_only,
                               std::atomic<bool>* cancelled,
                               std::vector<Entry>* out,
                               int timeout_ms) const {
    if (!out) return;
    out->clear();
    std::unique_lock<std::mutex> lock(mu_);
    auto has_new = [&]() {
        if (cancelled && cancelled->load(std::memory_order_acquire)) return true;
        return !entries_.empty() && entries_.back().seq > after_seq;
    };
    if (!has_new()) {
        cv_.wait_for(lock, std::chrono::milliseconds(timeout_ms), has_new);
    }
    for (const auto& e : entries_) {
        if (e.seq <= after_seq) continue;
        if (filter_uid_only != 0 && e.uid != filter_uid_only) continue;
        out->push_back(e);
    }
}

void LogRingBuffer::clear() {
    std::lock_guard<std::mutex> lock(mu_);
    entries_.clear();
}

void LogRingBuffer::notify_all() {
    cv_.notify_all();
}

// ---- VirtualShellEngine ----

VirtualShellEngine::VirtualShellEngine(ShellEnvConfig config)
    : config_(std::move(config)), vfs_(config_) {}

bool VirtualShellEngine::has_builtin(std::string_view name) {
    return std::binary_search(kBuiltinList.begin(), kBuiltinList.end(), name);
}

const std::vector<std::string_view>& VirtualShellEngine::builtin_names() {
    static const std::vector<std::string_view> names(kBuiltinList.begin(), kBuiltinList.end());
    return names;
}

bool VirtualShellEngine::is_app_public_property(std::string_view key) {
    static constexpr std::string_view kAllowedPrefixes[] = {
        "ro.build.",
        "ro.product.",
        "ro.sf.",
        "ro.hardware",
        "ro.board.",
        "ro.arch",
        "ro.boot.hardware",
        "ro.boot.verifiedbootstate",
        "ro.boot.flash.locked",
        "ro.boot.vbmeta.",
        "ro.boot.veritymode",
        "ro.boot.warranty_bit",
        "ro.secure",
        "ro.debuggable",
        "ro.oem_unlock_supported",
        "ro.dalvik.",
        "dalvik.vm.",
        "persist.sys.timezone",
        "persist.sys.locale",
        "sys.boot_completed",
        "sys.oem_unlock_allowed",
        "dev.bootcomplete",
    };
    for (auto p : kAllowedPrefixes) {
        if (key.size() >= p.size() && key.substr(0, p.size()) == p) {
            return true;
        }
    }
    return false;
}

std::unordered_map<std::string, std::string> VirtualShellEngine::build_base_properties() const {
    uint32_t dpi = runtime::kDefaultDisplayDpi;
    if (config_.backend) {
        auto st = config_.backend->status_json();
        if (st.is_object() && st.has("display")) {
            auto disp = st.get("display");
            if (disp.is_object() && disp.has("dpi")) {
                dpi = static_cast<uint32_t>(disp.get("dpi").as_int(runtime::kDefaultDisplayDpi));
            }
        }
    }

    std::unordered_map<std::string, std::string> props = {
        {"ro.build.version.sdk", "37"},
        {"ro.build.version.release", "17"},
        {"ro.build.version.codename", "REL"},
        {"ro.build.type", "user"},
        {"ro.build.tags", "release-keys"},
        {"ro.build.fingerprint", "artlet/artlet/artlet:17/BP2A/artlet:user/release-keys"},
        {"ro.product.name", "artlet"},
        {"ro.product.device", "artlet"},
        {"ro.product.model", "Artlet"},
        {"ro.product.brand", "Artlet"},
        {"ro.product.manufacturer", "Artlet"},
        {"ro.hardware", "artlet"},
        {"ro.boot.verifiedbootstate", "green"},
        {"ro.boot.flash.locked", "1"},
        {"ro.boot.vbmeta.device_state", "locked"},
        {"ro.boot.veritymode", "enforcing"},
        {"ro.boot.warranty_bit", "0"},
        {"ro.secure", "1"},
        {"ro.debuggable", "0"},
        {"ro.oem_unlock_supported", "0"},
        {"ro.sf.lcd_density", std::to_string(dpi)},
        {"sys.boot_completed", "1"},
        {"sys.oem_unlock_allowed", "0"},
        {"dev.bootcomplete", "1"},
        {"init.svc.adbd", "running"},
        {"persist.sys.timezone", "UTC"},
#if defined(__aarch64__)
        {"ro.product.cpu.abi", "arm64-v8a"},
        {"ro.product.cpu.abilist", "arm64-v8a"},
        {"ro.product.cpu.abilist64", "arm64-v8a"},
#else
        {"ro.product.cpu.abi", "x86_64"},
        {"ro.product.cpu.abilist", "x86_64,arm64-v8a"},
        {"ro.product.cpu.abilist64", "x86_64,arm64-v8a"},
#endif
    };

    for (auto& [k, v] : artlet::platform::list_system_properties()) {
        props[std::move(k)] = std::move(v);
    }

    std::lock_guard<std::mutex> lock(state_mu_);
    for (const auto& [k, v] : prop_overrides_) {
        props[k] = v;
    }
    return props;
}

std::string VirtualShellEngine::get_property(const std::string& key,
                                             const CallerIdentity& caller) const {
    if (!caller.has_cap(kCapAllProps) && !is_app_public_property(key)) {
        return {};
    }
    auto props = build_base_properties();
    auto it = props.find(key);
    return it != props.end() ? it->second : std::string();
}

std::vector<std::pair<std::string, std::string>> VirtualShellEngine::list_properties(
    const CallerIdentity& caller) const {
    auto props = build_base_properties();
    std::vector<std::pair<std::string, std::string>> out;
    out.reserve(props.size());
    for (auto& [k, v] : props) {
        if (!caller.has_cap(kCapAllProps) && !is_app_public_property(k)) continue;
        out.emplace_back(k, v);
    }
    std::sort(out.begin(), out.end());
    return out;
}

bool VirtualShellEngine::set_property(const std::string& key, const std::string& value) {
    if (key.empty() || key.rfind("ro.", 0) == 0) return false;
    std::lock_guard<std::mutex> lock(state_mu_);
    prop_overrides_[key] = value;
    return true;
}

int VirtualShellEngine::execute(const std::string& command_line,
                                const CallerIdentity& caller,
                                const ShellStreams& streams,
                                ShellSessionState* session) {
    ShellSessionState local_state;
    ShellSessionState& st = session ? *session : local_state;
    const int rc = execute_pipeline_list(command_line, caller, streams, st, 0);
    st.last_exit_code = rc;
    return rc;
}

int VirtualShellEngine::execute_argv(const std::vector<std::string>& argv,
                                     const CallerIdentity& caller,
                                     const ShellStreams& streams,
                                     ShellSessionState* session) {
    if (argv.empty()) return 0;
    ShellSessionState local_state;
    ShellSessionState& st = session ? *session : local_state;
    const int rc = invoke_builtin(argv, caller, streams, st, 0);
    st.last_exit_code = rc;
    return rc;
}

int VirtualShellEngine::execute_pipeline_list(const std::string& command_line,
                                              const CallerIdentity& caller,
                                              const ShellStreams& streams,
                                              ShellSessionState& session,
                                              int depth) {
    if (depth > kMaxShellDepth) {
        streams.err("artlet-sh: maximum shell recursion depth exceeded\n");
        return 1;
    }
    auto tokens = tokenize(command_line, session, caller);
    if (tokens.empty()) return 0;

    std::vector<Pipeline> pipes;
    std::string parse_err;
    if (!parse_pipelines(tokens, &pipes, &parse_err)) {
        streams.err("artlet-sh: " + parse_err + "\n");
        return 2;
    }

    int last_rc = 0;
    ChainOp prev_op = ChainOp::Semi;
    for (const auto& pl : pipes) {
        if (streams.is_cancelled()) return 130;
        if (prev_op == ChainOp::And && last_rc != 0) {
            prev_op = pl.next_op;
            continue;
        }
        if (prev_op == ChainOp::Or && last_rc == 0) {
            prev_op = pl.next_op;
            continue;
        }

        std::string pipe_in = streams.stdin_data;
        for (size_t idx = 0; idx < pl.cmds.size(); ++idx) {
            const auto& cmd = pl.cmds[idx];
            const bool is_last = (idx + 1 == pl.cmds.size());

            std::string cmd_stdin = pipe_in;
            if (!cmd.stdin_file.empty()) {
                VfsStatus st = vfs_.read_file(cmd.stdin_file, session.cwd, caller, &cmd_stdin);
                if (st != VfsStatus::Ok) {
                    streams.err("artlet-sh: " + cmd.stdin_file + ": " +
                                VirtualFs::status_message(st) + "\n");
                    last_rc = 1;
                    break;
                }
            }

            std::string captured_out;
            std::string captured_err;
            const bool buffer_out = !is_last || !cmd.stdout_file.empty();
            const bool buffer_err = !cmd.stderr_file.empty() || cmd.stderr_to_stdout;

            ShellStreams stage;
            stage.stdin_data = std::move(cmd_stdin);
            stage.cancelled = streams.cancelled;
            if (buffer_out) {
                stage.write_stdout = [&](const char* d, size_t n) { captured_out.append(d, n); };
            } else {
                stage.write_stdout = streams.write_stdout;
            }
            if (cmd.stderr_to_stdout) {
                stage.write_stderr = stage.write_stdout;
            } else if (buffer_err) {
                stage.write_stderr = [&](const char* d, size_t n) { captured_err.append(d, n); };
            } else {
                stage.write_stderr = streams.write_stderr;
            }

            if (cmd.argv.empty()) {
                last_rc = 0;
            } else {
                // Handle leading POSIX `VAR=VAL` prefix assignments (e.g. `CLASSPATH=... app_process ...`).
                auto is_env_assign = [](const std::string& tok) -> size_t {
                    size_t eq = tok.find('=');
                    if (eq == std::string::npos || eq == 0) return std::string::npos;
                    if (!(std::isalpha(static_cast<unsigned char>(tok[0])) || tok[0] == '_')) {
                        return std::string::npos;
                    }
                    for (size_t k = 1; k < eq; ++k) {
                        unsigned char ch = static_cast<unsigned char>(tok[k]);
                        if (!(std::isalnum(ch) || ch == '_')) return std::string::npos;
                    }
                    return eq;
                };
                size_t cmd_start = 0;
                std::vector<std::pair<std::string, std::string>> temp_assigns;
                while (cmd_start < cmd.argv.size()) {
                    size_t eq = is_env_assign(cmd.argv[cmd_start]);
                    if (eq == std::string::npos) break;
                    temp_assigns.emplace_back(cmd.argv[cmd_start].substr(0, eq),
                                              cmd.argv[cmd_start].substr(eq + 1));
                    ++cmd_start;
                }
                if (cmd_start >= cmd.argv.size()) {
                    for (const auto& [k, v] : temp_assigns) session.env[k] = v;
                    last_rc = 0;
                } else if (temp_assigns.empty()) {
                    last_rc = invoke_builtin(cmd.argv, caller, stage, session, depth);
                } else {
                    std::vector<std::pair<std::string, std::pair<bool, std::string>>> saved;
                    for (const auto& [k, v] : temp_assigns) {
                        auto it = session.env.find(k);
                        if (it != session.env.end()) {
                            saved.push_back({k, {true, it->second}});
                        } else {
                            saved.push_back({k, {false, {}}});
                        }
                        session.env[k] = v;
                    }
                    std::vector<std::string> sub_argv(
                        cmd.argv.begin() + static_cast<std::ptrdiff_t>(cmd_start), cmd.argv.end());
                    last_rc = invoke_builtin(sub_argv, caller, stage, session, depth);
                    for (const auto& [k, prev] : saved) {
                        if (prev.first) session.env[k] = prev.second;
                        else session.env.erase(k);
                    }
                }
            }

            if (!cmd.stdout_file.empty()) {
                VfsStatus st = vfs_.write_file(cmd.stdout_file, session.cwd, caller,
                                               captured_out.data(), captured_out.size(),
                                               cmd.stdout_append);
                if (st != VfsStatus::Ok) {
                    streams.err("artlet-sh: " + cmd.stdout_file + ": " +
                                VirtualFs::status_message(st) + "\n");
                    last_rc = 1;
                }
                captured_out.clear();
            }
            if (!cmd.stderr_file.empty()) {
                VfsStatus st = vfs_.write_file(cmd.stderr_file, session.cwd, caller,
                                               captured_err.data(), captured_err.size(),
                                               cmd.stderr_append);
                if (st != VfsStatus::Ok) {
                    streams.err("artlet-sh: " + cmd.stderr_file + ": " +
                                VirtualFs::status_message(st) + "\n");
                    last_rc = 1;
                }
            }
            pipe_in = std::move(captured_out);
            session.last_exit_code = last_rc;
        }
        prev_op = pl.next_op;
    }
    return last_rc;
}

int VirtualShellEngine::invoke_builtin(const std::vector<std::string>& argv,
                                       const CallerIdentity& caller,
                                       const ShellStreams& streams,
                                       ShellSessionState& session,
                                       int depth) {
    const std::string cmd = basename_cmd(argv[0]);

    auto require_cap = [&](uint32_t cap) -> bool {
        if (caller.has_cap(cap)) return true;
        log_shell_denied(caller, cmd);
        streams.err(cmd + ": Permission denied\n");
        return false;
    };

    // ---- Shell control ----
    if (cmd == "true") return 0;
    if (cmd == "false") return 1;

    if (cmd == "toybox") {
        // Dispatch directly with the original identity. Never re-parse arguments as a script.
        static constexpr std::string_view applets[] = {
            "[", "cat", "chmod", "cp", "cut", "date", "df", "echo", "false", "getenforce",
            "getprop", "grep", "head", "id", "ifconfig", "ls", "mkdir", "mount", "mv", "netstat",
            "printf", "ps", "pwd", "rm", "rmdir", "sleep", "sort", "stat", "tail", "test", "touch",
            "tr", "true", "uname", "uniq", "wc", "which", "whoami",
        };
        if (argv.size() == 1 || argv[1] == "--help") {
            for (auto tool : applets) streams.out(std::string(tool) + " ");
            streams.out("\n");
            return 0;
        }
        if (std::find(std::begin(applets), std::end(applets), argv[1]) == std::end(applets)) {
            streams.err("toybox: Unknown command " + argv[1] + "\n");
            return 127;
        }
        return invoke_builtin({argv.begin() + 1, argv.end()}, caller, streams, session, depth + 1);
    }
    if (cmd == "mount" && argv.size() == 1) {
        return invoke_builtin({"cat", "/proc/mounts"}, caller, streams, session, depth + 1);
    }
    if (cmd == "service" && ((argv.size() == 2 && argv[1] == "list") ||
                             (argv.size() == 3 && argv[1] == "check"))) {
        if (!config_.backend) return 1;
        auto names = config_.backend->system_services();
        if (argv[1] == "check") {
            const bool found = std::find(names.begin(), names.end(), argv[2]) != names.end();
            streams.out("Service " + argv[2] + (found ? ": found\n" : ": not found\n"));
        } else {
            streams.out("Found " + std::to_string(names.size()) + " services:\n");
            for (size_t i = 0; i < names.size(); ++i)
                streams.out(std::to_string(i) + "\t" + names[i] + "\n");
        }
        return 0;
    }
    if (cmd == "ip" || cmd == "ifconfig" || cmd == "netstat" || cmd == "mount" ||
        cmd == "monkey" || cmd == "service") {
        // No host netlink, mount, UI automation, or raw Binder access from a guest command.
        streams.err(cmd + ": Permission denied\n");
        return 1;
    }

    if (cmd == "exec") {
        if (argv.size() <= 1) return 0;
        std::vector<std::string> sub(argv.begin() + 1, argv.end());
        return invoke_builtin(sub, caller, streams, session, depth + 1);
    }

    if (cmd == "sh") {
        // Inherit exact same CallerIdentity: sh -c can never escalate privileges.
        for (size_t i = 1; i < argv.size(); ++i) {
            if (argv[i] == "-c" && i + 1 < argv.size()) {
                return execute_pipeline_list(argv[i + 1], caller, streams, session, depth + 1);
            }
        }
        return 0;
    }

    if (cmd == "echo") {
        bool newline = true;
        size_t start = 1;
        if (start < argv.size() && argv[start] == "-n") {
            newline = false;
            ++start;
        }
        std::string out;
        for (size_t i = start; i < argv.size(); ++i) {
            if (i > start) out.push_back(' ');
            out += argv[i];
        }
        if (newline) out.push_back('\n');
        streams.out(out);
        return 0;
    }

    if (cmd == "printf") {
        if (argv.size() < 2) return 0;
        std::string out;
        size_t arg_idx = 2;
        const std::string& fmt = argv[1];
        for (size_t i = 0; i < fmt.size(); ++i) {
            if (fmt[i] == '\\' && i + 1 < fmt.size()) {
                char c = fmt[++i];
                if (c == 'n') out.push_back('\n');
                else if (c == 't') out.push_back('\t');
                else if (c == 'r') out.push_back('\r');
                else out.push_back(c);
            } else if (fmt[i] == '%' && i + 1 < fmt.size()) {
                char spec = fmt[++i];
                if (spec == '%') {
                    out.push_back('%');
                } else if ((spec == 's' || spec == 'd') && arg_idx < argv.size()) {
                    out += argv[arg_idx++];
                }
            } else {
                out.push_back(fmt[i]);
            }
        }
        streams.out(out);
        return 0;
    }

    if (cmd == "pwd") {
        streams.out(session.cwd + "\n");
        return 0;
    }

    if (cmd == "cd") {
        std::string target = argv.size() > 1 ? argv[1] : "/";
        VfsEntry e;
        VfsStatus st = vfs_.stat_path(target, session.cwd, caller, &e);
        if (st != VfsStatus::Ok) {
            streams.err("cd: " + target + ": " + VirtualFs::status_message(st) + "\n");
            return 1;
        }
        if (!S_ISDIR(e.mode)) {
            streams.err("cd: " + target + ": Not a directory\n");
            return 1;
        }
        session.cwd = VirtualFs::normalize_path(target, session.cwd);
        return 0;
    }

    if (cmd == "export") {
        for (size_t i = 1; i < argv.size(); ++i) {
            size_t eq = argv[i].find('=');
            if (eq != std::string::npos) {
                session.env[argv[i].substr(0, eq)] = argv[i].substr(eq + 1);
            }
        }
        return 0;
    }

    if (cmd == "env") {
        streams.out("PATH=/system/bin:/vendor/bin\n");
        streams.out("EXTERNAL_STORAGE=/sdcard\n");
        streams.out("USER=" + caller.user_name + "\n");
        streams.out("PWD=" + session.cwd + "\n");
        for (const auto& [k, v] : session.env) {
            streams.out(k + "=" + v + "\n");
        }
        return 0;
    }

    if (cmd == "getenforce") {
        if (caller.role == CallerRole::App) {
            streams.err("getenforce: Permission denied\n");
            return 1;
        }
        streams.out("Enforcing\n");
        return 0;
    }
    if (cmd == "setenforce") {
        streams.err("setenforce: Permission denied\n");
        return 1;
    }
    if (cmd == "id" && argv.size() > 1 && argv[1] == "-Z") {
        streams.out(caller.role == CallerRole::App ? std::string(vfs::policy::domain) + "\n"
                                                   : "u:r:shell:s0\n");
        return 0;
    }
    if (cmd == "id") {
        std::ostringstream oss;
        if (argv.size() > 1 && argv[1] == "-u") {
            oss << caller.uid << "\n";
        } else {
            oss << "uid=" << caller.uid << "(" << caller.user_name << ") "
                << "gid=" << caller.gid << "(" << caller.user_name << ") "
                << "groups=" << caller.gid << "(" << caller.user_name << ")\n";
        }
        streams.out(oss.str());
        return 0;
    }

    if (cmd == "whoami") {
        streams.out(caller.user_name + "\n");
        return 0;
    }

    if (cmd == "uname") {
        const std::string flag = argv.size() > 1 ? argv[1] : "-s";
#if defined(__aarch64__)
        const std::string arch = "aarch64";
#else
        const std::string arch = "x86_64";
#endif
        if (flag == "-a") {
            streams.out("Linux localhost 6.6.30-android17-artlet #1 SMP PREEMPT " + arch + " Android\n");
        } else if (flag == "-m") {
            streams.out(arch + "\n");
        } else if (flag == "-r") {
            streams.out("6.6.30-android17-artlet\n");
        } else if (flag == "-n") {
            streams.out("localhost\n");
        } else {
            streams.out("Linux\n");
        }
        return 0;
    }

    if (cmd == "which") {
        if (argv.size() < 2) return 1;
        int rc = 0;
        for (size_t i = 1; i < argv.size(); ++i) {
            const std::string target = basename_cmd(argv[i]);
            if (has_executable(target)) {
                streams.out("/system/bin/" + target + "\n");
            } else {
                rc = 1;
            }
        }
        return rc;
    }

    if (cmd == "date") {
        std::time_t now = std::time(nullptr);
        if (argv.size() > 1 && argv[1] == "+%s") {
            streams.out(std::to_string(static_cast<long long>(now)) + "\n");
            return 0;
        }
        struct tm tm_utc {};
        gmtime_r(&now, &tm_utc);
        char buf[64];
        std::strftime(buf, sizeof(buf), "%a %b %e %H:%M:%S UTC %Y\n", &tm_utc);
        streams.out(buf);
        return 0;
    }

    if (cmd == "sleep") {
        if (argv.size() < 2) return 1;
        double secs = std::strtod(argv[1].c_str(), nullptr);
        if (secs < 0.0) secs = 0.0;
        if (secs > 30.0) secs = 30.0;
        const int64_t total_ms = static_cast<int64_t>(secs * 1000.0);
        int64_t waited = 0;
        while (waited < total_ms) {
            if (streams.is_cancelled()) return 130;
            const int64_t step = std::min<int64_t>(25, total_ms - waited);
            std::this_thread::sleep_for(std::chrono::milliseconds(step));
            waited += step;
        }
        return 0;
    }

    if (cmd == "test" || cmd == "[") {
        std::vector<std::string> args(argv.begin() + 1, argv.end());
        if (cmd == "[" && !args.empty() && args.back() == "]") args.pop_back();
        if (args.empty()) return 1;
        if (args.size() == 1) return args[0].empty() ? 1 : 0;
        if (args.size() == 2) {
            const auto& op = args[0];
            const auto& val = args[1];
            if (op == "-n") return val.empty() ? 1 : 0;
            if (op == "-z") return val.empty() ? 0 : 1;
            VfsEntry e;
            VfsStatus st = vfs_.stat_path(val, session.cwd, caller, &e);
            if (op == "-e") return st == VfsStatus::Ok ? 0 : 1;
            if (op == "-f") return (st == VfsStatus::Ok && S_ISREG(e.mode)) ? 0 : 1;
            if (op == "-d") return (st == VfsStatus::Ok && S_ISDIR(e.mode)) ? 0 : 1;
            return 1;
        }
        if (args.size() == 3) {
            if (args[1] == "=" || args[1] == "==") return args[0] == args[2] ? 0 : 1;
            if (args[1] == "!=") return args[0] != args[2] ? 0 : 1;
            long a = std::strtol(args[0].c_str(), nullptr, 10);
            long b = std::strtol(args[2].c_str(), nullptr, 10);
            if (args[1] == "-eq") return a == b ? 0 : 1;
            if (args[1] == "-ne") return a != b ? 0 : 1;
            if (args[1] == "-lt") return a < b ? 0 : 1;
            if (args[1] == "-le") return a <= b ? 0 : 1;
            if (args[1] == "-gt") return a > b ? 0 : 1;
            if (args[1] == "-ge") return a >= b ? 0 : 1;
        }
        return 1;
    }

    // ---- VFS filesystem builtins ----
    if (cmd == "ls") {
        bool long_fmt = false;
        bool labels = false;
        bool show_all = false;
        std::vector<std::string> targets;
        for (size_t i = 1; i < argv.size(); ++i) {
            if (!argv[i].empty() && argv[i][0] == '-' && argv[i].size() > 1) {
                for (size_t j = 1; j < argv[i].size(); ++j) {
                    if (argv[i][j] == 'l') long_fmt = true;
                    if (argv[i][j] == 'Z') labels = true;
                    if (argv[i][j] == 'a') show_all = true;
                }
            } else {
                targets.push_back(argv[i]);
            }
        }
        if (targets.empty()) targets.push_back(session.cwd);
        int rc = 0;
        for (const auto& t : targets) {
            VfsEntry st_ent;
            VfsStatus st = vfs_.stat_path(t, session.cwd, caller, &st_ent);
            if (st != VfsStatus::Ok) {
                streams.err("ls: " + t + ": " + VirtualFs::status_message(st) + "\n");
                rc = 1;
                continue;
            }
            auto print_entry = [&](const VfsEntry& e) {
                if (labels) {
                    auto path = S_ISDIR(st_ent.mode) ? t + "/" + e.name : t;
                    auto label = vfs::policy::label(VirtualFs::normalize_path(path, session.cwd));
                    streams.out(label.empty() ? "? " : std::string(label) + " ");
                }
                if (long_fmt) {
                    std::ostringstream oss;
                    oss << format_mode_string(e.mode) << " 1 " << caller.user_name << " "
                        << caller.user_name << " " << std::setw(8) << e.size << " " << e.name << "\n";
                    streams.out(oss.str());
                } else {
                    streams.out(e.name + "\n");
                }
            };
            if (!S_ISDIR(st_ent.mode)) {
                print_entry(st_ent);
                continue;
            }
            std::vector<VfsEntry> entries;
            st = vfs_.list_dir(t, session.cwd, caller, &entries);
            if (st != VfsStatus::Ok) {
                streams.err("ls: " + t + ": " + VirtualFs::status_message(st) + "\n");
                rc = 1;
                continue;
            }
            for (const auto& e : entries) {
                if (!show_all && !e.name.empty() && e.name[0] == '.') continue;
                print_entry(e);
            }
        }
        return rc;
    }

    if (cmd == "cat") {
        if (argv.size() == 1) {
            streams.out(streams.stdin_data);
            return 0;
        }
        int rc = 0;
        for (size_t i = 1; i < argv.size(); ++i) {
            if (argv[i] == "-") {
                streams.out(streams.stdin_data);
                continue;
            }
            std::string data;
            VfsStatus st = vfs_.read_file(argv[i], session.cwd, caller, &data);
            if (st != VfsStatus::Ok) {
                streams.err("cat: " + argv[i] + ": " + VirtualFs::status_message(st) + "\n");
                rc = 1;
                continue;
            }
            streams.out(data);
        }
        return rc;
    }

    if (cmd == "stat") {
        if (argv.size() < 2) return 1;
        int rc = 0;
        for (size_t i = 1; i < argv.size(); ++i) {
            if (!argv[i].empty() && argv[i][0] == '-') continue;
            VfsEntry e;
            VfsStatus st = vfs_.stat_path(argv[i], session.cwd, caller, &e);
            if (st != VfsStatus::Ok) {
                streams.err("stat: " + argv[i] + ": " + VirtualFs::status_message(st) + "\n");
                rc = 1;
                continue;
            }
            std::ostringstream oss;
            oss << "  File: " << VirtualFs::normalize_path(argv[i], session.cwd) << "\n"
                << "  Size: " << e.size << "   Mode: " << format_mode_string(e.mode) << "\n";
            streams.out(oss.str());
        }
        return rc;
    }

    if (cmd == "mkdir") {
        bool parents = false;
        int rc = 0;
        for (size_t i = 1; i < argv.size(); ++i) {
            if (argv[i] == "-p") {
                parents = true;
                continue;
            }
            VfsStatus st = vfs_.mkdir_path(argv[i], session.cwd, caller, parents);
            if (st != VfsStatus::Ok) {
                streams.err("mkdir: " + argv[i] + ": " + VirtualFs::status_message(st) + "\n");
                rc = 1;
            }
        }
        return rc;
    }

    if (cmd == "rm" || cmd == "rmdir") {
        bool recursive = (cmd == "rmdir");
        bool force = false;
        int rc = 0;
        for (size_t i = 1; i < argv.size(); ++i) {
            if (!argv[i].empty() && argv[i][0] == '-') {
                for (char c : argv[i].substr(1)) {
                    if (c == 'r' || c == 'R') recursive = true;
                    if (c == 'f') force = true;
                }
                continue;
            }
            VfsStatus st = vfs_.remove_path(argv[i], session.cwd, caller, recursive);
            if (st != VfsStatus::Ok && !(force && st == VfsStatus::NotFound)) {
                streams.err(cmd + ": " + argv[i] + ": " + VirtualFs::status_message(st) + "\n");
                rc = 1;
            }
        }
        return rc;
    }

    if (cmd == "touch") {
        int rc = 0;
        for (size_t i = 1; i < argv.size(); ++i) {
            if (!argv[i].empty() && argv[i][0] == '-') continue;
            VfsEntry existing;
            if (vfs_.stat_path(argv[i], session.cwd, caller, &existing) == VfsStatus::Ok) {
                continue;
            }
            VfsStatus st = vfs_.write_file(argv[i], session.cwd, caller, "", 0, false);
            if (st != VfsStatus::Ok) {
                streams.err("touch: " + argv[i] + ": " + VirtualFs::status_message(st) + "\n");
                rc = 1;
            }
        }
        return rc;
    }

    if (cmd == "cp" || cmd == "mv") {
        std::vector<std::string> paths;
        for (size_t i = 1; i < argv.size(); ++i) {
            if (!argv[i].empty() && argv[i][0] == '-') continue;
            paths.push_back(argv[i]);
        }
        if (paths.size() < 2) {
            streams.err(cmd + ": missing destination file operand\n");
            return 1;
        }
        std::string data;
        VfsStatus st = vfs_.read_file(paths[0], session.cwd, caller, &data);
        if (st != VfsStatus::Ok) {
            streams.err(cmd + ": " + paths[0] + ": " + VirtualFs::status_message(st) + "\n");
            return 1;
        }
        st = vfs_.write_file(paths[1], session.cwd, caller, data.data(), data.size(), false);
        if (st != VfsStatus::Ok) {
            streams.err(cmd + ": " + paths[1] + ": " + VirtualFs::status_message(st) + "\n");
            return 1;
        }
        if (cmd == "mv") {
            vfs_.remove_path(paths[0], session.cwd, caller, false);
        }
        return 0;
    }

    if (cmd == "chmod") {
        return 0;
    }

    // ---- Text filters ----
    auto load_input_text = [&](size_t first_file_arg, std::string* out_text) -> int {
        if (first_file_arg >= argv.size()) {
            *out_text = streams.stdin_data;
            return 0;
        }
        for (size_t i = first_file_arg; i < argv.size(); ++i) {
            std::string part;
            VfsStatus st = vfs_.read_file(argv[i], session.cwd, caller, &part);
            if (st != VfsStatus::Ok) {
                streams.err(cmd + ": " + argv[i] + ": " + VirtualFs::status_message(st) + "\n");
                return 1;
            }
            *out_text += part;
        }
        return 0;
    };

    if (cmd == "grep") {
        bool ignore_case = false;
        bool invert = false;
        bool count_only = false;
        size_t i = 1;
        while (i < argv.size() && !argv[i].empty() && argv[i][0] == '-') {
            for (char c : argv[i].substr(1)) {
                if (c == 'i') ignore_case = true;
                else if (c == 'v') invert = true;
                else if (c == 'c') count_only = true;
            }
            ++i;
        }
        if (i >= argv.size()) {
            streams.err("grep: missing pattern\n");
            return 2;
        }
        std::string pat = argv[i++];
        if (ignore_case) {
            std::transform(pat.begin(), pat.end(), pat.begin(),
                           [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        }
        std::string text;
        if (int r = load_input_text(i, &text); r != 0) return r;
        size_t matches = 0;
        for (const auto& line : split_lines(text)) {
            std::string hay = line;
            if (ignore_case) {
                std::transform(hay.begin(), hay.end(), hay.begin(),
                               [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            }
            bool hit = (hay.find(pat) != std::string::npos);
            if (invert) hit = !hit;
            if (hit) {
                ++matches;
                if (!count_only) streams.out(line + "\n");
            }
        }
        if (count_only) streams.out(std::to_string(matches) + "\n");
        return matches > 0 ? 0 : 1;
    }

    if (cmd == "head" || cmd == "tail") {
        size_t count = 10;
        size_t i = 1;
        if (i + 1 < argv.size() && argv[i] == "-n") {
            count = static_cast<size_t>(std::max<long>(0, std::strtol(argv[i + 1].c_str(), nullptr, 10)));
            i += 2;
        }
        std::string text;
        if (int r = load_input_text(i, &text); r != 0) return r;
        auto lines = split_lines(text);
        if (cmd == "head") {
            const size_t lim = std::min(count, lines.size());
            for (size_t k = 0; k < lim; ++k) streams.out(lines[k] + "\n");
        } else {
            const size_t start = lines.size() > count ? (lines.size() - count) : 0;
            for (size_t k = start; k < lines.size(); ++k) streams.out(lines[k] + "\n");
        }
        return 0;
    }

    if (cmd == "wc") {
        bool only_l = false, only_w = false, only_c = false;
        size_t i = 1;
        while (i < argv.size() && !argv[i].empty() && argv[i][0] == '-') {
            for (char c : argv[i].substr(1)) {
                if (c == 'l') only_l = true;
                else if (c == 'w') only_w = true;
                else if (c == 'c') only_c = true;
            }
            ++i;
        }
        std::string text;
        if (int r = load_input_text(i, &text); r != 0) return r;
        size_t lines = static_cast<size_t>(std::count(text.begin(), text.end(), '\n'));
        size_t bytes = text.size();
        size_t words = 0;
        bool in_word = false;
        for (unsigned char c : text) {
            if (std::isspace(c)) in_word = false;
            else if (!in_word) { in_word = true; ++words; }
        }
        if (only_l && !only_w && !only_c) streams.out(std::to_string(lines) + "\n");
        else if (only_w && !only_l && !only_c) streams.out(std::to_string(words) + "\n");
        else if (only_c && !only_l && !only_w) streams.out(std::to_string(bytes) + "\n");
        else streams.out(std::to_string(lines) + " " + std::to_string(words) + " " + std::to_string(bytes) + "\n");
        return 0;
    }

    if (cmd == "cut") {
        char delim = '\t';
        size_t field = 1;
        size_t i = 1;
        while (i < argv.size() && !argv[i].empty() && argv[i][0] == '-') {
            if (argv[i] == "-d" && i + 1 < argv.size() && !argv[i + 1].empty()) {
                delim = argv[++i][0];
            } else if (argv[i].rfind("-d", 0) == 0 && argv[i].size() > 2) {
                delim = argv[i][2];
            } else if (argv[i] == "-f" && i + 1 < argv.size()) {
                field = static_cast<size_t>(std::max<long>(1, std::strtol(argv[++i].c_str(), nullptr, 10)));
            } else if (argv[i].rfind("-f", 0) == 0 && argv[i].size() > 2) {
                field = static_cast<size_t>(std::max<long>(1, std::strtol(argv[i].c_str() + 2, nullptr, 10)));
            }
            ++i;
        }
        std::string text;
        if (int r = load_input_text(i, &text); r != 0) return r;
        for (const auto& line : split_lines(text)) {
            size_t cur_f = 1, start = 0;
            while (cur_f < field) {
                size_t p = line.find(delim, start);
                if (p == std::string::npos) { start = line.size(); break; }
                start = p + 1;
                ++cur_f;
            }
            size_t end = line.find(delim, start);
            streams.out((end == std::string::npos ? line.substr(start) : line.substr(start, end - start)) + "\n");
        }
        return 0;
    }

    if (cmd == "tr") {
        bool del = false;
        size_t i = 1;
        if (i < argv.size() && argv[i] == "-d") { del = true; ++i; }
        std::string set1 = i < argv.size() ? argv[i++] : "";
        std::string set2 = i < argv.size() ? argv[i++] : "";
        std::string out;
        out.reserve(streams.stdin_data.size());
        for (char c : streams.stdin_data) {
            size_t p = set1.find(c);
            if (p != std::string::npos) {
                if (!del && !set2.empty()) {
                    out.push_back(set2[std::min(p, set2.size() - 1)]);
                }
            } else {
                out.push_back(c);
            }
        }
        streams.out(out);
        return 0;
    }

    if (cmd == "sort" || cmd == "uniq") {
        std::string text;
        if (int r = load_input_text(1, &text); r != 0) return r;
        auto lines = split_lines(text);
        if (cmd == "sort") {
            std::sort(lines.begin(), lines.end());
            for (const auto& l : lines) streams.out(l + "\n");
        } else {
            for (size_t k = 0; k < lines.size(); ++k) {
                if (k == 0 || lines[k] != lines[k - 1]) streams.out(lines[k] + "\n");
            }
        }
        return 0;
    }

    if (cmd == "df") {
        streams.out("Filesystem     1K-blocks    Used Available Use% Mounted on\n");
        streams.out("/data            8388608 1048576   7340032  13% /data\n");
        streams.out("/sdcard          8388608 1048576   7340032  13% /sdcard\n");
        return 0;
    }

    if (cmd == "ps") {
        std::string pkg = config_.package_name;
        if (pkg.empty() && config_.backend) {
            pkg = config_.backend->status_json().get("packageName").as_string();
        }
        std::ostringstream oss;
        oss << "USER           PID  PPID     VSZ    RSS WCHAN            ADDR S NAME\n";
        oss << "u0_a" << (config_.logical_uid >= 10000u ? (config_.logical_uid - 10000u) : 0u)
            << "       " << std::setw(5) << static_cast<int>(::getpid())
            << "     1 1048576  98304 0                   0 R "
            << (pkg.empty() ? "dev.artlet.app" : pkg) << "\n";
        streams.out(oss.str());
        return 0;
    }

    if (cmd == "ping") {
        if (!require_cap(kCapNetworkProbe)) return 126;
        bool online = true;
        int32_t latency_ms = 1;
        if (config_.backend) {
            auto st = config_.backend->status_json();
            if (st.has("network")) {
                auto net = st.get("network");
                online = net.get("online").as_bool(true);
                latency_ms = static_cast<int32_t>(net.get("latencyMs").as_int(0));
            }
        }
        std::string host = "127.0.0.1";
        for (size_t i = 1; i < argv.size(); ++i) {
            if (!argv[i].empty() && argv[i][0] == '-') {
                if (argv[i] == "-c" || argv[i] == "-W" || argv[i] == "-w") ++i;
                continue;
            }
            host = argv[i];
            break;
        }
        if (!online) {
            streams.err("ping: connect: Network is unreachable\n");
            return 2;
        }
        std::ostringstream oss;
        oss << "PING " << host << " (127.0.0.1) 56(84) bytes of data.\n"
            << "64 bytes from " << host << ": icmp_seq=1 ttl=64 time="
            << std::max(1, latency_ms) << ".0 ms\n"
            << "1 packets transmitted, 1 received, 0% packet loss\n";
        streams.out(oss.str());
        return 0;
    }

    // ---- Android system commands ----
    if (cmd == "getprop") {
        if (argv.size() == 1) {
            for (const auto& [k, v] : list_properties(caller)) {
                streams.out("[" + k + "]: [" + v + "]\n");
            }
            return 0;
        }
        std::string val = get_property(argv[1], caller);
        if (val.empty() && argv.size() > 2) val = argv[2];
        streams.out(val + "\n");
        return 0;
    }

    if (cmd == "setprop") {
        if (!require_cap(kCapAllProps)) return 126;
        if (argv.size() < 3) {
            streams.err("usage: setprop NAME VALUE\n");
            return 1;
        }
        if (!set_property(argv[1], argv[2])) {
            streams.err("setprop: failed to set property '" + argv[1] + "'\n");
            return 1;
        }
        return 0;
    }

    if (cmd == "input") {
        if (!require_cap(kCapUiControl)) return 126;
        if (!config_.backend) {
            streams.err("input: runtime backend unavailable\n");
            return 1;
        }
        size_t i = 1;
        // Skip optional Android input source argument (touchscreen, keyboard, etc.).
        if (i < argv.size() &&
            (argv[i] == "touchscreen" || argv[i] == "keyboard" || argv[i] == "mouse" ||
             argv[i] == "dpad" || argv[i] == "trackball" || argv[i] == "stylus")) {
            ++i;
        }
        if (i >= argv.size()) {
            streams.err("usage: input [source] <tap|swipe|text|keyevent|motionevent> ...\n");
            return 1;
        }
        const std::string& action = argv[i++];
        uint64_t seq = 0;
        std::string err;
        artlet_status_t st = ARTLET_ERR_INVALID_ARG;
        if (action == "tap" && i + 1 < argv.size()) {
            int32_t x = static_cast<int32_t>(std::lround(std::strtod(argv[i].c_str(), nullptr)));
            int32_t y = static_cast<int32_t>(std::lround(std::strtod(argv[i + 1].c_str(), nullptr)));
            st = config_.backend->tap(x, y, &seq, &err);
        } else if (action == "swipe" && i + 3 < argv.size()) {
            int32_t x1 = static_cast<int32_t>(std::lround(std::strtod(argv[i].c_str(), nullptr)));
            int32_t y1 = static_cast<int32_t>(std::lround(std::strtod(argv[i + 1].c_str(), nullptr)));
            int32_t x2 = static_cast<int32_t>(std::lround(std::strtod(argv[i + 2].c_str(), nullptr)));
            int32_t y2 = static_cast<int32_t>(std::lround(std::strtod(argv[i + 3].c_str(), nullptr)));
            int32_t dur = (i + 4 < argv.size()) ? static_cast<int32_t>(std::strtol(argv[i + 4].c_str(), nullptr, 10)) : 300;
            st = config_.backend->swipe(x1, y1, x2, y2, dur, &seq, &err);
        } else if (action == "text" && i < argv.size()) {
            std::string txt = argv[i];
            // Android `input text` converts `%s` to space.
            for (size_t p = 0; (p = txt.find("%s", p)) != std::string::npos; ) {
                txt.replace(p, 2, " ");
                ++p;
            }
            st = config_.backend->text(txt, &seq, &err);
        } else if (action == "keyevent" && i < argv.size()) {
            if (argv[i] == "--longpress" && i + 1 < argv.size()) ++i;
            int32_t kc = parse_android_keycode(argv[i]);
            if (kc < 0) {
                streams.err("input: unknown keycode '" + argv[i] + "'\n");
                return 1;
            }
            st = config_.backend->key(kc, &seq, &err);
        } else if (action == "motionevent" && i + 2 < argv.size()) {
            runtime::TouchAction ta = runtime::TouchAction::Down;
            if (argv[i] == "DOWN") ta = runtime::TouchAction::Down;
            else if (argv[i] == "MOVE") ta = runtime::TouchAction::Move;
            else if (argv[i] == "UP") ta = runtime::TouchAction::Up;
            else if (argv[i] == "CANCEL") ta = runtime::TouchAction::Cancel;
            int32_t x = static_cast<int32_t>(std::lround(std::strtod(argv[i + 1].c_str(), nullptr)));
            int32_t y = static_cast<int32_t>(std::lround(std::strtod(argv[i + 2].c_str(), nullptr)));
            st = config_.backend->touch(ta, x, y, &seq, &err);
        } else {
            streams.err("input: invalid arguments for '" + action + "'\n");
            return 1;
        }
        if (st != ARTLET_OK) {
            streams.err("input: " + err + "\n");
            return 1;
        }
        return 0;
    }

    if (cmd == "screencap") {
        if (!require_cap(kCapUiControl)) return 126;
        if (!config_.backend) {
            streams.err("screencap: runtime backend unavailable\n");
            return 1;
        }
        bool as_png = false;
        std::string out_file;
        for (size_t i = 1; i < argv.size(); ++i) {
            if (argv[i] == "-p") as_png = true;
            else if (argv[i] == "-d" && i + 1 < argv.size()) ++i;
            else if (!argv[i].empty() && argv[i][0] != '-') out_file = argv[i];
        }
        if (!as_png && out_file.size() >= 4 &&
            out_file.substr(out_file.size() - 4) == ".png") {
            as_png = true;
        }
        runtime::SnapshotResult snap;
        std::string err;
        if (config_.backend->snapshot(&snap, &err, true, false) != ARTLET_OK || !snap.shm_owner.valid()) {
            streams.err("screencap: " + (err.empty() ? "snapshot failed" : err) + "\n");
            return 1;
        }
        std::vector<uint8_t> bytes;
        if (as_png) {
            if (!gfx::encode_png_rgba(snap.meta.buffer.width, snap.meta.buffer.height,
                                      snap.meta.buffer.stride, snap.shm_owner.data(),
                                      &bytes, &err)) {
                streams.err("screencap: " + err + "\n");
                return 1;
            }
        } else {
            // Android screencap raw v2 header: width, height, format (RGBA_8888=1), colorspace (0).
            const uint32_t hdr[4] = {
                snap.meta.buffer.width, snap.meta.buffer.height, 1u, 0u};
            const size_t px_size = static_cast<size_t>(snap.meta.buffer.width) *
                                   snap.meta.buffer.height * 4u;
            bytes.resize(sizeof(hdr) + px_size);
            std::memcpy(bytes.data(), hdr, sizeof(hdr));
            const uint32_t row_bytes = snap.meta.buffer.width * 4u;
            for (uint32_t y = 0; y < snap.meta.buffer.height; ++y) {
                std::memcpy(bytes.data() + sizeof(hdr) + static_cast<size_t>(y) * row_bytes,
                            snap.shm_owner.data() + static_cast<size_t>(y) * snap.meta.buffer.stride,
                            row_bytes);
            }
        }
        if (out_file.empty()) {
            streams.out_bytes(bytes.data(), bytes.size());
        } else {
            VfsStatus vst = vfs_.write_file(out_file, session.cwd, caller,
                                            bytes.data(), bytes.size(), false, 0644u, true);
            if (vst != VfsStatus::Ok) {
                streams.err("screencap: " + out_file + ": " + VirtualFs::status_message(vst) + "\n");
                return 1;
            }
        }
        return 0;
    }

    if (cmd == "uiautomator") {
        if (!require_cap(kCapUiControl)) return 126;
        if (!config_.backend) return 1;
        if (argv.size() < 2 || argv[1] != "dump") {
            streams.err("usage: uiautomator dump [--compressed] [file]\n");
            return 1;
        }
        std::string target = "/sdcard/window_dump.xml";
        for (size_t i = 2; i < argv.size(); ++i) {
            if (!argv[i].empty() && argv[i][0] != '-') target = argv[i];
        }
        std::vector<runtime::UiNode> nodes;
        std::string err;
        if (config_.backend->dump_tree(false, &nodes, &err) != ARTLET_OK) {
            streams.err("uiautomator: " + err + "\n");
            return 1;
        }
        const std::string pkg = config_.backend->status_json().get("packageName").as_string();
        std::ostringstream xml;
        xml << "<?xml version='1.0' encoding='UTF-8' standalone='yes' ?>\n"
            << "<hierarchy rotation=\"0\">";
        for (size_t idx = 0; idx < nodes.size(); ++idx) {
            const auto& n = nodes[idx];
            bool clickable = n.clickable ||
                             std::find(n.actions.begin(), n.actions.end(), "click") != n.actions.end();
            bool long_clickable = n.long_clickable ||
                                  std::find(n.actions.begin(), n.actions.end(), "long_click") != n.actions.end();
            bool scrollable = n.scrollable ||
                              std::find(n.actions.begin(), n.actions.end(), "scroll") != n.actions.end();
            const std::string& res_id = !n.resource_id.empty()
                                            ? n.resource_id
                                            : (!n.test_tag.empty() ? n.test_tag : n.node_id);
            const std::string& cls_name = !n.class_name.empty()
                                              ? n.class_name
                                              : (n.role.empty() ? "android.view.View" : n.role);
            const std::string& desc = !n.content_desc.empty() ? n.content_desc : n.test_tag;
            xml << "<node index=\"" << idx << "\" text=\"" << xml_escape(n.text)
                << "\" resource-id=\"" << xml_escape(res_id)
                << "\" class=\"" << xml_escape(cls_name)
                << "\" package=\"" << xml_escape(pkg)
                << "\" content-desc=\"" << xml_escape(desc)
                << "\" checkable=\"" << (n.checkable ? "true" : "false")
                << "\" checked=\"" << (n.checked ? "true" : "false")
                << "\" clickable=\"" << (clickable ? "true" : "false")
                << "\" enabled=\"" << (n.enabled ? "true" : "false")
                << "\" focusable=\"" << (n.focusable ? "true" : "false")
                << "\" focused=\"" << (n.focused ? "true" : "false")
                << "\" scrollable=\"" << (scrollable ? "true" : "false")
                << "\" long-clickable=\"" << (long_clickable ? "true" : "false")
                << "\" password=\"" << (n.password ? "true" : "false")
                << "\" selected=\"" << (n.selected ? "true" : "false")
                << "\" bounds=\"[" << n.left << "," << n.top << "][" << n.right << "," << n.bottom << "]\" />";
        }
        xml << "</hierarchy>\n";
        const std::string xml_str = xml.str();
        if (target == "/dev/tty" || target == "-") {
            streams.out(xml_str);
            return 0;
        }
        VfsStatus vst = vfs_.write_file(target, session.cwd, caller,
                                        xml_str.data(), xml_str.size(), false, 0644u, true);
        if (vst != VfsStatus::Ok) {
            streams.err("ERROR: could not write " + target + ": " + VirtualFs::status_message(vst) + "\n");
            return 1;
        }
        streams.out("UI hierchary dumped to: " + VirtualFs::normalize_path(target, session.cwd) + "\n");
        return 0;
    }

    if (cmd == "wm") {
        if (!require_cap(kCapUiControl)) return 126;
        if (!config_.backend) return 1;
        auto st = config_.backend->status_json();
        auto disp = st.has("display") ? st.get("display") : st;
        uint32_t cur_w = static_cast<uint32_t>(disp.get("width").as_int(runtime::kDefaultDisplayWidth));
        uint32_t cur_h = static_cast<uint32_t>(disp.get("height").as_int(runtime::kDefaultDisplayHeight));
        uint32_t cur_dpi = static_cast<uint32_t>(disp.get("dpi").as_int(runtime::kDefaultDisplayDpi));
        if (argv.size() < 2) {
            streams.err("usage: wm [size [WxH|reset] | density [DPI|reset]]\n");
            return 1;
        }
        if (argv[1] == "size") {
            if (argv.size() == 2) {
                streams.out("Physical size: " + std::to_string(cur_w) + "x" + std::to_string(cur_h) + "\n");
                return 0;
            }
            uint32_t nw = runtime::kDefaultDisplayWidth;
            uint32_t nh = runtime::kDefaultDisplayHeight;
            if (argv[2] != "reset") {
                size_t x = argv[2].find('x');
                if (x == std::string::npos) x = argv[2].find('X');
                if (x == std::string::npos) {
                    streams.err("wm size: invalid size '" + argv[2] + "'\n");
                    return 1;
                }
                nw = static_cast<uint32_t>(std::strtoul(argv[2].substr(0, x).c_str(), nullptr, 10));
                nh = static_cast<uint32_t>(std::strtoul(argv[2].substr(x + 1).c_str(), nullptr, 10));
            }
            runtime::DisplayResizeResult r;
            std::string err;
            if (config_.backend->resize_display(nw, nh, 0, false, &r, &err) != ARTLET_OK) {
                streams.err("wm size: " + err + "\n");
                return 1;
            }
            return 0;
        }
        if (argv[1] == "density") {
            if (argv.size() == 2) {
                streams.out("Physical density: " + std::to_string(cur_dpi) + "\n");
                return 0;
            }
            uint32_t ndpi = (argv[2] == "reset")
                                ? runtime::kDefaultDisplayDpi
                                : static_cast<uint32_t>(std::strtoul(argv[2].c_str(), nullptr, 10));
            runtime::DisplayResizeResult r;
            std::string err;
            if (config_.backend->resize_display(cur_w, cur_h, ndpi, false, &r, &err) != ARTLET_OK) {
                streams.err("wm density: " + err + "\n");
                return 1;
            }
            return 0;
        }
        return 1;
    }

    if (cmd == "svc") {
        if (!require_cap(kCapDeviceAdmin)) return 126;
        if (!config_.backend) return 1;
        if (argv.size() >= 3 && (argv[1] == "wifi" || argv[1] == "data")) {
            int32_t online = -1;
            if (argv[2] == "enable") online = 1;
            else if (argv[2] == "disable") online = 0;
            else {
                streams.err("usage: svc wifi|data enable|disable\n");
                return 1;
            }
            runtime::NetworkState ns;
            std::string err;
            if (config_.backend->configure_network(online, -1, &ns, &err) != ARTLET_OK) {
                streams.err("svc: " + err + "\n");
                return 1;
            }
            return 0;
        }
        streams.err("usage: svc wifi|data enable|disable\n");
        return 1;
    }

    if (cmd == "pm") {
        if (argv.size() < 2) {
            streams.err("usage: pm list packages | path <pkg> | clear <pkg>\n");
            return 1;
        }
        std::string active_pkg = config_.package_name;
        if (active_pkg.empty() && config_.backend) {
            active_pkg = config_.backend->status_json().get("packageName").as_string();
        }
        if (argv[1] == "list" && argv.size() >= 3 && argv[2] == "packages") {
            if (!active_pkg.empty()) streams.out("package:" + active_pkg + "\n");
            return 0;
        }
        if (argv[1] == "path" && argv.size() >= 3) {
            if (!active_pkg.empty() && argv[2] == active_pkg) {
                streams.out("package:/data/app/" + active_pkg + "/base.apk\n");
                return 0;
            }
            return 1;
        }
        if (argv[1] == "clear" && argv.size() >= 3) {
            if (!require_cap(kCapDeviceAdmin)) return 126;
            streams.out("Success\n");
            return 0;
        }
        if (!require_cap(kCapDeviceAdmin)) return 126;
        log_shell_unsupported(caller, "pm " + argv[1]);
        streams.err("pm: subcommand '" + argv[1] + "' not supported\n");
        return 1;
    }

    if (cmd == "am") {
        if (!require_cap(kCapDeviceAdmin)) return 126;
        if (argv.size() < 2) {
            streams.err("usage: am start [-a ACTION] [-d URI] [-n COMPONENT] | force-stop <pkg>\n");
            return 1;
        }
        if (argv[1] == "force-stop" && argv.size() >= 3) {
            std::string active_pkg = config_.package_name;
            if (active_pkg.empty() && config_.backend) {
                active_pkg = config_.backend->status_json().get("packageName").as_string();
            }
            if (!active_pkg.empty() && argv[2] == active_pkg && config_.on_stop_requested) {
                config_.on_stop_requested();
            }
            return 0;
        }
        if (argv[1] == "start" || argv[1] == "start-activity") {
            if (!config_.backend) {
                streams.err("am start: runtime backend unavailable\n");
                return 1;
            }
            std::string action;
            std::string data_uri;
            std::string component;
            for (size_t i = 2; i < argv.size(); ++i) {
                if (argv[i] == "-a" && i + 1 < argv.size()) {
                    action = argv[++i];
                } else if (argv[i] == "-d" && i + 1 < argv.size()) {
                    data_uri = argv[++i];
                } else if (argv[i] == "-n" && i + 1 < argv.size()) {
                    component = argv[++i];
                } else if ((argv[i] == "-c" || argv[i] == "-t" || argv[i] == "-f" ||
                            argv[i] == "--user") &&
                           i + 1 < argv.size()) {
                    ++i;
                } else if (argv[i] == "-W" || argv[i] == "-S") {
                    continue;
                } else if (!argv[i].empty() && argv[i][0] != '-') {
                    if (argv[i].find("://") != std::string::npos) {
                        data_uri = argv[i];
                    } else if (argv[i].find('/') != std::string::npos) {
                        component = argv[i];
                    }
                }
            }
            std::string detail;
            std::string err;
            artlet_status_t st =
                config_.backend->start_activity(action, data_uri, component, &detail, &err);
            if (st != ARTLET_OK) {
                streams.err("Error: " + (err.empty() ? "failed to start activity" : err) + "\n");
                return 1;
            }
            streams.out("Starting: Intent {");
            if (!action.empty()) streams.out(" act=" + action);
            if (!data_uri.empty()) streams.out(" dat=" + data_uri);
            if (!component.empty()) streams.out(" cmp=" + component);
            streams.out(" }\n");
            if (!detail.empty()) streams.out(detail + "\n");
            return 0;
        }
        log_shell_unsupported(caller, "am " + argv[1]);
        streams.err("am: subcommand '" + argv[1] + "' is not yet supported\n");
        return 1;
    }

    if (cmd == "dumpsys") {
        if (!require_cap(kCapDeviceAdmin)) return 126;
        if (!config_.backend) return 1;
        auto st = config_.backend->status_json();
        const std::string sub = argv.size() > 1 ? argv[1] : "";
        if (sub == "-l") {
            streams.out("Currently running services:\n  activity\n  display\n  gfxinfo\n  netstats\n  window\n");
            return 0;
        }
        if (sub == "activity" || sub == "window") {
            std::string pkg = st.get("packageName").as_string();
            std::string act = st.get("activityName").as_string();
            if (act.empty()) act = ".MainActivity";
            std::ostringstream oss;
            oss << "ACTIVITY MANAGER ACTIVITIES (dumpsys activity activities)\n"
                << "  mResumedActivity: ActivityRecord{artlet u0 " << pkg << "/" << act << " t1}\n"
                << "  mCurrentFocus=Window{artlet u0 " << pkg << "/" << act << "}\n";
            streams.out(oss.str());
            return 0;
        }
        if (sub == "display") {
            auto d = st.has("display") ? st.get("display") : st;
            streams.out("Artlet Display: " + std::to_string(d.get("width").as_int(runtime::kDefaultDisplayWidth)) + "x" +
                        std::to_string(d.get("height").as_int(runtime::kDefaultDisplayHeight)) + " @" +
                        std::to_string(d.get("dpi").as_int(runtime::kDefaultDisplayDpi)) + "dpi (" +
                        d.get("windowMode").as_string("fixed") + ")\n");
            return 0;
        }
        if (sub == "gfxinfo") {
            streams.out(config_.backend->frame_stats_json(false, false).dump() + "\n");
            return 0;
        }
        if (sub == "netstats") {
            streams.out(st.get("network").dump() + "\n");
            return 0;
        }
        streams.out(st.dump() + "\n");
        return 0;
    }

    if (cmd == "settings") {
        if (argv.size() < 4) {
            streams.err("usage: settings get|put <system|secure|global> <key> [value]\n");
            return 1;
        }
        const std::string full_key = argv[2] + "/" + argv[3];
        if (argv[1] == "get") {
            std::lock_guard<std::mutex> lock(state_mu_);
            auto it = settings_store_.find(full_key);
            streams.out((it != settings_store_.end() ? it->second : "null") + "\n");
            return 0;
        }
        if (argv[1] == "put" && argv.size() >= 5) {
            if (!require_cap(kCapDeviceAdmin)) return 126;
            std::lock_guard<std::mutex> lock(state_mu_);
            settings_store_[full_key] = argv[4];
            return 0;
        }
        return 1;
    }

    if (cmd == "logcat") {
        if (on_logcat_invoked_) on_logcat_invoked_();
        bool clear_flag = false;
        bool dump_only = false;
        size_t tail_n = 0;
        std::string filter_tag;
        char min_level = 'V';
        auto level_rank = [](char lvl) -> int {
            switch (lvl) {
                case 'V': return 2;
                case 'D': return 3;
                case 'I': return 4;
                case 'W': return 5;
                case 'E': return 6;
                case 'F':
                case 'A': return 7;
                case 'S': return 8;
                default: return 2;
            }
        };
        for (size_t i = 1; i < argv.size(); ++i) {
            if (argv[i] == "-c") clear_flag = true;
            else if (argv[i] == "-d") dump_only = true;
            else if (argv[i] == "-t" && i + 1 < argv.size()) {
                tail_n = static_cast<size_t>(std::max<long>(1, std::strtol(argv[++i].c_str(), nullptr, 10)));
                dump_only = true;
            } else if (argv[i] == "-s" && i + 1 < argv.size()) {
                filter_tag = argv[++i];
            } else if (argv[i] == "-v" && i + 1 < argv.size()) {
                ++i;
            } else if (argv[i].find(':') != std::string::npos && argv[i][0] != '-') {
                size_t col = argv[i].find(':');
                std::string t = argv[i].substr(0, col);
                if (t != "*") filter_tag = t;
                if (col + 1 < argv[i].size()) min_level = argv[i][col + 1];
            }
        }
        auto& ring = logs();
        if (clear_flag) {
            if (!require_cap(kCapAllLogs)) return 126;
            ring.clear();
            return 0;
        }
        const uint32_t uid_filter = caller.has_cap(kCapAllLogs) ? 0u : caller.uid;
        auto emit_entry = [&](const LogRingBuffer::Entry& e) {
            if (!filter_tag.empty() && e.tag != filter_tag) return;
            if (level_rank(e.level) < level_rank(min_level)) return;
            std::ostringstream oss;
            oss << e.level << "/" << e.tag << "(" << std::setw(5) << e.pid << "): " << e.message << "\n";
            streams.out(oss.str());
        };
        auto entries = ring.snapshot(uid_filter, tail_n);
        uint64_t last_seq = 0;
        for (const auto& e : entries) {
            if (e.seq > last_seq) last_seq = e.seq;
            emit_entry(e);
        }
        if (dump_only || !streams.cancelled) {
            return 0;
        }
        // Live streaming tail until Ctrl+C / ADB CLSE cancels the stream.
        std::vector<LogRingBuffer::Entry> batch;
        while (!streams.is_cancelled()) {
            ring.wait_after(last_seq, uid_filter, streams.cancelled, &batch, 100);
            for (const auto& e : batch) {
                if (e.seq > last_seq) last_seq = e.seq;
                emit_entry(e);
            }
        }
        return 0;
    }

    if (cmd == "app_process" || cmd == "app_process64" || cmd == "app_process32") {
        if (!require_cap(kCapUiControl)) return 126;
        for (size_t i = 1; i < argv.size(); ++i) {
            if (argv[i] == "com.genymobile.scrcpy.Server") {
                if (config_.scrcpy_handler) {
                    return config_.scrcpy_handler(argv, streams);
                }
                streams.err("app_process: scrcpy bridge unavailable\n");
                return 1;
            }
        }
        log_shell_unsupported(caller, cmd);
        streams.err("artlet-sh: app_process: only com.genymobile.scrcpy.Server is supported\n");
        return 127;
    }

    if (cmd == "cmd") {
        if (argv.size() < 2) return 1;
        std::vector<std::string> sub(argv.begin() + 1, argv.end());
        if (sub[0] == "activity") sub[0] = "am";
        else if (sub[0] == "package") sub[0] = "pm";
        else if (sub[0] == "window") sub[0] = "wm";
        return invoke_builtin(sub, caller, streams, session, depth + 1);
    }

    // Explicit refusal for su / unknown external binaries.
    if (cmd == "su") {
        log_shell_denied(caller, cmd);
        streams.err("artlet-sh: su: Permission denied\n");
        return 126;
    }

    log_shell_unsupported(caller, cmd);
    streams.err("artlet-sh: " + cmd + ": not found\n");
    return 127;
}

// ---- VirtualShellSession ----

VirtualShellSession::VirtualShellSession(VirtualShellEngine& engine,
                                         CallerIdentity caller,
                                         bool pty_echo)
    : engine_(engine), caller_(std::move(caller)), pty_echo_(pty_echo) {}

std::string VirtualShellSession::prompt() const {
    return "artlet:" + state_.cwd + (caller_.role == CallerRole::Root ? " # " : " $ ");
}

bool VirtualShellSession::feed_input(const char* data,
                                     size_t len,
                                     const ShellStreams& streams,
                                     int* out_exit_code) {
    if (closed_) return false;
    for (size_t i = 0; i < len; ++i) {
        const char c = data[i];
        if (c == '\x04') {  // Ctrl+D (EOF)
            if (line_buf_.empty()) {
                if (pty_echo_) streams.out("exit\r\n");
                closed_ = true;
                if (out_exit_code) *out_exit_code = state_.last_exit_code;
                return false;
            }
            continue;
        }
        if (c == '\x03') {  // Ctrl+C
            line_buf_.clear();
            streams.out(pty_echo_ ? ("^C\r\n" + prompt()) : ("^C\n" + prompt()));
            continue;
        }
        if (c == '\x7f' || c == '\b') {
            if (!line_buf_.empty()) {
                line_buf_.pop_back();
                if (pty_echo_) streams.out("\b \b");
            }
            continue;
        }
        if (c == '\r') {
            if (i + 1 < len && data[i + 1] == '\n') ++i;
            if (pty_echo_) streams.out("\r\n");
        } else if (c == '\n') {
            if (pty_echo_) streams.out("\r\n");
        } else {
            line_buf_.push_back(c);
            if (pty_echo_ && static_cast<unsigned char>(c) >= 0x20u) {
                streams.out_bytes(&c, 1);
            }
            continue;
        }

        std::string line = std::move(line_buf_);
        line_buf_.clear();
        // Trim leading/trailing spaces
        size_t s = line.find_first_not_of(" \t");
        if (s != std::string::npos) {
            size_t e = line.find_last_not_of(" \t");
            std::string trimmed = line.substr(s, e - s + 1);
            if (trimmed == "exit" || trimmed == "logout" || trimmed.rfind("exit ", 0) == 0) {
                int code = state_.last_exit_code;
                if (trimmed.rfind("exit ", 0) == 0) {
                    code = static_cast<int>(std::strtol(trimmed.c_str() + 5, nullptr, 10));
                }
                closed_ = true;
                if (out_exit_code) *out_exit_code = code;
                return false;
            }
            engine_.execute(trimmed, caller_, streams, &state_);
        }
        if (pty_echo_) streams.out(prompt());
    }
    return true;
}

}  // namespace artlet::shell
