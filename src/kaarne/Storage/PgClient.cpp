// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Storage/PgDriver.hpp"

#include "kaarne/Platform/PlatformName.hpp"
#include "kaarne/Utf8Path.hpp"

#include <algorithm>
#include <string>
#include <string_view>
#include <vector>

// The libpq-free half of PgDriver.hpp --
// which library files a client root names and the process-singleton decision.
// Compiled in EVERY build (with or without the libpq headers), so its tests run
// everywhere.

namespace kaarne::Storage
{
    std::string client_library_key(const std::filesystem::path& library)
    {
        std::string key = utf8_string(library.lexically_normal());
        std::replace(key.begin(), key.end(), '\\', '/');
        if (std::string_view(Platform::platform_name()) == "windows")
        {
            // NTFS names compare case-insensitively; ASCII folding is enough for a refusal that errs safe.
            std::transform(key.begin(), key.end(), key.begin(), [](char c) { return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c; });
        }
        return key;
    }

    std::string postgres_client_conflict(std::string_view loaded_from, const std::filesystem::path& client_root)
    {
        if (client_root.empty())
        {
            return {}; // the OS default search would resolve the plain name to the module already loaded
        }
        for (const auto& path : postgres_client_candidates(client_root))
        {
            if (client_library_key(path) == loaded_from)
            {
                return {};
            }
        }
        return "libpq is already loaded in this process from " + std::string(loaded_from) + "; a driver for client root \"" +
               utf8_string(client_root) + "\" is refused (one libpq per process, never unloaded -- restart the process to switch roots)";
    }

    std::vector<std::filesystem::path> postgres_client_candidates(const std::filesystem::path& client_root)
    {
        std::vector<std::filesystem::path> candidates;
        if (std::string_view(Platform::platform_name()) == "windows")
        {
            candidates.push_back(client_root.empty() ? std::filesystem::path("libpq.dll") : client_root / "bin" / "libpq.dll");
        }
        else if (client_root.empty())
        {
            candidates.emplace_back("libpq.so.5");
        }
        else
        {
            candidates.push_back(client_root / "lib" / "libpq.so.5");
            candidates.push_back(client_root / "lib" / "libpq.so");
        }
        return candidates;
    }
} // namespace kaarne::Storage
