// SPDX-License-Identifier: AGPL-3.0-or-later
// Platform::Signals -- POSIX backend: self-pipe + watcher thread (see Signals.hpp for the design).

#include "kaarne/Platform/Signals.hpp"

#include <atomic>
#include <cerrno>
#include <csignal>
#include <mutex>
#include <thread>

#include <fcntl.h>
#include <unistd.h>

namespace kaarne::Platform
{
    namespace
    {
        std::mutex g_mutex;                          // serialises install/uninstall (never taken by the handler)
        int g_pipe[2] = {-1, -1};                    // read end, write end
        std::atomic<int> g_write_fd{-1};             // what the handler writes to; lock-free atomic<int> is async-signal-safe
        std::atomic<TerminationCallback> g_callback{nullptr};
        // Heap-held and deliberately never destroyed while installed: production never uninstalls, and a
        // joinable std::thread with static storage would std::terminate() in its destructor at exit (every
        // normal return from main would abort with SIGABRT). At exit the watcher is still blocked in read(2)
        // and simply ends with the process.
        std::thread* g_watcher = nullptr;

        extern "C" void on_signal(int signo)
        {
            const int fd = g_write_fd.load(std::memory_order_relaxed);
            if (fd < 0)
            {
                return;
            }
            const int saved_errno = errno;
            const unsigned char byte = static_cast<unsigned char>(signo);
            // Non-blocking pipe: if it is full a stop is already pending, so dropping this byte loses nothing.
            const ssize_t ignored = ::write(fd, &byte, 1);
            (void)ignored;
            errno = saved_errno;
        }

        const char* reason_for(int signo)
        {
            switch (signo)
            {
            case SIGTERM:
                return "sigterm";
            case SIGINT:
                return "sigint";
            case SIGHUP:
                return "sighup";
            default:
                return "signal";
            }
        }

        void watch(int read_fd)
        {
            for (;;)
            {
                unsigned char byte = 0;
                const ssize_t n = ::read(read_fd, &byte, 1);
                if (n < 0)
                {
                    if (errno == EINTR)
                    {
                        continue;
                    }
                    return;
                }
                if (n == 0 || byte == 0)
                {
                    return; // write end closed, or the uninstall sentinel
                }
                if (const TerminationCallback cb = g_callback.load())
                {
                    cb(reason_for(byte));
                }
            }
        }

        void set_disposition(int signo, void (*handler)(int))
        {
            struct sigaction sa;
            sa.sa_handler = handler;
            sigemptyset(&sa.sa_mask);
            sa.sa_flags = SA_RESTART;
            ::sigaction(signo, &sa, nullptr);
        }

        constexpr int kSignals[] = {SIGTERM, SIGINT, SIGHUP};
    } // namespace

    void install_termination_handlers(TerminationCallback on_terminate)
    {
        std::lock_guard lock(g_mutex);
        g_callback.store(on_terminate);
        if (g_watcher != nullptr)
        {
            return; // already installed; callback replaced above
        }
        if (::pipe(g_pipe) != 0)
        {
            return;
        }
        for (const int fd : g_pipe)
        {
            ::fcntl(fd, F_SETFD, FD_CLOEXEC);
        }
        ::fcntl(g_pipe[1], F_SETFL, ::fcntl(g_pipe[1], F_GETFL) | O_NONBLOCK);
        g_write_fd.store(g_pipe[1]);
        g_watcher = new std::thread(watch, g_pipe[0]);
        for (const int signo : kSignals)
        {
            set_disposition(signo, on_signal);
        }
    }

    void uninstall_termination_handlers()
    {
        std::lock_guard lock(g_mutex);
        if (g_watcher == nullptr)
        {
            return;
        }
        for (const int signo : kSignals)
        {
            set_disposition(signo, SIG_DFL);
        }
        g_write_fd.store(-1);
        const unsigned char sentinel = 0;
        const ssize_t ignored = ::write(g_pipe[1], &sentinel, 1);
        (void)ignored;
        g_watcher->join();
        delete g_watcher;
        g_watcher = nullptr;
        ::close(g_pipe[0]);
        ::close(g_pipe[1]);
        g_pipe[0] = g_pipe[1] = -1;
        g_callback.store(nullptr);
    }

    void suppress_crash_dialogs() {}

    void ignore_sigpipe()
    {
        set_disposition(SIGPIPE, SIG_IGN);
    }

    bool sigpipe_is_ignored()
    {
        struct sigaction sa;
        if (::sigaction(SIGPIPE, nullptr, &sa) != 0)
        {
            return false;
        }
        return sa.sa_handler == SIG_IGN;
    }
} // namespace kaarne::Platform
