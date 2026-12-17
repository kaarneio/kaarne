// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// The endpoint a per-session agent host serves, computed
// by one pure function shared by the daemon-side client (which hands it to the host in the launch spec) so the
// two can never disagree and the length rule is unit-testable on Windows (no AF_UNIX needed).
//
//   Windows pipe:  \.\pipe\kaarne-agent-host-<sid>-<nonce>       (no length rule that matters)
//   POSIX socket:  <spool_dir>/<sid>-<nonce>.sock                 when it fits sun_path, else
//                  <short_dir>/<32 hex of a hash of sid+nonce>.sock  (deterministic, fixed length), else an error.
//
// The host is told the result through LaunchSpec::pipe, the existing channel; the wire protocol is untouched.

#include <cstddef>
#include <expected>
#include <filesystem>
#include <string>
#include <string_view>

namespace kaarne::AgentHost
{
    // sun_path is 104 bytes on macOS/BSD (108 on Linux): use the smaller, minus the terminating NUL.
    inline constexpr std::size_t kMaxSocketPathBytes = 103;

    enum class EndpointKind
    {
        windows_pipe,
        posix_socket,
    };

    // The kind the running platform uses (decided from Platform::local_pipe_endpoint's own contract).
    [[nodiscard]] EndpointKind native_endpoint_kind();

    // `short_dir` is only consulted on the posix_socket kind when the spool path is too long. It is the CALLER's
    // job to create the endpoint's parent directory (0700) before the host binds.
    [[nodiscard]] std::expected<std::string, std::string> compute_host_endpoint(EndpointKind kind,
        const std::filesystem::path& spool_dir, const std::filesystem::path& short_dir, std::string_view session_id,
        std::string_view nonce);

    // Convenience: native kind.
    [[nodiscard]] std::expected<std::string, std::string> compute_host_endpoint(
        const std::filesystem::path& spool_dir, const std::filesystem::path& short_dir, std::string_view session_id,
        std::string_view nonce);
} // namespace kaarne::AgentHost
