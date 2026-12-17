// SPDX-License-Identifier: AGPL-3.0-or-later
// Platform::TreeWalk, POSIX backend -- see TreeWalk.hpp.
#include "kaarne/Platform/TreeWalk.hpp"

#include <algorithm>
#include <chrono>
#include <system_error>

namespace kaarne::Platform
{
    namespace
    {
        [[nodiscard]] std::int64_t unix_seconds(std::filesystem::file_time_type time)
        {
            const auto system_time = std::chrono::clock_cast<std::chrono::system_clock>(time);
            return std::max<std::int64_t>(0, std::chrono::duration_cast<std::chrono::seconds>(system_time.time_since_epoch()).count());
        }
    } // namespace

    TreeUsage walk_tree_usage(const std::filesystem::path& dir, const std::function<bool()>& should_stop)
    {
        TreeUsage usage;
        std::error_code ec;
        std::filesystem::recursive_directory_iterator it(dir, std::filesystem::directory_options::skip_permission_denied, ec);
        if (ec)
        {
            ++usage.errors;
            return usage;
        }
        for (const std::filesystem::recursive_directory_iterator end; it != end;)
        {
            std::error_code entry_ec;
            if (it->is_symlink(entry_ec))
            {
                it.disable_recursion_pending(); // never followed
            }
            else if (it->is_directory(entry_ec))
            {
                if (should_stop && should_stop())
                {
                    usage.stopped = true;
                    break;
                }
            }
            else if (it->is_regular_file(entry_ec))
            {
                std::error_code size_ec;
                const auto size = it->file_size(size_ec);
                if (!size_ec)
                {
                    usage.bytes += size;
                    ++usage.files;
                }
                else
                {
                    ++usage.errors;
                }
                std::error_code time_ec;
                const auto mtime = it->last_write_time(time_ec);
                if (!time_ec)
                {
                    usage.newest = std::max(usage.newest, unix_seconds(mtime));
                }
            }
            std::error_code inc_ec;
            it.increment(inc_ec);
            if (inc_ec)
            {
                ++usage.errors;
                break;
            }
        }
        return usage;
    }

    NodeInfo stat_node_no_follow(const std::filesystem::path& path)
    {
        NodeInfo info;
        std::error_code ec;
        const auto status = std::filesystem::symlink_status(path, ec);
        if (ec || !std::filesystem::exists(status))
        {
            return info;
        }
        info.exists = true;
        info.link = std::filesystem::is_symlink(status);
        info.directory = std::filesystem::is_directory(status);
        if (std::filesystem::is_regular_file(status))
        {
            std::error_code size_ec;
            info.size = std::filesystem::file_size(path, size_ec);
        }
        std::error_code time_ec;
        const auto mtime = std::filesystem::last_write_time(path, time_ec);
        if (!time_ec)
        {
            info.mtime = unix_seconds(mtime);
        }
        return info;
    }
} // namespace kaarne::Platform
