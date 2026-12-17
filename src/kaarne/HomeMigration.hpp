// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// HOME + PROJECT DIRECTORIES: where a root's Kaarne directory is. A root is whatever holds the directory: a
// checkout, a private KAARNE_HOME, the user profile. The directory is `<root>/.kaarne` and the database in it
// `kaarne.db`, always. Nothing here creates, moves or deletes, and no other directory or database name is looked at.

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace kaarne
{
    // ".kaarne". The name alone, so a caller with a relative root keeps a relative path. `root` is not looked at.
    [[nodiscard]] std::string_view brand_dir_name_under(const std::filesystem::path& root);

    // root / ".kaarne".
    [[nodiscard]] std::filesystem::path brand_dir_under(const std::filesystem::path& root);

    // <dir>/kaarne.db.
    [[nodiscard]] std::filesystem::path database_file_in(const std::filesystem::path& dir);

    // A state file (daemon.json): <root>/.kaarne/<name>.
    [[nodiscard]] std::filesystem::path brand_file_for_read(const std::filesystem::path& root, std::string_view name);

    // A file a repository may track (build.json, index.json): <root>/.kaarne/<name>.
    [[nodiscard]] std::filesystem::path project_config_file(const std::filesystem::path& root, std::string_view name);

    // What holds the default home: USERPROFILE on Windows, HOME elsewhere, the cwd when that is unset.
    [[nodiscard]] std::filesystem::path default_home_root();
} // namespace kaarne
