// SPDX-License-Identifier: AGPL-3.0-or-later
// Platform::ChildProcess -- POSIX backend (Linux). Contract: ChildProcess.hpp.
//
// Spawn sequence (all on the one long-lived spawner thread, see spawner() below):
//   parent: resolve the program (child PATH), build argv/envp, pipes (all O_CLOEXEC, all >= fd 3), an exec-error
//           pipe and a "go" pipe; optionally mkdir a cgroup leaf; fork().
//   child:  only async-signal-safe calls -- setpgid(0,0); block on the go pipe; on 'P' (no cgroup)
//           PR_SET_PDEATHSIG(SIGTERM) and a getppid() re-check; reset signal dispositions and mask; dup2 the
//           pipes onto 0/1/2; close every other fd except the exec-error pipe; chdir; execve (ENOEXEC -> /bin/sh);
//           on any failure write (stage, errno) to the exec-error pipe and _exit(127).
//   parent: setpgid(pid,pid) too (closes the race either way); move the child into the cgroup leaf (write its
//           pid to cgroup.procs) BEFORE releasing it with the go byte; read the exec-error pipe to EOF -- data
//           means the exec failed (the child is reaped and spawn() fails), EOF means exec succeeded.
// Nothing here is ever signalled by name; the only kill this file sends is SIGKILL to its own, still unreaped
// direct child in the destructor (its pid cannot have been reused).
//
// CONTAINMENT TAG: every child's environment carries one entry
// KAARNE_CONTAINMENT_<pid>_<token hex>_<sequence>=1, unique on this machine by construction (this process's
// pid + start token + a sequence). Without a cgroup, contained_processes() also lists every process started at
// or after the child whose /proc/<pid>/environ holds that exact entry -- the double-fork + setsid escapee the
// process group and the ppid walk both lose. Identity: the token from the snapshot equals the token re-read
// after the environ read. Not reached (disclosed in ChildProcess.hpp): a descendant that scrubbed its
// environment before exec, or one whose environ this user may not read (a setuid image).

#include "kaarne/Platform/ChildProcess.hpp"
#include "kaarne/Platform/ProcessTable.hpp"
#include "kaarne/Platform/posix/Pidfd.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <condition_variable>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fcntl.h>
#include <fstream>
#include <functional>
#include <future>
#include <mutex>
#include <poll.h>
#include <sstream>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

extern char** environ;

#ifndef SYS_pidfd_open
#define SYS_pidfd_open 434
#endif
#ifndef SYS_close_range
#define SYS_close_range 436
#endif
#ifndef F_SETPIPE_SZ
#define F_SETPIPE_SZ 1031
#endif

namespace kaarne::Platform
{
    namespace
    {
        // ---------------------------------------------------------------- small fd helpers
        void close_fd(int& fd)
        {
            if (fd >= 0)
            {
                ::close(fd);
                fd = -1;
            }
        }

        // Moves `fd` to a number >= 3 (a daemon may have closed 0/1/2, and pipe() would then hand those out,
        // which would break the child's dup2 sequence). Keeps O_CLOEXEC.
        [[nodiscard]] int ensure_high_fd(int fd)
        {
            if (fd < 0 || fd >= 3)
            {
                return fd;
            }
            const int moved = ::fcntl(fd, F_DUPFD_CLOEXEC, 3);
            ::close(fd);
            return moved;
        }

        [[nodiscard]] bool make_pipe(int fds[2])
        {
            if (::pipe2(fds, O_CLOEXEC) != 0)
            {
                return false;
            }
            fds[0] = ensure_high_fd(fds[0]);
            fds[1] = ensure_high_fd(fds[1]);
            if (fds[0] < 0 || fds[1] < 0)
            {
                close_fd(fds[0]);
                close_fd(fds[1]);
                return false;
            }
            return true;
        }

        void wake(int fd)
        {
            if (fd >= 0)
            {
                const char byte = 'w';
                while (::write(fd, &byte, 1) < 0 && errno == EINTR)
                {
                }
            }
        }

        [[nodiscard]] std::string errno_text(int error)
        {
            return std::strerror(error);
        }

        // ---------------------------------------------------------------- environment snapshot
        std::once_flag g_environment_once;
        std::vector<std::string>* g_environment = nullptr; // never freed: read by children of any thread until exit

        // ---------------------------------------------------------------- containment detection
        std::atomic<bool> g_cgroup_disabled_for_test{false};
        std::mutex g_containment_mutex;
        bool g_containment_detected = false;
        std::string g_cgroup_base; // "/sys/fs/cgroup/<own path>" when a delegated cgroup v2 is usable
        std::atomic<unsigned long long> g_cgroup_sequence{0};

        // ---------------------------------------------------------------- pre-5.3 pidfd seam
        std::atomic<bool> g_pidfd_unavailable_for_test{false};

        // ---------------------------------------------------------------- containment tag
        std::atomic<unsigned long long> g_tag_sequence{0};

        // "KAARNE_CONTAINMENT_<pid>_<token hex>_<n>=1": unique on this machine for this boot (no two live
        // processes share pid + start token), so only this child's own descendants can carry it.
        [[nodiscard]] std::string make_containment_tag()
        {
            char text[96];
            std::snprintf(text, sizeof(text), "KAARNE_CONTAINMENT_%lld_%llx_%llu=1", Platform::current_pid(),
                Platform::current_start_token(), ++g_tag_sequence);
            return text;
        }

        // Whether /proc/<pid>/environ holds `entry` as one whole NUL-separated entry. False when unreadable
        // (another user's process, a setuid image, a zombie, gone).
        [[nodiscard]] bool environ_has_entry(long long pid, const std::string& entry)
        {
            const int fd = ::open(("/proc/" + std::to_string(pid) + "/environ").c_str(), O_RDONLY | O_CLOEXEC);
            if (fd < 0)
            {
                return false;
            }
            constexpr std::size_t kCap = 1 << 20; // far above any real environment; a bound, not a limit
            std::string data;
            char buffer[8192];
            for (;;)
            {
                const ssize_t n = ::read(fd, buffer, sizeof(buffer));
                if (n > 0)
                {
                    data.append(buffer, static_cast<std::size_t>(n));
                    if (data.size() >= kCap)
                    {
                        break;
                    }
                    continue;
                }
                if (n < 0 && errno == EINTR)
                {
                    continue;
                }
                break;
            }
            ::close(fd);
            for (std::size_t at = data.find(entry); at != std::string::npos; at = data.find(entry, at + 1))
            {
                const std::size_t end = at + entry.size();
                if ((at == 0 || data[at - 1] == '\0') && (end == data.size() || data[end] == '\0'))
                {
                    return true;
                }
            }
            return false;
        }

        [[nodiscard]] std::optional<std::string> read_text(const std::string& path)
        {
            std::ifstream in(path, std::ios::binary);
            if (!in)
            {
                return std::nullopt;
            }
            std::ostringstream buffer;
            buffer << in.rdbuf();
            return buffer.str();
        }

        // Own cgroup v2 path from /proc/self/cgroup ("0::/some/path"), or nullopt (v1/hybrid without the
        // unified line).
        [[nodiscard]] std::optional<std::string> own_cgroup_path()
        {
            const auto text = read_text("/proc/self/cgroup");
            if (!text)
            {
                return std::nullopt;
            }
            std::istringstream lines(*text);
            std::string line;
            while (std::getline(lines, line))
            {
                if (line.rfind("0::", 0) == 0)
                {
                    return line.substr(3);
                }
            }
            return std::nullopt;
        }

        // Probe: a sub-cgroup can be created, has cgroup.procs, and our own cgroup.procs is writable (moving a
        // process between two cgroups needs write access to their common ancestor's cgroup.procs).
        [[nodiscard]] std::string probe_cgroup_base()
        {
            const auto own = own_cgroup_path();
            if (!own || ::access("/sys/fs/cgroup/cgroup.controllers", F_OK) != 0)
            {
                return {};
            }
            std::string base = "/sys/fs/cgroup" + (*own == "/" ? std::string() : *own);
            if (::access((base + "/cgroup.procs").c_str(), W_OK) != 0)
            {
                return {};
            }
            const std::string probe = base + "/kaarne-probe-" + std::to_string(::getpid());
            if (::mkdir(probe.c_str(), 0755) != 0)
            {
                return {};
            }
            const bool usable = ::access((probe + "/cgroup.procs").c_str(), W_OK) == 0;
            ::rmdir(probe.c_str());
            return usable ? base : std::string();
        }

        [[nodiscard]] std::string cgroup_base_for_next_child()
        {
            if (g_cgroup_disabled_for_test.load())
            {
                return {};
            }
            std::lock_guard<std::mutex> lock(g_containment_mutex);
            if (!g_containment_detected)
            {
                g_cgroup_base = probe_cgroup_base();
                g_containment_detected = true;
            }
            return g_cgroup_base;
        }

        // ---------------------------------------------------------------- the spawner thread
        // PR_SET_PDEATHSIG is delivered when the THREAD that forked the child exits. Forking on whatever
        // thread called spawn() (an HTTP pool thread, a build job's own std::thread) would kill the child
        // as soon as that thread ends. So every fork runs here, on one thread that lives until the process
        // exits. Its state is heap-allocated and never freed, so static destruction at exit cannot pull it
        // out from under the (detached) thread.
        struct Spawner
        {
            std::mutex mutex;
            std::condition_variable cv;
            std::deque<std::function<void()>> jobs;
        };

        Spawner& spawner()
        {
            static Spawner* instance = [] {
                auto* created = new Spawner();
                std::thread([created] {
                    // An empty signal mask here, so the forked child starts from it as well.
                    sigset_t none;
                    sigemptyset(&none);
                    pthread_sigmask(SIG_SETMASK, &none, nullptr);
                    for (;;)
                    {
                        std::function<void()> job;
                        {
                            std::unique_lock<std::mutex> lock(created->mutex);
                            created->cv.wait(lock, [&] { return !created->jobs.empty(); });
                            job = std::move(created->jobs.front());
                            created->jobs.pop_front();
                        }
                        job();
                    }
                }).detach();
                return created;
            }();
            return *instance;
        }

        template <typename Result>
        Result run_on_spawner(std::function<Result()> work)
        {
            auto task = std::make_shared<std::packaged_task<Result()>>(std::move(work));
            std::future<Result> result = task->get_future();
            Spawner& s = spawner();
            {
                std::lock_guard<std::mutex> lock(s.mutex);
                s.jobs.emplace_back([task] { (*task)(); });
            }
            s.cv.notify_one();
            return result.get();
        }

        // ---------------------------------------------------------------- program resolution
        [[nodiscard]] bool is_executable_file(const std::string& path)
        {
            struct stat st
            {
            };
            return ::stat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode) && ::access(path.c_str(), X_OK) == 0;
        }

        [[nodiscard]] std::string env_value(const std::vector<std::string>& environment, std::string_view name)
        {
            for (const auto& entry : environment)
            {
                if (entry.size() > name.size() && entry.compare(0, name.size(), name) == 0 && entry[name.size()] == '=')
                {
                    return entry.substr(name.size() + 1);
                }
            }
            return {};
        }

        // execvp rules, with one deliberate difference: an EMPTY PATH element (which POSIX reads as "the
        // current directory") is skipped, so a hostile working directory can never shadow a bare name.
        [[nodiscard]] std::expected<std::string, std::string> resolve_program(
            const std::string& program, const std::filesystem::path& cwd, const std::vector<std::string>& environment)
        {
            if (program.empty())
            {
                return std::unexpected(std::string("empty program name"));
            }
            if (program.find('/') != std::string::npos)
            {
                std::string check = program;
                if (program.front() != '/' && !cwd.empty())
                {
                    check = (cwd / program).string();
                }
                if (::access(check.c_str(), F_OK) != 0)
                {
                    return std::unexpected(program + ": " + errno_text(errno));
                }
                return program; // execve reports anything else (permission, format)
            }
            std::string path_value = env_value(environment, "PATH");
            if (path_value.empty())
            {
                path_value = "/usr/local/bin:/usr/bin:/bin";
            }
            std::size_t start = 0;
            while (start <= path_value.size())
            {
                const auto colon = path_value.find(':', start);
                const std::string dir = path_value.substr(start, colon == std::string::npos ? std::string::npos : colon - start);
                if (!dir.empty())
                {
                    const std::string candidate = dir + (dir.back() == '/' ? "" : "/") + program;
                    if (is_executable_file(candidate))
                    {
                        return candidate;
                    }
                }
                if (colon == std::string::npos)
                {
                    break;
                }
                start = colon + 1;
            }
            return std::unexpected(program + ": not found in PATH");
        }

        // ---------------------------------------------------------------- exit status helpers
        [[nodiscard]] std::optional<ChildExit> exit_from_siginfo(const siginfo_t& info, pid_t pid)
        {
            if (info.si_pid != pid)
            {
                return std::nullopt;
            }
            ChildExit exit;
            if (info.si_code == CLD_EXITED)
            {
                exit.code = info.si_status;
            }
            else
            {
                exit.signal = info.si_status;
                exit.code = 128 + info.si_status;
            }
            return exit;
        }

        // The child's exit without reaping it (WNOWAIT), non-blocking.
        [[nodiscard]] std::optional<ChildExit> peek_exit(pid_t pid)
        {
            siginfo_t info{};
            for (;;)
            {
                if (::waitid(P_PID, static_cast<id_t>(pid), &info, WEXITED | WNOHANG | WNOWAIT) == 0)
                {
                    return exit_from_siginfo(info, pid);
                }
                if (errno != EINTR)
                {
                    return std::nullopt;
                }
            }
        }

        constexpr char kStageChdir = 'C';
        constexpr char kStageExec = 'E';
        constexpr char kStageSetup = 'S';

        // Async-signal-safe: report (stage, errno) to the parent and leave.
        [[noreturn]] void child_fail(int error_fd, char stage, int error)
        {
            char message[1 + sizeof(int)];
            message[0] = stage;
            std::memcpy(message + 1, &error, sizeof(int));
            ssize_t ignored = ::write(error_fd, message, sizeof(message));
            (void)ignored;
            ::_exit(127);
        }

        // Async-signal-safe: close every fd >= 3 except `keep`.
        void close_other_fds(int keep, int max_fd)
        {
            if (keep > 3 && ::syscall(SYS_close_range, 3u, static_cast<unsigned>(keep - 1), 0u) != 0)
            {
                for (int fd = 3; fd < keep; ++fd)
                {
                    ::close(fd);
                }
            }
            if (::syscall(SYS_close_range, static_cast<unsigned>(keep + 1), ~0u, 0u) != 0)
            {
                for (int fd = keep + 1; fd < max_fd; ++fd)
                {
                    ::close(fd);
                }
            }
        }
    } // namespace

    // =====================================================================================================
    struct ChildProcess::Impl
    {
        pid_t pid = -1;
        unsigned long long start_token = 0;
        Containment containment = Containment::process_group;
        std::string cgroup_leaf; // empty unless containment == cgroup
        std::string cgroup_parent;
        std::string containment_tag; // the child's KAARNE_CONTAINMENT_...=1 environment entry
        int pidfd = -1;

        // stdin
        int stdin_fd = -1;
        int writer_wake[2] = {-1, -1}; // [0] read end, [1] write end
        std::mutex input_mutex;
        std::condition_variable input_cv;
        bool input_closed = false; // no new frame may start
        bool input_busy = false;   // a frame is being written right now

        // reader
        int stdout_fd = -1;
        int stderr_fd = -1;
        int reader_wake[2] = {-1, -1};
        std::atomic<bool> stop_reader{false};
        std::thread reader;
        mutable std::mutex finished_mutex;
        mutable std::condition_variable finished_cv;
        bool reader_done = false;

        ChildSpawnOptions options;

        mutable std::mutex exit_mutex;
        mutable std::optional<ChildExit> exit;
        bool reaped = false;

        std::optional<ChildExit> observe_exit() const
        {
            std::lock_guard<std::mutex> lock(exit_mutex);
            if (!exit && !reaped)
            {
                exit = peek_exit(pid);
            }
            return exit;
        }

        void reader_loop()
        {
            char buffer[16384];
            bool out_open = stdout_fd >= 0;
            bool err_open = stderr_fd >= 0;
            const auto drain = [&](int& fd, bool& open, bool is_stdout) {
                for (;;)
                {
                    const ssize_t n = ::read(fd, buffer, sizeof(buffer));
                    if (n > 0)
                    {
                        const std::string_view chunk(buffer, static_cast<std::size_t>(n));
                        if (is_stdout)
                        {
                            if (options.on_stdout)
                            {
                                options.on_stdout(chunk);
                            }
                        }
                        else if (options.on_stderr)
                        {
                            options.on_stderr(chunk);
                        }
                        if (static_cast<std::size_t>(n) < sizeof(buffer))
                        {
                            return; // likely drained; poll again
                        }
                        continue;
                    }
                    if (n < 0 && errno == EINTR)
                    {
                        continue;
                    }
                    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
                    {
                        return;
                    }
                    // EOF (or a read error, treated the same as on Windows)
                    open = false;
                    close_fd(fd);
                    if (is_stdout && options.on_stdout_closed)
                    {
                        options.on_stdout_closed();
                    }
                    return;
                }
            };

            while ((out_open || err_open) && !stop_reader.load())
            {
                pollfd fds[3];
                int count = 0;
                int out_index = -1;
                int err_index = -1;
                if (out_open)
                {
                    out_index = count;
                    fds[count++] = pollfd{stdout_fd, POLLIN, 0};
                }
                if (err_open)
                {
                    err_index = count;
                    fds[count++] = pollfd{stderr_fd, POLLIN, 0};
                }
                const int wake_index = count;
                fds[count++] = pollfd{reader_wake[0], POLLIN, 0};
                const int ready = ::poll(fds, static_cast<nfds_t>(count), -1);
                if (ready < 0)
                {
                    if (errno == EINTR)
                    {
                        continue;
                    }
                    break;
                }
                if (fds[wake_index].revents != 0 && stop_reader.load())
                {
                    break;
                }
                // stderr first: a full stderr pipe must never stall a child that also writes stdout.
                if (err_index >= 0 && fds[err_index].revents != 0)
                {
                    drain(stderr_fd, err_open, false);
                }
                if (out_index >= 0 && fds[out_index].revents != 0)
                {
                    drain(stdout_fd, out_open, true);
                }
            }

            if (stop_reader.load())
            {
                std::lock_guard<std::mutex> lock(finished_mutex);
                reader_done = true;
                finished_cv.notify_all();
                return; // teardown: no on_finished
            }

            // Both streams at EOF: wait for the direct child itself to exit (it may outlive its stdout).
            std::optional<ChildExit> status;
            while (!stop_reader.load())
            {
                status = observe_exit();
                if (status)
                {
                    break;
                }
                if (pidfd >= 0)
                {
                    pollfd fds[2] = {pollfd{pidfd, POLLIN, 0}, pollfd{reader_wake[0], POLLIN, 0}};
                    (void)::poll(fds, 2, 1000);
                }
                else
                {
                    pollfd fds[1] = {pollfd{reader_wake[0], POLLIN, 0}};
                    (void)::poll(fds, 1, 10);
                }
            }
            if (status && options.on_finished)
            {
                options.on_finished(*status);
            }
            std::lock_guard<std::mutex> lock(finished_mutex);
            reader_done = true;
            finished_cv.notify_all();
        }
    };

    ChildProcess::ChildProcess() : impl_(std::make_unique<Impl>()) {}

    std::expected<std::unique_ptr<ChildProcess>, std::string> ChildProcess::spawn(ChildSpawnOptions options)
    {
        if (options.argv.empty())
        {
            return std::unexpected(std::string("spawn: empty argv"));
        }
        auto resolved = resolve_program(options.argv[0], options.cwd, options.environment);
        if (!resolved)
        {
            return std::unexpected(resolved.error());
        }
        // A write to a child's closed stdin must come back as EPIPE, never kill this process. main.cpp already
        // ignores SIGPIPE (Platform::ignore_sigpipe); this is for every other host of this library (tests).
        struct sigaction current
        {
        };
        if (::sigaction(SIGPIPE, nullptr, &current) == 0 && current.sa_handler == SIG_DFL)
        {
            ::signal(SIGPIPE, SIG_IGN);
        }

        std::unique_ptr<ChildProcess> child(new ChildProcess());
        Impl& impl = *child->impl_;
        const std::string cgroup_base = cgroup_base_for_next_child();
        impl.containment_tag = make_containment_tag();
        options.environment.push_back(impl.containment_tag);

        auto started = run_on_spawner<std::expected<void, std::string>>([&]() -> std::expected<void, std::string> {
            // Everything the child touches is prepared here, before fork.
            const std::string program_path = *resolved;
            std::vector<char*> argv;
            for (auto& arg : options.argv)
            {
                argv.push_back(arg.data());
            }
            argv.push_back(nullptr);
            std::vector<char*> envp;
            for (auto& entry : options.environment)
            {
                envp.push_back(entry.data());
            }
            envp.push_back(nullptr);
            std::string sh = "/bin/sh";
            std::string program_copy = program_path;
            std::vector<char*> sh_argv{sh.data(), program_copy.data()};
            for (std::size_t i = 1; i < options.argv.size(); ++i)
            {
                sh_argv.push_back(options.argv[i].data());
            }
            sh_argv.push_back(nullptr);
            const std::string cwd = options.cwd.empty() ? std::string() : options.cwd.string();

            int in_pipe[2] = {-1, -1};
            int out_pipe[2] = {-1, -1};
            int err_pipe[2] = {-1, -1};
            int exec_error[2] = {-1, -1};
            int go[2] = {-1, -1};
            const auto close_all = [&] {
                for (int* p : {in_pipe, out_pipe, err_pipe, exec_error, go})
                {
                    close_fd(p[0]);
                    close_fd(p[1]);
                }
            };
            if (!make_pipe(in_pipe) || !make_pipe(out_pipe) || (options.separate_stderr && !make_pipe(err_pipe))
                || !make_pipe(exec_error) || !make_pipe(go) || !make_pipe(impl.reader_wake)
                || !make_pipe(impl.writer_wake))
            {
                const int error = errno;
                close_all();
                return std::unexpected("pipe: " + errno_text(error));
            }

            // A per-child cgroup leaf, when this process may create one.
            std::string leaf;
            int procs_fd = -1;
            if (!cgroup_base.empty())
            {
                // Nothing lists leaves by name; each is reached through this path only.
                leaf = cgroup_base + "/kaarne-" + std::to_string(::getpid()) + "-" + std::to_string(++g_cgroup_sequence);
                if (::mkdir(leaf.c_str(), 0755) == 0)
                {
                    procs_fd = ::open((leaf + "/cgroup.procs").c_str(), O_WRONLY | O_CLOEXEC);
                    if (procs_fd < 0)
                    {
                        ::rmdir(leaf.c_str());
                        leaf.clear();
                    }
                }
                else
                {
                    leaf.clear();
                }
            }

            rlimit limit{};
            const int max_fd = (::getrlimit(RLIMIT_NOFILE, &limit) == 0 && limit.rlim_cur != RLIM_INFINITY)
                ? static_cast<int>(std::min<rlim_t>(limit.rlim_cur, 65536))
                : 65536;
            const pid_t parent = ::getpid();
            const int child_stdin = in_pipe[0];
            const int child_stdout = out_pipe[1];
            const int child_stderr = options.separate_stderr ? err_pipe[1] : out_pipe[1];
            const int error_write = exec_error[1];
            const int go_read = go[0];
            const int go_write = go[1];

            const pid_t pid = ::fork();
            if (pid < 0)
            {
                const int error = errno;
                close_all();
                close_fd(procs_fd);
                if (!leaf.empty())
                {
                    ::rmdir(leaf.c_str());
                }
                return std::unexpected("fork: " + errno_text(error));
            }
            if (pid == 0)
            {
                // ---------------- child: async-signal-safe calls only ----------------
                ::setpgid(0, 0);
                ::close(go_write); // so a parent that dies before releasing us yields EOF, not a hang
                char mode = 0;
                for (;;)
                {
                    const ssize_t n = ::read(go_read, &mode, 1);
                    if (n == 1)
                    {
                        break;
                    }
                    if (n < 0 && errno == EINTR)
                    {
                        continue;
                    }
                    ::_exit(127); // the parent never released us
                }
                if (mode == 'P')
                {
                    if (::prctl(PR_SET_PDEATHSIG, SIGTERM) != 0)
                    {
                        child_fail(error_write, kStageSetup, errno);
                    }
                    if (::getppid() != parent)
                    {
                        ::_exit(127); // the parent died before the death signal was armed
                    }
                }
                sigset_t none;
                sigemptyset(&none);
                ::sigprocmask(SIG_SETMASK, &none, nullptr);
                for (int sig = 1; sig < NSIG; ++sig)
                {
                    if (sig != SIGKILL && sig != SIGSTOP)
                    {
                        struct sigaction defaults
                        {
                        };
                        defaults.sa_handler = SIG_DFL;
                        sigemptyset(&defaults.sa_mask);
                        ::sigaction(sig, &defaults, nullptr);
                    }
                }
                if (::dup2(child_stdin, 0) < 0 || ::dup2(child_stdout, 1) < 0 || ::dup2(child_stderr, 2) < 0)
                {
                    child_fail(error_write, kStageSetup, errno);
                }
                close_other_fds(error_write, max_fd);
                if (!cwd.empty() && ::chdir(cwd.c_str()) != 0)
                {
                    child_fail(error_write, kStageChdir, errno);
                }
                ::execve(program_path.c_str(), argv.data(), envp.data());
                if (errno == ENOEXEC)
                {
                    ::execve(sh.c_str(), sh_argv.data(), envp.data());
                }
                child_fail(error_write, kStageExec, errno);
            }

            // ---------------- parent ----------------
            close_fd(in_pipe[0]);
            close_fd(out_pipe[1]);
            close_fd(err_pipe[1]);
            close_fd(exec_error[1]);
            close_fd(go[0]);
            (void)::setpgid(pid, pid); // EACCES once the child exec'd -- harmless, it did it itself

            char mode = 'P';
            if (procs_fd >= 0)
            {
                const std::string text = std::to_string(pid) + "\n";
                if (::write(procs_fd, text.data(), text.size()) == static_cast<ssize_t>(text.size()))
                {
                    mode = 'C';
                }
                close_fd(procs_fd);
                if (mode != 'C')
                {
                    ::rmdir(leaf.c_str());
                    leaf.clear();
                }
            }
            while (::write(go[1], &mode, 1) < 0 && errno == EINTR)
            {
            }
            close_fd(go[1]);

            // EOF on the exec-error pipe = exec succeeded (O_CLOEXEC closed it); data = it failed.
            char report[1 + sizeof(int)];
            std::size_t got = 0;
            while (got < sizeof(report))
            {
                const ssize_t n = ::read(exec_error[0], report + got, sizeof(report) - got);
                if (n > 0)
                {
                    got += static_cast<std::size_t>(n);
                    continue;
                }
                if (n < 0 && errno == EINTR)
                {
                    continue;
                }
                break;
            }
            close_fd(exec_error[0]);
            if (got > 0)
            {
                int error = 0;
                if (got == sizeof(report))
                {
                    std::memcpy(&error, report + 1, sizeof(int));
                }
                int status = 0;
                while (::waitpid(pid, &status, 0) < 0 && errno == EINTR)
                {
                }
                close_fd(in_pipe[1]);
                close_fd(out_pipe[0]);
                close_fd(err_pipe[0]);
                if (!leaf.empty())
                {
                    ::rmdir(leaf.c_str());
                }
                const std::string what = report[0] == kStageChdir ? "chdir " + cwd
                    : report[0] == kStageExec                     ? program_path
                                                                  : std::string("child setup");
                return std::unexpected(what + ": " + errno_text(error));
            }

            impl.pid = pid;
            impl.cgroup_leaf = leaf;
            impl.cgroup_parent = leaf.empty() ? std::string() : cgroup_base;
            impl.containment = leaf.empty() ? Containment::process_group : Containment::cgroup;
            impl.stdin_fd = in_pipe[1];
            impl.stdout_fd = out_pipe[0];
            impl.stderr_fd = err_pipe[0];
            return {};
        });
        if (!started)
        {
            close_fd(impl.reader_wake[0]);
            close_fd(impl.reader_wake[1]);
            close_fd(impl.writer_wake[0]);
            close_fd(impl.writer_wake[1]);
            impl.pid = -1;
            return std::unexpected(started.error());
        }

        impl.pidfd = detail::pidfd_open_or_unavailable(impl.pid);
        if (impl.pidfd >= 0)
        {
            (void)::fcntl(impl.pidfd, F_SETFD, FD_CLOEXEC);
        }
        // start_token_of_any: the child may already have exited (an unreaped zombie still has its token).
        impl.start_token = Platform::start_token_of_any(impl.pid).value_or(0);
        (void)::fcntl(impl.stdin_fd, F_SETFL, ::fcntl(impl.stdin_fd, F_GETFL) | O_NONBLOCK);
        if (options.stdin_buffer_bytes > 0)
        {
            (void)::fcntl(impl.stdin_fd, F_SETPIPE_SZ, static_cast<int>(options.stdin_buffer_bytes)); // best effort
        }
        (void)::fcntl(impl.stdout_fd, F_SETFL, ::fcntl(impl.stdout_fd, F_GETFL) | O_NONBLOCK);
        if (impl.stderr_fd >= 0)
        {
            (void)::fcntl(impl.stderr_fd, F_SETFL, ::fcntl(impl.stderr_fd, F_GETFL) | O_NONBLOCK);
        }
        impl.options = std::move(options);
        impl.reader = std::thread([&impl] { impl.reader_loop(); });
        return child;
    }

    ChildProcess::~ChildProcess()
    {
        Impl& impl = *impl_;
        if (impl.pid <= 0)
        {
            return;
        }
        impl.stop_reader.store(true);
        wake(impl.reader_wake[1]);
        if (impl.reader.joinable())
        {
            impl.reader.join(); // poll-driven: returns promptly on the wake byte
        }
        (void)close_input();

        // The direct child only, and only while it is still ours (not reaped => its pid cannot be reused).
        if (!impl.observe_exit())
        {
            ::kill(impl.pid, SIGKILL);
        }
        int status = 0;
        const auto reap_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        for (;;)
        {
            const pid_t reaped = ::waitpid(impl.pid, &status, WNOHANG);
            if (reaped == impl.pid || (reaped < 0 && errno != EINTR))
            {
                break;
            }
            if (std::chrono::steady_clock::now() >= reap_deadline)
            {
                break; // a child stuck in uninterruptible sleep stays a zombie rather than blocking teardown
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        {
            std::lock_guard<std::mutex> lock(impl.exit_mutex);
            impl.reaped = true;
        }
        close_fd(impl.pidfd);
        close_fd(impl.stdout_fd);
        close_fd(impl.stderr_fd);
        close_fd(impl.reader_wake[0]);
        close_fd(impl.reader_wake[1]);
        close_fd(impl.writer_wake[0]);
        close_fd(impl.writer_wake[1]);

        if (!impl.cgroup_leaf.empty() && ::rmdir(impl.cgroup_leaf.c_str()) != 0 && errno == EBUSY)
        {
            // Survivors the stop policy refused to kill (a shared build server, say): move them back to
            // the parent cgroup -- a move, never a signal -- so the leaf can go.
            if (const auto members = read_text(impl.cgroup_leaf + "/cgroup.procs"))
            {
                std::istringstream lines(*members);
                std::string line;
                while (std::getline(lines, line))
                {
                    if (!line.empty())
                    {
                        std::ofstream(impl.cgroup_parent + "/cgroup.procs") << line << "\n";
                    }
                }
            }
            ::rmdir(impl.cgroup_leaf.c_str());
        }
    }

    long long ChildProcess::pid() const { return static_cast<long long>(impl_->pid); }
    unsigned long long ChildProcess::start_token() const { return impl_->start_token; }
    Containment ChildProcess::containment() const { return impl_->containment; }

    std::expected<void, std::string> ChildProcess::write_input(
        std::string_view bytes, std::optional<std::chrono::steady_clock::time_point> deadline)
    {
        Impl& impl = *impl_;
        std::unique_lock<std::mutex> lock(impl.input_mutex);
        const auto expire = [&]() -> std::expected<void, std::string> {
            impl.input_closed = true;
            impl.input_cv.notify_all();
            lock.unlock();
            (void)close_input();
            return std::unexpected(std::string("deadline expired; stdin closed, delivery uncertain"));
        };
        if (deadline && std::chrono::steady_clock::now() >= *deadline)
        {
            return expire();
        }
        const auto slot_free = [&] { return impl.input_closed || !impl.input_busy; };
        if (deadline)
        {
            if (!impl.input_cv.wait_until(lock, *deadline, slot_free))
            {
                return expire();
            }
        }
        else
        {
            impl.input_cv.wait(lock, slot_free);
        }
        if (impl.input_closed || impl.stdin_fd < 0)
        {
            return std::unexpected(std::string("stdin was already closed via close_input() (or a failed or expired write)"));
        }
        if (deadline && std::chrono::steady_clock::now() >= *deadline)
        {
            return expire(); // never START a late write
        }
        impl.input_busy = true;
        const int fd = impl.stdin_fd;
        lock.unlock();

        std::expected<void, std::string> result;
        bool poison = false; // a partial or failed frame: nothing may follow it
        std::size_t written = 0;
        while (written < bytes.size())
        {
            const ssize_t n = ::write(fd, bytes.data() + written, bytes.size() - written);
            if (n > 0)
            {
                written += static_cast<std::size_t>(n);
                continue;
            }
            if (n < 0 && errno == EINTR)
            {
                continue;
            }
            if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK)
            {
                result = std::unexpected("write failed: " + errno_text(errno));
                poison = true;
                break;
            }
            int timeout_ms = -1;
            if (deadline)
            {
                const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(*deadline - std::chrono::steady_clock::now());
                if (left.count() <= 0)
                {
                    result = std::unexpected(std::string("deadline expired; stdin closed, delivery uncertain"));
                    poison = true;
                    break;
                }
                timeout_ms = static_cast<int>(std::min<long long>(left.count() + 1, 60000));
            }
            pollfd fds[2] = {pollfd{fd, POLLOUT, 0}, pollfd{impl.writer_wake[0], POLLIN, 0}};
            const int ready = ::poll(fds, 2, timeout_ms);
            if (ready < 0 && errno != EINTR)
            {
                result = std::unexpected("poll failed: " + errno_text(errno));
                poison = true;
                break;
            }
            if (fds[1].revents != 0)
            {
                result = std::unexpected(std::string("stdin closed during the write; delivery uncertain"));
                poison = true;
                break;
            }
            if (fds[0].revents & (POLLERR | POLLHUP))
            {
                result = std::unexpected(std::string("write failed: the child closed its stdin"));
                poison = true;
                break;
            }
        }

        lock.lock();
        impl.input_busy = false;
        if (poison)
        {
            impl.input_closed = true;
        }
        impl.input_cv.notify_all();
        const bool close_now = impl.input_closed;
        lock.unlock();
        if (close_now)
        {
            (void)close_input();
        }
        return result;
    }

    bool ChildProcess::close_input()
    {
        Impl& impl = *impl_;
        std::unique_lock<std::mutex> lock(impl.input_mutex);
        impl.input_closed = true;
        impl.input_cv.notify_all();
        if (impl.input_busy)
        {
            wake(impl.writer_wake[1]);
            if (!impl.input_cv.wait_for(lock, std::chrono::seconds(2), [&] { return !impl.input_busy; }))
            {
                return false;
            }
        }
        close_fd(impl.stdin_fd);
        return true;
    }

    std::optional<ChildExit> ChildProcess::exit_status() const
    {
        return impl_->observe_exit();
    }

    std::optional<ChildExit> ChildProcess::wait_exit(std::optional<std::chrono::milliseconds> timeout) const
    {
        const Impl& impl = *impl_;
        const auto deadline = timeout ? std::optional(std::chrono::steady_clock::now() + *timeout) : std::nullopt;
        for (;;)
        {
            if (auto status = impl.observe_exit())
            {
                return status;
            }
            int slice_ms = impl.pidfd >= 0 ? 1000 : 5;
            if (deadline)
            {
                const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(*deadline - std::chrono::steady_clock::now());
                if (left.count() <= 0)
                {
                    return std::nullopt;
                }
                slice_ms = static_cast<int>(std::min<long long>(slice_ms, left.count()));
            }
            if (impl.pidfd >= 0)
            {
                pollfd fds[1] = {pollfd{impl.pidfd, POLLIN, 0}};
                (void)::poll(fds, 1, slice_ms);
            }
            else
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(slice_ms));
            }
        }
    }

    bool ChildProcess::wait_reader_finished(std::chrono::milliseconds bound) const
    {
        std::unique_lock<std::mutex> lock(impl_->finished_mutex);
        return impl_->finished_cv.wait_for(lock, bound, [&] { return impl_->reader_done; });
    }

    bool ChildProcess::signal_child(StopSignal signal)
    {
        Impl& impl = *impl_;
        if (impl.pid <= 0 || impl.observe_exit())
        {
            return false;
        }
        const int number = signal == StopSignal::interrupt ? SIGINT : (signal == StopSignal::terminate ? SIGTERM : SIGKILL);
        return ::kill(impl.pid, number) == 0;
    }

    std::vector<ProcessInfo> ChildProcess::contained_processes() const
    {
        const Impl& impl = *impl_;
        std::vector<ProcessInfo> out;
        if (impl.pid <= 0)
        {
            return out;
        }
        if (impl.containment == Containment::cgroup)
        {
            const auto members = read_text(impl.cgroup_leaf + "/cgroup.procs");
            if (!members)
            {
                return out;
            }
            const std::string own_line = "0::" + impl.cgroup_leaf.substr(std::string("/sys/fs/cgroup").size());
            std::istringstream lines(*members);
            std::string line;
            while (std::getline(lines, line))
            {
                const long long pid = std::strtoll(line.c_str(), nullptr, 10);
                if (pid <= 0)
                {
                    continue;
                }
                // Membership and identity in one observation: token, cgroup, token again.
                const auto before = Platform::start_token(pid);
                const auto cgroup = read_text("/proc/" + std::to_string(pid) + "/cgroup");
                const auto after = Platform::query_process(pid, false);
                if (!before || !cgroup || !after || after->start_token != *before
                    || cgroup->find(own_line) == std::string::npos)
                {
                    continue;
                }
                out.push_back(*after);
            }
            return out;
        }
        // Process group: pgid and start token come from the same /proc/<pid>/stat read.
        const long long self = Platform::current_pid();
        for (auto& info : snapshot_processes(false))
        {
            if (info.group_id == static_cast<long long>(impl.pid))
            {
                if (auto detailed = Platform::query_process(info.pid, false); detailed && detailed->start_token == info.start_token)
                {
                    info.image = detailed->image;
                }
                out.push_back(std::move(info));
                continue;
            }
            // Outside the group: a descendant that left it (setsid / setpgid -- the double-fork escapee) still
            // carries the child's containment tag. Only a process started at or after the child can (the
            // lineage rule); the token read after the environ read must still be the snapshot's.
            if (impl.containment_tag.empty() || info.pid == self || info.start_token < impl.start_token
                || !environ_has_entry(info.pid, impl.containment_tag))
            {
                continue;
            }
            if (auto detailed = Platform::query_process(info.pid, false); detailed && detailed->start_token == info.start_token)
            {
                out.push_back(std::move(*detailed));
            }
        }
        return out;
    }

    std::vector<std::string> inherited_environment()
    {
        std::call_once(g_environment_once, [] {
            auto* snapshot = new std::vector<std::string>();
            for (char** entry = environ; entry != nullptr && *entry != nullptr; ++entry)
            {
                snapshot->emplace_back(*entry);
            }
            g_environment = snapshot;
        });
        return *g_environment;
    }

    Containment detect_containment()
    {
        return cgroup_base_for_next_child().empty() ? Containment::process_group : Containment::cgroup;
    }

    void set_cgroup_containment_disabled_for_test(bool disabled)
    {
        g_cgroup_disabled_for_test.store(disabled);
    }

    void set_pidfd_unavailable_for_test(bool unavailable)
    {
        g_pidfd_unavailable_for_test.store(unavailable);
    }

    int detail::pidfd_open_or_unavailable(pid_t pid)
    {
        if (g_pidfd_unavailable_for_test.load())
        {
            errno = ENOSYS;
            return -1;
        }
        return static_cast<int>(::syscall(SYS_pidfd_open, pid, 0));
    }
} // namespace kaarne::Platform
