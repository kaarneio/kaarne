// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Orchestrator/RootsConfig.hpp"

#include "kaarne/Env.hpp"
#include "kaarne/HomeMigration.hpp"
#include "kaarne/Platform/Paths.hpp"
#include "kaarne/ProjectRoot.hpp"
#include "kaarne/SecretFiles.hpp"
#include "kaarne/Orchestrator/StorageOpen.hpp" // storage_backend_available -- the driver registry decides
#include "kaarne/Storage/Database.hpp"
#include "kaarne/Storage/Maintenance.hpp" // engine version / FTS5 probes
#include "kaarne/Storage/Schema.hpp"
#include "kaarne/Storage/Statement.hpp"
#include "kaarne/Utf8Path.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <iostream>
#include <limits>
#include <sstream>
#include <utility>
#include <vector>

namespace kaarne::Orchestrator
{
    std::string root_source_label(RootSource source)
    {
        switch (source)
        {
        case RootSource::Env:
            return "env";
        case RootSource::Config:
            return "config";
        case RootSource::Default:
        default:
            return "default";
        }
    }

    std::filesystem::path kaarne_home_dir()
    {
        if (auto override_home = brand_env("HOME"); override_home && !override_home->empty())
        {
            // As it stands; a value naming the old directory is refused at start (HomeMigration.hpp).
            return path_from_utf8(*override_home);
        }
        return brand_dir_under(default_home_root());
    }

    std::filesystem::path roots_config_path()
    {
        return kaarne_home_dir() / "config.json";
    }

    std::string root_env_var_name(RootKind kind)
    {
        switch (kind)
        {
        case RootKind::Build:
            return "KAARNE_BUILD_ROOT";
        case RootKind::Cache:
            return "KAARNE_CACHE_ROOT";
        case RootKind::Worktrees:
        default:
            return "KAARNE_WORKTREES_ROOT";
        }
    }

    std::string root_config_key(RootKind kind)
    {
        switch (kind)
        {
        case RootKind::Build:
            return "build_root";
        case RootKind::Cache:
            return "cache_root";
        case RootKind::Worktrees:
        default:
            return "worktrees_root";
        }
    }

    namespace
    {
        [[nodiscard]] std::filesystem::path user_home_base()
        {
#ifdef _WIN32
            auto home = getenv_string("USERPROFILE");
#else
            auto home = getenv_string("HOME");
#endif
            return (home && !home->empty()) ? std::filesystem::path(*home) : std::filesystem::current_path();
        }

        [[nodiscard]] std::string_view root_leaf(RootKind kind)
        {
            switch (kind)
            {
            case RootKind::Build:
                return "build";
            case RootKind::Cache:
                return "cache";
            case RootKind::Worktrees:
            default:
                return "worktrees";
            }
        }
    } // namespace

    std::filesystem::path root_new_default_value(RootKind kind)
    {
        return user_home_base() / std::filesystem::path(Brand::kHomeDirName) / std::filesystem::path(root_leaf(kind));
    }

    std::filesystem::path root_default_value(RootKind kind)
    {
        // The new name only. A root under an earlier home folder is never found and used; a root is used in
        // place only when it is set explicitly (KAARNE_*_ROOT or --set-root).
        return root_new_default_value(kind);
    }

    namespace
    {
        // Raw JSON object read of config.json -- deliberately kept separate
        // from load_roots_config()'s typed RootsConfig so save_roots_config
        // can merge into whatever OTHER keys a future feature's own config
        // might have added, instead of clobbering the whole file down to
        // just the three root fields this module knows about. Tolerant of
        // a missing file (empty object) or a corrupt/non-object file
        // (empty object, never a thrown exception or a crash) -- a first
        // run and a hand-edited-badly file are both routine.
        [[nodiscard]] nlohmann::json read_config_json_object()
        {
            const std::filesystem::path path = roots_config_path();
            std::ifstream in(path, std::ios::binary);
            if (!in)
            {
                return nlohmann::json::object();
            }
            try
            {
                nlohmann::json parsed;
                in >> parsed;
                if (!parsed.is_object())
                {
                    return nlohmann::json::object();
                }
                return parsed;
            }
            catch (const std::exception&)
            {
                return nlohmann::json::object();
            }
        }

        [[nodiscard]] std::optional<std::string> string_field(const nlohmann::json& object, const std::string& key)
        {
            if (!object.contains(key))
            {
                return std::nullopt;
            }
            const auto& value = object.at(key);
            if (!value.is_string())
            {
                return std::nullopt;
            }
            const std::string text = value.get<std::string>();
            return text.empty() ? std::nullopt : std::make_optional(text);
        }

        // The write half of read_config_json_object above -- factored out
        // so save_roots_config and the two new build-budget
        // setters below share the exact same create-dir/truncate/dump
        // sequence instead of a third hand-copy of it.
        [[nodiscard]] std::expected<void, Error> write_config_json_object(const nlohmann::json& object)
        {
            const std::filesystem::path path = roots_config_path();
            // config.json holds credentials/tokens -- the directory and the file are created
            // owner-only on POSIX (Platform::ensure_private_dir / write_secret_file; Windows keeps the
            // profile ACL, honest no-op), and a pre-existing looser file is warned about, never refused.
            (void)Platform::ensure_private_dir(path.parent_path());

            const auto written = Platform::write_secret_file(path, object.dump(2) + "\n");
            if (!written)
            {
                if (written.error().stage == Platform::FileError::Stage::open)
                {
                    return std::unexpected(Error{.code = 0, .message = "write_config_json_object: could not open " + utf8_string(path) + " for writing"});
                }
                return std::unexpected(Error{.code = 0, .message = "write_config_json_object: write failed"});
            }
            warn_if_secret_file_loose(path, "config.json");
            return {};
        }

        // ASCII lowercase, no locale dependence -- both env var and
        // config.json values for build_reap are compared/normalized this
        // way.
        [[nodiscard]] std::string to_lower_ascii(std::string text)
        {
            for (char& ch : text)
            {
                if (ch >= 'A' && ch <= 'Z')
                {
                    ch = static_cast<char>(ch - 'A' + 'a');
                }
            }
            return text;
        }

        [[nodiscard]] bool is_valid_build_reap_mode(const std::string& lowered)
        {
            return lowered == "auto" || lowered == "manual";
        }
    } // namespace

    RootsConfig load_roots_config()
    {
        const nlohmann::json object = read_config_json_object();
        RootsConfig config;
        config.build_root = string_field(object, root_config_key(RootKind::Build));
        config.cache_root = string_field(object, root_config_key(RootKind::Cache));
        config.worktrees_root = string_field(object, root_config_key(RootKind::Worktrees));
        return config;
    }

    std::expected<void, Error> save_roots_config(const RootsConfig& config)
    {
        nlohmann::json object = read_config_json_object();
        if (config.build_root)
        {
            object[root_config_key(RootKind::Build)] = *config.build_root;
        }
        if (config.cache_root)
        {
            object[root_config_key(RootKind::Cache)] = *config.cache_root;
        }
        if (config.worktrees_root)
        {
            object[root_config_key(RootKind::Worktrees)] = *config.worktrees_root;
        }

        return write_config_json_object(object);
    }

    RootResolution resolve_root_with_source(RootKind kind)
    {
        // Env first, and returns immediately without ever touching
        // config.json when set -- every existing worktree_test.cpp case
        // that scopes KAARNE_BUILD_ROOT/KAARNE_CACHE_ROOT/KAARNE_WORKTREES_ROOT
        // via ScopedBuildRootEnv/ScopedWorktreesRootEnv keeps working
        // completely unchanged, and never risks reading a real
        // ~/.kaarne/config.json off the dev machine it's running on.
        if (auto override_root = getenv_string(root_env_var_name(kind).c_str()); override_root && !override_root->empty())
        {
            return RootResolution{std::filesystem::path(*override_root), RootSource::Env};
        }

        const RootsConfig config = load_roots_config();
        std::optional<std::string> configured;
        switch (kind)
        {
        case RootKind::Build:
            configured = config.build_root;
            break;
        case RootKind::Cache:
            configured = config.cache_root;
            break;
        case RootKind::Worktrees:
            configured = config.worktrees_root;
            break;
        }
        if (configured)
        {
            return RootResolution{std::filesystem::path(*configured), RootSource::Config};
        }

        return RootResolution{root_default_value(kind), RootSource::Default};
    }

    std::expected<std::filesystem::path, Error> set_root(RootKind kind, const std::filesystem::path& new_path)
    {
        if (new_path.empty())
        {
            return std::unexpected(Error{.code = 1, .message = "set_root: path must not be empty"});
        }

        const std::filesystem::path resolved = new_path.is_absolute() ? new_path : std::filesystem::absolute(new_path);

        std::error_code dir_ec;
        std::filesystem::create_directories(resolved, dir_ec);
        if (dir_ec && !std::filesystem::is_directory(resolved))
        {
            return std::unexpected(
                Error{.code = 1, .message = "set_root: could not create directory " + utf8_string(resolved) + ": " + dir_ec.message()});
        }

        RootsConfig update;
        const std::string value = utf8_string(resolved);
        switch (kind)
        {
        case RootKind::Build:
            update.build_root = value;
            break;
        case RootKind::Cache:
            update.cache_root = value;
            break;
        case RootKind::Worktrees:
            update.worktrees_root = value;
            break;
        }

        if (auto saved = save_roots_config(update); !saved)
        {
            return std::unexpected(saved.error());
        }

        return resolved;
    }

    int migrate_env_roots_to_config_once()
    {
        static constexpr RootKind kAllRoots[] = {RootKind::Build, RootKind::Cache, RootKind::Worktrees};

        RootsConfig existing = load_roots_config();
        RootsConfig migrated;
        int migrated_count = 0;

        for (const RootKind kind : kAllRoots)
        {
            const std::optional<std::string>* current = nullptr;
            switch (kind)
            {
            case RootKind::Build:
                current = &existing.build_root;
                break;
            case RootKind::Cache:
                current = &existing.cache_root;
                break;
            case RootKind::Worktrees:
                current = &existing.worktrees_root;
                break;
            }
            if (*current)
            {
                continue; // config already has this root -- never overwrite
            }

            auto env_value = getenv_string(root_env_var_name(kind).c_str());
            if (!env_value || env_value->empty())
            {
                continue; // nothing to migrate for this root
            }

            switch (kind)
            {
            case RootKind::Build:
                migrated.build_root = *env_value;
                break;
            case RootKind::Cache:
                migrated.cache_root = *env_value;
                break;
            case RootKind::Worktrees:
                migrated.worktrees_root = *env_value;
                break;
            }
            ++migrated_count;
        }

        if (migrated_count == 0)
        {
            return 0;
        }

        if (auto saved = save_roots_config(migrated); !saved)
        {
            std::cerr << "[kaarne] migrate_env_roots_to_config_once: " << saved.error().message << std::endl;
            return 0;
        }

        std::cerr << "[kaarne] migrated " << migrated_count << " root(s) from environment into " << utf8_string(roots_config_path())
                  << std::endl;
        return migrated_count;
    }

    std::string default_build_reap_mode()
    {
        return "manual";
    }

    std::string build_budget_env_var_name()
    {
        return "KAARNE_BUILD_BUDGET_BYTES";
    }

    std::string build_reap_env_var_name()
    {
        return "KAARNE_BUILD_REAP";
    }

    std::string build_budget_config_key()
    {
        return "build_budget_bytes";
    }

    std::string build_reap_config_key()
    {
        return "build_reap";
    }

    std::optional<std::uint64_t> parse_byte_size(const std::string& text)
    {
        // Trim ASCII whitespace only -- config/env/CLI values are never
        // expected to carry anything exotic, and a locale-aware trim
        // would be one more thing that could behave differently machine
        // to machine.
        std::size_t begin = 0;
        std::size_t end = text.size();
        while (begin < end && std::isspace(static_cast<unsigned char>(text[begin])))
        {
            ++begin;
        }
        while (end > begin && std::isspace(static_cast<unsigned char>(text[end - 1])))
        {
            --end;
        }
        if (begin >= end)
        {
            return std::nullopt;
        }
        std::string trimmed = text.substr(begin, end - begin);

        // Optional trailing 'B'/'b' ("40GB" as well as "40G") -- stripped
        // before the suffix-letter check below.
        if (trimmed.size() > 1 && (trimmed.back() == 'B' || trimmed.back() == 'b'))
        {
            trimmed.pop_back();
        }
        if (trimmed.empty())
        {
            return std::nullopt;
        }

        std::uint64_t multiplier = 1;
        const char last = trimmed.back();
        if (std::isalpha(static_cast<unsigned char>(last)))
        {
            switch (std::toupper(static_cast<unsigned char>(last)))
            {
            case 'K':
                multiplier = 1024ULL;
                break;
            case 'M':
                multiplier = 1024ULL * 1024;
                break;
            case 'G':
                multiplier = 1024ULL * 1024 * 1024;
                break;
            case 'T':
                multiplier = 1024ULL * 1024 * 1024 * 1024;
                break;
            default:
                return std::nullopt; // an unrecognized unit letter -- fail closed, never guess
            }
            trimmed.pop_back();
        }

        if (trimmed.empty() || !std::all_of(trimmed.begin(), trimmed.end(), [](unsigned char ch) { return std::isdigit(ch) != 0; }))
        {
            return std::nullopt; // no digits at all, or trailing garbage between the digits and the unit
        }

        std::uint64_t magnitude = 0;
        for (const char digit : trimmed)
        {
            const std::uint64_t next_digit = static_cast<std::uint64_t>(digit - '0');
            // Overflow guard -- a value large enough to overflow a
            // uint64_t byte count is never a real budget, only a typo
            // (an extra zero, a pasted timestamp) that must fail closed
            // rather than wrap into a small, silently-wrong number.
            if (magnitude > (std::numeric_limits<std::uint64_t>::max() - next_digit) / 10)
            {
                return std::nullopt;
            }
            magnitude = magnitude * 10 + next_digit;
        }

        if (magnitude > std::numeric_limits<std::uint64_t>::max() / multiplier)
        {
            return std::nullopt; // overflow guard for the multiply itself
        }

        return magnitude * multiplier;
    }

    BuildBudgetResolution resolve_build_budget_bytes()
    {
        if (auto env_value = getenv_string(build_budget_env_var_name().c_str()); env_value && !env_value->empty())
        {
            if (auto parsed = parse_byte_size(*env_value); parsed)
            {
                return BuildBudgetResolution{.bytes = *parsed, .source = RootSource::Env};
            }
            // Present but unparseable -- treated as unset, per this
            // function's own header comment, never a silent 0.
        }

        const nlohmann::json object = read_config_json_object();
        if (object.contains(build_budget_config_key()) && object.at(build_budget_config_key()).is_number_unsigned())
        {
            return BuildBudgetResolution{.bytes = object.at(build_budget_config_key()).get<std::uint64_t>(), .source = RootSource::Config};
        }

        return BuildBudgetResolution{.bytes = kDefaultBuildBudgetBytes, .source = RootSource::Default};
    }

    BuildReapResolution resolve_build_reap_mode()
    {
        if (auto env_value = getenv_string(build_reap_env_var_name().c_str()); env_value && !env_value->empty())
        {
            const std::string lowered = to_lower_ascii(*env_value);
            if (is_valid_build_reap_mode(lowered))
            {
                return BuildReapResolution{.mode = lowered, .source = RootSource::Env};
            }
        }

        const nlohmann::json object = read_config_json_object();
        if (object.contains(build_reap_config_key()) && object.at(build_reap_config_key()).is_string())
        {
            const std::string lowered = to_lower_ascii(object.at(build_reap_config_key()).get<std::string>());
            if (is_valid_build_reap_mode(lowered))
            {
                return BuildReapResolution{.mode = lowered, .source = RootSource::Config};
            }
        }

        return BuildReapResolution{.mode = default_build_reap_mode(), .source = RootSource::Default};
    }

    std::expected<std::uint64_t, Error> set_build_budget_bytes(const std::string& raw_value)
    {
        auto parsed = parse_byte_size(raw_value);
        if (!parsed)
        {
            return std::unexpected(Error{.code = 1, .message = "set_build_budget_bytes: could not parse \"" + raw_value + "\" as a byte size (expected a plain integer or a K/M/G/T-suffixed value, e.g. \"40G\")"});
        }

        nlohmann::json object = read_config_json_object();
        object[build_budget_config_key()] = *parsed;
        if (auto written = write_config_json_object(object); !written)
        {
            return std::unexpected(written.error());
        }
        return *parsed;
    }

    std::expected<std::string, Error> set_build_reap_mode(const std::string& raw_mode)
    {
        const std::string lowered = to_lower_ascii(raw_mode);
        if (!is_valid_build_reap_mode(lowered))
        {
            return std::unexpected(Error{.code = 1, .message = "set_build_reap_mode: \"" + raw_mode + "\" is not \"auto\" or \"manual\""});
        }

        nlohmann::json object = read_config_json_object();
        object[build_reap_config_key()] = lowered;
        if (auto written = write_config_json_object(object); !written)
        {
            return std::unexpected(written.error());
        }
        return lowered;
    }

    std::string max_worktrees_env_var_name()
    {
        return "KAARNE_MAX_WORKTREES_PER_REPO";
    }

    std::string max_worktrees_config_key()
    {
        return "max_worktrees_per_repo";
    }

    std::optional<int> parse_worktree_cap(const std::string& text)
    {
        std::size_t begin = 0;
        std::size_t end = text.size();
        while (begin < end && std::isspace(static_cast<unsigned char>(text[begin])))
        {
            ++begin;
        }
        while (end > begin && std::isspace(static_cast<unsigned char>(text[end - 1])))
        {
            --end;
        }
        if (begin >= end)
        {
            return std::nullopt;
        }
        const std::string trimmed = text.substr(begin, end - begin);
        if (!std::all_of(trimmed.begin(), trimmed.end(), [](unsigned char ch) { return std::isdigit(ch) != 0; }))
        {
            return std::nullopt; // no leading '+'/'-', no suffix letter, no trailing garbage
        }

        std::uint64_t magnitude = 0;
        for (const char digit : trimmed)
        {
            const std::uint64_t next_digit = static_cast<std::uint64_t>(digit - '0');
            if (magnitude > (static_cast<std::uint64_t>(std::numeric_limits<int>::max()) - next_digit) / 10)
            {
                return std::nullopt; // overflow guard -- a typo'd extra digit must fail closed, not wrap
            }
            magnitude = magnitude * 10 + next_digit;
        }
        return static_cast<int>(magnitude);
    }

    MaxWorktreesResolution resolve_max_worktrees_per_repo()
    {
        if (auto env_value = getenv_string(max_worktrees_env_var_name().c_str()); env_value && !env_value->empty())
        {
            if (auto parsed = parse_worktree_cap(*env_value); parsed)
            {
                return MaxWorktreesResolution{.value = *parsed, .source = RootSource::Env};
            }
            // Present but unparseable -- treated as unset, per this
            // function's own header comment, never a silent 0.
        }

        const nlohmann::json object = read_config_json_object();
        if (object.contains(max_worktrees_config_key()) && object.at(max_worktrees_config_key()).is_number_integer())
        {
            const auto raw = object.at(max_worktrees_config_key()).get<std::int64_t>();
            if (raw >= 0 && raw <= static_cast<std::int64_t>(std::numeric_limits<int>::max()))
            {
                return MaxWorktreesResolution{.value = static_cast<int>(raw), .source = RootSource::Config};
            }
            // A negative or absurdly large stored value is treated as
            // unset (same "present but invalid -> fall through" stance
            // as resolve_build_reap_mode) rather than silently clamped.
        }

        return MaxWorktreesResolution{.value = kDefaultMaxWorktreesPerRepo, .source = RootSource::Default};
    }

    std::expected<int, Error> set_max_worktrees_per_repo(const std::string& raw_value)
    {
        auto parsed = parse_worktree_cap(raw_value);
        if (!parsed)
        {
            return std::unexpected(Error{
                .code = 1,
                .message = "set_max_worktrees_per_repo: could not parse \"" + raw_value +
                    "\" as a worktree count (expected a plain non-negative integer, e.g. \"8\"; \"0\" means unlimited)"});
        }

        nlohmann::json object = read_config_json_object();
        object[max_worktrees_config_key()] = *parsed;
        if (auto written = write_config_json_object(object); !written)
        {
            return std::unexpected(written.error());
        }
        return *parsed;
    }

    // ---------------------------------------------------------------
    // cache backend (local | s3).
    // ---------------------------------------------------------------

    std::string cache_backend_label(CacheBackend backend)
    {
        switch (backend)
        {
        case CacheBackend::S3:
            return "s3";
        case CacheBackend::Local:
        default:
            return "local";
        }
    }

    std::optional<CacheBackend> parse_cache_backend(const std::string& text)
    {
        const std::string lowered = to_lower_ascii(text);
        if (lowered == "local")
        {
            return CacheBackend::Local;
        }
        if (lowered == "s3")
        {
            return CacheBackend::S3;
        }
        return std::nullopt;
    }

    std::string cache_backend_env_var_name()
    {
        return "KAARNE_CACHE_BACKEND";
    }

    std::string cache_backend_config_key()
    {
        return "cache_backend";
    }

    std::string cache_s3_endpoint_env_var_name()
    {
        return "KAARNE_CACHE_S3_ENDPOINT";
    }

    std::string cache_s3_endpoint_config_key()
    {
        return "cache_s3_endpoint";
    }

    std::string cache_s3_bucket_env_var_name()
    {
        return "KAARNE_CACHE_S3_BUCKET";
    }

    std::string cache_s3_bucket_config_key()
    {
        return "cache_s3_bucket";
    }

    std::string cache_s3_region_env_var_name()
    {
        return "KAARNE_CACHE_S3_REGION";
    }

    std::string cache_s3_region_config_key()
    {
        return "cache_s3_region";
    }

    std::string cache_s3_prefix_env_var_name()
    {
        return "KAARNE_CACHE_S3_PREFIX";
    }

    std::string cache_s3_prefix_config_key()
    {
        return "cache_s3_key_prefix";
    }

    std::string cache_s3_use_ssl_env_var_name()
    {
        return "KAARNE_CACHE_S3_USE_SSL";
    }

    std::string cache_s3_use_ssl_config_key()
    {
        return "cache_s3_use_ssl";
    }

    std::string default_cache_s3_key_prefix()
    {
        return std::string(Brand::kProductName) + "/";
    }

    namespace
    {
        // Same "present but unparseable/invalid -> treat as unset" stance
        // every other bool-ish setting in this file follows -- never
        // silently guesses true or false for a typo'd value.
        [[nodiscard]] std::optional<bool> parse_bool_flag(const std::string& text)
        {
            const std::string lowered = to_lower_ascii(text);
            if (lowered == "true" || lowered == "1")
            {
                return true;
            }
            if (lowered == "false" || lowered == "0")
            {
                return false;
            }
            return std::nullopt;
        }

        // Env > config.json for one optional string s3_* field -- an
        // empty env value is treated as unset (same convention every
        // other env accessor in this file uses), and an empty string
        // makes no sense as an endpoint/bucket/region/prefix anyway.
        [[nodiscard]] std::optional<std::string> resolve_optional_string_setting(
            const std::string& env_var_name, const std::string& config_key, const nlohmann::json& config_object)
        {
            if (auto env_value = getenv_string(env_var_name.c_str()); env_value && !env_value->empty())
            {
                return *env_value;
            }
            return string_field(config_object, config_key);
        }
    } // namespace

    CacheBackendResolution resolve_cache_backend()
    {
        CacheBackendResolution result;

        if (auto env_value = getenv_string(cache_backend_env_var_name().c_str()); env_value && !env_value->empty())
        {
            if (auto parsed = parse_cache_backend(*env_value); parsed)
            {
                result.config.backend = *parsed;
                result.backend_source = RootSource::Env;
            }
            // Present but unparseable -- falls through to config.json/
            // default below, never a silent Local.
        }

        const nlohmann::json object = read_config_json_object();
        if (result.backend_source == RootSource::Default) // env didn't resolve it above
        {
            if (auto config_value = string_field(object, cache_backend_config_key()); config_value)
            {
                if (auto parsed = parse_cache_backend(*config_value); parsed)
                {
                    result.config.backend = *parsed;
                    result.backend_source = RootSource::Config;
                }
            }
        }

        result.config.s3_endpoint = resolve_optional_string_setting(cache_s3_endpoint_env_var_name(), cache_s3_endpoint_config_key(), object);
        result.config.s3_bucket = resolve_optional_string_setting(cache_s3_bucket_env_var_name(), cache_s3_bucket_config_key(), object);
        result.config.s3_region = resolve_optional_string_setting(cache_s3_region_env_var_name(), cache_s3_region_config_key(), object);

        if (auto prefix = resolve_optional_string_setting(cache_s3_prefix_env_var_name(), cache_s3_prefix_config_key(), object); prefix)
        {
            result.config.s3_key_prefix = *prefix;
        }
        else
        {
            result.config.s3_key_prefix = default_cache_s3_key_prefix();
        }

        if (auto env_ssl = getenv_string(cache_s3_use_ssl_env_var_name().c_str()); env_ssl && !env_ssl->empty())
        {
            if (auto parsed = parse_bool_flag(*env_ssl); parsed)
            {
                result.config.s3_use_ssl = *parsed;
            }
            // else: falls through to config.json below, same "unparseable
            // is unset" stance.
        }
        else if (object.contains(cache_s3_use_ssl_config_key()) && object.at(cache_s3_use_ssl_config_key()).is_boolean())
        {
            result.config.s3_use_ssl = object.at(cache_s3_use_ssl_config_key()).get<bool>();
        }
        // else: stays the struct's own default (true).

        return result;
    }

    std::expected<CacheBackendConfig, Error> set_cache_backend(
        const std::string& raw_backend, std::optional<std::string> endpoint, std::optional<std::string> bucket,
        std::optional<std::string> region, std::optional<std::string> prefix, std::optional<bool> use_ssl)
    {
        auto parsed_backend = parse_cache_backend(raw_backend);
        if (!parsed_backend)
        {
            return std::unexpected(
                Error{.code = 1, .message = "set_cache_backend: \"" + raw_backend + "\" is not \"local\" or \"s3\""});
        }

        nlohmann::json object = read_config_json_object();
        object[cache_backend_config_key()] = cache_backend_label(*parsed_backend);
        if (endpoint && !endpoint->empty())
        {
            object[cache_s3_endpoint_config_key()] = *endpoint;
        }
        if (bucket && !bucket->empty())
        {
            object[cache_s3_bucket_config_key()] = *bucket;
        }
        if (region && !region->empty())
        {
            object[cache_s3_region_config_key()] = *region;
        }
        if (prefix && !prefix->empty())
        {
            object[cache_s3_prefix_config_key()] = *prefix;
        }
        if (use_ssl)
        {
            object[cache_s3_use_ssl_config_key()] = *use_ssl;
        }

        // Fail closed BEFORE writing anything: switching to "s3" with no
        // endpoint/bucket resolvable (neither just passed nor already on
        // disk from an earlier call) would silently degrade every future
        // sccache_environment() call to the local-only fallback path --
        // indistinguishable from a real reachability failure. Read back
        // from the WOULD-BE object (not yet written) so a same-call
        // `--endpoint`/`--bucket` pair is honored without a second read.
        if (*parsed_backend == CacheBackend::S3)
        {
            const auto resolved_endpoint = string_field(object, cache_s3_endpoint_config_key());
            const auto resolved_bucket = string_field(object, cache_s3_bucket_config_key());
            if (!resolved_endpoint || !resolved_bucket)
            {
                return std::unexpected(Error{
                    .code = 1,
                    .message = "set_cache_backend: backend \"s3\" needs both --endpoint and --bucket (pass them now, "
                               "or set them once and re-run --set-cache-backend s3 afterward); nothing written"});
            }
        }

        if (auto written = write_config_json_object(object); !written)
        {
            return std::unexpected(written.error());
        }

        return resolve_cache_backend().config;
    }

    // ---------------------------------------------------------------
    // The background build-census
    // refresher's own two settings.
    // ---------------------------------------------------------------

    std::string census_interval_env_var_name()
    {
        return "KAARNE_CENSUS_INTERVAL_SECONDS";
    }

    std::string census_interval_config_key()
    {
        return "census_interval_seconds";
    }

    std::string census_pause_during_gate_env_var_name()
    {
        return "KAARNE_CENSUS_PAUSE_DURING_GATE";
    }

    std::string census_pause_during_gate_config_key()
    {
        return "census_pause_during_gate";
    }

    CensusIntervalResolution resolve_census_interval_seconds()
    {
        if (auto env_value = getenv_string(census_interval_env_var_name().c_str()); env_value && !env_value->empty())
        {
            // parse_worktree_cap's own "plain non-negative base-10
            // integer" vocabulary is exactly what a second count -- this
            // one, seconds -- needs too; reused rather than a near-
            // identical hand-copy.
            if (auto parsed = parse_worktree_cap(*env_value); parsed)
            {
                return CensusIntervalResolution{.seconds = *parsed, .source = RootSource::Env};
            }
            // Present but unparseable -- treated as unset, never a silent 0.
        }

        const nlohmann::json object = read_config_json_object();
        if (object.contains(census_interval_config_key()) && object.at(census_interval_config_key()).is_number_integer())
        {
            const auto raw = object.at(census_interval_config_key()).get<std::int64_t>();
            if (raw >= 0 && raw <= static_cast<std::int64_t>(std::numeric_limits<int>::max()))
            {
                return CensusIntervalResolution{.seconds = static_cast<int>(raw), .source = RootSource::Config};
            }
            // A negative or absurdly large stored value is treated as
            // unset, same "present but invalid -> fall through" stance as
            // resolve_max_worktrees_per_repo.
        }

        return CensusIntervalResolution{.seconds = kDefaultCensusIntervalSeconds, .source = RootSource::Default};
    }

    std::expected<int, Error> set_census_interval_seconds(const std::string& raw_value)
    {
        auto parsed = parse_worktree_cap(raw_value);
        if (!parsed)
        {
            return std::unexpected(Error{
                .code = 1,
                .message = "set_census_interval_seconds: could not parse \"" + raw_value +
                    "\" as a second count (expected a plain non-negative integer, e.g. \"300\")"});
        }

        nlohmann::json object = read_config_json_object();
        object[census_interval_config_key()] = *parsed;
        if (auto written = write_config_json_object(object); !written)
        {
            return std::unexpected(written.error());
        }
        return *parsed;
    }

    CensusPauseDuringGateResolution resolve_census_pause_during_gate()
    {
        if (auto env_value = getenv_string(census_pause_during_gate_env_var_name().c_str()); env_value && !env_value->empty())
        {
            if (auto parsed = parse_bool_flag(*env_value); parsed)
            {
                return CensusPauseDuringGateResolution{.value = *parsed, .source = RootSource::Env};
            }
            // Present but unparseable -- treated as unset, never a silent guess.
        }

        const nlohmann::json object = read_config_json_object();
        if (object.contains(census_pause_during_gate_config_key()) && object.at(census_pause_during_gate_config_key()).is_boolean())
        {
            return CensusPauseDuringGateResolution{
                .value = object.at(census_pause_during_gate_config_key()).get<bool>(), .source = RootSource::Config};
        }

        return CensusPauseDuringGateResolution{.value = kDefaultCensusPauseDuringGate, .source = RootSource::Default};
    }

    std::expected<bool, Error> set_census_pause_during_gate(bool value)
    {
        nlohmann::json object = read_config_json_object();
        object[census_pause_during_gate_config_key()] = value;
        if (auto written = write_config_json_object(object); !written)
        {
            return std::unexpected(written.error());
        }
        return value;
    }

    // See resolve_hang_exit_after_seconds's
    // own RootsConfig.hpp comment.
    std::string hang_exit_after_seconds_env_var_name()
    {
        return "KAARNE_HANG_EXIT_AFTER_SECONDS";
    }

    std::string hang_exit_after_seconds_config_key()
    {
        return "hang_exit_after_seconds";
    }

    HangExitAfterResolution resolve_hang_exit_after_seconds()
    {
        if (auto env_value = getenv_string(hang_exit_after_seconds_env_var_name().c_str()); env_value && !env_value->empty())
        {
            if (auto parsed = parse_worktree_cap(*env_value); parsed)
            {
                return HangExitAfterResolution{.seconds = *parsed, .source = RootSource::Env};
            }
        }

        const nlohmann::json object = read_config_json_object();
        if (object.contains(hang_exit_after_seconds_config_key()) && object.at(hang_exit_after_seconds_config_key()).is_number_integer())
        {
            const auto raw = object.at(hang_exit_after_seconds_config_key()).get<std::int64_t>();
            if (raw >= 0 && raw <= static_cast<std::int64_t>(std::numeric_limits<int>::max()))
            {
                return HangExitAfterResolution{.seconds = static_cast<int>(raw), .source = RootSource::Config};
            }
        }

        return HangExitAfterResolution{.seconds = kDefaultHangExitAfterSeconds, .source = RootSource::Default};
    }

    // ---------------------------------------------------------------
    // The shared
    // reap validators and the two new schedule settings (RootsConfig.hpp).
    // ---------------------------------------------------------------

    std::optional<double> parse_hours(const std::string& text)
    {
        std::size_t begin = 0;
        std::size_t end = text.size();
        while (begin < end && std::isspace(static_cast<unsigned char>(text[begin])))
        {
            ++begin;
        }
        while (end > begin && std::isspace(static_cast<unsigned char>(text[end - 1])))
        {
            --end;
        }
        if (begin >= end)
        {
            return std::nullopt;
        }
        double value = 0.0;
        const char* first = text.data() + begin;
        const char* last = text.data() + end;
        const auto result = std::from_chars(first, last, value, std::chars_format::fixed);
        if (result.ec != std::errc{} || result.ptr != last || !std::isfinite(value))
        {
            return std::nullopt; // trailing garbage, "nan", "inf", an exponent -- fail closed
        }
        return value;
    }

    std::string format_hours(double hours)
    {
        char buffer[64];
        const auto result = std::to_chars(buffer, buffer + sizeof(buffer), hours);
        if (result.ec != std::errc{})
        {
            return "nan";
        }
        return std::string(buffer, result.ptr);
    }

    namespace
    {
        [[nodiscard]] std::string show_hours(double hours)
        {
            return format_hours(hours); // one hour formatter (see format_hours)
        }
    } // namespace

    std::expected<int, Error> validate_reap_after_hours(double hours, const std::string& setting)
    {
        if (!std::isfinite(hours))
        {
            return std::unexpected(Error{.code = 1, .message = setting + " must be a number of hours."});
        }
        if (hours < static_cast<double>(kMinReapAfterHours))
        {
            return std::unexpected(Error{
                .code = 1,
                .message = setting + " must be at least " + std::to_string(kMinReapAfterHours) + " hours (got " +
                    show_hours(hours) + "): nothing is reaped younger than a day."});
        }
        if (hours > static_cast<double>(kMaxReapAfterHours))
        {
            return std::unexpected(Error{
                .code = 1,
                .message = setting + " must be at most " + std::to_string(kMaxReapAfterHours) + " hours (got " +
                    show_hours(hours) + ")."});
        }
        if (std::floor(hours) != hours)
        {
            return std::unexpected(
                Error{.code = 1, .message = setting + " must be a whole number of hours (got " + show_hours(hours) + ")."});
        }
        return static_cast<int>(hours);
    }

    std::expected<double, Error> validate_reap_run_interval_hours(double hours)
    {
        if (!std::isfinite(hours) || hours < kMinReapRunIntervalHours || hours > kMaxReapRunIntervalHours)
        {
            return std::unexpected(Error{
                .code = 1,
                .message = "reap_run_interval_hours must be between " + show_hours(kMinReapRunIntervalHours) + " and " +
                    show_hours(kMaxReapRunIntervalHours) + " hours (got " + show_hours(hours) + ")."});
        }
        return hours;
    }

    namespace
    {
        // The read-side twin of validate_reap_after_hours for a value that
        // is already an integer (env parsed by parse_worktree_cap, a JSON
        // integer): true iff the shared validator would accept it.
        [[nodiscard]] bool legacy_or_valid_after_hours(std::int64_t hours)
        {
            return validate_reap_after_hours(static_cast<double>(hours), "after_hours").has_value();
        }
    } // namespace

    std::string build_reap_after_hours_env_var_name()
    {
        return "KAARNE_BUILD_REAP_AFTER_HOURS";
    }

    std::string build_reap_after_hours_config_key()
    {
        return "build_reap_after_hours";
    }

    std::string reap_run_interval_hours_env_var_name()
    {
        return "KAARNE_REAP_RUN_INTERVAL_HOURS";
    }

    std::string reap_run_interval_hours_config_key()
    {
        return "reap_run_interval_hours";
    }

    BuildReapAfterHoursResolution resolve_build_reap_after_hours()
    {
        if (auto env_value = getenv_string(build_reap_after_hours_env_var_name().c_str()); env_value && !env_value->empty())
        {
            if (auto parsed = parse_hours(*env_value); parsed)
            {
                if (auto valid = validate_reap_after_hours(*parsed, build_reap_after_hours_config_key()); valid)
                {
                    return BuildReapAfterHoursResolution{.hours = *valid, .source = RootSource::Env};
                }
            }
            // Present but unparseable or below the floor -- treated as unset.
        }

        const nlohmann::json object = read_config_json_object();
        if (object.contains(build_reap_after_hours_config_key()) && object.at(build_reap_after_hours_config_key()).is_number())
        {
            const double raw = object.at(build_reap_after_hours_config_key()).get<double>();
            if (auto valid = validate_reap_after_hours(raw, build_reap_after_hours_config_key()); valid)
            {
                return BuildReapAfterHoursResolution{.hours = *valid, .source = RootSource::Config};
            }
        }

        return BuildReapAfterHoursResolution{.hours = kDefaultBuildReapAfterHours, .source = RootSource::Default};
    }

    ReapRunIntervalResolution resolve_reap_run_interval_hours()
    {
        if (auto env_value = getenv_string(reap_run_interval_hours_env_var_name().c_str()); env_value && !env_value->empty())
        {
            if (auto parsed = parse_hours(*env_value); parsed)
            {
                if (auto valid = validate_reap_run_interval_hours(*parsed); valid)
                {
                    return ReapRunIntervalResolution{.hours = *valid, .source = RootSource::Env};
                }
            }
            // Present but unparseable or out of bounds -- treated as unset.
        }

        const nlohmann::json object = read_config_json_object();
        if (object.contains(reap_run_interval_hours_config_key()) && object.at(reap_run_interval_hours_config_key()).is_number())
        {
            const double raw = object.at(reap_run_interval_hours_config_key()).get<double>();
            if (auto valid = validate_reap_run_interval_hours(raw); valid)
            {
                return ReapRunIntervalResolution{.hours = *valid, .source = RootSource::Config};
            }
        }

        return ReapRunIntervalResolution{.hours = kDefaultReapRunIntervalHours, .source = RootSource::Default};
    }

    std::chrono::seconds reap_run_interval()
    {
        const double hours = resolve_reap_run_interval_hours().hours;
        const auto seconds = static_cast<std::int64_t>(std::llround(hours * 3600.0));
        const auto floor_seconds = static_cast<std::int64_t>(kMinReapRunIntervalHours * 3600.0);
        return std::chrono::seconds(std::max(seconds, floor_seconds));
    }

    std::expected<int, Error> set_build_reap_after_hours(const std::string& raw_value)
    {
        auto parsed = parse_hours(raw_value);
        if (!parsed)
        {
            return std::unexpected(Error{
                .code = 1,
                .message = "set_build_reap_after_hours: could not parse \"" + raw_value +
                    "\" as an hour count (expected a whole number of hours >= 24, e.g. \"48\")"});
        }
        auto validated = validate_reap_after_hours(*parsed, build_reap_after_hours_config_key());
        if (!validated)
        {
            return std::unexpected(validated.error());
        }

        nlohmann::json object = read_config_json_object();
        object[build_reap_after_hours_config_key()] = *validated;
        if (auto written = write_config_json_object(object); !written)
        {
            return std::unexpected(written.error());
        }
        return *validated;
    }

    std::expected<double, Error> set_reap_run_interval_hours(const std::string& raw_value)
    {
        auto parsed = parse_hours(raw_value);
        if (!parsed)
        {
            return std::unexpected(Error{
                .code = 1,
                .message = "set_reap_run_interval_hours: could not parse \"" + raw_value +
                    "\" as an hour count (expected a number of hours, e.g. \"6\" or \"0.5\")"});
        }
        auto validated = validate_reap_run_interval_hours(*parsed);
        if (!validated)
        {
            return std::unexpected(validated.error());
        }

        nlohmann::json object = read_config_json_object();
        // A whole number stays a JSON integer ("24", not "24.0") -- the file is hand-read too.
        if (std::floor(*validated) == *validated)
        {
            object[reap_run_interval_hours_config_key()] = static_cast<std::int64_t>(*validated);
        }
        else
        {
            object[reap_run_interval_hours_config_key()] = *validated;
        }
        if (auto written = write_config_json_object(object); !written)
        {
            return std::unexpected(written.error());
        }
        return *validated;
    }

    // ---------------------------------------------------------------
    // The
    // session-age reaper's own two settings (see RootsConfig.hpp).
    // ---------------------------------------------------------------

    std::string session_reap_enabled_env_var_name()
    {
        return "KAARNE_SESSION_REAP_ENABLED";
    }

    std::string session_reap_enabled_config_key()
    {
        return "session_reap_enabled";
    }

    std::string session_reap_after_hours_env_var_name()
    {
        return "KAARNE_SESSION_REAP_AFTER_HOURS";
    }

    std::string session_reap_after_hours_config_key()
    {
        return "session_reap_after_hours";
    }

    SessionReapEnabledResolution resolve_session_reap_enabled()
    {
        if (auto env_value = getenv_string(session_reap_enabled_env_var_name().c_str()); env_value && !env_value->empty())
        {
            if (auto parsed = parse_bool_flag(*env_value); parsed)
            {
                return SessionReapEnabledResolution{.value = *parsed, .source = RootSource::Env};
            }
            // Present but unparseable -- treated as unset, never a silent guess.
        }

        const nlohmann::json object = read_config_json_object();
        if (object.contains(session_reap_enabled_config_key()) && object.at(session_reap_enabled_config_key()).is_boolean())
        {
            return SessionReapEnabledResolution{
                .value = object.at(session_reap_enabled_config_key()).get<bool>(), .source = RootSource::Config};
        }

        return SessionReapEnabledResolution{.value = kDefaultSessionReapEnabled, .source = RootSource::Default};
    }

    // See RootsConfig.hpp.
    std::string resume_agents_at_startup_env_var_name()
    {
        return "KAARNE_RESUME_AGENTS_AT_STARTUP";
    }

    std::string resume_agents_at_startup_config_key()
    {
        return "resume_agents_at_startup";
    }

    ResumeAgentsAtStartupResolution resolve_resume_agents_at_startup()
    {
        if (auto env_value = getenv_string(resume_agents_at_startup_env_var_name().c_str()); env_value && !env_value->empty())
        {
            if (auto parsed = parse_bool_flag(*env_value); parsed)
            {
                return ResumeAgentsAtStartupResolution{.value = *parsed, .source = RootSource::Env};
            }
            // Present but unparseable -- treated as unset, never a silent guess.
        }

        const nlohmann::json object = read_config_json_object();
        if (object.contains(resume_agents_at_startup_config_key()) && object.at(resume_agents_at_startup_config_key()).is_boolean())
        {
            return ResumeAgentsAtStartupResolution{
                .value = object.at(resume_agents_at_startup_config_key()).get<bool>(), .source = RootSource::Config};
        }

        return ResumeAgentsAtStartupResolution{.value = kDefaultResumeAgentsAtStartup, .source = RootSource::Default};
    }

    // See the header. Same env > config >
    // default shape as resolve_resume_agents_at_startup just above.
    std::string agent_host_backend_env_var_name()
    {
        return "KAARNE_AGENT_HOST_BACKEND";
    }

    std::string agent_host_backend_config_key()
    {
        return "agent_host_backend";
    }

    std::string agent_host_backend_label(AgentHostBackend backend)
    {
        switch (backend)
        {
        case AgentHostBackend::Off: return "off";
        case AgentHostBackend::New: return "new";
        case AgentHostBackend::All: return "all";
        }
        return "off";
    }

    std::optional<AgentHostBackend> parse_agent_host_backend(std::string_view raw)
    {
        while (!raw.empty() && std::isspace(static_cast<unsigned char>(raw.front())) != 0)
        {
            raw.remove_prefix(1);
        }
        while (!raw.empty() && std::isspace(static_cast<unsigned char>(raw.back())) != 0)
        {
            raw.remove_suffix(1);
        }
        std::string lowered(raw);
        std::transform(lowered.begin(), lowered.end(), lowered.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (lowered == "off")
        {
            return AgentHostBackend::Off;
        }
        if (lowered == "new")
        {
            return AgentHostBackend::New;
        }
        if (lowered == "all")
        {
            return AgentHostBackend::All;
        }
        return std::nullopt;
    }

    AgentHostBackendResolution resolve_agent_host_backend()
    {
        if (auto env_value = getenv_string(agent_host_backend_env_var_name().c_str()); env_value && !env_value->empty())
        {
            if (auto parsed = parse_agent_host_backend(*env_value); parsed)
            {
                return AgentHostBackendResolution{.value = *parsed, .source = RootSource::Env};
            }
            // Present but unknown -- treated as unset, never a silent guess.
        }

        const nlohmann::json object = read_config_json_object();
        if (object.contains(agent_host_backend_config_key()) && object.at(agent_host_backend_config_key()).is_string())
        {
            if (auto parsed = parse_agent_host_backend(object.at(agent_host_backend_config_key()).get<std::string>()); parsed)
            {
                return AgentHostBackendResolution{.value = *parsed, .source = RootSource::Config};
            }
        }

        return AgentHostBackendResolution{.value = kDefaultAgentHostBackend, .source = RootSource::Default};
    }

    // See the header. One shared resolver so the two keys can
    // never drift: env > config.json > default, a present value outside [lo, hi] (or not a whole
    // number) is refused for that tier with a recorded reason, never clamped.
    std::string agent_host_idle_ttl_hours_env_var_name()
    {
        return "KAARNE_AGENT_HOST_IDLE_TTL_HOURS";
    }

    std::string agent_host_idle_ttl_hours_config_key()
    {
        return "agent_host_idle_ttl_hours";
    }

    std::string agent_host_spool_cap_mb_env_var_name()
    {
        return "KAARNE_AGENT_HOST_SPOOL_CAP_MB";
    }

    std::string agent_host_spool_cap_mb_config_key()
    {
        return "agent_host_spool_cap_mb";
    }

    namespace
    {
        AgentHostLimitResolution resolve_ranged_agent_host_limit(
            const std::string& env_name, const std::string& config_key, int lo, int hi, int fallback)
        {
            AgentHostLimitResolution result{.value = fallback, .source = RootSource::Default, .refused = {}};
            const std::string rule = "must be a whole number in " + std::to_string(lo) + ".." + std::to_string(hi);

            if (auto env_value = getenv_string(env_name.c_str()); env_value && !env_value->empty())
            {
                if (auto parsed = parse_worktree_cap(*env_value); parsed && *parsed >= lo && *parsed <= hi)
                {
                    result.value = *parsed;
                    result.source = RootSource::Env;
                    return result;
                }
                result.refused.push_back("env " + brand_env_set_name(env_name) + "=" + env_value->substr(0, 40) + " refused: " + rule);
            }

            const nlohmann::json object = read_config_json_object();
            if (object.contains(config_key))
            {
                const nlohmann::json& field = object.at(config_key);
                if (field.is_number_integer())
                {
                    const auto raw = field.get<std::int64_t>();
                    if (raw >= lo && raw <= hi)
                    {
                        result.value = static_cast<int>(raw);
                        result.source = RootSource::Config;
                        return result;
                    }
                    result.refused.push_back("config.json " + config_key + "=" + std::to_string(raw) + " refused: " + rule);
                }
                else if (!field.is_null())
                {
                    result.refused.push_back("config.json " + config_key + "=" + field.dump().substr(0, 40) + " refused: " + rule);
                }
            }
            return result;
        }
    } // namespace

    AgentHostLimitResolution resolve_agent_host_idle_ttl_hours()
    {
        return resolve_ranged_agent_host_limit(agent_host_idle_ttl_hours_env_var_name(), agent_host_idle_ttl_hours_config_key(),
            kMinAgentHostIdleTtlHours, kMaxAgentHostIdleTtlHours, kDefaultAgentHostIdleTtlHours);
    }

    AgentHostLimitResolution resolve_agent_host_spool_cap_mb()
    {
        return resolve_ranged_agent_host_limit(agent_host_spool_cap_mb_env_var_name(), agent_host_spool_cap_mb_config_key(),
            kMinAgentHostSpoolCapMb, kMaxAgentHostSpoolCapMb, kDefaultAgentHostSpoolCapMb);
    }

    SessionReapAfterHoursResolution resolve_session_reap_after_hours()
    {
        if (auto env_value = getenv_string(session_reap_after_hours_env_var_name().c_str()); env_value && !env_value->empty())
        {
            // 0 (the legacy "off") or a value the shared
            // validator accepts; 1..23 (below the floor) is treated
            // as unset, never honoured.
            if (auto parsed = parse_worktree_cap(*env_value); parsed && (*parsed == 0 || legacy_or_valid_after_hours(*parsed)))
            {
                return SessionReapAfterHoursResolution{.hours = *parsed, .source = RootSource::Env};
            }
            // Present but unparseable -- treated as unset, never a silent 0.
        }

        const nlohmann::json object = read_config_json_object();
        if (object.contains(session_reap_after_hours_config_key()) && object.at(session_reap_after_hours_config_key()).is_number_integer())
        {
            const auto raw = object.at(session_reap_after_hours_config_key()).get<std::int64_t>();
            if (raw == 0 || legacy_or_valid_after_hours(raw))
            {
                return SessionReapAfterHoursResolution{.hours = static_cast<int>(raw), .source = RootSource::Config};
            }
        }

        return SessionReapAfterHoursResolution{.hours = kDefaultSessionReapAfterHours, .source = RootSource::Default};
    }

    // See RootsConfig.hpp.
    std::string reap_unowned_enabled_env_var_name()
    {
        return "KAARNE_REAP_UNOWNED_ENABLED";
    }

    std::string reap_unowned_enabled_config_key()
    {
        return "reap_unowned_enabled";
    }

    std::string reap_unowned_after_days_env_var_name()
    {
        return "KAARNE_REAP_UNOWNED_AFTER_DAYS";
    }

    std::string reap_unowned_after_days_config_key()
    {
        return "reap_unowned_after_days";
    }

    // See RootsConfig.hpp.
    std::vector<std::string> reclaim_switch_kinds()
    {
        return {"job_temp", "job_logs", "test_scratch", "scratch", "extra_build", "legacy", "unmanifested"};
    }

    std::string reclaim_switch_config_key(std::string_view kind)
    {
        return "reclaim_" + std::string(kind) + "_enabled";
    }

    std::string reclaim_switch_env_var_name(std::string_view kind)
    {
        std::string upper(kind);
        for (char& c : upper)
        {
            c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
        }
        return "KAARNE_RECLAIM_" + upper + "_ENABLED";
    }

    ReclaimSwitchResolution resolve_reclaim_switch(std::string_view kind)
    {
        if (auto env_value = getenv_string(reclaim_switch_env_var_name(kind).c_str()); env_value && !env_value->empty())
        {
            if (auto parsed = parse_bool_flag(*env_value); parsed)
            {
                return ReclaimSwitchResolution{.value = *parsed, .source = RootSource::Env};
            }
        }
        const nlohmann::json object = read_config_json_object();
        const std::string key = reclaim_switch_config_key(kind);
        if (object.contains(key) && object.at(key).is_boolean())
        {
            return ReclaimSwitchResolution{.value = object.at(key).get<bool>(), .source = RootSource::Config};
        }
        return ReclaimSwitchResolution{.value = kDefaultReclaimSwitchEnabled, .source = RootSource::Default};
    }

    // See RootsConfig.hpp.
    std::string reclaim_budget_env_var_name()
    {
        return "KAARNE_RECLAIM_BUDGET_BYTES";
    }

    std::string reclaim_budget_config_key()
    {
        return "reclaim_budget_bytes";
    }

    std::string free_space_floor_env_var_name()
    {
        return "KAARNE_FREE_SPACE_FLOOR_BYTES";
    }

    std::string free_space_floor_config_key()
    {
        return "free_space_floor_bytes";
    }

    namespace
    {
        [[nodiscard]] ReclaimByteSettingResolution resolve_reclaim_byte_setting(
            const std::string& env_name, const std::string& config_key, std::uint64_t default_bytes)
        {
            if (auto env_value = getenv_string(env_name.c_str()); env_value && !env_value->empty())
            {
                if (auto parsed = parse_byte_size(*env_value); parsed)
                {
                    return ReclaimByteSettingResolution{.bytes = *parsed, .source = RootSource::Env};
                }
            }
            const nlohmann::json object = read_config_json_object();
            if (object.contains(config_key) && object.at(config_key).is_number_unsigned())
            {
                return ReclaimByteSettingResolution{.bytes = object.at(config_key).get<std::uint64_t>(), .source = RootSource::Config};
            }
            return ReclaimByteSettingResolution{.bytes = default_bytes, .source = RootSource::Default};
        }
    } // namespace

    ReclaimByteSettingResolution resolve_reclaim_budget_bytes()
    {
        return resolve_reclaim_byte_setting(reclaim_budget_env_var_name(), reclaim_budget_config_key(), kDefaultReclaimBudgetBytes);
    }

    ReclaimByteSettingResolution resolve_free_space_floor_bytes()
    {
        return resolve_reclaim_byte_setting(free_space_floor_env_var_name(), free_space_floor_config_key(), kDefaultFreeSpaceFloorBytes);
    }

    ReapUnownedEnabledResolution resolve_reap_unowned_enabled()
    {
        if (auto env_value = getenv_string(reap_unowned_enabled_env_var_name().c_str()); env_value && !env_value->empty())
        {
            if (auto parsed = parse_bool_flag(*env_value); parsed)
            {
                return ReapUnownedEnabledResolution{.value = *parsed, .source = RootSource::Env};
            }
        }
        const nlohmann::json object = read_config_json_object();
        if (object.contains(reap_unowned_enabled_config_key()) && object.at(reap_unowned_enabled_config_key()).is_boolean())
        {
            return ReapUnownedEnabledResolution{
                .value = object.at(reap_unowned_enabled_config_key()).get<bool>(), .source = RootSource::Config};
        }
        return ReapUnownedEnabledResolution{.value = kDefaultReapUnownedEnabled, .source = RootSource::Default};
    }

    ReapUnownedAfterDaysResolution resolve_reap_unowned_after_days()
    {
        if (auto env_value = getenv_string(reap_unowned_after_days_env_var_name().c_str()); env_value && !env_value->empty())
        {
            if (auto parsed = parse_worktree_cap(*env_value); parsed && *parsed >= 1)
            {
                return ReapUnownedAfterDaysResolution{.days = *parsed, .source = RootSource::Env};
            }
        }
        const nlohmann::json object = read_config_json_object();
        if (object.contains(reap_unowned_after_days_config_key()) && object.at(reap_unowned_after_days_config_key()).is_number_integer())
        {
            const auto raw = object.at(reap_unowned_after_days_config_key()).get<std::int64_t>();
            if (raw >= 1 && raw <= static_cast<std::int64_t>(std::numeric_limits<int>::max()))
            {
                return ReapUnownedAfterDaysResolution{.days = static_cast<int>(raw), .source = RootSource::Config};
            }
        }
        return ReapUnownedAfterDaysResolution{.days = kDefaultReapUnownedAfterDays, .source = RootSource::Default};
    }

    std::expected<bool, Error> set_session_reap_enabled(const std::string& raw_value)
    {
        const std::string lowered = to_lower_ascii(raw_value);
        std::optional<bool> parsed = parse_bool_flag(lowered);
        if (lowered == "on")
        {
            parsed = true;
        }
        else if (lowered == "off")
        {
            parsed = false;
        }
        if (!parsed)
        {
            return std::unexpected(Error{
                .code = 1,
                .message = "set_session_reap_enabled: could not parse \"" + raw_value + "\" (expected on|off|true|false|1|0)"});
        }

        nlohmann::json object = read_config_json_object();
        object[session_reap_enabled_config_key()] = *parsed;
        if (auto written = write_config_json_object(object); !written)
        {
            return std::unexpected(written.error());
        }
        return *parsed;
    }

    std::expected<int, Error> set_session_reap_after_hours(const std::string& raw_value)
    {
        auto parsed = parse_hours(raw_value);
        if (!parsed)
        {
            return std::unexpected(Error{
                .code = 1,
                .message = "set_session_reap_after_hours: could not parse \"" + raw_value +
                    "\" as an hour count (expected a whole number of hours >= 24, e.g. \"24\")"});
        }
        auto validated = validate_reap_after_hours(*parsed, "worktree_reap_after_hours");
        if (!validated)
        {
            return std::unexpected(validated.error());
        }

        nlohmann::json object = read_config_json_object();
        object[session_reap_after_hours_config_key()] = *validated;
        if (auto written = write_config_json_object(object); !written)
        {
            return std::unexpected(written.error());
        }
        return *validated;
    }

    // See RootsConfig.hpp.
    std::string index_max_depth_env_var_name()
    {
        return "KAARNE_INDEX_MAX_DEPTH";
    }

    std::string index_max_depth_config_key()
    {
        return "index_max_depth";
    }

    std::string index_walk_budget_entries_env_var_name()
    {
        return "KAARNE_INDEX_WALK_BUDGET_ENTRIES";
    }

    std::string index_walk_budget_entries_config_key()
    {
        return "index_walk_budget_entries";
    }

    namespace
    {
        [[nodiscard]] std::optional<int> parse_ranged_int(const std::string& text, int minimum, int maximum)
        {
            auto parsed = parse_worktree_cap(text);
            if (!parsed || *parsed < minimum || *parsed > maximum)
            {
                return std::nullopt;
            }
            return parsed;
        }

        // env > config.json > nullopt, each tier range-checked; an invalid
        // value at a tier is treated as unset.
        struct RangedSetting
        {
            std::optional<int> value;
            RootSource source = RootSource::Default;
        };

        [[nodiscard]] RangedSetting resolve_ranged_setting(const std::string& env_name, const std::string& config_key, int minimum, int maximum)
        {
            if (auto env_value = getenv_string(env_name.c_str()); env_value && !env_value->empty())
            {
                if (auto parsed = parse_ranged_int(*env_value, minimum, maximum); parsed)
                {
                    return RangedSetting{.value = *parsed, .source = RootSource::Env};
                }
            }
            const nlohmann::json object = read_config_json_object();
            if (object.contains(config_key) && object.at(config_key).is_number_integer())
            {
                const auto raw = object.at(config_key).get<std::int64_t>();
                if (raw >= minimum && raw <= maximum)
                {
                    return RangedSetting{.value = static_cast<int>(raw), .source = RootSource::Config};
                }
            }
            return RangedSetting{};
        }

        [[nodiscard]] std::expected<int, Error> set_ranged_setting(
            const std::string& label, const std::string& config_key, const std::string& raw_value, int minimum, int maximum)
        {
            auto parsed = parse_ranged_int(raw_value, minimum, maximum);
            if (!parsed)
            {
                return std::unexpected(Error{
                    .code = 1,
                    .message = label + ": could not accept \"" + raw_value + "\" (expected a plain integer from " + std::to_string(minimum) +
                        " to " + std::to_string(maximum) + ")"});
            }
            nlohmann::json object = read_config_json_object();
            object[config_key] = *parsed;
            if (auto written = write_config_json_object(object); !written)
            {
                return std::unexpected(written.error());
            }
            return *parsed;
        }
    } // namespace

    IndexMaxDepthResolution resolve_index_max_depth()
    {
        const auto resolved = resolve_ranged_setting(
            index_max_depth_env_var_name(), index_max_depth_config_key(), kMinIndexMaxDepth, kMaxIndexMaxDepth);
        return resolved.value ? IndexMaxDepthResolution{.value = *resolved.value, .source = resolved.source}
                              : IndexMaxDepthResolution{.value = kDefaultIndexMaxDepth, .source = RootSource::Default};
    }

    IndexWalkBudgetResolution resolve_index_walk_budget_entries()
    {
        const auto resolved = resolve_ranged_setting(
            index_walk_budget_entries_env_var_name(), index_walk_budget_entries_config_key(), kMinIndexWalkBudgetEntries,
            kMaxIndexWalkBudgetEntries);
        return resolved.value ? IndexWalkBudgetResolution{.value = *resolved.value, .source = resolved.source}
                              : IndexWalkBudgetResolution{.value = kDefaultIndexWalkBudgetEntries, .source = RootSource::Default};
    }

    std::expected<int, Error> set_index_max_depth(const std::string& raw_value)
    {
        return set_ranged_setting("set_index_max_depth", index_max_depth_config_key(), raw_value, kMinIndexMaxDepth, kMaxIndexMaxDepth);
    }

    std::expected<int, Error> set_index_walk_budget_entries(const std::string& raw_value)
    {
        return set_ranged_setting(
            "set_index_walk_budget_entries", index_walk_budget_entries_config_key(), raw_value, kMinIndexWalkBudgetEntries,
            kMaxIndexWalkBudgetEntries);
    }

    std::string quick_chat_scratch_reap_days_env_var_name()
    {
        return "KAARNE_QUICK_CHAT_SCRATCH_REAP_DAYS";
    }

    std::string quick_chat_scratch_reap_days_config_key()
    {
        return "quick_chat_scratch_reap_days";
    }

    QuickChatScratchReapDaysResolution resolve_quick_chat_scratch_reap_days()
    {
        if (auto env_value = getenv_string(quick_chat_scratch_reap_days_env_var_name().c_str()); env_value && !env_value->empty())
        {
            if (auto parsed = parse_worktree_cap(*env_value); parsed)
            {
                return QuickChatScratchReapDaysResolution{.days = *parsed, .source = RootSource::Env};
            }
        }

        const nlohmann::json object = read_config_json_object();
        if (object.contains(quick_chat_scratch_reap_days_config_key()) &&
            object.at(quick_chat_scratch_reap_days_config_key()).is_number_integer())
        {
            const auto raw = object.at(quick_chat_scratch_reap_days_config_key()).get<std::int64_t>();
            if (raw >= 0 && raw <= static_cast<std::int64_t>(std::numeric_limits<int>::max()))
            {
                return QuickChatScratchReapDaysResolution{.days = static_cast<int>(raw), .source = RootSource::Config};
            }
        }

        return QuickChatScratchReapDaysResolution{.days = kDefaultQuickChatScratchReapDays, .source = RootSource::Default};
    }

    std::string superseded_retention_days_env_var_name()
    {
        return "KAARNE_MEMORY_SUPERSEDED_RETENTION_DAYS";
    }

    std::string superseded_retention_days_config_key()
    {
        return "memory.superseded_retention_days";
    }

    SupersededRetentionDaysResolution resolve_superseded_retention_days()
    {
        const auto clamp_days = [](std::int64_t raw) {
            return static_cast<int>(std::min<std::int64_t>(raw, kMaxSupersededRetentionDays));
        };
        if (auto env_value = getenv_string(superseded_retention_days_env_var_name().c_str()); env_value && !env_value->empty())
        {
            if (auto parsed = parse_worktree_cap(*env_value); parsed)
            {
                return SupersededRetentionDaysResolution{.days = clamp_days(*parsed), .source = RootSource::Env};
            }
        }

        const nlohmann::json object = read_config_json_object();
        if (const auto memory = object.find("memory"); memory != object.end() && memory->is_object())
        {
            if (const auto days = memory->find("superseded_retention_days"); days != memory->end() && days->is_number_integer())
            {
                const auto raw = days->get<std::int64_t>();
                if (raw >= 0)
                {
                    return SupersededRetentionDaysResolution{.days = clamp_days(raw), .source = RootSource::Config};
                }
            }
        }

        return SupersededRetentionDaysResolution{.days = kDefaultSupersededRetentionDaysSetting, .source = RootSource::Default};
    }

    std::expected<int, Error> set_quick_chat_scratch_reap_days(const std::string& raw_value)
    {
        auto parsed = parse_worktree_cap(raw_value);
        if (!parsed)
        {
            return std::unexpected(Error{
                .code = 1,
                .message = "set_quick_chat_scratch_reap_days: could not parse \"" + raw_value +
                    "\" as a day count (expected a plain non-negative integer, e.g. \"7\"; 0 = off)"});
        }

        nlohmann::json object = read_config_json_object();
        object[quick_chat_scratch_reap_days_config_key()] = *parsed;
        if (auto written = write_config_json_object(object); !written)
        {
            return std::unexpected(written.error());
        }
        return *parsed;
    }

    // ---------------------------------------------------------------
    // The Kaarne-
    // owned sccache server's own port (Worktree.cpp's sccache_
    // environment()).
    // ---------------------------------------------------------------

    std::string sccache_server_port_env_var_name()
    {
        return "KAARNE_SCCACHE_SERVER_PORT";
    }

    std::string sccache_server_port_config_key()
    {
        return "sccache_server_port";
    }

    std::optional<int> parse_sccache_server_port(const std::string& text)
    {
        // Same base-10, no-suffix lexer parse_worktree_cap already
        // implements -- reused rather than a near-identical hand-copy --
        // narrowed here to the valid TCP port range (parse_worktree_cap's
        // own "0 means unlimited" special case does NOT apply to a port
        // number, so 0 is rejected here even though parse_worktree_cap
        // itself accepts it).
        const std::optional<int> raw = parse_worktree_cap(text);
        if (!raw || *raw < 1 || *raw > 65535)
        {
            return std::nullopt;
        }
        return raw;
    }

    SccacheServerPortResolution resolve_sccache_server_port()
    {
        if (auto env_value = getenv_string(sccache_server_port_env_var_name().c_str()); env_value && !env_value->empty())
        {
            if (auto parsed = parse_sccache_server_port(*env_value); parsed)
            {
                return SccacheServerPortResolution{.port = *parsed, .source = RootSource::Env};
            }
            // Present but unparseable/out-of-range -- treated as unset,
            // never a silent guess.
        }

        const nlohmann::json object = read_config_json_object();
        if (object.contains(sccache_server_port_config_key()) && object.at(sccache_server_port_config_key()).is_number_integer())
        {
            const auto raw = object.at(sccache_server_port_config_key()).get<std::int64_t>();
            if (raw >= 1 && raw <= 65535)
            {
                return SccacheServerPortResolution{.port = static_cast<int>(raw), .source = RootSource::Config};
            }
            // Out-of-range stored value -- treated as unset, same
            // "present but invalid -> fall through" stance as
            // resolve_max_worktrees_per_repo.
        }

        return SccacheServerPortResolution{.port = kDefaultSccacheServerPort, .source = RootSource::Default};
    }

    // ---------------------------------------------------------------
    // per-repo
    // test_concurrency / build_concurrency.
    // ---------------------------------------------------------------

    std::string test_concurrency_env_var_name()
    {
        return "KAARNE_TEST_CONCURRENCY";
    }

    std::string build_concurrency_env_var_name()
    {
        return "KAARNE_BUILD_CONCURRENCY";
    }

    std::string test_concurrency_config_key()
    {
        return "test_concurrency";
    }

    std::string build_concurrency_config_key()
    {
        return "build_concurrency";
    }

    std::optional<int> parse_concurrency(const std::string& text)
    {
        // Same digit-only lexer parse_worktree_cap uses, reused rather
        // than hand-copied -- narrowed here to >= 1 (parse_worktree_cap's
        // own "0 means unlimited" carve-out does NOT apply to a
        // concurrency slot count, see this header's own comment on why).
        const std::optional<int> raw = parse_worktree_cap(text);
        if (!raw || *raw < 1)
        {
            return std::nullopt;
        }
        return raw;
    }

    namespace
    {
        [[nodiscard]] ConcurrencyResolution resolve_concurrency(
            const std::string& env_var_name, const std::string& config_key, int default_value)
        {
            if (auto env_value = getenv_string(env_var_name.c_str()); env_value && !env_value->empty())
            {
                if (auto parsed = parse_concurrency(*env_value); parsed)
                {
                    return ConcurrencyResolution{.value = *parsed, .source = RootSource::Env};
                }
                // Present but unparseable/non-positive -- treated as
                // unset, never a silent guess.
            }

            const nlohmann::json object = read_config_json_object();
            if (object.contains(config_key) && object.at(config_key).is_number_integer())
            {
                const auto raw = object.at(config_key).get<std::int64_t>();
                if (raw >= 1 && raw <= static_cast<std::int64_t>(std::numeric_limits<int>::max()))
                {
                    return ConcurrencyResolution{.value = static_cast<int>(raw), .source = RootSource::Config};
                }
                // A non-positive or absurdly large stored value is
                // treated as unset, same "present but invalid -> fall
                // through" stance as resolve_max_worktrees_per_repo.
            }

            return ConcurrencyResolution{.value = default_value, .source = RootSource::Default};
        }

        [[nodiscard]] std::expected<int, Error> set_concurrency(
            const std::string& raw_value, const std::string& config_key, const char* setter_name)
        {
            auto parsed = parse_concurrency(raw_value);
            if (!parsed)
            {
                return std::unexpected(Error{
                    .code = 1,
                    .message = std::string(setter_name) + ": could not parse \"" + raw_value +
                        "\" as a concurrency slot count (expected a plain positive integer, e.g. \"2\")"});
            }

            nlohmann::json object = read_config_json_object();
            object[config_key] = *parsed;
            if (auto written = write_config_json_object(object); !written)
            {
                return std::unexpected(written.error());
            }
            return *parsed;
        }
    } // namespace

    ConcurrencyResolution resolve_test_concurrency()
    {
        return resolve_concurrency(test_concurrency_env_var_name(), test_concurrency_config_key(), kDefaultTestConcurrency);
    }

    ConcurrencyResolution resolve_build_concurrency()
    {
        return resolve_concurrency(build_concurrency_env_var_name(), build_concurrency_config_key(), kDefaultBuildConcurrency);
    }

    std::string web_test_concurrency_env_var_name()
    {
        return "KAARNE_WEB_TEST_CONCURRENCY";
    }

    std::string web_test_concurrency_config_key()
    {
        return "web_test_concurrency";
    }

    ConcurrencyResolution resolve_web_test_concurrency()
    {
        return resolve_concurrency(web_test_concurrency_env_var_name(), web_test_concurrency_config_key(), kDefaultWebTestConcurrency);
    }

    std::string job_backup_keep_env_var_name()
    {
        return "KAARNE_JOB_BACKUP_KEEP";
    }

    std::string job_backup_keep_config_key()
    {
        return "job_backup_keep";
    }

    ConcurrencyResolution resolve_job_backup_keep()
    {
        return resolve_concurrency(job_backup_keep_env_var_name(), job_backup_keep_config_key(), kDefaultJobBackupKeep);
    }

    std::string test_concurrency_concurrent_env_var_name()
    {
        return "KAARNE_TEST_CONCURRENCY_CONCURRENT";
    }

    std::string test_concurrency_concurrent_config_key()
    {
        return "test_concurrency_concurrent";
    }

    ConcurrencyResolution resolve_test_concurrency_concurrent()
    {
        return resolve_concurrency(
            test_concurrency_concurrent_env_var_name(), test_concurrency_concurrent_config_key(), kDefaultTestConcurrencyConcurrent);
    }

    std::expected<int, Error> set_test_concurrency(const std::string& raw_value)
    {
        return set_concurrency(raw_value, test_concurrency_config_key(), "set_test_concurrency");
    }

    std::expected<int, Error> set_build_concurrency(const std::string& raw_value)
    {
        return set_concurrency(raw_value, build_concurrency_config_key(), "set_build_concurrency");
    }

    std::expected<int, Error> set_web_test_concurrency(const std::string& raw_value)
    {
        return set_concurrency(raw_value, web_test_concurrency_config_key(), "set_web_test_concurrency");
    }

    std::expected<int, Error> set_test_concurrency_concurrent(const std::string& raw_value)
    {
        return set_concurrency(raw_value, test_concurrency_concurrent_config_key(), "set_test_concurrency_concurrent");
    }

    // See the header.
    std::string gate_lock_dir_env_var_name()
    {
        return "KAARNE_GATE_LOCK_DIR";
    }

    std::string gate_lock_dir_config_key()
    {
        return "gate_lock_dir";
    }

    RootResolution resolve_gate_lock_dir()
    {
        if (auto env_value = getenv_string(gate_lock_dir_env_var_name().c_str()); env_value && !env_value->empty())
        {
            return RootResolution{path_from_utf8(*env_value), RootSource::Env};
        }
        const nlohmann::json object = read_config_json_object();
        if (auto configured = string_field(object, gate_lock_dir_config_key()); configured)
        {
            return RootResolution{path_from_utf8(*configured), RootSource::Config};
        }
        // The default lock is under the build root, whatever old-name folder exists beside it.
        const RootResolution build = resolve_root_with_source(RootKind::Build);
        return RootResolution{build.value / std::filesystem::path(kGateLockDirName), RootSource::Default};
    }
    // ---------------------------------------------------------------
    // `storage.*`; see the
    // header block above for the contract.
    // ---------------------------------------------------------------

    std::string storage_backend_label(StorageBackend backend)
    {
        return backend == StorageBackend::Postgres ? "postgres" : "sqlite";
    }

    std::optional<StorageBackend> parse_storage_backend(const std::string& text)
    {
        const std::string lowered = to_lower_ascii(text);
        if (lowered == "sqlite")
        {
            return StorageBackend::Sqlite;
        }
        if (lowered == "postgres")
        {
            return StorageBackend::Postgres;
        }
        return std::nullopt;
    }

    std::string storage_backend_env_var_name()
    {
        return "KAARNE_STORAGE_BACKEND";
    }

    std::string storage_dsn_env_var_name()
    {
        return "KAARNE_STORAGE_DSN";
    }

    std::string storage_schema_env_var_name()
    {
        return "KAARNE_STORAGE_SCHEMA";
    }

    std::string storage_password_env_var_name()
    {
        return "KAARNE_STORAGE_PASSWORD";
    }

    std::string storage_config_key()
    {
        return "storage";
    }

    std::string storage_backend_config_key()
    {
        return "backend";
    }

    std::string storage_dsn_config_key()
    {
        return "dsn";
    }

    std::string storage_schema_config_key()
    {
        return "schema";
    }

    std::string storage_password_env_config_key()
    {
        return "password_env";
    }

    std::string storage_pool_config_key()
    {
        return "pool";
    }

    std::string storage_pool_readers_config_key()
    {
        return "readers";
    }

    std::string default_storage_schema()
    {
        return "kaarne_{project}";
    }

    std::string storage_backend_unavailable_message(StorageBackend backend)
    {
        return "storage backend \"" + storage_backend_label(backend) + "\" is not available in this build";
    }

    bool is_valid_env_var_name(const std::string& text)
    {
        if (text.empty() || std::isdigit(static_cast<unsigned char>(text.front())))
        {
            return false;
        }
        return std::all_of(text.begin(), text.end(), [](char ch) {
            return std::isalnum(static_cast<unsigned char>(ch)) || ch == '_';
        });
    }

    namespace
    {
        [[nodiscard]] const nlohmann::json& storage_object_of(const nlohmann::json& root)
        {
            static const nlohmann::json kEmpty = nlohmann::json::object();
            if (root.contains(storage_config_key()) && root.at(storage_config_key()).is_object())
            {
                return root.at(storage_config_key());
            }
            return kEmpty;
        }

        [[nodiscard]] std::string clip_for_message(const std::string& text)
        {
            return text.size() <= 64 ? text : text.substr(0, 64) + "...";
        }

        // `kaarne_{project}`-style template: the `{project}` token plus [A-Za-z0-9_], not starting
        // with a digit, at most 63 characters (a Postgres identifier). Nothing else reaches search_path.
        [[nodiscard]] bool is_valid_storage_schema(const std::string& schema)
        {
            if (schema.empty() || schema.size() > 63 || std::isdigit(static_cast<unsigned char>(schema.front())))
            {
                return false;
            }
            std::string rest = schema;
            const std::string token = "{project}";
            for (std::size_t at = rest.find(token); at != std::string::npos; at = rest.find(token))
            {
                rest.erase(at, token.size());
            }
            return std::all_of(rest.begin(), rest.end(), [](char ch) {
                return std::isalnum(static_cast<unsigned char>(ch)) || ch == '_';
            });
        }

        [[nodiscard]] bool is_dsn_boundary(char ch)
        {
            return std::isspace(static_cast<unsigned char>(ch)) || ch == '?' || ch == '&' || ch == ';';
        }

        // Start offsets (into `dsn`) of every `password` keyword that is followed by `=` -- the libpq
        // keyword/value form and the URI query form share it.
        [[nodiscard]] std::vector<std::size_t> dsn_password_keyword_offsets(const std::string& dsn)
        {
            std::vector<std::size_t> offsets;
            const std::string lowered = to_lower_ascii(dsn);
            const std::string keyword = "password";
            for (std::size_t at = lowered.find(keyword); at != std::string::npos; at = lowered.find(keyword, at + 1))
            {
                if (at != 0 && !is_dsn_boundary(lowered[at - 1]))
                {
                    continue;
                }
                std::size_t after = at + keyword.size();
                while (after < lowered.size() && std::isspace(static_cast<unsigned char>(lowered[after])))
                {
                    ++after;
                }
                if (after < lowered.size() && lowered[after] == '=')
                {
                    offsets.push_back(at);
                }
            }
            return offsets;
        }

        // [begin, end) of a URI DSN's userinfo password (after the first ':' of "user:pass@"), if any.
        [[nodiscard]] std::optional<std::pair<std::size_t, std::size_t>> dsn_uri_password_span(const std::string& dsn)
        {
            const std::string lowered = to_lower_ascii(dsn);
            std::size_t scheme_end = std::string::npos;
            for (const char* scheme : {"postgresql://", "postgres://"})
            {
                if (lowered.rfind(scheme, 0) == 0)
                {
                    scheme_end = std::string(scheme).size();
                    break;
                }
            }
            if (scheme_end == std::string::npos)
            {
                return std::nullopt;
            }
            const std::size_t authority_end = dsn.find_first_of("/?#", scheme_end);
            const std::string authority =
                dsn.substr(scheme_end, authority_end == std::string::npos ? std::string::npos : authority_end - scheme_end);
            const std::size_t at = authority.rfind('@');
            if (at == std::string::npos)
            {
                return std::nullopt;
            }
            const std::size_t colon = authority.find(':');
            if (colon == std::string::npos || colon > at)
            {
                return std::nullopt;
            }
            return std::make_pair(scheme_end + colon + 1, scheme_end + at);
        }
    } // namespace

    bool storage_dsn_carries_password(const std::string& dsn)
    {
        return !dsn_password_keyword_offsets(dsn).empty() || dsn_uri_password_span(dsn).has_value();
    }

    std::string redact_storage_dsn(const std::string& dsn)
    {
        std::string out = dsn;
        if (auto span = dsn_uri_password_span(out); span)
        {
            out.replace(span->first, span->second - span->first, "***");
        }
        // Each replacement changes the length, so recompute the offsets after every one.
        for (std::size_t guard = 0; guard < 64; ++guard)
        {
            std::optional<std::size_t> target;
            for (std::size_t at : dsn_password_keyword_offsets(out))
            {
                // Already redacted (`password=***`)? Skip it so the loop terminates.
                std::size_t value_at = out.find('=', at) + 1;
                while (value_at < out.size() && std::isspace(static_cast<unsigned char>(out[value_at])))
                {
                    ++value_at;
                }
                if (out.compare(value_at, 3, "***") != 0)
                {
                    target = at;
                    break;
                }
            }
            if (!target)
            {
                break;
            }
            std::size_t value_begin = out.find('=', *target) + 1;
            while (value_begin < out.size() && std::isspace(static_cast<unsigned char>(out[value_begin])))
            {
                ++value_begin;
            }
            std::size_t value_end = value_begin;
            if (value_begin < out.size() && out[value_begin] == '\'')
            {
                value_end = value_begin + 1;
                while (value_end < out.size() && out[value_end] != '\'')
                {
                    value_end += (out[value_end] == '\\' && value_end + 1 < out.size()) ? 2 : 1;
                }
                value_end = std::min(out.size(), value_end + 1);
            }
            else
            {
                while (value_end < out.size() && !std::isspace(static_cast<unsigned char>(out[value_end])) && out[value_end] != '&')
                {
                    ++value_end;
                }
            }
            out.replace(value_begin, value_end - value_begin, "***");
        }
        return out;
    }

    namespace
    {
        // FAIL CLOSED: GET /api/storage shows host/port/database to every
        // signed-in principal, so each piece is accepted only when it is a strictly well-formed token. A DSN that
        // does not parse cleanly yields NO host/port/database at all -- never a guess, because a password with an
        // unencoded '/', '?', '#' or '@' splits a URI into fragments that would otherwise be read as a host or a port.
        [[nodiscard]] bool dsn_port_ok(const std::string& port)
        {
            if (port.empty() || port.size() > 5 || !std::all_of(port.begin(), port.end(), [](char c) { return c >= '0' && c <= '9'; }))
            {
                return false;
            }
            const int value = std::stoi(port);
            return value >= 1 && value <= 65535;
        }

        [[nodiscard]] bool dsn_host_name_ok(const std::string& host)
        {
            if (host.empty() || host.size() > 253)
            {
                return false;
            }
            if (host.front() == '[')
            {
                return host.size() > 2 && host.back() == ']' &&
                       std::all_of(host.begin() + 1, host.end() - 1, [](char c) { return std::isxdigit(static_cast<unsigned char>(c)) || c == ':' || c == '.'; });
            }
            return std::all_of(host.begin(), host.end(), [](char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '.' || c == '-' || c == '_'; });
        }

        [[nodiscard]] bool dsn_database_ok(const std::string& database)
        {
            return !database.empty() && database.size() <= 63 &&
                   std::all_of(database.begin(), database.end(), [](char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '.' || c == '-' || c == '$'; });
        }

        // "host", "host:5432", "[::1]:5432" or a comma list of them -> host (first entry, "(+N more)" for the rest) and the
        // first entry's port. False when any entry is malformed (nothing is written to `out` then).
        [[nodiscard]] bool parse_dsn_host_list(const std::string& hosts, StorageConnection& out)
        {
            if (hosts.empty())
            {
                return false;
            }
            std::size_t count = 0;
            std::string first_host;
            std::string first_port;
            for (std::size_t begin = 0; begin <= hosts.size();)
            {
                std::size_t end = hosts.find(',', begin);
                if (end == std::string::npos)
                {
                    end = hosts.size();
                }
                const std::string entry = hosts.substr(begin, end - begin);
                std::string host = entry;
                std::string port;
                if (!entry.empty() && entry.front() == '[')
                {
                    const std::size_t close = entry.find(']');
                    if (close == std::string::npos)
                    {
                        return false;
                    }
                    host = entry.substr(0, close + 1);
                    if (close + 1 < entry.size())
                    {
                        if (entry[close + 1] != ':')
                        {
                            return false;
                        }
                        port = entry.substr(close + 2);
                        if (!dsn_port_ok(port))
                        {
                            return false;
                        }
                    }
                }
                else if (const std::size_t colon = entry.find(':'); colon != std::string::npos)
                {
                    host = entry.substr(0, colon);
                    port = entry.substr(colon + 1);
                    if (!dsn_port_ok(port))
                    {
                        return false;
                    }
                }
                if (!dsn_host_name_ok(host))
                {
                    return false;
                }
                if (count == 0)
                {
                    first_host = host;
                    first_port = port;
                }
                ++count;
                begin = end + 1;
            }
            out.host = count > 1 ? first_host + " (+" + std::to_string(count - 1) + " more)" : first_host;
            if (!first_port.empty())
            {
                out.port = first_port;
            }
            return true;
        }

        [[nodiscard]] bool parse_dsn_uri(const std::string& dsn, std::size_t scheme_end, StorageConnection& out)
        {
            const std::size_t authority_end = dsn.find_first_of("/?#", scheme_end);
            const std::string rest = authority_end == std::string::npos ? std::string() : dsn.substr(authority_end);
            // A '@' past the authority means the userinfo (a password with an unencoded '/', '?' or '#') was cut short:
            // what is left of it would read as a host or port.
            if (rest.find('@') != std::string::npos)
            {
                return false;
            }
            std::string authority =
                dsn.substr(scheme_end, authority_end == std::string::npos ? std::string::npos : authority_end - scheme_end);
            if (const std::size_t at = authority.rfind('@'); at != std::string::npos)
            {
                authority.erase(0, at + 1); // userinfo (user[:password]) never leaves this function
            }
            std::string database;
            if (!rest.empty() && rest.front() == '/')
            {
                const std::size_t db_end = rest.find_first_of("?#");
                database = rest.substr(1, db_end == std::string::npos ? std::string::npos : db_end - 1);
                if (!database.empty() && !dsn_database_ok(database))
                {
                    return false;
                }
            }
            StorageConnection parsed;
            if (!parse_dsn_host_list(authority, parsed))
            {
                return false;
            }
            out.host = parsed.host;
            out.port = parsed.port;
            if (!database.empty())
            {
                out.database = database;
            }
            return true;
        }

        [[nodiscard]] bool parse_dsn_keywords(const std::string& dsn, StorageConnection& out)
        {
            std::size_t at = 0;
            const std::size_t size = dsn.size();
            std::string host;
            std::string port;
            std::string database;
            const auto skip_space = [&] {
                while (at < size && std::isspace(static_cast<unsigned char>(dsn[at])))
                {
                    ++at;
                }
            };
            skip_space();
            while (at < size)
            {
                const std::size_t key_begin = at;
                while (at < size && dsn[at] != '=' && !std::isspace(static_cast<unsigned char>(dsn[at])))
                {
                    ++at;
                }
                const std::string key = to_lower_ascii(dsn.substr(key_begin, at - key_begin));
                skip_space();
                if (key.empty() || at >= size || dsn[at] != '=')
                {
                    return false; // a stray word (maybe a password fragment): not a key/value DSN
                }
                ++at;
                skip_space();
                std::string value;
                if (at < size && dsn[at] == '\'')
                {
                    ++at;
                    bool closed = false;
                    while (at < size)
                    {
                        if (dsn[at] == '\'')
                        {
                            closed = true;
                            ++at;
                            break;
                        }
                        if (dsn[at] == '\\' && at + 1 < size)
                        {
                            ++at;
                        }
                        value += dsn[at++];
                    }
                    if (!closed)
                    {
                        return false;
                    }
                }
                else
                {
                    while (at < size && !std::isspace(static_cast<unsigned char>(dsn[at])))
                    {
                        value += dsn[at++];
                    }
                }
                if (key == "host")
                {
                    host = value;
                }
                else if (key == "port")
                {
                    port = value;
                }
                else if (key == "dbname")
                {
                    database = value;
                }
                skip_space();
            }
            StorageConnection parsed;
            if (!host.empty() && !parse_dsn_host_list(host, parsed))
            {
                return false;
            }
            if (!port.empty() && !dsn_port_ok(port))
            {
                return false;
            }
            if (!database.empty() && !dsn_database_ok(database))
            {
                return false;
            }
            if (!parsed.port && !port.empty())
            {
                parsed.port = port;
            }
            out.host = parsed.host;
            out.port = parsed.port;
            if (!database.empty())
            {
                out.database = database;
            }
            return true;
        }
    } // namespace

    StorageConnection storage_connection_from_dsn(const std::string& dsn)
    {
        StorageConnection out;
        const std::string lowered = to_lower_ascii(dsn);
        std::size_t scheme_end = std::string::npos;
        for (const char* scheme : {"postgresql://", "postgres://"})
        {
            if (lowered.rfind(scheme, 0) == 0)
            {
                scheme_end = std::string(scheme).size();
                break;
            }
        }
        const bool ok = scheme_end != std::string::npos ? parse_dsn_uri(dsn, scheme_end, out) : parse_dsn_keywords(dsn, out);
        if (!ok)
        {
            out = StorageConnection{}; // fail closed: no host, port or database
        }
        return out;
    }

    std::expected<StorageResolution, StorageConfigError> resolve_storage_config()
    {
        StorageResolution resolved;
        resolved.schema = default_storage_schema();
        resolved.password_env = storage_password_env_var_name();

        const nlohmann::json root = read_config_json_object();
        const nlohmann::json& storage = storage_object_of(root);

        // backend: env > config.json > sqlite. Unknown is a NAMED error, never a guess.
        if (auto env_value = getenv_string(storage_backend_env_var_name().c_str()); env_value && !env_value->empty())
        {
            const auto parsed = parse_storage_backend(*env_value);
            if (!parsed)
            {
                return std::unexpected(StorageConfigError{
                    .message = "unknown storage backend \"" + clip_for_message(*env_value) + "\" (from env " + brand_env_set_name(storage_backend_env_var_name()) +
                               "); expected \"sqlite\" or \"postgres\"",
                    .raw_value = *env_value,
                    .source = RootSource::Env});
            }
            resolved.backend = *parsed;
            resolved.backend_source = RootSource::Env;
        }
        else if (storage.contains(storage_backend_config_key()) && !storage.at(storage_backend_config_key()).is_null())
        {
            const auto& value = storage.at(storage_backend_config_key());
            const std::string raw = value.is_string() ? value.get<std::string>() : value.dump();
            if (!(value.is_string() && raw.empty())) // an empty string is "unset"
            {
                const auto parsed = value.is_string() ? parse_storage_backend(raw) : std::nullopt;
                if (!parsed)
                {
                    return std::unexpected(StorageConfigError{
                        .message = "unknown storage backend \"" + clip_for_message(raw) + "\" (from config.json " + storage_config_key() + "." +
                                   storage_backend_config_key() + "); expected \"sqlite\" or \"postgres\"",
                        .raw_value = raw,
                        .source = RootSource::Config});
                }
                resolved.backend = *parsed;
                resolved.backend_source = RootSource::Config;
            }
        }

        // dsn / schema: env > config.json > (none | default).
        if (auto env_value = getenv_string(storage_dsn_env_var_name().c_str()); env_value && !env_value->empty())
        {
            resolved.dsn = *env_value;
            resolved.dsn_source = RootSource::Env;
        }
        else if (auto configured = string_field(storage, storage_dsn_config_key()); configured)
        {
            resolved.dsn = *configured;
            resolved.dsn_source = RootSource::Config;
        }

        if (auto env_value = getenv_string(storage_schema_env_var_name().c_str()); env_value && !env_value->empty())
        {
            resolved.schema = *env_value;
            resolved.schema_source = RootSource::Env;
        }
        else if (auto configured = string_field(storage, storage_schema_config_key()); configured)
        {
            resolved.schema = *configured;
            resolved.schema_source = RootSource::Config;
        }

        // password_env: a NAME, config.json only; an unusable (not a valid variable name) value is unset.
        if (auto configured = string_field(storage, storage_password_env_config_key()); configured && is_valid_env_var_name(*configured))
        {
            resolved.password_env = *configured;
            resolved.password_env_source = RootSource::Config;
        }

        // pool.readers: config.json only; a JSON integer inside 0..kMaxStoragePoolReaders, else unset.
        if (storage.contains(storage_pool_config_key()) && storage.at(storage_pool_config_key()).is_object())
        {
            const auto& pool = storage.at(storage_pool_config_key());
            if (pool.contains(storage_pool_readers_config_key()) && pool.at(storage_pool_readers_config_key()).is_number_integer())
            {
                const auto readers = pool.at(storage_pool_readers_config_key()).get<long long>();
                if (readers >= 0 && readers <= kMaxStoragePoolReaders)
                {
                    resolved.pool_readers = static_cast<int>(readers);
                    resolved.pool_readers_source = RootSource::Config;
                }
            }
        }
        return resolved;
    }

    std::expected<StoredStorageConfig, Error> set_storage(
        const std::string& raw_backend, std::optional<std::string> dsn, std::optional<std::string> schema,
        std::optional<std::string> password_env, std::optional<std::string> pool_readers)
    {
        const auto fail = [](const std::string& message) {
            return std::unexpected(Error{.code = 1, .message = "set_storage: " + message + "; nothing written"});
        };

        const auto backend = parse_storage_backend(raw_backend);
        if (!backend)
        {
            return fail("unknown storage backend \"" + clip_for_message(raw_backend) + "\" (expected \"sqlite\" or \"postgres\")");
        }
        if (dsn && !dsn->empty() && storage_dsn_carries_password(*dsn))
        {
            return fail("--dsn must not carry a password (use the env var named by --password-env, or libpq's PGPASSWORD/.pgpass)");
        }
        if (schema && !schema->empty() && !is_valid_storage_schema(*schema))
        {
            return fail("--schema must be letters, digits, '_' and the {project} token (not starting with a digit, at most 63 characters)");
        }
        if (password_env && !password_env->empty() && !is_valid_env_var_name(*password_env))
        {
            return fail("--password-env must be the NAME of an environment variable (letters, digits, '_'), never the password itself");
        }
        std::optional<int> readers;
        if (pool_readers)
        {
            const auto parsed = parse_worktree_cap(*pool_readers);
            if (!parsed || *parsed > kMaxStoragePoolReaders)
            {
                return fail("--pool-readers must be a whole number from 0 to " + std::to_string(kMaxStoragePoolReaders));
            }
            readers = *parsed;
        }

        nlohmann::json object = read_config_json_object();
        if (!object.contains(storage_config_key()) || !object.at(storage_config_key()).is_object())
        {
            object[storage_config_key()] = nlohmann::json::object();
        }
        nlohmann::json& storage = object[storage_config_key()];
        storage[storage_backend_config_key()] = storage_backend_label(*backend);
        const auto set_or_clear = [&storage](const std::string& key, const std::optional<std::string>& value) {
            if (!value)
            {
                return;
            }
            if (value->empty())
            {
                storage.erase(key);
            }
            else
            {
                storage[key] = *value;
            }
        };
        set_or_clear(storage_dsn_config_key(), dsn);
        set_or_clear(storage_schema_config_key(), schema);
        set_or_clear(storage_password_env_config_key(), password_env);
        if (readers)
        {
            if (!storage.contains(storage_pool_config_key()) || !storage.at(storage_pool_config_key()).is_object())
            {
                storage[storage_pool_config_key()] = nlohmann::json::object();
            }
            storage[storage_pool_config_key()][storage_pool_readers_config_key()] = *readers;
        }

        if (auto written = write_config_json_object(object); !written)
        {
            return std::unexpected(written.error());
        }

        // Report what config.json now holds (config tier + defaults; env is not applied).
        StoredStorageConfig stored;
        stored.backend = *backend;
        stored.dsn = string_field(storage, storage_dsn_config_key());
        stored.schema = string_field(storage, storage_schema_config_key()).value_or(default_storage_schema());
        stored.password_env = string_field(storage, storage_password_env_config_key()).value_or(storage_password_env_var_name());
        if (storage.contains(storage_pool_config_key()) && storage.at(storage_pool_config_key()).is_object())
        {
            const auto& pool = storage.at(storage_pool_config_key());
            if (pool.contains(storage_pool_readers_config_key()) && pool.at(storage_pool_readers_config_key()).is_number_integer())
            {
                stored.pool_readers = pool.at(storage_pool_readers_config_key()).get<int>();
            }
        }
        return stored;
    }

    // ---------------------------------------------------------------
    // storage.backup.* (RootsConfig.hpp).
    // ---------------------------------------------------------------
    std::string storage_backup_config_key()
    {
        return "backup";
    }

    std::string backup_setting_config_key(BackupSettingKey key)
    {
        switch (key)
        {
        case BackupSettingKey::Enabled:
            return "enabled";
        case BackupSettingKey::IntervalMinutes:
            return "interval_minutes";
        case BackupSettingKey::Keep:
            return "keep";
        case BackupSettingKey::Dir:
            return "dir";
        case BackupSettingKey::QuietWhileGate:
            return "quiet_while_gate";
        case BackupSettingKey::Command:
        default:
            return "command";
        }
    }

    std::string backup_setting_env_var_name(BackupSettingKey key)
    {
        std::string suffix = backup_setting_config_key(key);
        std::transform(suffix.begin(), suffix.end(), suffix.begin(), [](unsigned char ch) { return static_cast<char>(std::toupper(ch)); });
        return "KAARNE_STORAGE_BACKUP_" + suffix;
    }

    bool storage_backend_has_builtin_backup(StorageBackend backend)
    {
        return backend == StorageBackend::Sqlite;
    }

    std::string storage_builtin_backup_label(StorageBackend backend)
    {
        return storage_backend_has_builtin_backup(backend) ? "sqlite-online-copy" : "none";
    }

    std::string storage_builtin_backup_refusal(StorageBackend backend)
    {
        return "the " + storage_backend_label(backend) +
               " backend has no built-in backup: it is handled by your database server (e.g. pg_dump or base backups); set "
               "storage.backup.command to have Kaarne run your own backup command";
    }

    namespace
    {
        [[nodiscard]] const nlohmann::json& backup_object_of(const nlohmann::json& storage)
        {
            static const nlohmann::json kEmpty = nlohmann::json::object();
            if (storage.contains(storage_backup_config_key()) && storage.at(storage_backup_config_key()).is_object())
            {
                return storage.at(storage_backup_config_key());
            }
            return kEmpty;
        }

        [[nodiscard]] bool interval_minutes_in_range(std::int64_t value)
        {
            return value >= kMinBackupIntervalMinutes && value <= kMaxBackupIntervalMinutes;
        }

        [[nodiscard]] bool keep_in_range(std::int64_t value)
        {
            return value >= 0 && value <= kMaxBackupKeep;
        }

        [[nodiscard]] std::optional<std::string> backup_command_problem(const std::string& command)
        {
            if (command.size() > kMaxBackupCommandLength)
            {
                return "command must be at most " + std::to_string(kMaxBackupCommandLength) + " characters";
            }
            if (command.find_first_of("\r\n") != std::string::npos || command.find('\0') != std::string::npos)
            {
                return "command must be one line (no line breaks)";
            }
            return std::nullopt;
        }

        [[nodiscard]] std::optional<std::string> backup_dir_problem(const std::string& dir)
        {
            if (dir.size() > 1024)
            {
                return "dir must be at most 1024 characters";
            }
            if (dir.find_first_of("\r\n") != std::string::npos || dir.find('\0') != std::string::npos)
            {
                return "dir must be one line (no line breaks)";
            }
            return std::nullopt;
        }

        // An absolute, normalised directory: `raw` as-is when absolute, else under `base`.
        [[nodiscard]] std::string absolute_backup_dir(const std::filesystem::path& base, const std::string& raw)
        {
            std::filesystem::path path = path_from_utf8(raw);
            if (!path.is_absolute())
            {
                path = base / path;
            }
            std::error_code ec;
            const std::filesystem::path absolute = std::filesystem::absolute(path, ec);
            return utf8_string((ec ? path : absolute).lexically_normal());
        }
    } // namespace

    std::filesystem::path backup_dir_base(BackupDirDefault which, const std::string& database_path)
    {
        std::error_code ec;
        std::filesystem::path base = which == BackupDirDefault::KaarneHome ? kaarne_home_dir() : path_from_utf8(database_path).parent_path();
        if (base.empty())
        {
            base = std::filesystem::current_path(ec);
        }
        const std::filesystem::path absolute = std::filesystem::absolute(base, ec);
        return (ec ? base : absolute).lexically_normal();
    }

    BackupSettingsResolution resolve_backup_settings(const std::string& database_path, BackupDirDefault dir_default)
    {
        BackupSettingsResolution out;
        if (const auto storage = resolve_storage_config(); storage)
        {
            out.backend = storage->backend;
        }
        out.builtin_supported = storage_backend_has_builtin_backup(out.backend);
        out.enabled_default = out.builtin_supported;
        out.enabled = out.enabled_default;

        // kBackupDirDefault decides the base (B, <database dir>).
        const std::filesystem::path base = backup_dir_base(dir_default, database_path);
        out.default_dir = utf8_string((base / "backups").lexically_normal());
        out.dir = out.default_dir;

        const nlohmann::json root = read_config_json_object();
        const nlohmann::json& backup = backup_object_of(storage_object_of(root));
        const auto env_of = [](BackupSettingKey key) { return getenv_string(backup_setting_env_var_name(key).c_str()); };
        const auto config_of = [&backup](BackupSettingKey key) -> const nlohmann::json* {
            const auto it = backup.find(backup_setting_config_key(key));
            return it == backup.end() ? nullptr : &*it;
        };

        // Booleans: env (true/false/1/0) > config (a JSON boolean) > default.
        const auto resolve_bool = [&](BackupSettingKey key, bool& value, RootSource& source) {
            if (auto env_value = env_of(key); env_value && !env_value->empty())
            {
                if (auto parsed = parse_bool_flag(*env_value); parsed)
                {
                    value = *parsed;
                    source = RootSource::Env;
                    return;
                }
            }
            if (const auto* configured = config_of(key); configured && configured->is_boolean())
            {
                value = configured->get<bool>();
                source = RootSource::Config;
            }
        };
        // Integers: env (plain digits) > config (a JSON integer) > default, each inside its range.
        const auto resolve_int = [&](BackupSettingKey key, int& value, RootSource& source, bool (*in_range)(std::int64_t)) {
            if (auto env_value = env_of(key); env_value && !env_value->empty())
            {
                if (auto parsed = parse_worktree_cap(*env_value); parsed && in_range(*parsed))
                {
                    value = *parsed;
                    source = RootSource::Env;
                    return;
                }
            }
            if (const auto* configured = config_of(key); configured && configured->is_number_integer())
            {
                const auto raw = configured->get<std::int64_t>();
                if (in_range(raw))
                {
                    value = static_cast<int>(raw);
                    source = RootSource::Config;
                }
            }
        };
        // Strings: env (non-empty) > config (a non-empty JSON string) > default; `ok` vets the text.
        const auto resolve_string = [&](BackupSettingKey key, std::string& value, RootSource& source,
                                        std::optional<std::string> (*problem)(const std::string&)) {
            if (auto env_value = env_of(key); env_value && !env_value->empty() && !problem(*env_value))
            {
                value = *env_value;
                source = RootSource::Env;
                return;
            }
            if (const auto* configured = config_of(key); configured && configured->is_string())
            {
                const std::string text = configured->get<std::string>();
                if (!text.empty() && !problem(text))
                {
                    value = text;
                    source = RootSource::Config;
                }
            }
        };

        resolve_bool(BackupSettingKey::Enabled, out.enabled, out.enabled_source);
        resolve_int(BackupSettingKey::IntervalMinutes, out.interval_minutes, out.interval_minutes_source, &interval_minutes_in_range);
        resolve_int(BackupSettingKey::Keep, out.keep, out.keep_source, &keep_in_range);
        std::string raw_dir;
        RootSource dir_source = RootSource::Default;
        resolve_string(BackupSettingKey::Dir, raw_dir, dir_source, &backup_dir_problem);
        if (dir_source != RootSource::Default)
        {
            out.dir = absolute_backup_dir(base, raw_dir);
            out.dir_source = dir_source;
        }
        resolve_bool(BackupSettingKey::QuietWhileGate, out.quiet_while_gate, out.quiet_while_gate_source);
        resolve_string(BackupSettingKey::Command, out.command, out.command_source, &backup_command_problem);
        return out;
    }

    BackupSettingsResolution resolve_backup_settings()
    {
        return resolve_backup_settings(resolve_database_path_from_env(kDefaultDatabasePath).path);
    }

    std::expected<void, BackupSettingsError> validate_backup_settings_update(const BackupSettingsUpdate& update)
    {
        if (update.interval_minutes && !interval_minutes_in_range(*update.interval_minutes))
        {
            return std::unexpected(BackupSettingsError{
                .key = BackupSettingKey::IntervalMinutes,
                .message = "interval_minutes must be a whole number from " + std::to_string(kMinBackupIntervalMinutes) + " to " +
                           std::to_string(kMaxBackupIntervalMinutes) + " (got " + std::to_string(*update.interval_minutes) + ")"});
        }
        if (update.keep && !keep_in_range(*update.keep))
        {
            return std::unexpected(BackupSettingsError{
                .key = BackupSettingKey::Keep,
                .message = "keep must be a whole number from 0 (keep all) to " + std::to_string(kMaxBackupKeep) + " (got " +
                           std::to_string(*update.keep) + ")"});
        }
        if (update.dir)
        {
            if (auto problem = backup_dir_problem(*update.dir); problem)
            {
                return std::unexpected(BackupSettingsError{.key = BackupSettingKey::Dir, .message = *problem});
            }
        }
        if (update.command)
        {
            if (auto problem = backup_command_problem(*update.command); problem)
            {
                return std::unexpected(BackupSettingsError{.key = BackupSettingKey::Command, .message = *problem});
            }
        }
        return {};
    }

    std::expected<void, BackupSettingsError> set_backup_settings(const BackupSettingsUpdate& update)
    {
        if (auto valid = validate_backup_settings_update(update); !valid)
        {
            return valid;
        }
        nlohmann::json object = read_config_json_object();
        if (!object.contains(storage_config_key()) || !object.at(storage_config_key()).is_object())
        {
            object[storage_config_key()] = nlohmann::json::object();
        }
        nlohmann::json& storage = object[storage_config_key()];
        if (!storage.contains(storage_backup_config_key()) || !storage.at(storage_backup_config_key()).is_object())
        {
            storage[storage_backup_config_key()] = nlohmann::json::object();
        }
        nlohmann::json& backup = storage[storage_backup_config_key()];
        if (update.enabled)
        {
            backup[backup_setting_config_key(BackupSettingKey::Enabled)] = *update.enabled;
        }
        if (update.interval_minutes)
        {
            backup[backup_setting_config_key(BackupSettingKey::IntervalMinutes)] = *update.interval_minutes;
        }
        if (update.keep)
        {
            backup[backup_setting_config_key(BackupSettingKey::Keep)] = *update.keep;
        }
        if (update.quiet_while_gate)
        {
            backup[backup_setting_config_key(BackupSettingKey::QuietWhileGate)] = *update.quiet_while_gate;
        }
        const auto set_or_clear = [&backup](BackupSettingKey key, const std::optional<std::string>& value) {
            if (!value)
            {
                return;
            }
            if (value->empty())
            {
                backup.erase(backup_setting_config_key(key));
            }
            else
            {
                backup[backup_setting_config_key(key)] = *value;
            }
        };
        set_or_clear(BackupSettingKey::Dir, update.dir);
        set_or_clear(BackupSettingKey::Command, update.command);
        if (auto written = write_config_json_object(object); !written)
        {
            return std::unexpected(BackupSettingsError{.key = BackupSettingKey::Enabled, .message = written.error().message, .io = true});
        }
        return {};
    }

    std::expected<std::string, Error> storage_startup_line()
    {
        const auto resolved = resolve_storage_config();
        if (!resolved)
        {
            return std::unexpected(Error{.code = 1, .message = resolved.error().message});
        }
        // "available" = a driver is registered under the backend's name
        // (Storage::DriverRegistry); this build registers sqlite only.
        if (!storage_backend_available(resolved->backend))
        {
            return std::unexpected(Error{.code = 1, .message = storage_backend_unavailable_message(resolved->backend)});
        }
        return "storage backend=" + storage_backend_label(resolved->backend) + " source=" + root_source_label(resolved->backend_source);
    }

    namespace
    {
        [[nodiscard]] StorageCheck failed_check(StorageCheck check, std::string message)
        {
            check.reachable = false;
            check.writable = false;
            check.server_version.reset();
            check.schema_version.reset();
            check.error = std::move(message);
            return check;
        }

        // The nearest ancestor of `dir` that exists, for the "database file not created yet" case.
        [[nodiscard]] std::filesystem::path nearest_existing_directory(std::filesystem::path dir)
        {
            std::error_code ec;
            while (!dir.empty() && !std::filesystem::is_directory(dir, ec))
            {
                const std::filesystem::path parent = dir.parent_path();
                if (parent == dir)
                {
                    break;
                }
                dir = parent;
            }
            return dir;
        }

        // Create-and-remove a probe file: the honest "can this directory take a new database" test.
        [[nodiscard]] bool directory_is_writable(const std::filesystem::path& dir)
        {
            const std::filesystem::path probe =
                dir / (".kaarne-storage-check-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".tmp");
            {
                std::ofstream out(probe, std::ios::binary);
                if (!out)
                {
                    return false;
                }
                out << "probe";
            }
            std::error_code ec;
            std::filesystem::remove(probe, ec);
            return true;
        }

        // The probe of a server backend whose driver is registered. Read-only: the server
        // is opened as a READER, which never creates the schema (a Writer open would), so a check leaves
        // nothing behind -- a schema that does not exist yet reads as schema_version 0, like a sqlite file
        // not created yet. Everything reported comes from the connection (features(), storage_facts()).
        // The DSN text never enters the result (the caller already filled `connection` credential-free)
        // and a driver message is passed through as the driver wrote it (it never echoes the target).
        [[nodiscard]] StorageCheck check_server_storage(StorageCheck check, const StorageResolution& resolved)
        {
            if (!resolved.dsn || resolved.dsn->empty())
            {
                return failed_check(std::move(check), "storage backend \"" + check.backend + "\": no storage.dsn is configured");
            }
            auto db = open_configured_storage(resolved, std::string{}, Storage::ConnectionRole::Reader);
            if (!db)
            {
                return failed_check(std::move(check), "could not reach the database server: " + db.error().message);
            }
            return storage_check_from_server(std::move(check), *db);
        }
    } // namespace

    // The server branch of the storage check on an already-open connection (split from the open so a
    // test can hand it a connection whose driver injects the probe -- no replica needed for the standby branch). The
    // probe is Connection::server_probe(): the driver's own schema-independent read (version, standby, schema exists).
    StorageCheck storage_check_from_server(StorageCheck check, Storage::Database& db)
    {
        const Storage::DriverFeatures features = db.connection().features();
        // The server's version, role and whether storage.schema exists (Connection::server_probe: the driver's own
        // schema-independent read, unlike Connection::storage_facts(), which needs current_schema() -- NULL while
        // storage.schema does not exist yet, a fresh install the daemon has not migrated; that must read as
        // "reachable, schema_version 0").
        const auto probe = db.connection().server_probe();
        if (!probe)
        {
            return failed_check(std::move(check), "reachable, but the server probe failed: " + probe.error().message);
        }
        const std::string server_version = probe->server_version;
        const bool standby = probe->in_recovery;
        const bool schema_exists = probe->schema_exists;
        int schema_version_now = 0; // a schema the daemon has not created yet: a fresh install, like a missing sqlite file
        if (schema_exists)
        {
            const auto version = Storage::schema_version(db);
            if (!version)
            {
                return failed_check(std::move(check),
                                    "could not read the schema version (is this a Kaarne database?): " + version.error().message);
            }
            schema_version_now = *version;
        }
        check.reachable = true;
        check.server_version = server_version;
        check.schema_version = schema_version_now;
        check.features.fts = features.fts;
        check.features.returning = features.returning;
        check.features.online_backup = features.online_backup;
        check.features.read_pool = features.read_pool;
        // Writable = the server takes writes: a standby (pg_is_in_recovery) refuses them.
        check.writable = !standby;
        if (standby)
        {
            check.error = "the database server is in recovery (a standby): writes fail";
        }
        return check;
    }

    StorageCheck run_storage_check()
    {
        StorageCheck check;
        const auto resolved = resolve_storage_config();
        if (!resolved)
        {
            check.backend = resolved.error().raw_value;
            check.source = root_source_label(resolved.error().source);
            return failed_check(std::move(check), resolved.error().message);
        }
        check.backend = storage_backend_label(resolved->backend);
        check.source = root_source_label(resolved->backend_source);
        // The effective storage.backup.* values -- also for a refused
        // backend, so a postgres config shows its honest "builtin: none".
        check.backup = resolve_backup_settings(resolve_database_path_from_env(kDefaultDatabasePath).path);
        if (resolved->backend != StorageBackend::Sqlite)
        {
            // Host/port/database from the DSN (credentials dropped) + the env var NAME for the password.
            StorageConnection connection = resolved->dsn ? storage_connection_from_dsn(*resolved->dsn) : StorageConnection{};
            connection.schema = resolved->schema;
            connection.password_env = resolved->password_env;
            connection.dsn_source = root_source_label(resolved->dsn_source);
            connection.dsn_set = resolved->dsn.has_value();
            check.connection = std::move(connection);
        }
        // refused when no driver is registered for it (see storage_startup_line). Production
        // registers sqlite only, so a postgres config stays refused there; a build/run that HAS registered
        // the postgres driver (the recorded test seam) gets the server probe instead.
        if (!storage_backend_available(resolved->backend))
        {
            return failed_check(std::move(check), storage_backend_unavailable_message(resolved->backend));
        }
        if (resolved->backend != StorageBackend::Sqlite)
        {
            return check_server_storage(std::move(check), *resolved);
        }

        // Where the daemon would open its file (the same resolution Server::create and the admin CLI use).
        const std::string database_path = resolve_database_path_from_env(kDefaultDatabasePath).path;
        std::error_code ec;
        const std::filesystem::path absolute_path = std::filesystem::absolute(path_from_utf8(database_path), ec).lexically_normal();
        check.path = utf8_string(ec ? path_from_utf8(database_path) : absolute_path);

        // Engine facts come from a throwaway in-memory database: the library version and whether FTS5 is
        // really compiled in are properties of this build, not of the file.
        auto memory = Storage::Database::create(":memory:");
        if (!memory)
        {
            return failed_check(std::move(check), "could not open the sqlite engine: " + memory.error().message);
        }
        int major = 0;
        int minor = 0;
        {
            auto version = Storage::prepare_engine_version_query(*memory);
            if (!version)
            {
                return failed_check(std::move(check), "could not query the sqlite version: " + version.error().message);
            }
            auto row = version->step();
            if (!row || !*row)
            {
                return failed_check(std::move(check), "could not query the sqlite version");
            }
            const std::string text = version->column_text(0);
            std::sscanf(text.c_str(), "%d.%d", &major, &minor);
            check.server_version = text;
        }
        check.features.fts = Storage::probe_fts5(*memory);
        check.features.returning = major > 3 || (major == 3 && minor >= 35);
        check.features.online_backup = true; // sqlite3_backup, file-backed
        check.features.read_pool = true;     // a file-backed WAL database serves extra read connections

        if (!std::filesystem::is_regular_file(path_from_utf8(*check.path), ec))
        {
            // A fresh install: the daemon creates <root>/.kaarne/kaarne.db (and the directory) on first
            // start. Reachable means "it can": the nearest existing directory takes a new file.
            const std::filesystem::path writable_dir = nearest_existing_directory(path_from_utf8(*check.path).parent_path());
            if (writable_dir.empty() || !directory_is_writable(writable_dir))
            {
                return failed_check(std::move(check), "cannot create the database: " + utf8_string(writable_dir) + " is not writable");
            }
            check.reachable = true;
            check.writable = true;
            check.schema_version = 0;
            return check;
        }

        auto db = Storage::Database::create(*check.path);
        if (!db)
        {
            return failed_check(std::move(check), "could not open the database: " + db.error().message);
        }
        const auto version = Storage::schema_version(*db);
        if (!version)
        {
            return failed_check(std::move(check), "could not read the schema version (is this a Kaarne database?): " + version.error().message);
        }
        check.reachable = true;
        check.schema_version = *version;
        // Writable = the write lock can be taken (BEGIN IMMEDIATE, rolled back by the guard). A lock held by
        // the running daemon is a writable database that is merely busy.
        auto txn = Storage::Transaction::begin(*db);
        check.writable = txn.has_value() || Storage::is_busy(txn.error());
        return check;
    }

    std::string storage_check_to_json(const StorageCheck& check)
    {
        nlohmann::ordered_json out = nlohmann::ordered_json::object();
        out["backend"] = check.backend;
        out["source"] = check.source;
        out["reachable"] = check.reachable;
        out["server_version"] = check.server_version ? nlohmann::ordered_json(*check.server_version) : nlohmann::ordered_json(nullptr);
        out["schema_version"] = check.schema_version ? nlohmann::ordered_json(*check.schema_version) : nlohmann::ordered_json(nullptr);
        out["features"] = nlohmann::ordered_json{{"fts", check.features.fts},
                                                 {"returning", check.features.returning},
                                                 {"online_backup", check.features.online_backup},
                                                 {"read_pool", check.features.read_pool}};
        out["writable"] = check.writable;
        if (check.path)
        {
            out["path"] = *check.path;
        }
        if (check.backup)
        {
            const BackupSettingsResolution& b = *check.backup;
            const auto entry = [](nlohmann::ordered_json value, RootSource source) {
                return nlohmann::ordered_json{{"value", std::move(value)}, {"source", root_source_label(source)}};
            };
            nlohmann::ordered_json backup = nlohmann::ordered_json::object();
            backup["builtin"] = storage_builtin_backup_label(b.backend);
            backup["enabled"] = entry(b.enabled, b.enabled_source);
            backup["interval_minutes"] = entry(b.interval_minutes, b.interval_minutes_source);
            backup["keep"] = entry(b.keep, b.keep_source);
            backup["dir"] = entry(b.dir, b.dir_source);
            backup["quiet_while_gate"] = entry(b.quiet_while_gate, b.quiet_while_gate_source);
            // The command line may carry a target or a token: only whether one is set (GET /api/storage is
            // readable by every signed-in principal and must stay byte-identical to this output).
            backup["command"] = nlohmann::ordered_json{{"set", !b.command.empty()}, {"source", root_source_label(b.command_source)}};
            out["backup"] = std::move(backup);
        }
        if (check.connection)
        {
            const StorageConnection& c = *check.connection;
            const auto text_or_null = [](const std::optional<std::string>& value) {
                return value ? nlohmann::ordered_json(*value) : nlohmann::ordered_json(nullptr);
            };
            out["connection"] = nlohmann::ordered_json{{"host", text_or_null(c.host)},
                                                       {"port", text_or_null(c.port)},
                                                       {"database", text_or_null(c.database)},
                                                       {"schema", c.schema},
                                                       {"password_env", c.password_env},
                                                       {"dsn_source", c.dsn_source},
                                                       {"dsn_set", c.dsn_set}};
        }
        if (check.error)
        {
            out["error"] = *check.error;
        }
        return out.dump(2);
    }
} // namespace kaarne::Orchestrator
