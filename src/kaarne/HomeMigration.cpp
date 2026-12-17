// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/HomeMigration.hpp"

#include "kaarne/Brand.hpp"
#include "kaarne/Env.hpp"
#include "kaarne/Platform/Paths.hpp"
#include "kaarne/Utf8Path.hpp"

// HomeMigration.hpp carries the design.

namespace kaarne
{
    namespace
    {
        [[nodiscard]] std::filesystem::path named(const std::filesystem::path& dir, std::string_view name)
        {
            return dir / path_from_utf8(std::string(name));
        }
    } // namespace

    std::string_view brand_dir_name_under(const std::filesystem::path&)
    {
        return Brand::kHomeDirName;
    }

    std::filesystem::path brand_dir_under(const std::filesystem::path& root)
    {
        return root / std::filesystem::path(Brand::kHomeDirName);
    }

    std::filesystem::path database_file_in(const std::filesystem::path& dir)
    {
        return named(dir, Brand::kDatabaseFileName);
    }

    std::filesystem::path brand_file_for_read(const std::filesystem::path& root, std::string_view name)
    {
        return named(brand_dir_under(root), name);
    }

    std::filesystem::path project_config_file(const std::filesystem::path& root, std::string_view name)
    {
        return named(brand_dir_under(root), name);
    }

    std::filesystem::path default_home_root()
    {
        const auto home = getenv_string(Platform::user_home_env_var());
        return home && !home->empty() ? path_from_utf8(*home) : std::filesystem::current_path();
    }
} // namespace kaarne
