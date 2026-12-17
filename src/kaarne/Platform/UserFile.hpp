// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// Platform::UserFile -- two mechanisms the remote-access tunnel install needs
// (ruling Q-F2-1 = A):
//
//   write_user_only_file()  Create a NEW file holding `content` that only the CURRENT USER can read or write.
//                           Windows: CreateFile with a protected DACL holding one allow entry for the user's SID, applied at
//                           creation so the file never exists with the inherited ACL (Administrators and SYSTEM are not
//                           listed; an elevated token of the same user keeps the user SID). POSIX: not supported.
//   open_application()      Start `program` through the shell's plain "open" verb with NO arguments and NEVER elevated
//                           (no "runas"). Windows: ShellExecute. POSIX: not supported.
//
// Neither call elevates, and neither echoes `content` in an error. No OS type crosses this header (Platform/README.md).

#include <expected>
#include <filesystem>
#include <string>
#include <string_view>

namespace kaarne::Platform
{
    // `path` must not exist (CREATE_NEW). The error names the failing step and its OS error code, never the content.
    [[nodiscard]] std::expected<void, std::string> write_user_only_file(const std::filesystem::path& path, std::string_view content);

    struct OpenApplicationResult
    {
        bool started = false;
        std::string error;
    };
    [[nodiscard]] OpenApplicationResult open_application(const std::filesystem::path& program);
} // namespace kaarne::Platform
