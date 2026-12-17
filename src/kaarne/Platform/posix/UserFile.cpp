// SPDX-License-Identifier: AGPL-3.0-or-later
// Platform::UserFile, POSIX backend -- see UserFile.hpp.
// The tunnel install is Windows only (Q-F2-1); Linux renders wg-quick / systemd lines and installs nothing.
#include "kaarne/Platform/UserFile.hpp"

namespace kaarne::Platform
{
    std::expected<void, std::string> write_user_only_file(const std::filesystem::path&, std::string_view)
    {
        return std::unexpected(std::string("the user-only temporary file is Windows only"));
    }

    OpenApplicationResult open_application(const std::filesystem::path&)
    {
        return {false, "opening the WireGuard app is Windows only"};
    }
} // namespace kaarne::Platform
