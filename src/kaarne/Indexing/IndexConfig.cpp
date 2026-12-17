// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Indexing/IndexConfig.hpp"

#include "kaarne/HomeMigration.hpp"
#include "kaarne/Storage/PathNormalize.hpp"
#include "kaarne/Utf8Path.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <fstream>
#include <sstream>
#include <system_error>

namespace kaarne::Indexing
{
    namespace
    {
        [[nodiscard]] std::string to_lower(std::string_view text)
        {
            std::string lowered(text);
            std::transform(lowered.begin(), lowered.end(), lowered.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            return lowered;
        }

        [[nodiscard]] std::string to_forward_slashes(std::string_view path)
        {
            std::string normalized(path);
            std::replace(normalized.begin(), normalized.end(), '\\', '/');
            return normalized;
        }

        [[nodiscard]] std::string_view base_name(std::string_view path)
        {
            const auto slash = path.find_last_of("/\\");
            return slash == std::string_view::npos ? path : path.substr(slash + 1);
        }

        // Backtracking matcher for `*`, `**`, `?` over '/'-separated text.
        // Patterns are short and user-written; no memoization needed.
        [[nodiscard]] bool glob_match_from(std::string_view pattern, std::string_view text)
        {
            while (!pattern.empty())
            {
                if (pattern.starts_with("**"))
                {
                    // "**/" may also match zero directories.
                    if (pattern.size() >= 3 && pattern[2] == '/' && glob_match_from(pattern.substr(3), text))
                    {
                        return true;
                    }
                    const std::string_view rest = pattern.substr(2);
                    for (std::size_t i = 0; i <= text.size(); ++i)
                    {
                        if (glob_match_from(rest, text.substr(i)))
                        {
                            return true;
                        }
                    }
                    return false;
                }
                if (pattern.front() == '*')
                {
                    const std::string_view rest = pattern.substr(1);
                    for (std::size_t i = 0; i <= text.size(); ++i)
                    {
                        if (glob_match_from(rest, text.substr(i)))
                        {
                            return true;
                        }
                        if (i < text.size() && text[i] == '/')
                        {
                            return false; // a single '*' never crosses a directory separator
                        }
                    }
                    return false;
                }
                if (text.empty())
                {
                    return false;
                }
                if (pattern.front() == '?')
                {
                    if (text.front() == '/')
                    {
                        return false;
                    }
                }
                else if (pattern.front() != text.front())
                {
                    return false;
                }
                pattern.remove_prefix(1);
                text.remove_prefix(1);
            }
            return text.empty();
        }

        // Last extension of a file NAME, lowercased with its dot (".uid");
        // empty when there is none ("Makefile", ".gitignore").
        [[nodiscard]] std::string last_extension(std::string_view name)
        {
            const auto dot = name.find_last_of('.');
            if (dot == std::string_view::npos || dot == 0)
            {
                return {};
            }
            return to_lower(name.substr(dot));
        }

        [[nodiscard]] bool valid_nested_mode(std::string_view mode)
        {
            return mode == "exclude" || mode == "partial" || mode == "full" || mode == "link";
        }

        void append_error(std::string& errors, const std::string& message)
        {
            errors += (errors.empty() ? "" : "; ") + message;
        }
    } // namespace

    bool has_hidden_component(std::string_view relative_path)
    {
        std::size_t start = 0;
        while (start <= relative_path.size())
        {
            const auto separator = relative_path.find_first_of("/\\", start);
            const auto end = separator == std::string_view::npos ? relative_path.size() : separator;
            const std::string_view component = relative_path.substr(start, end - start);
            if (!component.empty() && component.front() == '.' && component != "." && component != "..")
            {
                return true;
            }
            if (separator == std::string_view::npos)
            {
                break;
            }
            start = separator + 1;
        }
        return false;
    }

    bool glob_match(std::string_view pattern_in, std::string_view relative_path)
    {
        std::string pattern = to_forward_slashes(pattern_in);
        if (pattern.starts_with("./"))
        {
            pattern.erase(0, 2);
        }
        while (pattern.starts_with('/'))
        {
            pattern.erase(0, 1);
        }
        if (pattern.empty())
        {
            return false;
        }
        if (pattern.ends_with('/'))
        {
            pattern += "**";
        }
        std::string path = to_forward_slashes(relative_path);
        if (path.starts_with("./"))
        {
            path.erase(0, 2);
        }
        if (pattern.find('/') == std::string::npos)
        {
            return glob_match_from(pattern, base_name(path));
        }
        return glob_match_from(pattern, path);
    }

    bool is_denied_secret_name(std::string_view relative_path)
    {
        const std::string name = to_lower(base_name(relative_path));
        if (name.empty())
        {
            return false;
        }
        static constexpr std::array<std::string_view, 5> kExactNames = {".netrc", ".npmrc", ".pypirc", ".htpasswd", "daemon.json"};
        static constexpr std::array<std::string_view, 10> kSuffixes = {
            ".pem", ".key", ".p12", ".pfx", ".jks", ".kdbx", ".ppk", ".secret", ".secrets", ".token"};
        static constexpr std::array<std::string_view, 5> kPrefixes = {"id_rsa", "id_ed25519", "id_ecdsa", "credentials", "secrets."};
        if (name == ".env" || name.starts_with(".env."))
        {
            return true;
        }
        for (const auto exact : kExactNames)
        {
            if (name == exact)
            {
                return true;
            }
        }
        for (const auto suffix : kSuffixes)
        {
            if (name.ends_with(suffix))
            {
                return true;
            }
        }
        for (const auto prefix : kPrefixes)
        {
            if (name.starts_with(prefix))
            {
                return true;
            }
        }
        return false;
    }

    bool is_secret_sniff_candidate(std::string_view relative_path)
    {
        const std::string name = to_lower(base_name(relative_path));
        return name == "config.json" || name == "settings.json" || name.ends_with(".local.json");
    }

    bool has_token_shaped_key(std::string_view content)
    {
        const std::string text = to_lower(content.substr(0, std::min(content.size(), kSecretSniffBytes)));
        if (text.find("authorization: bearer") != std::string::npos)
        {
            return true;
        }
        // A quoted JSON key — "...", optional whitespace, ':' — whose name
        // contains one of the token-shaped words. Containment (not
        // equality) also catches "access_token", "clientSecret",
        // "db_password"; a false positive only keeps one config file out of
        // the index, and it is listed in deniedSecrets for the user to see.
        static constexpr std::array<std::string_view, 5> kKeyWords = {"token", "api_key", "apikey", "secret", "password"};
        std::size_t position = 0;
        while ((position = text.find('"', position)) != std::string::npos)
        {
            const std::size_t key_start = position + 1;
            std::size_t key_end = key_start;
            while (key_end < text.size() && text[key_end] != '"' && text[key_end] != '\n')
            {
                key_end += text[key_end] == '\\' ? 2 : 1;
            }
            if (key_end >= text.size() || text[key_end] != '"')
            {
                break;
            }
            std::size_t after = key_end + 1;
            while (after < text.size() && (text[after] == ' ' || text[after] == '\t' || text[after] == '\r' || text[after] == '\n'))
            {
                ++after;
            }
            if (after < text.size() && text[after] == ':')
            {
                const std::string_view key = std::string_view(text).substr(key_start, key_end - key_start);
                for (const auto word : kKeyWords)
                {
                    if (key.find(word) != std::string_view::npos)
                    {
                        return true;
                    }
                }
            }
            position = key_end + 1;
        }
        return false;
    }

    bool is_denied_secret_path(std::string_view relative_path, const std::filesystem::path& on_disk)
    {
        if (is_denied_secret_name(relative_path))
        {
            return true;
        }
        if (on_disk.empty() || !is_secret_sniff_candidate(relative_path))
        {
            return false;
        }
        std::ifstream in(on_disk, std::ios::binary);
        if (!in)
        {
            return true; // fail closed: an unreadable sniff candidate is not indexed
        }
        std::string head(kSecretSniffBytes, '\0');
        in.read(head.data(), static_cast<std::streamsize>(head.size()));
        head.resize(static_cast<std::size_t>(in.gcount()));
        return has_token_shaped_key(head);
    }

    bool is_denied_secret_content(std::string_view relative_path, std::string_view content)
    {
        return is_denied_secret_name(relative_path) || (is_secret_sniff_candidate(relative_path) && has_token_shaped_key(content));
    }

    IndexRefusal classify_path_for_index(std::string_view relative_path, const std::filesystem::path& on_disk)
    {
        if (has_hidden_component(relative_path))
        {
            return IndexRefusal::Dotfile;
        }
        return is_denied_secret_path(relative_path, on_disk) ? IndexRefusal::Secret : IndexRefusal::None;
    }

    IndexRefusal classify_content_for_index(std::string_view relative_path, std::string_view content)
    {
        if (has_hidden_component(relative_path))
        {
            return IndexRefusal::Dotfile;
        }
        return is_denied_secret_content(relative_path, content) ? IndexRefusal::Secret : IndexRefusal::None;
    }

    std::filesystem::path canonical_rules_root(const std::filesystem::path& root)
    {
        std::error_code ec;
        std::filesystem::path canonical = std::filesystem::weakly_canonical(root, ec);
        if (ec || canonical.empty())
        {
            return {};
        }
        return canonical.lexically_normal();
    }

    IndexRefusal classify_real_path_for_index(const std::filesystem::path& on_disk, const std::filesystem::path& canonical_root,
                                              std::string* real_relative)
    {
        if (canonical_root.empty())
        {
            return IndexRefusal::OutsideRoot;
        }
        std::error_code ec;
        const std::filesystem::path real = std::filesystem::weakly_canonical(on_disk, ec);
        if (ec || real.empty())
        {
            return IndexRefusal::OutsideRoot; // cannot prove where it really is: fail closed
        }
        const std::filesystem::path relative = real.lexically_normal().lexically_relative(canonical_root);
        if (relative.empty() || relative.is_absolute() || relative.has_root_name() ||
            relative.begin()->native() == std::filesystem::path("..").native() ||
            relative.native() == std::filesystem::path(".").native())
        {
            return IndexRefusal::OutsideRoot;
        }
        std::string generic = kaarne::utf8_string(relative);
        std::replace(generic.begin(), generic.end(), '\\', '/');
        if (real_relative != nullptr)
        {
            *real_relative = generic;
        }
        return classify_path_for_index(generic, real);
    }

    std::filesystem::path index_config_path(const std::filesystem::path& root)
    {
        return project_config_file(root, "index.json");
    }

    IndexConfigFile load_index_config(const std::filesystem::path& root, std::optional<int> max_depth_ceiling)
    {
        IndexConfigFile file;
        file.path = index_config_path(root);

        std::error_code exists_ec;
        if (!std::filesystem::exists(file.path, exists_ec) || exists_ec)
        {
            return file; // "missing" — silent
        }

        constexpr std::uintmax_t kMaxConfigBytes = 1024 * 1024;
        std::error_code size_ec;
        const auto size = std::filesystem::file_size(file.path, size_ec);
        if (size_ec || size > kMaxConfigBytes)
        {
            file.status = "invalid";
            file.error = size_ec ? "could not stat the file: " + size_ec.message() : "file is larger than 1 MB";
            return file;
        }
        std::ifstream in(file.path, std::ios::binary);
        if (!in)
        {
            file.status = "invalid";
            file.error = "could not open the file";
            return file;
        }
        std::ostringstream buffer;
        buffer << in.rdbuf();

        nlohmann::json parsed;
        try
        {
            parsed = nlohmann::json::parse(buffer.str());
        }
        catch (const nlohmann::json::exception& e)
        {
            file.status = "invalid";
            file.error = e.what();
            return file;
        }
        if (!parsed.is_object())
        {
            file.status = "invalid";
            file.error = "the top level is not a JSON object";
            return file;
        }
        if (auto version = parsed.find("version"); version != parsed.end())
        {
            if (!version->is_number_integer() || version->get<std::int64_t>() != kIndexConfigVersion)
            {
                file.status = "invalid";
                file.error = "unsupported \"version\" " + version->dump() + " (this build reads version " + std::to_string(kIndexConfigVersion) + ")";
                return file;
            }
        }
        file.status = "loaded";

        const auto read_string_array = [&](const char* key, bool extensions) -> std::optional<std::vector<std::string>> {
            auto it = parsed.find(key);
            if (it == parsed.end())
            {
                return std::nullopt;
            }
            if (!it->is_array())
            {
                append_error(file.error, std::string("\"") + key + "\" is not an array of strings — ignored");
                return std::nullopt;
            }
            std::vector<std::string> values;
            for (const auto& item : *it)
            {
                if (!item.is_string() || item.get<std::string>().empty() || (extensions && !item.get<std::string>().starts_with('.')))
                {
                    append_error(
                        file.error, std::string("\"") + key + "\" entry " + item.dump() +
                            (extensions ? " is not a dot-prefixed extension string (e.g. \".uid\")" : " is not a non-empty glob string") + " — ignored");
                    continue;
                }
                values.push_back(extensions ? to_lower(item.get<std::string>()) : item.get<std::string>());
            }
            return values;
        };
        file.exclude = read_string_array("exclude", false);
        file.exclude_extensions = read_string_array("excludeExtensions", true);

        if (auto depth = parsed.find("maxDepth"); depth != parsed.end())
        {
            if (depth->is_null())
            {
                file.max_depth_present = true;
            }
            else if (depth->is_number_integer() && depth->get<std::int64_t>() >= 0 &&
                     (!max_depth_ceiling || depth->get<std::int64_t>() <= *max_depth_ceiling))
            {
                file.max_depth_present = true;
                file.max_depth = static_cast<int>(depth->get<std::int64_t>());
            }
            else
            {
                append_error(
                    file.error, "\"maxDepth\" " + depth->dump() + " is not null or an integer from 0 to the index_max_depth setting" +
                        (max_depth_ceiling ? " (" + std::to_string(*max_depth_ceiling) + ")" : std::string{}) + " — ignored");
            }
        }

        if (auto depth_it = parsed.find("depth"); depth_it != parsed.end())
        {
            if (depth_it->is_string() && is_valid_index_depth(depth_it->get<std::string>()))
            {
                file.depth = depth_it->get<std::string>();
            }
            else
            {
                append_error(file.error, "\"depth\" " + depth_it->dump() + " is not \"full\" or \"declarations\" — ignored");
            }
        }

        if (auto nested = parsed.find("nested"); nested != parsed.end())
        {
            // The same parser the `nested` tool argument goes through.
            const auto entries = parse_nested_entries(nested->dump(), "index.json", file.error, file.refused_dot_entries);
            nlohmann::json kept = nlohmann::json::object();
            for (const auto& entry : entries)
            {
                kept[entry.path] = entry.link_repo.empty() ? nlohmann::json(entry.mode)
                                                           : nlohmann::json{{"mode", entry.mode}, {"repo", entry.link_repo}};
            }
            file.nested_json = kept.dump();
        }
        if (auto nested_default = parsed.find("nestedDefault"); nested_default != parsed.end() && !nested_default->is_null())
        {
            if (nested_default->is_string() && valid_nested_mode(nested_default->get<std::string>()))
            {
                file.nested_default = nested_default->get<std::string>();
            }
            else
            {
                append_error(file.error, "\"nestedDefault\" " + nested_default->dump() + " is not exclude|partial|full|link — ignored");
            }
        }
        if (auto by = parsed.find("writtenBy"); by != parsed.end() && by->is_string())
        {
            file.written_by = by->get<std::string>();
        }
        if (auto at = parsed.find("writtenAt"); at != parsed.end() && at->is_string())
        {
            file.written_at = at->get<std::string>();
        }
        return file;
    }

    namespace
    {
        // A `nested` key as a boundary path: '/' separators, no leading
        // "./", no trailing '/'.
        [[nodiscard]] std::string normalize_nested_key(std::string_view key)
        {
            std::string path(key);
            std::replace(path.begin(), path.end(), '\\', '/');
            while (path.starts_with("./"))
            {
                path.erase(0, 2);
            }
            while (!path.empty() && path.back() == '/')
            {
                path.pop_back();
            }
            return path;
        }
    } // namespace

    std::vector<NestedModeEntry> parse_nested_entries(
        std::string_view json_object_text, std::string_view source, std::string& errors, std::vector<std::string>& refused_dot)
    {
        std::vector<NestedModeEntry> entries;
        nlohmann::json parsed = nlohmann::json::parse(json_object_text, nullptr, false);
        if (parsed.is_discarded() || !parsed.is_object())
        {
            append_error(errors, "\"nested\" is not an object (or a mode string) — ignored");
            return entries;
        }
        for (const auto& [key, value] : parsed.items())
        {
            if (has_hidden_component(key))
            {
                refused_dot.push_back(key);
                continue;
            }
            const std::string path = normalize_nested_key(key);
            std::string mode;
            std::string link_repo;
            if (value.is_string())
            {
                mode = value.get<std::string>();
            }
            else if (value.is_object() && value.contains("mode") && value.at("mode").is_string())
            {
                mode = value.at("mode").get<std::string>();
                if (const auto repo = value.find("repo"); repo != value.end() && repo->is_string())
                {
                    link_repo = repo->get<std::string>();
                }
            }
            if (path.empty() || !valid_nested_mode(mode))
            {
                append_error(errors, "\"nested\" entry \"" + key + "\" has no valid mode (exclude|partial|full|link) — ignored");
                continue;
            }
            if (mode != "link")
            {
                link_repo.clear();
            }
            entries.push_back(NestedModeEntry{.path = path, .mode = mode, .link_repo = link_repo, .source = std::string(source)});
        }
        return entries;
    }

    NestedConfig resolve_nested_config(const IndexConfigArgs& args, const IndexConfigFile& file, bool first_onboarding)
    {
        NestedConfig nested;
        nested.default_mode = first_onboarding ? "exclude" : "full";
        nested.default_source = "default";

        std::vector<NestedModeEntry> argument_entries;
        if (args.nested_mode)
        {
            // One mode for every boundary. `link` names a repo per path, so
            // it cannot be a blanket mode.
            if (*args.nested_mode != "link" && valid_nested_mode(*args.nested_mode))
            {
                nested.default_mode = *args.nested_mode;
                nested.default_source = "argument";
                nested.argument_applies_to_all = true;
                return nested;
            }
            append_error(
                nested.argument_error, "`nested` \"" + *args.nested_mode +
                    "\" is not exclude|partial|full (a link needs an object entry {\"<path>\": {\"mode\":\"link\",\"repo\":\"ws/key\"}}) — ignored");
        }
        else if (args.nested_json)
        {
            argument_entries = parse_nested_entries(*args.nested_json, "argument", nested.argument_error, nested.argument_refused_dot);
        }

        if (file.nested_default)
        {
            nested.default_mode = *file.nested_default;
            nested.default_source = "index.json";
        }
        std::string ignored_errors; // index.json's were already reported by load_index_config
        std::vector<std::string> ignored_dot;
        auto file_entries = parse_nested_entries(file.nested_json, "index.json", ignored_errors, ignored_dot);
        nested.entries = std::move(argument_entries);
        for (auto& entry : file_entries)
        {
            const bool overridden = std::any_of(
                nested.entries.begin(), nested.entries.end(), [&](const NestedModeEntry& existing) { return existing.path == entry.path; });
            if (!overridden)
            {
                nested.entries.push_back(std::move(entry));
            }
        }
        return nested;
    }

    ResolvedNestedMode resolve_nested_mode(const NestedConfig& config, std::string_view path)
    {
        if (!config.argument_applies_to_all)
        {
            const std::string key = normalize_nested_key(path);
            for (const auto& entry : config.entries)
            {
                if (entry.path == key)
                {
                    return ResolvedNestedMode{.mode = entry.mode, .link_repo = entry.link_repo, .source = entry.source, .from_entry = true};
                }
            }
        }
        return ResolvedNestedMode{.mode = config.default_mode, .link_repo = {}, .source = config.default_source};
    }

    std::string depth_prefix_for_path(const std::string& path, const std::filesystem::path& absolute_base)
    {
        std::string prefix = absolute_base.empty()
            ? path
            : Storage::normalize_path(kaarne::utf8_string((absolute_base / kaarne::path_from_utf8(path)).lexically_normal()));
        if (prefix.empty() || prefix.back() != '/')
        {
            prefix += '/';
        }
        return prefix;
    }

    namespace
    {
        void add_depth_prefix(DepthPrefixes& out, const std::string& mode, const std::string& source, const std::string& path,
                              const std::filesystem::path& absolute_base)
        {
            if (mode == "partial")
            {
                out.declarations.push_back(depth_prefix_for_path(path, absolute_base));
            }
            else if (mode == "full" && source != "default")
            {
                out.full.push_back(depth_prefix_for_path(path, absolute_base));
            }
        }
    } // namespace

    DepthPrefixes resolve_depth_prefixes(
        const NestedConfig& config, const std::vector<std::string>* boundary_paths, const std::filesystem::path& absolute_base)
    {
        DepthPrefixes out;
        if (boundary_paths != nullptr)
        {
            for (const auto& path : *boundary_paths)
            {
                const ResolvedNestedMode resolved = resolve_nested_mode(config, path);
                add_depth_prefix(out, resolved.mode, resolved.source, normalize_nested_key(path), absolute_base);
            }
        }
        else if (!config.argument_applies_to_all)
        {
            for (const auto& entry : config.entries)
            {
                add_depth_prefix(out, entry.mode, entry.source, entry.path, absolute_base);
            }
        }
        return out;
    }

    std::string root_depth_prefix()
    {
        return {};
    }

    void add_root_depth_prefix(DepthPrefixes& prefixes, const IndexDepthChoice& depth)
    {
        if (depth.mode == "declarations")
        {
            prefixes.declarations.push_back(root_depth_prefix());
        }
        else if (depth.mode == "full" && depth.source != "default")
        {
            prefixes.full.push_back(root_depth_prefix());
        }
    }

    bool is_valid_index_depth(std::string_view depth)
    {
        return depth == "full" || depth == "declarations";
    }

    IndexDepthChoice resolve_index_depth(const IndexConfigArgs& args, const IndexConfigFile& file)
    {
        if (args.depth)
        {
            return IndexDepthChoice{.mode = *args.depth, .source = "argument"};
        }
        if (file.depth)
        {
            return IndexDepthChoice{.mode = *file.depth, .source = "index.json"};
        }
        return {};
    }

    DepthPrefixes resolve_depth_prefixes_for_repo(const std::filesystem::path& local_root, std::optional<int> max_depth_ceiling)
    {
        if (local_root.empty())
        {
            return {};
        }
        const IndexConfigFile file = load_index_config(local_root, max_depth_ceiling);
        if (file.status != "loaded")
        {
            return {};
        }
        const NestedConfig nested = resolve_nested_config(IndexConfigArgs{}, file, /*first_onboarding=*/false);
        DepthPrefixes out = resolve_depth_prefixes(nested, /*boundary_paths=*/nullptr);
        add_root_depth_prefix(out, resolve_index_depth(IndexConfigArgs{}, file));
        return out;
    }

    int depth_for_stored_path(std::string_view stored_path, const DepthPrefixes& prefixes)
    {
        // `best` doubles as "found": the root-wide prefix is the empty string
        // (length 0), which must still beat "no prefix matched".
        std::size_t best_length = 0;
        int best = -1;
        const auto consider = [&](const std::vector<std::string>& list, int value) {
            for (const auto& prefix : list)
            {
                if ((best < 0 || prefix.size() > best_length) && stored_path.starts_with(prefix))
                {
                    best_length = prefix.size();
                    best = value;
                }
            }
        };
        consider(prefixes.declarations, 1);
        consider(prefixes.full, 0);
        return best;
    }

    const std::vector<std::string>& godot_preset_exclude_extensions()
    {
        static const std::vector<std::string> kGodot = {".uid", ".import"};
        return kGodot;
    }

    EffectiveIndexConfig resolve_index_config(const IndexConfigArgs& args, IndexConfigFile file, bool godot_detected, bool first_onboarding)
    {
        EffectiveIndexConfig config;
        config.nested = resolve_nested_config(args, file, first_onboarding);
        if (godot_detected)
        {
            config.preset = "godot";
        }

        if (args.exclude)
        {
            config.exclude = *args.exclude;
            config.exclude_source = "argument";
        }
        else if (file.exclude)
        {
            config.exclude = *file.exclude;
            config.exclude_source = "index.json";
        }

        if (args.exclude_extensions)
        {
            for (const auto& extension : *args.exclude_extensions)
            {
                config.exclude_extensions.push_back(to_lower(extension));
            }
            config.exclude_extensions_source = "argument";
        }
        else if (file.exclude_extensions)
        {
            config.exclude_extensions = *file.exclude_extensions;
            config.exclude_extensions_source = "index.json";
        }
        else if (godot_detected)
        {
            config.exclude_extensions = godot_preset_exclude_extensions();
            config.exclude_extensions_source = "preset:godot";
        }

        if (args.max_depth)
        {
            config.max_depth = args.max_depth;
            config.max_depth_source = "argument";
        }
        else if (file.max_depth_present)
        {
            config.max_depth = file.max_depth;
            config.max_depth_source = "index.json";
        }

        const IndexDepthChoice depth = resolve_index_depth(args, file);
        config.depth = depth.mode;
        config.depth_source = depth.source;

        config.file = std::move(file);
        return config;
    }

    bool is_excluded_by_extension(const EffectiveIndexConfig& config, std::string_view relative_path)
    {
        if (config.exclude_extensions.empty())
        {
            return false;
        }
        const std::string extension = last_extension(base_name(relative_path));
        if (extension.empty())
        {
            return false;
        }
        return std::find(config.exclude_extensions.begin(), config.exclude_extensions.end(), extension) != config.exclude_extensions.end();
    }

    bool is_excluded_by_glob(const EffectiveIndexConfig& config, std::string_view relative_path)
    {
        return std::any_of(config.exclude.begin(), config.exclude.end(), [&](const std::string& pattern) { return glob_match(pattern, relative_path); });
    }

    std::string render_index_config(
        const EffectiveIndexConfig& config, const std::optional<int>& explicit_max_depth, std::string_view written_by, std::string_view written_at)
    {
        nlohmann::ordered_json body;
        body["version"] = kIndexConfigVersion;
        body["exclude"] = config.exclude;
        body["excludeExtensions"] = config.exclude_extensions;
        // What this run applied, so the next run (which reads this file
        // with no argument) keeps the same nested files.
        nlohmann::ordered_json nested = nlohmann::ordered_json::object();
        if (!config.nested.argument_applies_to_all)
        {
            for (const auto& entry : config.nested.entries)
            {
                nested[entry.path] = entry.link_repo.empty() ? nlohmann::ordered_json(entry.mode)
                                                             : nlohmann::ordered_json{{"mode", entry.mode}, {"repo", entry.link_repo}};
            }
        }
        body["nested"] = nested;
        body["nestedDefault"] = config.nested.default_mode;
        // Only a non-default depth is recorded: a written "full" would later read
        // back as an EXPLICIT full and upgrade stored declarations files.
        if (config.depth != "full")
        {
            body["depth"] = config.depth;
        }
        body["maxDepth"] = explicit_max_depth ? nlohmann::ordered_json(*explicit_max_depth) : nlohmann::ordered_json(nullptr);
        body["writtenBy"] = std::string(written_by);
        body["writtenAt"] = std::string(written_at);
        return body.dump(2) + "\n";
    }

    std::expected<bool, std::string> write_index_config_if_absent(const std::filesystem::path& root, std::string_view body)
    {
        const std::filesystem::path path = index_config_path(root);
        std::error_code exists_ec;
        if (std::filesystem::exists(path, exists_ec))
        {
            return false; // the user's file — never overwritten
        }
        if (exists_ec)
        {
            return std::unexpected("could not check " + kaarne::utf8_string(path) + ": " + exists_ec.message());
        }
        std::error_code dir_ec;
        std::filesystem::create_directories(path.parent_path(), dir_ec);
        if (dir_ec)
        {
            return std::unexpected("could not create " + kaarne::utf8_string(path.parent_path()) + ": " + dir_ec.message());
        }
        {
            std::ofstream out(path, std::ios::binary | std::ios::trunc);
            if (!out)
            {
                return std::unexpected("could not open " + kaarne::utf8_string(path) + " for writing");
            }
            out.write(body.data(), static_cast<std::streamsize>(body.size()));
            if (!out)
            {
                return std::unexpected("could not write " + kaarne::utf8_string(path));
            }
        }
        return true;
    }
} // namespace kaarne::Indexing
