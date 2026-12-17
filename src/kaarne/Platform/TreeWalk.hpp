// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// Platform::TreeWalk -- the disk-usage walk the folder census needs:
//
//   walk_tree_usage()       Every regular file under `dir`, recursively: logical sizes summed, files counted, the newest
//                           last-write time. A reparse point (a junction or a symlink) is NEVER entered. Windows:
//                           FindFirstFileEx (basic info, large fetch) -- size and time come from the listing, no file is
//                           opened, and `\\?\` paths reach trees deeper than MAX_PATH. POSIX: std::filesystem, symlinks
//                           not followed.
//   stat_node_no_follow()   One path's own attributes, a link not followed.
//
// Read-only: lists and stats, never opens a file for reading or writing, never deletes. No OS type crosses this
// header (Platform/README.md).

#include <cstdint>
#include <filesystem>
#include <functional>

namespace kaarne::Platform
{
    struct TreeUsage
    {
        std::uint64_t bytes = 0;
        std::uint64_t files = 0;
        std::uint64_t errors = 0;  // directories or entries that could not be read (permission, vanished mid-walk)
        std::int64_t newest = 0;   // newest file's last-write time, Unix seconds; 0 = no file
        bool stopped = false;      // should_stop() answered true: the walk ended early, the totals are partial
    };

    // `should_stop` (optional) is polled once per directory.
    [[nodiscard]] TreeUsage walk_tree_usage(const std::filesystem::path& dir, const std::function<bool()>& should_stop = {});

    struct NodeInfo
    {
        bool exists = false;
        bool directory = false;
        bool link = false;          // a reparse point / symlink
        std::uint64_t size = 0;     // files only
        std::int64_t mtime = 0;     // Unix seconds, 0 = unknown
    };

    [[nodiscard]] NodeInfo stat_node_no_follow(const std::filesystem::path& path);
} // namespace kaarne::Platform
