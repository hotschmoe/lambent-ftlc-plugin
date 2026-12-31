// MIT License / Lambent FTLC Compiler Plugin (`ftlc-lambent`)
// Integrates Lambent CoreMir v3 directly into FTLC via:
//   - Provider: __import("module.lmb") -> namespace lambent::<mod> (C++23 + _mt + k_ptx + k_facts_json)
//   - Literal:  lambent`...`           -> constexpr Module bundle (C++23 + _mt + k_ptx + k_facts_json)
//
// Thread-safe, exception-free, shell-free (POSIX pipe/fork/execv + mkdtemp RAII cleanup).

#pragma once

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "plugin/plugin.h"
#include "support/sha256.h"

namespace Ftl::Plugins::Lambent {

using Ftl::Plugin::Diags;
using Ftl::Plugin::FileIn;
using Ftl::Plugin::LiteralIn;
using Ftl::Plugin::Out;

#ifndef FTLC_LAMBENT_DEFAULT_BIN
#define FTLC_LAMBENT_DEFAULT_BIN ""
#endif

namespace {

inline constexpr usize kMaxPipeBytes = 16U * 1024U * 1024U;
inline constexpr int kProcTimeoutMs = 60000;

Atomic<u64> g_tmp_seq{0};

bool is_ident_start(char c) noexcept {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
}

bool is_ident_char(char c) noexcept {
    return is_ident_start(c) || (c >= '0' && c <= '9');
}

String hex_u32(u32 v) {
    static constexpr char kHex[] = "0123456789abcdef";
    String out;
    out.resize(8);
    for (int i = 7; i >= 0; --i) {
        out[static_cast<usize>(i)] = kHex[v & 0xFU];
        v >>= 4;
    }
    return out;
}

String hex_u64(u64 v) {
    static constexpr char kHex[] = "0123456789abcdef";
    String out;
    out.resize(16);
    for (int i = 15; i >= 0; --i) {
        out[static_cast<usize>(i)] = kHex[v & 0xFULL];
        v >>= 4;
    }
    return out;
}

u32 fnv1a_32(StringView s, u32 seed = 2166136261U) noexcept {
    u32 h = seed;
    for (char c : s) {
        h ^= static_cast<u8>(c);
        h *= 16777619U;
    }
    return h;
}

u64 fnv1a_64(StringView s, u64 seed = 14695981039346656037ULL) noexcept {
    u64 h = seed;
    for (char c : s) {
        h ^= static_cast<u8>(c);
        h *= 1099511628211ULL;
    }
    return h;
}

String trim_ws(StringView s) {
    usize b = 0;
    usize e = s.size();
    while (b < e && (s[b] == ' ' || s[b] == '\t' || s[b] == '\r' || s[b] == '\n')) ++b;
    while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t' || s[e - 1] == '\r' || s[e - 1] == '\n')) --e;
    return String(s.substr(b, e - b));
}

bool is_reserved_mod_name(StringView s) noexcept {
    if (Ftl::is_c_cxx_keyword(s)) return true;
    static constexpr StringView kReserved[] = {
        "atomic_cancel", "atomic_commit", "atomic_noexcept", "reflexpr", "synchronized",
        "lambent_cpp23_detail", "_lb_detail", "std", "posix",
        "int8_t", "uint8_t", "int16_t", "uint16_t", "int32_t", "uint32_t",
        "int64_t", "uint64_t", "size_t", "ssize_t", "uintptr_t", "intptr_t",
        "ptrdiff_t", "pthread_t", "pthread_mutex_t", "pthread_cond_t",
    };
    for (StringView kw : kReserved) {
        if (s == kw) return true;
    }
    return false;
}

bool is_clean_mod_ident(StringView s) noexcept {
    if (s.empty() || s.size() > 96) return false;
    if (!((s[0] >= 'a' && s[0] <= 'z') || (s[0] >= 'A' && s[0] <= 'Z'))) return false;
    for (usize i = 0; i < s.size(); ++i) {
        char c = s[i];
        if (!is_ident_char(c)) return false;
        if (c == '_' && i > 0 && s[i - 1] == '_') return false;
    }
    if (s.back() == '_') return false;
    return !is_reserved_mod_name(s);
}

String sanitize_mod_ident(StringView path) {
    usize slash = path.rfind('/');
    usize bslash = path.rfind('\\');
    usize start = 0;
    if (slash != StringView::npos) start = slash + 1;
    if (bslash != StringView::npos && bslash + 1 > start) start = bslash + 1;
    StringView base = path.substr(start);
    if (base.size() > 4 && Ftl::Plugin::iequal(base.substr(base.size() - 4), ".lmb")) {
        base = base.substr(0, base.size() - 4);
    }

    // Preserve exact clean non-reserved C++ identifiers; append FNV-1a hash whenever mutated.
    if (is_clean_mod_ident(base)) return String(base);

    String out;
    out.reserve(base.size() + 16);
    bool prev_underscore = false;
    for (char c : base) {
        char mapped = is_ident_char(c) ? c : '_';
        if (mapped == '_') {
            if (prev_underscore) continue;
            prev_underscore = true;
        } else {
            prev_underscore = false;
        }
        out += mapped;
    }
    while (!out.empty() && out.back() == '_') out.pop_back();
    if (out.empty()) out = "module";
    if (out[0] >= '0' && out[0] <= '9') {
        out.insert(0, "m_");
    } else if (out[0] == '_') {
        out.insert(0, "m");
    }
    if (is_reserved_mod_name(out)) {
        out.insert(0, "m_");
    }
    if (out.size() > 87) out.resize(87);
    while (!out.empty() && out.back() == '_') out.pop_back();
    if (out.empty()) out = "module";
    out += '_';
    out += hex_u32(fnv1a_32(base));
    return out;
}

String resolve_lambent_bin() {
    auto is_exec = [](const String& p) -> bool {
        return !p.empty() && access(p.c_str(), X_OK) == 0;
    };
    if (const char* env_bin = std::getenv("LAMBENT_BIN"); env_bin && *env_bin) {
        String cand(env_bin);
        if (is_exec(cand)) return cand;
    }
    {
        String def_bin(FTLC_LAMBENT_DEFAULT_BIN);
        if (is_exec(def_bin)) return def_bin;
    }
    if (const char* path_env = std::getenv("PATH"); path_env && *path_env) {
        StringView pv(path_env);
        usize pos = 0;
        while (pos <= pv.size()) {
            usize colon = pv.find(':', pos);
            StringView dir = colon == StringView::npos ? pv.substr(pos) : pv.substr(pos, colon - pos);
            if (!dir.empty()) {
                String cand(dir);
                if (cand.back() != '/') cand += '/';
                cand += "lambent";
                if (is_exec(cand)) return cand;
            }
            if (colon == StringView::npos) break;
            pos = colon + 1;
        }
    }
    return {};
}

struct TempDir {
    String dir;
    Vec<String> files;

    bool create() {
        const char* base = "/tmp";
        if (const char* env_tmp = std::getenv("TMPDIR"); env_tmp && env_tmp[0] == '/') {
            if (access(env_tmp, W_OK | X_OK) == 0) base = env_tmp;
        }
        u64 seq = g_tmp_seq.fetch_add(1, std::memory_order_relaxed);
        String tmpl = String(base);
        if (!tmpl.empty() && tmpl.back() != '/') tmpl += '/';
        tmpl += "ftlc_lmb_";
        tmpl += std::to_string(static_cast<unsigned long long>(getpid()));
        tmpl += "_";
        tmpl += std::to_string(static_cast<unsigned long long>(seq));
        tmpl += "_XXXXXX";
        Vec<char> buf(tmpl.begin(), tmpl.end());
        buf.push_back('\0');
        char* created = mkdtemp(buf.data());
        if (!created) return false;
        dir.assign(created);
        return true;
    }

    String file_path(StringView name) {
        String p = dir + "/" + String(name);
        files.push_back(p);
        return p;
    }

    ~TempDir() noexcept {
        for (usize i = files.size(); i > 0; --i) {
            (void)unlink(files[i - 1].c_str());
        }
        if (!dir.empty()) {
            (void)rmdir(dir.c_str());
        }
    }

    TempDir() = default;
    TempDir(const TempDir&) = delete;
    TempDir& operator=(const TempDir&) = delete;
};

bool write_file_secure(const String& path, StringView bytes) noexcept {
    int fd = open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) return false;
    usize off = 0;
    while (off < bytes.size()) {
        ssize_t n = write(fd, bytes.data() + off, bytes.size() - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            close(fd);
            return false;
        }
        off += static_cast<usize>(n);
    }
    int rc = close(fd);
    return rc == 0;
}

bool read_file_bytes(const String& path, String& out) {
    out.clear();
    int fd = open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return false;
    char buf[8192];
    for (;;) {
        ssize_t n = read(fd, buf, sizeof(buf));
        if (n < 0) {
            if (errno == EINTR) continue;
            close(fd);
            return false;
        }
        if (n == 0) break;
        if (out.size() + static_cast<usize>(n) > kMaxPipeBytes) {
            close(fd);
            return false;
        }
        out.append(buf, static_cast<usize>(n));
    }
    close(fd);
    return true;
}

u64 monotonic_ms() noexcept {
    struct timespec ts{};
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return static_cast<u64>(ts.tv_sec) * 1000ULL + static_cast<u64>(ts.tv_nsec) / 1000000ULL;
}

struct ProcResult {
    bool spawned = false;
    bool timed_out = false;
    int exit_code = -1;
    String out;
    String err;
};

bool make_cloexec_pipe(int p[2]) noexcept {
#if defined(__linux__)
    if (pipe2(p, O_CLOEXEC) == 0) return true;
    if (errno != ENOSYS) return false;
#endif
    if (pipe(p) != 0) return false;
    if (fcntl(p[0], F_SETFD, FD_CLOEXEC) != 0 || fcntl(p[1], F_SETFD, FD_CLOEXEC) != 0) {
        close(p[0]);
        close(p[1]);
        p[0] = -1;
        p[1] = -1;
        return false;
    }
    return true;
}

ProcResult run_proc(const String& bin, const Vec<String>& args) {
    ProcResult res;
    int out_p[2] = {-1, -1};
    int err_p[2] = {-1, -1};
    if (!make_cloexec_pipe(out_p)) return res;
    if (!make_cloexec_pipe(err_p)) {
        close(out_p[0]);
        close(out_p[1]);
        return res;
    }

    Vec<char*> argv;
    argv.reserve(args.size() + 2);
    argv.push_back(const_cast<char*>(bin.c_str()));
    for (const String& a : args) argv.push_back(const_cast<char*>(a.c_str()));
    argv.push_back(nullptr);

    pid_t pid = fork();
    if (pid < 0) {
        close(out_p[0]);
        close(out_p[1]);
        close(err_p[0]);
        close(err_p[1]);
        return res;
    }
    if (pid == 0) {
        // Relocate write ends >= 3 so dup2 onto stdio never clobbers a live end and always clears FD_CLOEXEC.
        int out_w = out_p[1];
        int err_w = err_p[1];
        if (out_w < 3) {
            out_w = fcntl(out_w, F_DUPFD_CLOEXEC, 3);
            if (out_w < 0) _exit(126);
        }
        if (err_w < 3) {
            err_w = fcntl(err_w, F_DUPFD_CLOEXEC, 3);
            if (err_w < 0) _exit(126);
        }
        int devnull = open("/dev/null", O_RDONLY | O_CLOEXEC);
        if (devnull >= 0) {
            if (devnull != STDIN_FILENO) {
                while (dup2(devnull, STDIN_FILENO) < 0) {
                    if (errno != EINTR) _exit(126);
                }
                close(devnull);
            } else {
                int fl = fcntl(STDIN_FILENO, F_GETFD, 0);
                if (fl >= 0) (void)fcntl(STDIN_FILENO, F_SETFD, fl & ~FD_CLOEXEC);
            }
        }
        while (dup2(out_w, STDOUT_FILENO) < 0) {
            if (errno != EINTR) _exit(126);
        }
        while (dup2(err_w, STDERR_FILENO) < 0) {
            if (errno != EINTR) _exit(126);
        }
        if (out_p[0] >= 3) close(out_p[0]);
        if (out_p[1] >= 3 && out_p[1] != out_w) close(out_p[1]);
        if (err_p[0] >= 3) close(err_p[0]);
        if (err_p[1] >= 3 && err_p[1] != err_w) close(err_p[1]);
        close(out_w);
        close(err_w);
        execv(bin.c_str(), argv.data());
        _exit(127);
    }

    res.spawned = true;
    close(out_p[1]);
    close(err_p[1]);

    auto set_nonblock = [](int fd) noexcept {
        int flags = fcntl(fd, F_GETFL, 0);
        if (flags >= 0) (void)fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    };
    set_nonblock(out_p[0]);
    set_nonblock(err_p[0]);

    bool out_open = true;
    bool err_open = true;
    bool poll_err = false;
    const u64 t_start = monotonic_ms();
    char chunk[4096];

    while (out_open || err_open) {
        const u64 now = monotonic_ms();
        const u64 elapsed = (now >= t_start) ? (now - t_start) : 0ULL;
        if (elapsed >= static_cast<u64>(kProcTimeoutMs)) {
            res.timed_out = true;
            (void)kill(pid, SIGKILL);
            break;
        }
        int rem_ms = static_cast<int>(static_cast<u64>(kProcTimeoutMs) - elapsed);
        if (rem_ms > 500) rem_ms = 500;
        if (rem_ms < 1) rem_ms = 1;

        struct pollfd fds[2];
        nfds_t nfds = 0;
        int out_idx = -1, err_idx = -1;
        if (out_open) {
            out_idx = static_cast<int>(nfds);
            fds[nfds++] = {out_p[0], POLLIN, 0};
        }
        if (err_open) {
            err_idx = static_cast<int>(nfds);
            fds[nfds++] = {err_p[0], POLLIN, 0};
        }
        int pr = poll(fds, nfds, rem_ms);
        if (pr < 0) {
            if (errno == EINTR) continue;
            poll_err = true;
            (void)kill(pid, SIGKILL);
            break;
        }
        if (pr == 0) continue;

        auto drain = [&](int fd, String& dst, bool& is_open) {
            for (;;) {
                ssize_t n = read(fd, chunk, sizeof(chunk));
                if (n > 0) {
                    if (dst.size() < kMaxPipeBytes) {
                        usize take = static_cast<usize>(n);
                        if (dst.size() + take > kMaxPipeBytes) take = kMaxPipeBytes - dst.size();
                        dst.append(chunk, take);
                    }
                    continue;
                }
                if (n == 0) {
                    is_open = false;
                    break;
                }
                if (errno == EINTR) continue;
                if (errno == EAGAIN || errno == EWOULDBLOCK) break;
                is_open = false;
                break;
            }
        };

        if (out_idx >= 0 && (fds[out_idx].revents & (POLLIN | POLLHUP | POLLERR | POLLNVAL))) {
            drain(out_p[0], res.out, out_open);
        }
        if (err_idx >= 0 && (fds[err_idx].revents & (POLLIN | POLLHUP | POLLERR | POLLNVAL))) {
            drain(err_p[0], res.err, err_open);
        }
    }

    close(out_p[0]);
    close(err_p[0]);

    int status = 0;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno == EINTR) continue;
        break;
    }
    if (res.timed_out) {
        res.exit_code = 124;
    } else if (poll_err) {
        res.exit_code = -1;
    } else if (WIFEXITED(status)) {
        res.exit_code = WEXITSTATUS(status);
    } else if (WIFSIGNALED(status)) {
        res.exit_code = 128 + WTERMSIG(status);
    }
    return res;
}

u32 line_col_to_offset(StringView src, u32 line, u32 col) noexcept {
    if (src.empty()) return 0;
    u32 want_line = line == 0 ? 1 : line;
    u32 cur_line = 1;
    usize line_start = 0;
    for (usize i = 0; i < src.size() && cur_line < want_line; ++i) {
        if (src[i] == '\n') {
            ++cur_line;
            line_start = i + 1;
        }
    }
    if (line_start >= src.size()) return static_cast<u32>(src.size());
    usize line_end = line_start;
    while (line_end < src.size() && src[line_end] != '\n' && src[line_end] != '\r') ++line_end;
    usize col_off = col > 0 ? static_cast<usize>(col - 1) : 0;
    usize off = line_start + col_off;
    if (off > line_end) off = line_end;
    return static_cast<u32>(off);
}

u32 token_len_at(StringView src, u32 at, StringView sym) noexcept {
    if (at >= src.size()) return 0;
    if (!sym.empty() && at + sym.size() <= src.size() && src.substr(at, sym.size()) == sym) {
        return static_cast<u32>(sym.size());
    }
    if (is_ident_char(src[at])) {
        usize e = at;
        while (e < src.size() && is_ident_char(src[e])) ++e;
        return static_cast<u32>(e - at);
    }
    if (src[at] == '\n' || src[at] == '\r') return 0;
    return 1;
}

bool parse_json_str(StringView s, usize& pos, String& out) {
    if (pos >= s.size() || s[pos] != '"') return false;
    ++pos;
    out.clear();
    while (pos < s.size()) {
        char c = s[pos++];
        if (c == '"') return true;
        if (c == '\\' && pos < s.size()) {
            char e = s[pos++];
            switch (e) {
                case '"': out += '"'; break;
                case '\\': out += '\\'; break;
                case '/': out += '/'; break;
                case 'n': out += '\n'; break;
                case 'r': out += '\r'; break;
                case 't': out += '\t'; break;
                default: out += e; break;
            }
        } else {
            out += c;
        }
    }
    return false;
}

bool json_extract_string(StringView obj, StringView key, String& out) {
    String pat = "\"" + String(key) + "\"";
    usize pos = 0;
    while (pos < obj.size()) {
        usize k = obj.find(pat, pos);
        if (k == StringView::npos) return false;
        usize p = k + pat.size();
        while (p < obj.size() && (obj[p] == ' ' || obj[p] == '\t' || obj[p] == '\r' || obj[p] == '\n')) ++p;
        if (p < obj.size() && obj[p] == ':') {
            ++p;
            while (p < obj.size() && (obj[p] == ' ' || obj[p] == '\t' || obj[p] == '\r' || obj[p] == '\n')) ++p;
            if (parse_json_str(obj, p, out)) return true;
        }
        pos = k + pat.size();
    }
    return false;
}

bool json_extract_u32(StringView obj, StringView key, u32& out) {
    String pat = "\"" + String(key) + "\"";
    usize pos = 0;
    while (pos < obj.size()) {
        usize k = obj.find(pat, pos);
        if (k == StringView::npos) return false;
        usize p = k + pat.size();
        while (p < obj.size() && (obj[p] == ' ' || obj[p] == '\t' || obj[p] == '\r' || obj[p] == '\n')) ++p;
        if (p < obj.size() && obj[p] == ':') {
            ++p;
            while (p < obj.size() && (obj[p] == ' ' || obj[p] == '\t' || obj[p] == '\r' || obj[p] == '\n')) ++p;
            if (p < obj.size() && obj[p] >= '0' && obj[p] <= '9') {
                u64 val = 0;
                while (p < obj.size() && obj[p] >= '0' && obj[p] <= '9') {
                    val = val * 10ULL + static_cast<u64>(obj[p] - '0');
                    if (val > 0xFFFFFFFFULL) val = 0xFFFFFFFFULL;
                    ++p;
                }
                out = static_cast<u32>(val);
                return true;
            }
        }
        pos = k + pat.size();
    }
    return false;
}

bool find_fn_offset(StringView src, StringView fn_name, u32& at_out, u32& len_out) noexcept {
    if (fn_name.empty()) return false;
    usize i = 0;
    while (i < src.size()) {
        char c = src[i];
        if (c == '/' && i + 1 < src.size() && src[i + 1] == '/') {
            i += 2;
            while (i < src.size() && src[i] != '\n') ++i;
            continue;
        }
        if (c == '"') {
            ++i;
            while (i < src.size()) {
                if (src[i] == '\\' && i + 1 < src.size()) {
                    i += 2;
                    continue;
                }
                if (src[i] == '"') {
                    ++i;
                    break;
                }
                ++i;
            }
            continue;
        }
        if (is_ident_start(c)) {
            usize start = i;
            while (i < src.size() && is_ident_char(src[i])) ++i;
            StringView kw = src.substr(start, i - start);
            if (kw == "fn" || kw == "kernel") {
                usize p = i;
                while (p < src.size() && (src[p] == ' ' || src[p] == '\t' || src[p] == '\r' || src[p] == '\n')) ++p;
                if (p + fn_name.size() <= src.size() && src.substr(p, fn_name.size()) == fn_name
                    && (p + fn_name.size() == src.size() || !is_ident_char(src[p + fn_name.size()]))) {
                    at_out = static_cast<u32>(p);
                    len_out = static_cast<u32>(fn_name.size());
                    return true;
                }
            }
            continue;
        }
        ++i;
    }
    return false;
}

void report_lambent_diagnostics(StringView src, StringView lmb_path, StringView raw_out, StringView raw_err, Diags& diags) {
    bool reported = false;
    for (StringView stream : {raw_out, raw_err}) {
        usize dpos = stream.find("\"diagnostics\"");
        if (dpos == StringView::npos) continue;
        usize brk = stream.find('[', dpos);
        if (brk == StringView::npos) continue;
        usize i = brk + 1;
        bool in_str = false;
        int arr_depth = 1;
        while (i < stream.size() && arr_depth > 0) {
            char c = stream[i];
            if (in_str) {
                if (c == '\\' && i + 1 < stream.size()) {
                    i += 2;
                    continue;
                }
                if (c == '"') in_str = false;
                ++i;
                continue;
            }
            if (c == '"') {
                in_str = true;
                ++i;
                continue;
            }
            if (c == '[') {
                ++arr_depth;
                ++i;
                continue;
            }
            if (c == ']') {
                --arr_depth;
                ++i;
                continue;
            }
            if (c == '{') {
                usize obj_start = i;
                int obj_depth = 0;
                bool obj_str = false;
                while (i < stream.size()) {
                    char oc = stream[i];
                    if (obj_str) {
                        if (oc == '\\' && i + 1 < stream.size()) {
                            i += 2;
                            continue;
                        }
                        if (oc == '"') obj_str = false;
                        ++i;
                        continue;
                    }
                    if (oc == '"') {
                        obj_str = true;
                    } else if (oc == '{') {
                        ++obj_depth;
                    } else if (oc == '}') {
                        --obj_depth;
                        if (obj_depth == 0) {
                            ++i;
                            break;
                        }
                    }
                    ++i;
                }
                StringView obj = stream.substr(obj_start, i - obj_start);
                String stage, code, sym, msg, hint;
                u32 line = 0, col = 0;
                (void)json_extract_string(obj, "stage", stage);
                (void)json_extract_string(obj, "code", code);
                (void)json_extract_string(obj, "symbol", sym);
                (void)json_extract_string(obj, "message", msg);
                (void)json_extract_string(obj, "hint", hint);
                bool has_line = json_extract_u32(obj, "line", line);
                (void)json_extract_u32(obj, "col", col);

                if (msg.empty()) continue;
                String full = "lambent";
                if (!stage.empty()) {
                    full += " ";
                    full += stage;
                    if (!code.empty()) full += "[" + code + "]";
                }
                if (!sym.empty()) full += " (" + sym + ")";
                full += ": " + msg;
                if (!hint.empty()) full += " | fix: " + hint;

                u32 at = 0;
                u32 len = 0;
                if (has_line && line > 0) {
                    at = line_col_to_offset(src, line, col);
                    len = token_len_at(src, at, sym);
                } else {
                    usize bq1 = msg.find('`');
                    if (bq1 != String::npos) {
                        usize bq2 = msg.find('`', bq1 + 1);
                        if (bq2 != String::npos && bq2 > bq1 + 1) {
                            StringView fn_nm = StringView(msg).substr(bq1 + 1, bq2 - bq1 - 1);
                            (void)find_fn_offset(src, fn_nm, at, len);
                        }
                    }
                }
                diags.error(at, full, len);
                reported = true;
                continue;
            }
            ++i;
        }
        if (reported) return;
    }

    // Fallback: parse plain `<path>:<line>:<col>: error ...` lines from stderr/stdout.
    String combined = trim_ws(raw_err);
    if (combined.empty()) combined = trim_ws(raw_out);
    if (combined.empty()) {
        diags.error(0, "lambent failed without diagnostic output");
        return;
    }

    usize pos = 0;
    while (pos < combined.size()) {
        usize nl = combined.find('\n', pos);
        StringView ln = nl == StringView::npos ? StringView(combined).substr(pos)
                                               : StringView(combined).substr(pos, nl - pos);
        if (nl == StringView::npos) pos = combined.size();
        else pos = nl + 1;

        usize c1 = ln.find(':');
        if (c1 != StringView::npos) {
            StringView file_part = ln.substr(0, c1);
            bool matches_lmb = (file_part == lmb_path) ||
                               (file_part.size() > 4 && Ftl::Plugin::iequal(file_part.substr(file_part.size() - 4), ".lmb"));
            usize c2 = matches_lmb ? ln.find(':', c1 + 1) : StringView::npos;
            usize c3 = c2 != StringView::npos ? ln.find(':', c2 + 1) : StringView::npos;
            if (c2 != StringView::npos && c3 != StringView::npos && c2 > c1 + 1 && c3 > c2 + 1) {
                auto parse_num = [](StringView sv, u32& v) -> bool {
                    if (sv.empty()) return false;
                    u64 acc = 0;
                    for (char ch : sv) {
                        if (ch < '0' || ch > '9') return false;
                        acc = acc * 10ULL + static_cast<u64>(ch - '0');
                    }
                    v = static_cast<u32>(acc);
                    return true;
                };
                u32 line = 0, col = 0;
                if (parse_num(ln.substr(c1 + 1, c2 - c1 - 1), line)
                    && parse_num(ln.substr(c2 + 1, c3 - c2 - 1), col)) {
                    String msg = trim_ws(ln.substr(c3 + 1));
                    u32 at = line_col_to_offset(src, line, col);
                    u32 len = token_len_at(src, at, {});
                    diags.error(at, "lambent: " + msg, len);
                    reported = true;
                }
            }
        }
    }

    if (!reported) {
        u32 at = 0, len = 0;
        usize bq1 = combined.find('`');
        if (bq1 != String::npos) {
            usize bq2 = combined.find('`', bq1 + 1);
            if (bq2 != String::npos && bq2 > bq1 + 1) {
                StringView fn_nm = StringView(combined).substr(bq1 + 1, bq2 - bq1 - 1);
                (void)find_fn_offset(src, fn_nm, at, len);
            }
        }
        if (combined.size() > 512) combined.resize(512);
        diags.error(at, "lambent: " + combined, len);
    }
}

bool split_plugin_sections(StringView plugin_cpp, StringView mod_name, String& detail_body, String& mod_body) {
    static constexpr StringView kDetOpen = "namespace _lb_detail {";
    static constexpr StringView kDetClose = "} // namespace _lb_detail";
    static constexpr StringView kOuterClose = "} // namespace lambent";
    usize d0 = plugin_cpp.find(kDetOpen);
    if (d0 == StringView::npos) return false;
    d0 += kDetOpen.size();
    usize d1 = plugin_cpp.find(kDetClose, d0);
    if (d1 == StringView::npos) return false;
    detail_body.assign(plugin_cpp.substr(d0, d1 - d0));

    usize m0 = d1 + kDetClose.size();
    usize outer = plugin_cpp.rfind(kOuterClose);
    if (outer == StringView::npos || outer <= m0) return false;
    String mod_close = "} // namespace " + String(mod_name);
    usize m1 = plugin_cpp.rfind(mod_close, outer - 1);
    if (m1 == StringView::npos || m1 < m0 || m1 >= outer) return false;
    mod_body.assign(plugin_cpp.substr(m0, m1 - m0));
    return true;
}

bool is_reserved_metadata_name(StringView sym) noexcept {
    static constexpr StringView kReserved[] = {
        "k_has_ptx",
        "k_ptx_len",
        "k_ptx",
        "k_ptx_sha256",
        "k_facts_json",
        "_lb_detail",
    };
    for (StringView r : kReserved) {
        if (sym == r) return true;
    }
    return false;
}

bool is_reserved_export_symbol(StringView sym, bool is_literal) noexcept {
    if (is_reserved_metadata_name(sym)) return true;
    if (is_literal && sym == "Module") return true;
    return false;
}

Vec<String> extract_exported_cpp_symbols(StringView mod_body) {
    Vec<String> syms;
    int depth = 0;
    bool in_block_comment = false;
    usize pos = 0;
    while (pos < mod_body.size()) {
        usize nl = mod_body.find('\n', pos);
        usize end = nl == StringView::npos ? mod_body.size() : nl + 1;
        StringView line = mod_body.substr(pos, end - pos);
        pos = end;

        if (depth == 0 && !in_block_comment) {
            usize p = line.find_first_not_of(" \t\r\n");
            if (p != StringView::npos) {
                StringView trimmed = line.substr(p);
                if (!trimmed.starts_with("//") && !trimmed.starts_with("/*") && !trimmed.starts_with("}")) {
                    while (p + 1 < line.size() && line[p] == '[' && line[p + 1] == '[') {
                        usize close_attr = line.find("]]", p + 2);
                        if (close_attr == StringView::npos) break;
                        p = close_attr + 2;
                        while (p < line.size() && (line[p] == ' ' || line[p] == '\t')) ++p;
                    }
                    while (line.substr(p).starts_with("__attribute__")) {
                        p += 13;
                        while (p < line.size() && (line[p] == ' ' || line[p] == '\t')) ++p;
                        if (p < line.size() && line[p] == '(') {
                            int pd = 0;
                            bool attr_str = false;
                            while (p < line.size()) {
                                char c = line[p++];
                                if (attr_str) {
                                    if (c == '\\' && p < line.size()) {
                                        ++p;
                                        continue;
                                    }
                                    if (c == '"') attr_str = false;
                                } else if (c == '"') {
                                    attr_str = true;
                                } else if (c == '(') {
                                    ++pd;
                                } else if (c == ')') {
                                    if (--pd == 0) break;
                                }
                            }
                        }
                        while (p < line.size() && (line[p] == ' ' || line[p] == '\t')) ++p;
                    }
                    usize lparen = line.find('(', p);
                    if (lparen != StringView::npos && lparen > p) {
                        usize name_end = lparen;
                        while (name_end > p && (line[name_end - 1] == ' ' || line[name_end - 1] == '\t')) {
                            --name_end;
                        }
                        usize name_start = name_end;
                        while (name_start > p && is_ident_char(line[name_start - 1])) {
                            --name_start;
                        }
                        if (name_end > name_start) {
                            syms.push_back(String(line.substr(name_start, name_end - name_start)));
                        }
                    }
                }
            }
        }

        bool in_str = false;
        for (usize i = 0; i < line.size(); ++i) {
            char c = line[i];
            if (in_block_comment) {
                if (c == '*' && i + 1 < line.size() && line[i + 1] == '/') {
                    in_block_comment = false;
                    ++i;
                }
                continue;
            }
            if (in_str) {
                if (c == '\\' && i + 1 < line.size()) {
                    ++i;
                    continue;
                }
                if (c == '"') in_str = false;
                continue;
            }
            if (c == '/' && i + 1 < line.size() && line[i + 1] == '/') break;
            if (c == '/' && i + 1 < line.size() && line[i + 1] == '*') {
                in_block_comment = true;
                ++i;
                continue;
            }
            if (c == '"') in_str = true;
            else if (c == '{') ++depth;
            else if (c == '}') --depth;
        }
    }
    return syms;
}

bool check_reserved_exports(StringView source_bytes, StringView mod_body, bool is_literal, Diags& diags) {
    Vec<String> syms = extract_exported_cpp_symbols(mod_body);
    bool ok = true;
    for (const String& sym : syms) {
        String collided;
        if (is_reserved_export_symbol(sym, is_literal)) {
            collided = sym;
        } else {
            String s_range = sym + "_range";
            String s_mt = sym + "_mt";
            if (is_reserved_export_symbol(s_range, is_literal)) collided = s_range;
            else if (is_reserved_export_symbol(s_mt, is_literal)) collided = s_mt;
        }
        if (collided.empty()) continue;

        u32 at = 0;
        u32 len = 0;
        if (!find_fn_offset(source_bytes, sym, at, len)) {
            StringView sv(sym);
            if (sv.ends_with("_range")) {
                (void)find_fn_offset(source_bytes, sv.substr(0, sv.size() - 6), at, len);
            } else if (sv.ends_with("_mt")) {
                (void)find_fn_offset(source_bytes, sv.substr(0, sv.size() - 3), at, len);
            }
        }
        String msg = "lambent: exported symbol '" + collided + "' conflicts with reserved ";
        msg += (is_literal && collided == "Module") ? "inline literal wrapper identifier"
                                                    : "FTLC plugin metadata identifier";
        diags.error(at, msg, len);
        ok = false;
    }
    return ok;
}

String make_static_methods(StringView mod_body) {
    String out;
    out.reserve(mod_body.size() + 256);
    int depth = 0;
    bool in_block_comment = false;
    usize pos = 0;
    while (pos < mod_body.size()) {
        usize nl = mod_body.find('\n', pos);
        usize end = nl == StringView::npos ? mod_body.size() : nl + 1;
        StringView line = mod_body.substr(pos, end - pos);
        pos = end;

        usize fnw = line.find_first_not_of(" \t\r\n");
        if (depth == 0 && !in_block_comment && fnw != StringView::npos) {
            StringView trimmed = line.substr(fnw);
            if (!trimmed.starts_with("//") && !trimmed.starts_with("/*") && !trimmed.starts_with("}")) {
                usize insert_at = fnw;
                while (insert_at + 1 < line.size() && line[insert_at] == '[' && line[insert_at + 1] == '[') {
                    usize close_attr = line.find("]]", insert_at + 2);
                    if (close_attr == StringView::npos) break;
                    insert_at = close_attr + 2;
                    while (insert_at < line.size() && (line[insert_at] == ' ' || line[insert_at] == '\t')) {
                        ++insert_at;
                    }
                }
                StringView after_attrs = line.substr(insert_at);
                if (!after_attrs.starts_with("static ")) {
                    out.append(line.data(), insert_at);
                    out += "static ";
                    out.append(line.data() + insert_at, line.size() - insert_at);
                } else {
                    out.append(line.data(), line.size());
                }
            } else {
                out.append(line.data(), line.size());
            }
        } else {
            out.append(line.data(), line.size());
        }

        bool in_str = false;
        for (usize i = 0; i < line.size(); ++i) {
            char c = line[i];
            if (in_block_comment) {
                if (c == '*' && i + 1 < line.size() && line[i + 1] == '/') {
                    in_block_comment = false;
                    ++i;
                }
                continue;
            }
            if (in_str) {
                if (c == '\\' && i + 1 < line.size()) {
                    ++i;
                    continue;
                }
                if (c == '"') in_str = false;
                continue;
            }
            if (c == '/' && i + 1 < line.size() && line[i + 1] == '/') break;
            if (c == '/' && i + 1 < line.size() && line[i + 1] == '*') {
                in_block_comment = true;
                ++i;
                continue;
            }
            if (c == '"') in_str = true;
            else if (c == '{') ++depth;
            else if (c == '}') --depth;
        }
    }
    return out;
}

struct CompiledLambent {
    bool ok = false;
    String cpp_plugin;
    String detail_body;
    String mod_body;
    bool has_ptx = false;
    String ptx_bytes;
    String ptx_sha256;
    String facts_json;
};

CompiledLambent compile_lambent_source(StringView source_bytes, StringView mod_name, bool is_literal, Diags& diags) {
    CompiledLambent res;
    String bin = resolve_lambent_bin();
    if (bin.empty()) {
        diags.error(0, "lambent binary not found (set LAMBENT_BIN or install 'lambent' on PATH)");
        return res;
    }

    TempDir tmp;
    if (!tmp.create()) {
        diags.error(0, "lambent plugin failed to create temporary directory");
        return res;
    }

    String lmb_path = tmp.file_path("mod.lmb");
    String cpp_path = tmp.file_path("mod.cpp");
    String ptx_path = tmp.file_path("mod.ptx");

    if (!write_file_secure(lmb_path, source_bytes)) {
        diags.error(0, "lambent plugin failed to write temporary .lmb file");
        return res;
    }

    // 1. Mandatory C++23 plugin-mode build (0 '#' directives, scoped _lb_detail, structured JSON diagnostics).
    String full_ns = "lambent::" + String(mod_name);
    Vec<String> cpp_args = {
        "build", lmb_path, "--emit", "cpp23", "--cpp-plugin-mode", "--cpp-ns", full_ns, "--out", cpp_path, "--json"};
    ProcResult cpp_proc = run_proc(bin, cpp_args);
    if (!cpp_proc.spawned) {
        diags.error(0, "lambent plugin failed to spawn lambent process");
        return res;
    }
    if (cpp_proc.timed_out) {
        diags.error(0, "lambent timed out while compiling module");
        return res;
    }
    if (cpp_proc.exit_code != 0) {
        report_lambent_diagnostics(source_bytes, lmb_path, cpp_proc.out, cpp_proc.err, diags);
        return res;
    }

    String raw_cpp;
    if (!read_file_bytes(cpp_path, raw_cpp) || raw_cpp.empty()) {
        diags.error(0, "lambent produced empty C++23 output");
        return res;
    }
    if (raw_cpp.find('#') != String::npos) {
        diags.error(0, "lambent --cpp-plugin-mode output unexpectedly contained a preprocessor directive");
        return res;
    }
    if (!split_plugin_sections(raw_cpp, mod_name, res.detail_body, res.mod_body)) {
        diags.error(0, "lambent plugin could not locate _lb_detail/module sections in --cpp-plugin-mode output");
        return res;
    }
    if (!check_reserved_exports(source_bytes, res.mod_body, is_literal, diags)) {
        return res;
    }
    res.cpp_plugin = std::move(raw_cpp);

    // 2. Best-effort Blackwell sm_120 PTX via general CoreMir v3 `ptx-ast` emitter.
    Vec<String> ptx_args = {"build", lmb_path, "--emit", "ptx-ast", "--out", ptx_path};
    ProcResult ptx_proc = run_proc(bin, ptx_args);
    if (ptx_proc.spawned && !ptx_proc.timed_out && ptx_proc.exit_code == 0) {
        String ptx;
        if (read_file_bytes(ptx_path, ptx) && !ptx.empty() && ptx.find('\0') == String::npos) {
            res.has_ptx = true;
            res.ptx_sha256 = Ftl::sha256_hex(ptx);
            res.ptx_bytes = std::move(ptx);
        }
    }

    // 3. Best-effort `lambent facts --json` metadata capture.
    Vec<String> facts_args = {"facts", lmb_path, "--json"};
    ProcResult facts_proc = run_proc(bin, facts_args);
    if (facts_proc.spawned && !facts_proc.timed_out && facts_proc.exit_code == 0) {
        String fj = trim_ws(facts_proc.out);
        if (!fj.empty() && fj.find('\0') == String::npos) {
            res.facts_json = std::move(fj);
        }
    }
    if (res.facts_json.empty()) res.facts_json = "{}";

    res.ok = true;
    return res;
}

}  // namespace

void provide(const FileIn& in, Out& out) {
    String mod_name = sanitize_mod_ident(in.path);
    CompiledLambent c = compile_lambent_source(in.bytes, mod_name, /*is_literal=*/false, out);
    if (!c.ok) return;

    out.code(c.cpp_plugin, 0);
    out.code("\nnamespace lambent {\nnamespace " + mod_name + " {\n", 0);
    out.code(String("inline constexpr bool k_has_ptx = ") + (c.has_ptx ? "true;\n" : "false;\n"), 0);
    out.code("inline constexpr std::size_t k_ptx_len = " + std::to_string(c.ptx_bytes.size()) + "ULL;\n", 0);
    out.code("inline constexpr char k_ptx[] = ", 0);
    out.string(c.ptx_bytes, 0);
    out.code(";\ninline constexpr char k_ptx_sha256[] = ", 0);
    out.string(c.ptx_sha256, 0);
    out.code(";\ninline constexpr char k_facts_json[] = ", 0);
    out.string(c.facts_json, 0);
    out.code(";\n}\n}\n", 0);
}

void literal(const LiteralIn& in, Out& out) {
    for (const LiteralIn::Part& p : in.parts) {
        if (p.hole) {
            out.error(p.begin, "lambent literals do not support ${...} interpolation holes");
            return;
        }
    }

    String mod_name = "inline_" + hex_u64(fnv1a_64(in.text));
    CompiledLambent c = compile_lambent_source(in.text, mod_name, /*is_literal=*/true, out);
    if (!c.ok) return;

    String static_mod = make_static_methods(c.mod_body);

    out.code("([]() constexpr {\nstruct Module {\nstruct _lb_detail {\n", 0);
    out.code(c.detail_body, 0);
    out.code("\n};\nbool k_has_ptx = ", 0);
    out.code(c.has_ptx ? "true;\n" : "false;\n", 0);
    out.code("std::size_t k_ptx_len = " + std::to_string(c.ptx_bytes.size()) + "ULL;\n", 0);
    out.code("const char* k_ptx = ", 0);
    out.string(c.ptx_bytes, 0);
    out.code(";\nconst char* k_ptx_sha256 = ", 0);
    out.string(c.ptx_sha256, 0);
    out.code(";\nconst char* k_facts_json = ", 0);
    out.string(c.facts_json, 0);
    out.code(";\n", 0);
    out.code(static_mod, 0);
    out.code("\n};\nreturn Module{};\n}())", 0);
}

}  // namespace Ftl::Plugins::Lambent

FTLC_PLUGIN({
    .name = "lambent",
    .literals = {"lambent"},
    .literal = Ftl::Plugins::Lambent::literal,
    .providers = {".lmb"},
    .provide = Ftl::Plugins::Lambent::provide,
    .support_headers = {"atomic", "bit", "cmath", "cstddef", "cstdint", "cstring", "pthread.h", "thread"},
});
