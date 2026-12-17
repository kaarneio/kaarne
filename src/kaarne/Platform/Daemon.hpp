// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// Platform::Daemon -- the OS mechanisms a long-lived Kaarne process (the http daemon, the model host) needs to be ONE
// instance, to start detached from whatever launched it, and to be found again by identity.
// Policy -- which file a target locks, what the
// identity text says, who may stop whom, what is printed -- stays in DaemonControl (portable code).
//
//   InstanceLock    POSIX: flock(LOCK_EX | LOCK_NB) on a file in instance_lock_dir(). The holder writes its identity
//                   text into the file (a pidfile that is only believed while the lock is held: the kernel drops a
//                   flock with its last descriptor, so a crashed holder never leaves a "held" lock behind). The
//                   descriptor is O_CLOEXEC: a child the daemon spawns never inherits ownership. release() empties
//                   and unlinks the file; acquire() re-checks after locking that the path still names the locked
//                   inode, so an unlink racing an acquire can never give two owners.
//                   Windows: not used -- DaemonControl keeps its named mutex `Local\Kaarne-daemon-<port>` there
//                   (honest no-op: acquire() answers error, probe answers "not held").
//   spawn_daemon    POSIX: fork -> setsid -> fork; the intermediate reports the grandchild's pid and exits at once, so
//                   the daemon is reparented (init or a subreaper), has no controlling terminal (no SIGHUP when the
//                   launching terminal closes) and is never the launcher's zombie. stdin = /dev/null, stdout and
//                   stderr appended to `log_path` (O_APPEND, created 0600), every other descriptor closed, the
//                   signal mask and the dispositions the launcher changed (SIGPIPE ignored, SIGTERM/SIGINT/SIGHUP
//                   handled) reset, the environment inherited minus the W2 containment tags (KAARNE_CONTAINMENT_*:
//                   the Windows arm's CREATE_BREAKAWAY_FROM_JOB counterpart -- a daemon an agent session starts must
//                   not be swept with that session's job). The cwd is inherited unless `command.cwd` is set. An exec
//                   failure (missing binary, not executable) is reported back over a CLOEXEC pipe, not guessed.
//                   Not placed outside the launcher's cgroup (that needs systemd; the --user unit is the service
//                   path).
//                   Windows: not used -- DaemonControl's launch_detached_child (CreateProcessW) is the Windows arm.
//
// Stopping by identity is Platform::signal_process (ProcessTable.hpp: pidfd + start-token re-check); nothing here
// signals anything. No OS type crosses this header.

#include "kaarne/Platform/Process.hpp"

#include <expected>
#include <filesystem>
#include <string>
#include <string_view>

namespace kaarne::Platform
{
    // Where instance locks live. POSIX: $XDG_RUNTIME_DIR/kaarne when XDG_RUNTIME_DIR is an absolute directory, else
    // <temp>/kaarne-run-<uid>; created 0700, refused when it is a symlink, not owned by this user, or not a directory
    // (a group/world-accessible one this user owns is tightened to 0700). Per user, like the Windows `Local\` names.
    // Windows: an error (named kernel objects instead).
    [[nodiscard]] std::expected<std::filesystem::path, std::string> instance_lock_dir();

    class InstanceLock
    {
    public:
        enum class State
        {
            acquired,
            held_elsewhere,
            error,
        };

        InstanceLock() = default;
        ~InstanceLock();
        InstanceLock(const InstanceLock&) = delete;
        InstanceLock& operator=(const InstanceLock&) = delete;

        // Takes the lock on `path` (creating the file 0600) and writes `identity` into it. Another holder -- another
        // process, or another InstanceLock in this one -- answers held_elsewhere (after a short bounded retry, so a
        // probe's momentary shared lock is never mistaken for an owner). `error` is set only for State::error.
        [[nodiscard]] State acquire(const std::filesystem::path& path, std::string_view identity, std::string& error);
        // Empties and unlinks the file, then drops the lock. Idempotent.
        void release();
        [[nodiscard]] bool owned() const { return fd_ >= 0; }

    private:
        int fd_ = -1;
        std::filesystem::path path_;
    };

    struct InstanceLockProbe
    {
        bool held = false;
        std::string identity; // the holder's identity text (may be empty in the instant after it locked)
    };
    // Read-only: never creates the file, never keeps a lock (a shared lock taken for an instant is how "nobody holds
    // it" is told apart from "someone does"). A missing or unreadable file is "not held".
    [[nodiscard]] InstanceLockProbe probe_instance_lock(const std::filesystem::path& path);

    struct DaemonSpawn
    {
        long long pid = 0;
        unsigned long long start_token = 0; // 0 when it could not be read (the child already exited)
    };
    // Starts `command` (program must be an absolute path) detached, as described above. `header` is appended to the
    // log first (by this process, before the child exists). The error text names the failing step.
    [[nodiscard]] std::expected<DaemonSpawn, std::string> spawn_daemon(
        const CommandSpec& command, const std::filesystem::path& log_path, std::string_view header);
} // namespace kaarne::Platform
