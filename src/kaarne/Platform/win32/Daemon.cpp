// SPDX-License-Identifier: AGPL-3.0-or-later
// Platform::Daemon, Windows backend. An honest no-op (Platform/README.md):
// on Windows the daemon's singleton is the named mutex `Local\Kaarne-daemon-<port>`, its stop channel the named event
// `Local\Kaarne-daemon-stop-<port>` and its detached launch CreateProcessW -- all in DaemonControl, unchanged. Nothing
// on Windows calls these; they never fake a result.

#include "kaarne/Platform/Daemon.hpp"

namespace kaarne::Platform
{
    std::expected<std::filesystem::path, std::string> instance_lock_dir()
    {
        return std::unexpected(std::string("no instance lock directory on Windows (DaemonControl uses named kernel objects)"));
    }

    InstanceLock::~InstanceLock()
    {
        release();
    }

    InstanceLock::State InstanceLock::acquire(const std::filesystem::path& path, std::string_view identity, std::string& error)
    {
        (void)path;
        (void)identity;
        error = "not supported on Windows (DaemonControl uses a named mutex)";
        return State::error;
    }

    void InstanceLock::release()
    {
        fd_ = -1;
        path_.clear();
    }

    InstanceLockProbe probe_instance_lock(const std::filesystem::path& path)
    {
        (void)path;
        return {};
    }

    std::expected<DaemonSpawn, std::string> spawn_daemon(const CommandSpec& command, const std::filesystem::path& log_path, std::string_view header)
    {
        (void)command;
        (void)log_path;
        (void)header;
        return std::unexpected(std::string("not supported on Windows (DaemonControl launches the daemon with CreateProcessW)"));
    }
} // namespace kaarne::Platform
