// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/ProjectRoot.hpp"

#include "kaarne/Env.hpp"
#include "kaarne/HomeMigration.hpp"
#include "kaarne/LogPath.hpp"
#include "kaarne/Utf8Path.hpp"

#include <filesystem>
#include <system_error>

namespace kaarne
{
    bool is_kaarne_source_checkout(const std::filesystem::path& dir)
    {
        std::error_code ec;
        return std::filesystem::is_regular_file(dir / "CMakeLists.txt", ec) && !ec
            && std::filesystem::is_regular_file(dir / "src" / "kaarne" / "main.cpp", ec) && !ec;
    }

    std::filesystem::path default_data_root_holder(const std::filesystem::path& cwd)
    {
        return is_kaarne_source_checkout(cwd) ? cwd : default_home_root();
    }

    std::filesystem::path default_data_root_holder()
    {
        std::error_code ec;
        const std::filesystem::path cwd = std::filesystem::current_path(ec);
        return ec ? default_home_root() : default_data_root_holder(cwd);
    }

    namespace
    {
        [[nodiscard]] bool has_value(const std::optional<std::string>& value)
        {
            return value && !value->empty();
        }

        // CLAUDE_PROJECT_DIR is ambient: it decides only for a source checkout (ProjectRoot.hpp, step 3).
        [[nodiscard]] bool claude_dir_counts(const std::optional<std::string>& claude_project_dir)
        {
            return has_value(claude_project_dir) && is_kaarne_source_checkout(path_from_utf8(*claude_project_dir));
        }

        [[nodiscard]] std::string database_path_under(const std::string& root)
        {
            return utf8_string(database_file_in(brand_dir_under(std::filesystem::path(root))));
        }

        // The relative form stays "./<dir>/<file>" on every platform: it is logged and compared.
        [[nodiscard]] std::string database_path_under_cwd()
        {
            const std::filesystem::path cwd(".");
            return "./" + std::string(brand_dir_name_under(cwd)) + "/" + utf8_string(database_file_in(brand_dir_under(cwd)).filename());
        }

        [[nodiscard]] std::string default_database_path()
        {
            return is_kaarne_source_checkout(std::filesystem::path(".")) ? database_path_under_cwd() : database_path_under(utf8_string(default_home_root()));
        }
    } // namespace

    std::string resolve_database_path(
        std::optional<std::string> kaarne_repo_root,
        std::optional<std::string> kaarne_project_root,
        std::optional<std::string> claude_project_dir,
        std::string_view default_relative_path)
    {
        // path::string() converts through the
        // native/ANSI codepage on Windows, not UTF-8 — the returned
        // std::string flows straight into sqlite3_open_v2 (which always
        // treats its filename argument as UTF-8, on every platform), so a
        // non-ASCII root would otherwise open the wrong (mojibake) path.
        // utf8_string() closes that gap the same way
        // Discovery/GitDiscovery.cpp's own path handling already does.
        if (has_value(kaarne_repo_root))
        {
            return database_path_under(*kaarne_repo_root);
        }
        if (has_value(kaarne_project_root))
        {
            return database_path_under(*kaarne_project_root);
        }
        if (claude_dir_counts(claude_project_dir))
        {
            return database_path_under(*claude_project_dir);
        }
        return default_relative_path == kDefaultDatabasePath ? default_database_path() : std::string(default_relative_path);
    }

    // See this function's own doc comment (ProjectRoot.hpp) — the same
    // KAARNE_REPO_ROOT > KAARNE_PROJECT_ROOT > CLAUDE_PROJECT_DIR precedence
    // as resolve_database_path above, minus the final default-relative-
    // path fallback (there is no honest "default repo root," only "no
    // override resolvable").
    std::optional<std::string> own_repo_root_env(
        std::optional<std::string> kaarne_repo_root,
        std::optional<std::string> kaarne_project_root,
        std::optional<std::string> claude_project_dir)
    {
        if (kaarne_repo_root && !kaarne_repo_root->empty())
        {
            return kaarne_repo_root;
        }
        if (kaarne_project_root && !kaarne_project_root->empty())
        {
            return kaarne_project_root;
        }
        if (claude_project_dir && !claude_project_dir->empty())
        {
            return claude_project_dir;
        }
        return std::nullopt;
    }

    DatabasePathResolution resolve_database_path_with_source(
        std::optional<std::string> private_home,
        std::optional<std::string> kaarne_repo_root,
        std::optional<std::string> kaarne_project_root,
        std::optional<std::string> claude_project_dir,
        std::string_view default_relative_path)
    {
        // An explicit, non-empty KAARNE_REPO_ROOT
        // ("bound into this repo" -- what every test fixture isolates a case
        // with) still wins; a private home beats the AMBIENT KAARNE_PROJECT_ROOT
        // and CLAUDE_PROJECT_DIR an agent-session env inherits. Residual: an inherited KAARNE_REPO_ROOT still decides --
        // a scratch daemon must clear it.
        if (private_home && !private_home->empty() && !(kaarne_repo_root && !kaarne_repo_root->empty()))
        {
            return {database_path_under(*private_home), "KAARNE_HOME"};
        }
        // Same presence checks, same order, as resolve_database_path: the label
        // names exactly the variable that function picked.
        const char* source = has_value(kaarne_repo_root) ? "repo-root"
            : has_value(kaarne_project_root)                 ? "project-root"
            : claude_dir_counts(claude_project_dir)         ? "claude-project-dir"
            : default_relative_path == kDefaultDatabasePath && is_kaarne_source_checkout(std::filesystem::path("."))
            ? "dev-checkout"
            : "default";
        return {resolve_database_path(std::move(kaarne_repo_root), std::move(kaarne_project_root), std::move(claude_project_dir),
                    default_relative_path),
            source};
    }

    DatabasePathResolution resolve_database_path_from_env(std::string_view default_relative_path)
    {
        // The SAME private-home rule the log trail uses (LogPath.hpp):
        // a KAARNE_HOME naming the default home is not private.
        return resolve_database_path_with_source(explicit_private_kaarne_home(),
            brand_env("REPO_ROOT"), brand_env("PROJECT_ROOT"), getenv_string("CLAUDE_PROJECT_DIR"),
            default_relative_path);
    }

    DataRootResolution resolve_data_root_from_env()
    {
        const DatabasePathResolution database = resolve_database_path_from_env();
        std::error_code ec;
        const std::filesystem::path path = path_from_utf8(database.path);
        std::filesystem::path absolute = std::filesystem::absolute(path, ec);
        if (ec)
        {
            absolute = path;
        }
        const std::filesystem::path dir = absolute.lexically_normal().parent_path();
        return {utf8_string(dir), utf8_string(dir.parent_path()), database.source};
    }

    std::optional<std::string> own_database_root_env()
    {
        const DataRootResolution data_root = resolve_data_root_from_env();
        if (data_root.source == "default")
        {
            return data_root.holder;
        }
        const auto claude_project_dir = getenv_string("CLAUDE_PROJECT_DIR");
        return own_repo_root_env(brand_env("REPO_ROOT"), brand_env("PROJECT_ROOT"), claude_dir_counts(claude_project_dir) ? claude_project_dir : std::nullopt);
    }

    std::string generated_config_repo_root()
    {
        const DataRootResolution data_root = resolve_data_root_from_env();
        return data_root.source == "default" || data_root.source == "KAARNE_HOME" ? data_root.holder : std::string();
    }

    std::string project_own_store_reason(const std::filesystem::path& project_root, bool count_checkout)
    {
        std::error_code ec;
        const std::filesystem::path database = database_file_in(brand_dir_under(project_root));
        if (std::filesystem::is_regular_file(database, ec) && !ec)
        {
            return "holds its own database " + utf8_string(database);
        }
        if (count_checkout && is_kaarne_source_checkout(project_root))
        {
            return "is a kaarne source checkout";
        }
        return {};
    }

    bool same_directory(const std::filesystem::path& a, const std::filesystem::path& b)
    {
        std::error_code ec;
        if (std::filesystem::equivalent(a, b, ec) && !ec)
        {
            return true;
        }
        const auto normal = [](const std::filesystem::path& path) {
            std::error_code absolute_ec;
            std::filesystem::path absolute = std::filesystem::absolute(path, absolute_ec);
            absolute = (absolute_ec ? path : absolute).lexically_normal();
            return absolute.has_filename() ? absolute : absolute.parent_path();
        };
        return normal(a) == normal(b);
    }

    std::string database_path_for_root(const std::string& root)
    {
        return database_path_under(root);
    }

    ConfigRepoRoot generated_config_repo_root(const std::filesystem::path& project_root)
    {
        const DataRootResolution data_root = resolve_data_root_from_env();
        ConfigRepoRoot result{.value = data_root.source == "default" || data_root.source == "KAARNE_HOME" ? data_root.holder : std::string(),
            .source = data_root.source,
            .own_store = project_own_store_reason(project_root, /*count_checkout=*/true)};
        if (data_root.source == "default" && !result.own_store.empty())
        {
            result.value.clear(); // --project-root wins: its KAARNE_PROJECT_ROOT opens the project's own store
        }
        return result;
    }

    std::optional<std::string> ignored_cwd_database_warning()
    {
        const DataRootResolution data_root = resolve_data_root_from_env();
        if (data_root.source != "default")
        {
            return std::nullopt;
        }
        std::error_code ec;
        const std::filesystem::path cwd = std::filesystem::current_path(ec);
        if (ec || path_from_utf8(data_root.holder) == cwd.lexically_normal())
        {
            return std::nullopt;
        }
        const std::filesystem::path candidate = database_file_in(brand_dir_under(cwd));
        if (!std::filesystem::is_regular_file(candidate, ec) || ec)
        {
            return std::nullopt;
        }
        return "Kaarne: ignoring the database in the current directory (" + utf8_string(candidate) + "): the data root is " + data_root.dir
            + ". To keep using that database, set KAARNE_PROJECT_ROOT=" + utf8_string(cwd) + " for every Kaarne process.";
    }
} // namespace kaarne
