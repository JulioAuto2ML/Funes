// =============================================================================
// src/core/tools/process_runner.cpp — fork/exec with timeout + output capture
// =============================================================================

#include "../funes_config.h"
#include "process_runner.h"
#include "../cgroup.h"
#include "../observe.h"
#include "../sandbox.h"
#include "../staging.h"
#include "../text_utils.h"
#include <algorithm>
#include <cstdlib>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <poll.h>
#include <sstream>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

extern char** environ;

namespace fs = std::filesystem;

namespace funes::proc {

namespace {

// Where `funes _exec` lives; empty = no trampoline, so no cgroup either.
std::string g_trampoline;

UsageObserver g_usage_observer;

} // namespace

void set_usage_observer(UsageObserver observer) { g_usage_observer = std::move(observer); }

void notify_usage(const std::vector<std::string>& argv, const funes::cgroup::Usage& usage) {
    if (g_usage_observer) g_usage_observer(argv, usage);
}

std::optional<funes::cgroup::Usage> Wrapped::finish() {
    std::optional<funes::cgroup::Usage> usage;
    if (scope) {
        usage = scope->finish();
        scope.reset();
    }
    if (!tmpdir.empty()) {
        std::error_code ec;
        fs::remove_all(tmpdir, ec);
        tmpdir.clear();
    }
    if (!observe_file.empty()) {
        std::ifstream in(observe_file);
        std::ostringstream ss;
        ss << in.rdbuf();
        observed = ss.str();
        std::error_code ec;
        fs::remove(observe_file, ec);
        observe_file.clear();
    }
    return usage;
}

// With cgroups on (cgroup.h) the child is wrapped: it execs the trampoline,
// which joins the child's own cgroup, confines itself with `policy`
// (sandbox.h) and then execs argv. A temp directory of the call's own goes
// with the sandbox: it does not grant /tmp, which every account's children
// would otherwise share.
std::unique_ptr<Wrapped> wrap(const std::vector<std::string>& argv,
                              const std::optional<funes::cgroup::Limits>& limits,
                              const std::optional<funes::sandbox::Policy>& policy) {
    auto w = std::make_unique<Wrapped>();
    if (!g_trampoline.empty())
        w->scope = funes::cgroup::Scope::create(argv.empty() ? "exec" : argv[0],
                                                limits ? *limits : funes::cgroup::default_limits());

    std::vector<std::string> confine;
    if (!g_trampoline.empty() && policy && funes::sandbox::enabled()) {
        funes::sandbox::Policy p = *policy;
        std::string tmpl = (fs::temp_directory_path() / "funes-exec-XXXXXX").string();
        if (mkdtemp(tmpl.data())) {
            w->tmpdir = tmpl;
            p.write.push_back(w->tmpdir);
        }
        confine = funes::sandbox::trampoline_args(p);
    }
    // Outside the private temp dir on purpose: the child can write there, and
    // a record the watched program can edit records nothing.
    if (!g_trampoline.empty() && policy && policy->observe) {
        std::string tmpl = (fs::temp_directory_path() / "funes-observe-XXXXXX").string();
        const int fd = mkstemp(tmpl.data());
        if (fd >= 0) {
            close(fd);
            w->observe_file = tmpl;
            confine.push_back("--observe=" + tmpl);
        }
    }

    if (w->scope || !confine.empty()) {
        w->argv = {g_trampoline, "_exec"};
        if (w->scope) w->argv.push_back("--cgroup=" + w->scope->path());
        w->argv.insert(w->argv.end(), confine.begin(), confine.end());
        w->argv.push_back("--");
    }
    w->argv.insert(w->argv.end(), argv.begin(), argv.end());
    return w;
}

namespace {

// Runs argv (argv[0] resolved against PATH) with `env_strings` as its whole
// environment. Captures stdout and stderr — merged into one stream, or apart
// when `split` is set — enforces the timeout, and cleans up the truncation
// boundary.
//
// The child is wrapped by wrap() above. Everything — the trampoline's argv,
// the envp — is built here, before the fork, so the fork child still does
// nothing but dup2, chdir and exec, the only things safe in the child of a
// multi-threaded process.
Result run_forked(const std::vector<std::string>& argv, std::vector<std::string> env_strings,
                  const fs::path& cwd, int timeout_seconds, size_t max_output_bytes,
                  bool split, const std::optional<funes::cgroup::Limits>& limits,
                  const std::optional<funes::sandbox::Policy>& policy) {
    Result result;

    // A staged run (staging.h) only exists inside the trampoline's sandbox;
    // without one the program would change the real directories.
    if (policy && !policy->stage.empty() && (g_trampoline.empty() || !funes::sandbox::enabled())) {
        result.exit_code = 126;
        result.output = "staging is not available here, so this was not run";
        return result;
    }

    const std::unique_ptr<Wrapped> w = wrap(argv, limits, policy);
    if (!w->tmpdir.empty()) {
        env_strings.erase(std::remove_if(env_strings.begin(), env_strings.end(),
            [](const std::string& e) { return e.rfind("TMPDIR=", 0) == 0; }),
            env_strings.end());
        env_strings.push_back("TMPDIR=" + w->tmpdir);
    }
    const std::vector<std::string>& run = w->argv;
    funes::cgroup::Scope* const scope = w->scope.get();
    std::vector<char*> c_argv;
    c_argv.reserve(run.size() + 1);
    for (const auto& a : run) c_argv.push_back(const_cast<char*>(a.c_str()));
    c_argv.push_back(nullptr);
    std::vector<char*> envp;
    envp.reserve(env_strings.size() + 1);
    for (auto& e : env_strings) envp.push_back(const_cast<char*>(e.c_str()));
    envp.push_back(nullptr);

    // outfd carries stdout; errfd carries stderr only when the caller asked
    // for them apart, and is otherwise the same pipe (one fd, two dup2s).
    // O_CLOEXEC (7.32.1): a concurrent run's child, forked between this
    // pipe2 and our close, would otherwise hold this run's output pipe —
    // close_fds_above_stdio covers our own child, this covers everyone else's.
    int outfd[2];
    if (pipe2(outfd, O_CLOEXEC) != 0) {
        result.output = "pipe() failed";
        return result;
    }
    int errfd[2] = {outfd[0], outfd[1]};
    if (split && pipe2(errfd, O_CLOEXEC) != 0) {
        close(outfd[0]);
        close(outfd[1]);
        result.output = "pipe() failed";
        return result;
    }
    // stdin is /dev/null, not the server's own: a program that reads it (a
    // pager, a prompt) gets EOF instead of blocking until the timeout, or
    // reading a terminal Funes was started from.
    const int devnull = ::open("/dev/null", O_RDONLY | O_CLOEXEC);

    const pid_t pid = fork();
    if (pid < 0) {
        close(outfd[0]);
        close(outfd[1]);
        if (split) { close(errfd[0]); close(errfd[1]); }
        if (devnull >= 0) close(devnull);
        result.output = "fork() failed";
        return result;
    }

    if (pid == 0) {
        // Child: own process group so a timeout can kill the whole tree,
        // stdout and stderr go to their pipe(s), cwd is set before exec.
        // dup2 clears O_CLOEXEC on 0, 1 and 2; everything above is closed.
        setpgid(0, 0);
        if (devnull >= 0) dup2(devnull, STDIN_FILENO);
        dup2(outfd[1], STDOUT_FILENO);
        dup2(errfd[1], STDERR_FILENO);
        close_fds_above_stdio();
        if (::chdir(cwd.c_str()) != 0) _exit(126);
        // execvp resolves argv[0] against the parent's PATH (the one it was
        // started with), then the child runs with the filtered block.
        environ = envp.data();
        execvp(c_argv[0], c_argv.data());
        _exit(127);
    }

    // Parent.
    setpgid(pid, pid);  // avoid a race with the child's own setpgid call
    if (devnull >= 0) close(devnull);
    close(outfd[1]);
    if (split) close(errfd[1]);
    for (int fd : {outfd[0], split ? errfd[0] : -1}) {
        if (fd < 0) continue;
        const int flags = fcntl(fd, F_GETFL, 0);
        fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    }

    auto drain_one = [&](int fd, std::string& into) {
        char buf[4096];
        ssize_t n;
        while ((n = read(fd, buf, sizeof(buf))) > 0) {
            if (into.size() < max_output_bytes)
                into.append(buf, static_cast<size_t>(n));
        }
    };
    auto drain = [&] {
        drain_one(outfd[0], result.output);
        if (split) drain_one(errfd[0], result.stderr_output);
    };

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(timeout_seconds);
    int status = 0;
    while (true) {
        drain();

        const pid_t w = waitpid(pid, &status, WNOHANG);
        if (w == pid) break;

        const auto remaining = deadline - std::chrono::steady_clock::now();
        if (remaining <= std::chrono::milliseconds(0)) {
            result.timed_out = true;
            // The cgroup holds everything the child started, including what
            // left the process group; the group kill covers no-cgroup runs
            // and the instant before the trampoline has joined.
            if (scope) scope->kill();
            kill(-pid, SIGKILL);  // negative pid → whole process group
            waitpid(pid, &status, 0);
            break;
        }

        struct pollfd pfds[2] = {{outfd[0], POLLIN, 0}, {errfd[0], POLLIN, 0}};
        const int wait_ms = static_cast<int>(std::min<std::chrono::milliseconds::rep>(
            std::chrono::duration_cast<std::chrono::milliseconds>(remaining).count(), 200));
        poll(pfds, split ? 2 : 1, std::max(wait_ms, 0));
    }

    drain();
    close(outfd[0]);
    if (split) close(errfd[0]);
    result.usage = w->finish();
    result.observed = std::move(w->observed);
    if (result.usage) notify_usage(argv, *result.usage);

    if (!result.timed_out && WIFEXITED(status)) result.exit_code = WEXITSTATUS(status);
    // The byte cap above can land mid-character; trim back to a clean UTF-8
    // boundary before the caller ever sees this text.
    for (std::string* stream : {&result.output, &result.stderr_output}) {
        if (stream->size() < max_output_bytes) continue;
        funes::truncate_utf8_safe(*stream, max_output_bytes);
        *stream += "\n[output truncated at " + std::to_string(max_output_bytes / 1024) + " KB]";
    }
    return result;
}

} // namespace

std::vector<std::string> child_environment(
    const std::vector<std::pair<std::string, std::string>>& extra_env, bool session_bus) {
    // Exact names a program needs to start and find its libraries, and the
    // prefixes for locale and desktop-session plumbing. Deliberately no
    // FUNES_* entry: the server's own configuration is not the child's
    // business, and its secrets least of all.
    static const char* const kExact[] = {
        "PATH", "HOME", "USER", "LOGNAME", "SHELL", "TERM", "TMPDIR", "TZ",
        "LANG", "LANGUAGE",
        "PYTHONPATH", "PYTHONUNBUFFERED", "PYTHONDONTWRITEBYTECODE", "VIRTUAL_ENV",
        "SSL_CERT_FILE", "SSL_CERT_DIR", "REQUESTS_CA_BUNDLE", "CURL_CA_BUNDLE",
        "http_proxy", "https_proxy", "no_proxy", "HTTP_PROXY", "HTTPS_PROXY", "NO_PROXY",
    };
    static const char* const kPrefix[] = {"LC_", "XDG_"};

    std::vector<std::string> extra_names;
    if (const char* more = funes::config_value("FUNES_CHILD_ENV")) {
        std::string s(more);
        size_t pos = 0;
        while (pos <= s.size()) {
            size_t end = s.find(',', pos);
            if (end == std::string::npos) end = s.size();
            std::string name = s.substr(pos, end - pos);
            name.erase(0, name.find_first_not_of(" \t"));
            if (!name.empty()) name.erase(name.find_last_not_of(" \t") + 1);
            if (!name.empty()) extra_names.push_back(name);
            pos = end + 1;
        }
    }

    auto passes = [&](const std::string& key) {
        if (!session_bus && (key == "XDG_RUNTIME_DIR" || key == "DBUS_SESSION_BUS_ADDRESS"))
            return false;
        for (const char* k : kExact)  if (key == k) return true;
        for (const char* p : kPrefix) if (key.rfind(p, 0) == 0) return true;
        for (const auto& n : extra_names) if (key == n) return true;
        return false;
    };
    auto overridden = [&](const std::string& key) {
        return std::any_of(extra_env.begin(), extra_env.end(),
                           [&key](const auto& kv) { return kv.first == key; });
    };

    std::vector<std::string> out;
    for (char** e = environ; e && *e; ++e) {
        const std::string entry(*e);
        const size_t eq = entry.find('=');
        if (eq == std::string::npos) continue;
        const std::string key = entry.substr(0, eq);
        if (passes(key) && !overridden(key)) out.push_back(entry);
    }
    // A name the operator listed in FUNES_CHILD_ENV whose value lives in
    // funes.local or a credential: since 7.8 that is config, not environment
    // (funes_config.h), so the loop above cannot see it.
    for (const auto& n : extra_names) {
        if (std::getenv(n.c_str()) || overridden(n)) continue;
        if (const char* v = funes::config_value(n)) out.push_back(n + "=" + v);
    }
    for (const auto& kv : extra_env) out.push_back(kv.first + "=" + kv.second);
    return out;
}

void set_trampoline(const std::string& exe) { g_trampoline = exe; }

void close_fds_above_stdio() noexcept {
#ifdef SYS_close_range
    if (::syscall(SYS_close_range, 3U, ~0U, 0U) == 0) return;
#endif
    // Kernels before 5.9: every fd up to the limit, which is what close_range
    // does in one call. getrlimit is a plain syscall, safe after fork.
    struct rlimit rl{};
    int max_fd = 65536;
    if (::getrlimit(RLIMIT_NOFILE, &rl) == 0 && rl.rlim_cur != RLIM_INFINITY)
        max_fd = static_cast<int>(std::min<rlim_t>(rl.rlim_cur, 1u << 20));
    for (int fd = 3; fd < max_fd; ++fd) ::close(fd);
}

int trampoline_main(int argc, char** argv) {
    // funes _exec [--cgroup=DIR] [--sandbox --ro=P --rx=P --rw=P --connect=N --unix]
    //             -- PROGRAM ARGS...
    // Nothing the parent held reaches the program, whoever forked us (the
    // vendored MCP client as well as run_forked). The trampoline opens what
    // it needs itself, after this.
    close_fds_above_stdio();
    std::string cgroup, observe_to;
    bool sandboxed = false;
    funes::sandbox::Policy policy;
    int i = 2;
    for (; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--") { ++i; break; }
        if (a.rfind("--cgroup=", 0) == 0) cgroup = a.substr(9);
        else if (a == "--sandbox")           sandboxed = true;
        else if (a.rfind("--ro=", 0) == 0)  policy.read.push_back(a.substr(5));
        else if (a.rfind("--rx=", 0) == 0)  policy.exec.push_back(a.substr(5));
        else if (a.rfind("--rw=", 0) == 0)  policy.write.push_back(a.substr(5));
        else if (a.rfind("--connect=", 0) == 0) policy.connect.push_back(std::atoi(a.c_str() + 10));
        else if (a == "--unix")              policy.unix_sockets = true;
        else if (a.rfind("--observe=", 0) == 0) observe_to = a.substr(10);
        else if (a.rfind("--stage=", 0) == 0)   policy.stage = a.substr(8);
        else if (a.rfind("--overlay=", 0) == 0) policy.overlay.push_back(a.substr(10));
        else { std::fprintf(stderr, "funes _exec: unknown option %s\n", a.c_str()); return 126; }
    }
    if (i >= argc) { std::fprintf(stderr, "funes _exec: no program\n"); return 126; }
    if (!cgroup.empty()) {
        // Joining fails closed: the parent made this cgroup to hold limits,
        // and a child running outside it would run without them.
        const std::string procs = cgroup + "/cgroup.procs";
        FILE* f = std::fopen(procs.c_str(), "we");
        const bool ok = f && std::fputs("0", f) >= 0;
        if (!f || std::fclose(f) != 0 || !ok) {
            std::fprintf(stderr, "funes _exec: cannot join %s: %s\n", cgroup.c_str(),
                         std::strerror(errno));
            return 126;
        }
    }
    // Staging (staging.h): the overlays go up after the cgroup is joined (that
    // write needs the real filesystem) and before the sandbox, whose rules
    // must name the overlay rather than the directory beneath it. Fails
    // closed: a program meant to change a copy does not get the original.
    if (!policy.stage.empty()) {
        if (!sandboxed) { std::fprintf(stderr, "funes _exec: staging needs the sandbox\n"); return 126; }
        const std::string err = funes::staging::enter(policy.stage, policy.overlay);
        if (!err.empty()) {
            std::fprintf(stderr, "funes _exec: stage: %s\n", err.c_str());
            return 126;
        }
    }
    // Opened before the sandbox: the record lives where the program may not go.
    int observe_fd = -1;
    if (!observe_to.empty()) {
        observe_fd = open(observe_to.c_str(), O_WRONLY | O_APPEND | O_CLOEXEC);
        if (observe_fd < 0) {
            std::fprintf(stderr, "funes _exec: observe: %s: %s\n", observe_to.c_str(),
                         std::strerror(errno));
            return 126;
        }
    }
    // The supervisor reads the child's arguments out of /proc/<pid>/mem, under
    // the same sandbox. Every real policy has /proc (sandbox::base()); one
    // that does not would leave the record silently empty.
    if (sandboxed && observe_fd >= 0) policy.read.push_back("/proc");
    // After the cgroup is joined (that write is outside any sandbox), before
    // exec. Fails closed for the same reason as the join.
    if (sandboxed) {
        const std::string err = funes::sandbox::apply(policy);
        if (!err.empty()) {
            std::fprintf(stderr, "funes _exec: sandbox: %s\n", err.c_str());
            return 126;
        }
    }
    if (observe_fd >= 0) {
        // The supervisor shares the program's sandbox and cgroup — it is only
        // a reader of its arguments — and passes its exit status through.
        std::string err;
        const int rc = funes::observe::supervise(argv + i, observe_fd, err);
        if (rc < 0) {
            std::fprintf(stderr, "funes _exec: observe: %s\n", err.c_str());
            return 126;
        }
        if (rc > 128 && rc < 128 + 65) {
            std::signal(rc - 128, SIG_DFL);
            std::raise(rc - 128);
        }
        return rc;
    }
    execvp(argv[i], argv + i);
    std::fprintf(stderr, "funes _exec: %s: %s\n", argv[i], std::strerror(errno));
    return 127;
}

namespace {
// A sandboxed run without the unix grant is not told where the user's bus is.
bool keeps_session_bus(const std::optional<funes::sandbox::Policy>& policy) {
    return !(policy && !policy->unix_sockets && funes::sandbox::enabled());
}
} // namespace

Result run_argv(const std::vector<std::string>& argv, const fs::path& cwd,
                int timeout_seconds, size_t max_output_bytes,
                const std::vector<std::pair<std::string, std::string>>& extra_env,
                bool separate_stderr, const std::optional<funes::cgroup::Limits>& limits,
                const std::optional<funes::sandbox::Policy>& policy) {
    if (argv.empty()) return {-1, "run_argv: empty argv", {}, false, {}};
    return run_forked(argv, child_environment(extra_env, keeps_session_bus(policy)), cwd, timeout_seconds,
                      max_output_bytes, separate_stderr, limits, policy);
}

Result run_shell_command(const std::string& command, const fs::path& cwd,
                         int timeout_seconds, size_t max_output_bytes,
                         const std::optional<funes::cgroup::Limits>& limits,
                         const std::optional<funes::sandbox::Policy>& policy) {
    // Same filtered block as run_argv. A shell is unconfined by nature, but
    // "unconfined" is about what it can reach on the machine — not a reason
    // to also hand it the server's own service token, which `env` would then
    // print straight into the model's context.
    return run_forked({"/bin/sh", "-c", command}, child_environment({}, keeps_session_bus(policy)), cwd, timeout_seconds,
                      max_output_bytes, false, limits, policy);
}

} // namespace funes::proc
