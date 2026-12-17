// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// Secret-file policy: config.json, daemon.json and the database are created
// owner-only on POSIX (Platform::write_secret_file / create_private_file_if_missing /
// ensure_private_dir) and a LOUD warning -- server.log plus stderr -- is emitted when an existing one is
// looser. Never a refusal: an operator with a deliberately shared file keeps a working daemon.
//
// Policy lives here, portable; the mechanism (stat, mode bits) is Platform::check_private, so on Windows
// this never says anything.

#include <filesystem>
#include <string_view>

namespace kaarne
{
    // Emits the warning for `path` when Platform::check_private reports it. `label` names the file's role
    // ("database", "config.json", "daemon.json"). Once per process per path (a boot-time backfill writes
    // many sidecars; one line each is enough). Returns true when a warning was emitted by THIS call.
    bool warn_if_secret_file_loose(const std::filesystem::path& path, std::string_view label);
} // namespace kaarne
