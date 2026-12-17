// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/SecretFiles.hpp"

#include "kaarne/LogPath.hpp"
#include "kaarne/Platform/Paths.hpp"
#include "kaarne/Utf8Path.hpp"

#include <iostream>
#include <mutex>
#include <set>
#include <string>

namespace kaarne
{
    bool warn_if_secret_file_loose(const std::filesystem::path& path, std::string_view label)
    {
        const auto warning = Platform::check_private(path);
        if (!warning)
        {
            return false;
        }
        {
            static std::mutex mutex;
            static std::set<std::string> already_warned;
            std::lock_guard<std::mutex> lock(mutex);
            if (!already_warned.insert(utf8_string(path)).second)
            {
                return false;
            }
        }
        const std::string line = "SECURITY WARNING: " + std::string(label) + ": " + *warning;
        append_server_log_line(line);
        std::cerr << line << std::endl;
        return true;
    }
} // namespace kaarne
