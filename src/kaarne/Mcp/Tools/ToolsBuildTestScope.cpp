// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Mcp/Tools/ToolsBuildTestScope.hpp"

#include "kaarne/Orchestrator/Worktree.hpp"
#include "kaarne/Utf8Path.hpp"

#include <algorithm>
#include <cctype>
#include <fstream>
#include <sstream>
#include <system_error>

// See the header
// and docs/build-test-scopes.md.

namespace kaarne::Mcp::Tools::TestScope
{
    namespace
    {
        [[nodiscard]] bool ends_with(std::string_view text, std::string_view suffix)
        {
            return text.size() >= suffix.size() && text.substr(text.size() - suffix.size()) == suffix;
        }

        [[nodiscard]] std::string base_name(std::string_view path)
        {
            const auto slash = path.find_last_of("/\\");
            return std::string(slash == std::string_view::npos ? path : path.substr(slash + 1));
        }

        [[nodiscard]] std::string stem_of(std::string_view path)
        {
            std::string base = base_name(path);
            if (const auto dot = base.find_last_of('.'); dot != std::string::npos)
            {
                base.resize(dot);
            }
            return base;
        }

        [[nodiscard]] std::string forward_slashes(std::string text)
        {
            std::replace(text.begin(), text.end(), '\\', '/');
            while (text.starts_with("./"))
            {
                text.erase(0, 2);
            }
            return text;
        }

        // A direct child of tests/ that is a test translation unit.
        [[nodiscard]] bool is_test_file_name(std::string_view name)
        {
            return ends_with(name, ".cpp") && name != "main.cpp" && name != "main_known_flaky.cpp";
        }

        void add_unique(std::vector<std::string>& into, const std::string& value)
        {
            if (std::find(into.begin(), into.end(), value) == into.end())
            {
                into.push_back(value);
            }
        }

        // `#include "x"` targets of one source, in order, without duplicates.
        // Line-based: an optional indent, '#', optional blanks, `include`,
        // blanks, a double-quoted path. Angle-bracket includes are system /
        // third-party headers and never name a repo file.
        [[nodiscard]] std::vector<std::string> quoted_includes(std::string_view text)
        {
            std::vector<std::string> out;
            std::size_t pos = 0;
            while (pos < text.size())
            {
                const std::size_t nl = text.find('\n', pos);
                std::string_view line = text.substr(pos, (nl == std::string_view::npos ? text.size() : nl) - pos);
                pos = nl == std::string_view::npos ? text.size() : nl + 1;
                std::size_t i = 0;
                // A UTF-8 BOM on the first line.
                if (line.size() >= 3 && static_cast<unsigned char>(line[0]) == 0xEF && static_cast<unsigned char>(line[1]) == 0xBB &&
                    static_cast<unsigned char>(line[2]) == 0xBF)
                {
                    i = 3;
                }
                while (i < line.size() && (line[i] == ' ' || line[i] == '\t'))
                {
                    ++i;
                }
                if (i >= line.size() || line[i] != '#')
                {
                    continue;
                }
                ++i;
                while (i < line.size() && (line[i] == ' ' || line[i] == '\t'))
                {
                    ++i;
                }
                if (line.substr(i, 7) != "include")
                {
                    continue;
                }
                i += 7;
                while (i < line.size() && (line[i] == ' ' || line[i] == '\t'))
                {
                    ++i;
                }
                if (i >= line.size() || line[i] != '"')
                {
                    continue;
                }
                const std::size_t close = line.find('"', i + 1);
                if (close == std::string_view::npos || close == i + 1)
                {
                    continue;
                }
                add_unique(out, forward_slashes(std::string(line.substr(i + 1, close - i - 1))));
            }
            return out;
        }

        [[nodiscard]] std::string join(const std::vector<std::string>& items, std::string_view sep)
        {
            std::string out;
            for (const auto& item : items)
            {
                if (!out.empty())
                {
                    out += sep;
                }
                out += item;
            }
            return out;
        }

        [[nodiscard]] std::string trim(std::string text)
        {
            while (!text.empty() && std::isspace(static_cast<unsigned char>(text.back())))
            {
                text.pop_back();
            }
            std::size_t start = 0;
            while (start < text.size() && std::isspace(static_cast<unsigned char>(text[start])))
            {
                ++start;
            }
            return text.substr(start);
        }

        [[nodiscard]] bool is_full_sha(std::string_view text)
        {
            return text.size() == 40 && std::all_of(text.begin(), text.end(), [](char c) { return std::isxdigit(static_cast<unsigned char>(c)) != 0; });
        }

        // `-z` output of git: NUL-separated records. run_git_bounded combines
        // stdout and stderr, so a stderr line (a CRLF warning, a hint) can
        // share the buffer: a record holding a newline, or starting with
        // git's own message prefixes, is not a path.
        [[nodiscard]] std::vector<std::string> split_z_paths(const std::string& output)
        {
            std::vector<std::string> out;
            std::size_t pos = 0;
            while (pos < output.size())
            {
                const std::size_t nul = output.find('\0', pos);
                const std::size_t end = nul == std::string::npos ? output.size() : nul;
                std::string record = output.substr(pos, end - pos);
                pos = end + 1;
                if (record.empty() || record.find('\n') != std::string::npos || record.find('\r') != std::string::npos ||
                    record.starts_with("warning: ") || record.starts_with("fatal: ") || record.starts_with("hint: ") || record.starts_with("error: "))
                {
                    continue;
                }
                out.push_back(forward_slashes(std::move(record)));
            }
            return out;
        }

        // Every git call here: no CRLF chatter on stderr, raw (unquoted) paths.
        [[nodiscard]] std::vector<std::string> git_args(std::initializer_list<std::string> args)
        {
            std::vector<std::string> out{"-c", "core.safecrlf=false", "-c", "core.quotepath=false"};
            out.insert(out.end(), args.begin(), args.end());
            return out;
        }
    } // namespace

    std::optional<Kind> kind_from_name(std::string_view text)
    {
        if (text == "quick")
        {
            return Kind::Quick;
        }
        if (text == "touched")
        {
            return Kind::Touched;
        }
        if (text == "cases")
        {
            return Kind::Cases;
        }
        if (text == "area")
        {
            return Kind::Area;
        }
        return std::nullopt;
    }

    std::optional<Kind> parse_kind(std::string_view text)
    {
        // Every recorded scope name is a submittable one: the area runner exists (run_scoped_test_job, ToolsBuild.cpp).
        return kind_from_name(text);
    }

    std::string_view to_string(Kind kind)
    {
        switch (kind)
        {
        case Kind::Quick:
            return "quick";
        case Kind::Touched:
            return "touched";
        case Kind::Cases:
            return "cases";
        case Kind::Area:
            return "area";
        case Kind::Full:
            break;
        }
        return "full";
    }

    std::string target_for(Kind kind)
    {
        return std::string(kTargetPrefix) + std::string(to_string(kind));
    }

    Kind kind_from_targets(std::string_view action, const std::vector<std::string>& targets)
    {
        if (action != "test")
        {
            return Kind::Full;
        }
        for (const auto& target : targets)
        {
            if (target.starts_with(kTargetPrefix))
            {
                if (const auto kind = kind_from_name(std::string_view(target).substr(kTargetPrefix.size())))
                {
                    return *kind;
                }
            }
        }
        return Kind::Full;
    }

    Kind kind_from_targets_json(std::string_view action, std::string_view targets_json)
    {
        if (action != "test" || targets_json.empty())
        {
            return Kind::Full;
        }
        const auto parsed = nlohmann::json::parse(targets_json, /*cb=*/nullptr, /*allow_exceptions=*/false);
        std::vector<std::string> targets;
        if (parsed.is_array())
        {
            for (const auto& target : parsed)
            {
                if (target.is_string())
                {
                    targets.push_back(target.get<std::string>());
                }
            }
        }
        return kind_from_targets(action, targets);
    }

    std::string cases_target_for(std::string_view pattern)
    {
        return std::string(kCasesTargetPrefix) + std::string(pattern);
    }

    std::string cases_from_targets(std::string_view action, const std::vector<std::string>& targets)
    {
        if (kind_from_targets(action, targets) != Kind::Cases)
        {
            return {};
        }
        for (const auto& target : targets)
        {
            if (target.starts_with(kCasesTargetPrefix))
            {
                return target.substr(kCasesTargetPrefix.size());
            }
        }
        return {};
    }

    std::string cases_from_targets_json(std::string_view action, std::string_view targets_json)
    {
        if (action != "test" || targets_json.empty())
        {
            return {};
        }
        const auto parsed = nlohmann::json::parse(targets_json, /*cb=*/nullptr, /*allow_exceptions=*/false);
        std::vector<std::string> targets;
        if (parsed.is_array())
        {
            for (const auto& target : parsed)
            {
                if (target.is_string())
                {
                    targets.push_back(target.get<std::string>());
                }
            }
        }
        return cases_from_targets(action, targets);
    }

    std::string cases_repeat_target_for(int repeat)
    {
        return std::string(kCasesRepeatTargetPrefix) + std::to_string(repeat);
    }

    int cases_repeat_from_targets(std::string_view action, const std::vector<std::string>& targets)
    {
        if (kind_from_targets(action, targets) != Kind::Cases)
        {
            return 1;
        }
        for (const auto& target : targets)
        {
            if (target.starts_with(kCasesRepeatTargetPrefix))
            {
                const std::string digits = target.substr(kCasesRepeatTargetPrefix.size());
                if (digits.size() == 1 && digits[0] >= '1' && digits[0] <= static_cast<char>('0' + kMaxCasesRepeat))
                {
                    return digits[0] - '0';
                }
            }
        }
        return 1;
    }

    int cases_repeat_from_targets_json(std::string_view action, std::string_view targets_json)
    {
        if (action != "test" || targets_json.empty())
        {
            return 1;
        }
        const auto parsed = nlohmann::json::parse(targets_json, /*cb=*/nullptr, /*allow_exceptions=*/false);
        std::vector<std::string> targets;
        if (parsed.is_array())
        {
            for (const auto& target : parsed)
            {
                if (target.is_string())
                {
                    targets.push_back(target.get<std::string>());
                }
            }
        }
        return cases_repeat_from_targets(action, targets);
    }

    std::string validate_cases_pattern(std::string_view pattern)
    {
        if (pattern.empty())
        {
            return "`cases` must not be empty";
        }
        if (pattern.size() > kMaxCasesPatternBytes)
        {
            return "`cases` is longer than " + std::to_string(kMaxCasesPatternBytes) + " bytes";
        }
        if (pattern.front() == '-')
        {
            return "`cases` must not start with '-' (it is a case-name pattern, not a test-binary option)";
        }
        // G1 tightening: every comma-separated element is only '*', '?' and spaces (a space is sent as '?'), so
        // the pattern matches everything (`*`, `*?*`, `* *`, `**,?*`); an empty element counts as wildcard-only.
        bool only_wildcards = true;
        for (const unsigned char c : pattern)
        {
            if (c < 0x20 || c == 0x7f)
            {
                return "`cases` must not contain a control character (CR/LF/TAB/NUL ...)";
            }
            if (c == '"')
            {
                return "`cases` must not contain a double quote";
            }
            if (c != '*' && c != '?' && c != ' ' && c != ',')
            {
                only_wildcards = false;
            }
        }
        if (only_wildcards)
        {
            return "`cases` must name cases: a wildcard-only pattern (\"*\") selects the whole suite -- an unattested full run";
        }
        return {};
    }

    std::string cases_step_args(std::string_view pattern)
    {
        std::string token = "-tc=";
        for (const unsigned char c : pattern)
        {
            token += c == ' ' ? '?' : (c > 127 ? '*' : static_cast<char>(c));
        }
        return token + " " + std::string(kFilteredRunMarker);
    }

    std::string base_target_for(std::string_view base_sha)
    {
        return std::string(kBaseTargetPrefix) + std::string(base_sha);
    }

    std::string base_from_targets(std::string_view action, const std::vector<std::string>& targets)
    {
        if (kind_from_targets(action, targets) == Kind::Full)
        {
            return {};
        }
        for (const auto& target : targets)
        {
            if (target.starts_with(kBaseTargetPrefix))
            {
                return target.substr(kBaseTargetPrefix.size());
            }
        }
        return {};
    }

    std::string base_from_targets_json(std::string_view action, std::string_view targets_json)
    {
        if (action != "test" || targets_json.empty())
        {
            return {};
        }
        const auto parsed = nlohmann::json::parse(targets_json, /*cb=*/nullptr, /*allow_exceptions=*/false);
        std::vector<std::string> targets;
        if (parsed.is_array())
        {
            for (const auto& target : parsed)
            {
                if (target.is_string())
                {
                    targets.push_back(target.get<std::string>());
                }
            }
        }
        return base_from_targets(action, targets);
    }

    namespace
    {
        // The strings of a targets_json array; [] for anything that is not one (malformed JSON included).
        [[nodiscard]] std::vector<std::string> targets_of_json(std::string_view targets_json)
        {
            std::vector<std::string> targets;
            if (targets_json.empty())
            {
                return targets;
            }
            const auto parsed = nlohmann::json::parse(targets_json, /*cb=*/nullptr, /*allow_exceptions=*/false);
            if (parsed.is_array())
            {
                for (const auto& target : parsed)
                {
                    if (target.is_string())
                    {
                        targets.push_back(target.get<std::string>());
                    }
                }
            }
            return targets;
        }
    } // namespace

    std::optional<AreaDepth> parse_area_depth(std::string_view text)
    {
        if (text == "quick")
        {
            return AreaDepth::Quick;
        }
        if (text == "all")
        {
            return AreaDepth::All;
        }
        return std::nullopt;
    }

    std::string_view to_string(AreaDepth depth)
    {
        return depth == AreaDepth::All ? "all" : "quick";
    }

    std::vector<std::string> area_targets(std::string_view area_id, AreaDepth depth, std::string_view base_sha)
    {
        std::vector<std::string> out{target_for(Kind::Area), std::string(kAreaTargetPrefix) + std::string(area_id),
            std::string(kDepthTargetPrefix) + std::string(to_string(depth))};
        if (!base_sha.empty())
        {
            out.push_back(base_target_for(base_sha));
        }
        return out;
    }

    std::string area_from_targets(std::string_view action, const std::vector<std::string>& targets)
    {
        if (kind_from_targets(action, targets) != Kind::Area)
        {
            return {};
        }
        for (const auto& target : targets)
        {
            if (target.starts_with(kAreaTargetPrefix))
            {
                return target.substr(kAreaTargetPrefix.size());
            }
        }
        return {};
    }

    std::string area_from_targets_json(std::string_view action, std::string_view targets_json)
    {
        if (action != "test")
        {
            return {};
        }
        return area_from_targets(action, targets_of_json(targets_json));
    }

    AreaDepth area_depth_from_targets(std::string_view action, const std::vector<std::string>& targets)
    {
        if (kind_from_targets(action, targets) != Kind::Area)
        {
            return AreaDepth::Quick;
        }
        for (const auto& target : targets)
        {
            if (target.starts_with(kDepthTargetPrefix))
            {
                return parse_area_depth(std::string_view(target).substr(kDepthTargetPrefix.size())).value_or(AreaDepth::Quick);
            }
        }
        return AreaDepth::Quick;
    }

    AreaDepth area_depth_from_targets_json(std::string_view action, std::string_view targets_json)
    {
        if (action != "test")
        {
            return AreaDepth::Quick;
        }
        return area_depth_from_targets(action, targets_of_json(targets_json));
    }

    std::string validate_area_id(std::string_view id)
    {
        if (id.empty())
        {
            return "`area` must not be empty";
        }
        if (id.size() > kMaxAreaIdBytes)
        {
            return "`area` is longer than " + std::to_string(kMaxAreaIdBytes) + " bytes";
        }
        const auto lower_or_digit = [](char c) { return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9'); };
        if (!lower_or_digit(id.front()) || !std::all_of(id.begin(), id.end(), [&](char c) { return lower_or_digit(c) || c == '-'; }))
        {
            return "`area` must be an area id: [a-z0-9][a-z0-9-]* (at most " + std::to_string(kMaxAreaIdBytes) + " bytes)";
        }
        return {};
    }

    const std::vector<Hub>& hubs()
    {
        // Reviewed list (each selects 481-658 s
        // of concurrent cases through its include fan-out). `own` is the
        // module's own test file; Database's lives in transaction_test.cpp and
        // Schema's in schema_migration_test.cpp (no <stem>_test.cpp exists).
        static const std::vector<Hub> kHubs = {
            {"Server", {"server_test.cpp"}},
            {"AgentSessionStore", {"agent_session_store_test.cpp"}},
            {"Worktree", {"worktree_test.cpp"}},
            {"Database", {"transaction_test.cpp"}},
            {"Schema", {"schema_migration_test.cpp"}},
            {"GateAttestationStore", {"gate_attestation_store_test.cpp"}},
        };
        return kHubs;
    }

    std::string own_test_file_name(std::string_view stem)
    {
        std::string out;
        for (std::size_t i = 0; i < stem.size(); ++i)
        {
            const char c = stem[i];
            const bool upper = std::isupper(static_cast<unsigned char>(c)) != 0;
            if (upper && i > 0)
            {
                const char prev = stem[i - 1];
                if (std::islower(static_cast<unsigned char>(prev)) != 0 || std::isdigit(static_cast<unsigned char>(prev)) != 0)
                {
                    out += '_';
                }
            }
            out += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        }
        return out + "_test.cpp";
    }

    ImpactMap build_impact_map(const std::vector<TestSource>& sources, const std::function<bool(const std::string&)>& repo_file_exists)
    {
        ImpactMap map;
        for (const auto& source : sources)
        {
            if (!is_test_file_name(source.file))
            {
                continue;
            }
            map.test_files.insert(source.file);
            if (source.text.find("description(\"exclusive") != std::string::npos)
            {
                map.exclusive_test_files.insert(source.file);
            }
            auto& includes = map.includes_by_test[source.file];
            for (const auto& include : quoted_includes(source.text))
            {
                // A test's quoted include resolves against src/ ("kaarne/...")
                // or tests/ ("support/..."), the two include roots the test
                // target uses.
                for (const std::string candidate : {"src/" + include, "tests/" + include})
                {
                    if (repo_file_exists(candidate))
                    {
                        add_unique(includes, candidate);
                        map.tests_by_include[candidate].insert(source.file);
                    }
                }
            }
        }
        return map;
    }

    ImpactMap build_impact_map_from_tree(const std::filesystem::path& repo_root)
    {
        std::vector<TestSource> sources;
        std::error_code ec;
        const std::filesystem::path tests_dir = repo_root / "tests";
        for (auto it = std::filesystem::directory_iterator(tests_dir, ec); !ec && it != std::filesystem::directory_iterator(); it.increment(ec))
        {
            std::error_code type_ec;
            if (!it->is_regular_file(type_ec) || type_ec)
            {
                continue;
            }
            const std::string name = kaarne::utf8_string(it->path().filename());
            if (!is_test_file_name(name))
            {
                continue;
            }
            std::ifstream in(it->path(), std::ios::binary);
            std::ostringstream text;
            text << in.rdbuf();
            sources.push_back(TestSource{name, text.str()});
        }
        std::sort(sources.begin(), sources.end(), [](const TestSource& a, const TestSource& b) { return a.file < b.file; });
        return build_impact_map(sources, [&repo_root](const std::string& relative) {
            std::error_code exists_ec;
            return std::filesystem::is_regular_file(repo_root / kaarne::path_from_utf8(relative), exists_ec) && !exists_ec;
        });
    }

    nlohmann::json impact_map_json(const ImpactMap& map)
    {
        nlohmann::json includes = nlohmann::json::object();
        for (const auto& [test, files] : map.includes_by_test)
        {
            includes[test] = files;
        }
        return nlohmann::json{
            {"testFiles", map.test_files.size()},
            {"exclusiveTestFiles", map.exclusive_test_files},
            {"includesByTest", includes},
        };
    }

    namespace
    {
        // "web/" = only paths below it; "x" = x itself or anything below x/.
        bool path_matches_entry(std::string_view path, std::string entry)
        {
            entry = forward_slashes(std::move(entry));
            if (entry.empty())
            {
                return false;
            }
            if (entry.back() == '/')
            {
                return path.starts_with(entry);
            }
            return path == entry || (path.starts_with(entry) && path.size() > entry.size() && path[entry.size()] == '/');
        }
    } // namespace

    bool path_is_web(std::string_view path, const WebPaths& web)
    {
        const auto matches = [path](const std::string& entry) { return path_matches_entry(path, entry); };
        if (!std::any_of(web.paths.begin(), web.paths.end(), matches))
        {
            return false;
        }
        return !std::any_of(web.exclude.begin(), web.exclude.end(), matches);
    }

    bool path_is_desktop(std::string_view path, const std::vector<std::string>& desktop_paths)
    {
        return std::any_of(desktop_paths.begin(), desktop_paths.end(), [path](const std::string& entry) { return path_matches_entry(path, entry); });
    }

    Selection select(Kind kind, const std::vector<std::string>& changed_paths, const ImpactMap& map, const WebPaths& web,
        const std::vector<std::string>& desktop_paths)
    {
        Selection out;
        out.kind = kind;
        for (const auto& raw : changed_paths)
        {
            const std::string path = forward_slashes(raw);
            if (path.empty() || std::find(out.changed_paths.begin(), out.changed_paths.end(), path) != out.changed_paths.end())
            {
                continue;
            }
            out.changed_paths.push_back(path);
            ChangeRule change{.path = path};

            if (path_is_web(path, web))
            {
                change.kind = "web";
                change.rule = "web-phase";
                out.web_touched = true;
                out.web_files.push_back(path);
                out.changes.push_back(std::move(change));
                continue;
            }

            if (path_is_desktop(path, desktop_paths))
            {
                change.kind = "desktop";
                change.rule = "desktop-phase";
                out.desktop_touched = true;
                out.desktop_files.push_back(path);
                out.changes.push_back(std::move(change));
                continue;
            }

            const bool under_tests = path.starts_with("tests/");
            const bool under_src = path.starts_with("src/");
            const std::string name = base_name(path);
            const bool direct_test_child = under_tests && path.find('/', 6) == std::string::npos;
            const bool header = ends_with(path, ".hpp") || ends_with(path, ".h");
            const bool cpp = ends_with(path, ".cpp");

            if (direct_test_child && cpp)
            {
                change.kind = "test";
                if (kind != Kind::Touched)
                {
                    change.rule = "quick-scope";
                }
                else if (map.test_files.contains(name))
                {
                    change.rule = "direct";
                    change.tests.push_back(name);
                    add_unique(out.touched_test_files, name);
                    add_unique(out.impacted_test_files, name);
                    if (map.exclusive_test_files.contains(name))
                    {
                        add_unique(out.exclusive_test_files, name);
                    }
                }
                else
                {
                    change.rule = "q-only"; // main.cpp, a deleted test file
                }
                out.changes.push_back(std::move(change));
                continue;
            }

            if ((under_src && (header || cpp)) || (under_tests && !direct_test_child && header && !path.starts_with("tests/fixtures/")))
            {
                change.kind = under_src ? "src" : "test-support";
                if (kind != Kind::Touched)
                {
                    change.rule = "quick-scope";
                    out.changes.push_back(std::move(change));
                    continue;
                }
                // The module's header: X.cpp -> X.hpp beside it.
                const std::string module_header = cpp ? path.substr(0, path.size() - 4) + ".hpp" : path;
                const std::string stem = stem_of(path);
                const auto own_existing = [&](const std::vector<std::string>& candidates) {
                    std::vector<std::string> own;
                    for (const auto& candidate : candidates)
                    {
                        if (map.test_files.contains(candidate))
                        {
                            add_unique(own, candidate);
                        }
                    }
                    return own;
                };
                const auto hub = std::find_if(hubs().begin(), hubs().end(), [&](const Hub& h) { return h.stem == stem; });
                if (under_src && hub != hubs().end())
                {
                    std::vector<std::string> candidates;
                    for (const auto own : hub->own)
                    {
                        candidates.emplace_back(own);
                    }
                    change.rule = "hub";
                    change.tests = own_existing(candidates);
                }
                else
                {
                    std::vector<std::string> tests;
                    if (const auto it = map.tests_by_include.find(module_header); it != map.tests_by_include.end())
                    {
                        tests.assign(it->second.begin(), it->second.end());
                    }
                    const std::vector<std::string> own = under_src ? own_existing({own_test_file_name(stem)}) : std::vector<std::string>{};
                    for (const auto& file : own)
                    {
                        add_unique(tests, file);
                    }
                    if (tests.size() > kMaxImpactedTestFilesPerChange)
                    {
                        change.rule = "fan-out-cap";
                        change.tests = own;
                    }
                    else if (tests.empty())
                    {
                        change.rule = "no-test-include";
                    }
                    else
                    {
                        change.rule = "include-map";
                        change.tests = std::move(tests);
                    }
                }
                for (const auto& file : change.tests)
                {
                    add_unique(out.impacted_test_files, file);
                }
                out.changes.push_back(std::move(change));
                continue;
            }

            change.kind = "other";
            change.rule = "q-only";
            out.changes.push_back(std::move(change));
        }
        std::sort(out.touched_test_files.begin(), out.touched_test_files.end());
        std::sort(out.impacted_test_files.begin(), out.impacted_test_files.end());
        std::sort(out.exclusive_test_files.begin(), out.exclusive_test_files.end());
        return out;
    }

    nlohmann::json selection_json(const Selection& selection)
    {
        nlohmann::json changes = nlohmann::json::array();
        for (const auto& change : selection.changes)
        {
            changes.push_back(nlohmann::json{{"path", change.path}, {"kind", change.kind}, {"rule", change.rule}, {"tests", change.tests}});
        }
        return nlohmann::json{
            {"scope", std::string(to_string(selection.kind))},
            {"quickTag", "KAARNE_QUICK"},
            {"changedPaths", selection.changed_paths.size()},
            {"changes", changes},
            {"touchedTestFiles", selection.touched_test_files},
            {"impactedTestFiles", selection.impacted_test_files},
            {"exclusiveTestFiles", selection.exclusive_test_files},
            {"webTouched", selection.web_touched},
            {"webFiles", selection.web_files},
            {"desktopTouched", selection.desktop_touched},
            {"desktopFiles", selection.desktop_files},
            {"hubs", [] {
                 nlohmann::json out = nlohmann::json::array();
                 for (const auto& hub : hubs())
                 {
                     out.push_back(std::string(hub.stem));
                 }
                 return out;
             }()},
            {"maxImpactedTestFilesPerChange", kMaxImpactedTestFilesPerChange},
        };
    }

    bool path_always_outside_areas(std::string_view raw)
    {
        const std::string path = forward_slashes(std::string(raw));
        if (path.starts_with("tests/support/") || path.starts_with("tests/fixtures/"))
        {
            return true;
        }
        if (path == ".kaarne/build.json")
        {
            return true;
        }
        // The test program (tests/main.cpp, tests/main_known_flaky.cpp): not tests, and it decides what every run selects.
        return path.starts_with("tests/main") && path.find('/', 6) == std::string::npos && ends_with(path, ".cpp");
    }

    nlohmann::json area_selection_json(const AreaSelection& selection)
    {
        nlohmann::json out{
            {"scope", std::string(to_string(Kind::Area))},
            {"area", selection.area_id},
            {"depth", std::string(to_string(selection.depth))},
            {"refusal", selection.refusal.empty() ? nlohmann::json(nullptr) : nlohmann::json(selection.refusal)},
            {"changedPaths", selection.changed_paths.size()},
            {"outside", selection.outside},
            {"concurrentFiles", selection.concurrent_files},
            {"changedTestFiles", selection.changed_test_files},
            {"listIncomplete", selection.list_incomplete},
            {"exclusiveTestFiles", selection.exclusive_test_files},
            {"guards", selection.guards},
        };
        if (selection.refusal.empty())
        {
            out["includeMap"] = selection_json(selection.touched);
        }
        return out;
    }

    std::string area_refusal_text(const AreaSelection& selection)
    {
        const std::string head = "area run area=" + selection.area_id + ": refused (" + selection.refusal + ") -- ";
        if (selection.refusal == kAreaEmptyDiffReason)
        {
            return head + "the diff is empty: there is no change to judge, and a lane record for no change is meaningless";
        }
        if (selection.refusal == kAreaUnknownReason)
        {
            return head + "the area list has no area \"" + selection.area_id + "\"";
        }
        if (selection.refusal == kAreaOutsideReason)
        {
            std::string text = head + std::to_string(selection.outside.size()) + " changed file(s) are outside the area:";
            for (std::size_t i = 0; i < selection.outside.size() && i < kMaxOutsideFilesNamed; ++i)
            {
                text += "\n  " + selection.outside[i];
            }
            if (selection.outside.size() > kMaxOutsideFilesNamed)
            {
                text += "\n  ... and " + std::to_string(selection.outside.size() - kMaxOutsideFilesNamed) + " more";
            }
            text += "\nuse scope=touched (an area run judges only a change inside its area; tests/support/**, tests/fixtures/**, "
                    "tests/main.cpp, the area list and .kaarne/build.json are outside every area)";
            return text;
        }
        return {};
    }

    std::string area_step_args(
        std::string_view concurrent_args, AreaDepth depth, const std::vector<std::string>& files, const std::vector<std::string>& guards)
    {
        std::string args = trim(std::string(concurrent_args));
        args += (args.empty() ? "" : " ");
        args += depth == AreaDepth::All ? "--kaarne-files=" : "--kaarne-quick-of=";
        args += join(files, ",");
        std::vector<std::string> patterns;
        for (const auto& guard : guards)
        {
            std::string pattern;
            for (const unsigned char c : guard)
            {
                pattern += (c <= ' ' || c == 0x7f || c == '"') ? '?' : (c > 127 ? '*' : static_cast<char>(c));
            }
            if (!pattern.empty())
            {
                patterns.push_back(std::move(pattern));
            }
        }
        if (!patterns.empty())
        {
            args += " --kaarne-guards=" + join(patterns, ",");
        }
        args += " ";
        args += kFilteredRunMarker;
        return args;
    }

    std::string quick_step_args(std::string_view concurrent_args, const std::vector<std::string>& impacted_test_files)
    {
        std::string args = trim(std::string(concurrent_args));
        args += (args.empty() ? "" : " ");
        args += "--kaarne-quick";
        if (!impacted_test_files.empty())
        {
            args += " --kaarne-files=" + join(impacted_test_files, ",");
        }
        args += " ";
        args += kFilteredRunMarker;
        return args;
    }

    std::string exclusive_step_filter_token(const std::vector<std::string>& exclusive_test_files)
    {
        std::vector<std::string> patterns;
        for (const auto& file : exclusive_test_files)
        {
            // doctest matches -sf against the case's __FILE__ ('\' on
            // Windows, '/' elsewhere); the separator keeps "build_test.cpp"
            // from also matching "tools_build_test.cpp".
            patterns.push_back("*\\" + file);
            patterns.push_back("*/" + file);
        }
        return "-sf=" + join(patterns, ",");
    }

    std::vector<std::string> selection_flag_tokens(const std::vector<std::string>& exclusive_test_files)
    {
        std::vector<std::string> tokens{std::string(kFilteredRunMarker)};
        if (!exclusive_test_files.empty())
        {
            tokens.push_back(exclusive_step_filter_token(exclusive_test_files));
        }
        return tokens;
    }

    std::string exclusive_step_args(std::string_view exclusive_args, const std::vector<std::string>& exclusive_test_files)
    {
        std::string args = trim(std::string(exclusive_args));
        args += (args.empty() ? "" : " ");
        args += exclusive_step_filter_token(exclusive_test_files);
        args += " ";
        args += kFilteredRunMarker;
        return args;
    }

    bool is_stray_conninfo_path(std::string_view path)
    {
        if (path.find('/') != std::string_view::npos || path.find(' ') == std::string_view::npos)
        {
            return false;
        }
        static constexpr std::string_view kKeys[] = {
            "host", "hostaddr", "port", "dbname", "user", "password", "sslmode", "connect_timeout", "application_name", "options"};
        int pairs = 0;
        std::size_t pos = 0;
        while (pos < path.size())
        {
            const std::size_t end = std::min(path.find(' ', pos), path.size());
            const std::string_view token = path.substr(pos, end - pos);
            pos = end + 1;
            if (token.empty())
            {
                continue;
            }
            const std::size_t eq = token.find('=');
            if (eq != std::string_view::npos && std::find(std::begin(kKeys), std::end(kKeys), token.substr(0, eq)) != std::end(kKeys))
            {
                ++pairs;
            }
        }
        return pairs >= 2;
    }

    ChangedPaths collect_changed_paths(
        const std::filesystem::path& worktree, const std::optional<std::filesystem::path>& primary_root, int timeout_ms, std::string_view lane_base)
    {
        ChangedPaths out;
        const auto run = [timeout_ms](const std::filesystem::path& cwd, std::initializer_list<std::string> args) -> std::optional<std::string> {
            auto result = Orchestrator::run_git_bounded(cwd, git_args(args), timeout_ms);
            if (!result || result->first != 0)
            {
                return std::nullopt;
            }
            return std::move(result->second);
        };

        std::string why_fallback;
        if (!lane_base.empty())
        {
            // The caller's explicit base replaces the merge-base.
            out.base_sha = std::string(lane_base);
            out.base_ref = "lane base " + out.base_sha;
        }
        else if (!primary_root.has_value() || primary_root->empty())
        {
            why_fallback = "no primary checkout (KAARNE_PROJECT_ROOT unset)";
        }
        else if (const auto tip = run(*primary_root, {"rev-parse", "HEAD"}); !tip || !is_full_sha(trim(*tip)))
        {
            why_fallback = "could not read the primary checkout's HEAD in \"" + kaarne::utf8_string(*primary_root) + "\"";
        }
        else
        {
            out.tip_sha = trim(*tip);
            if (const auto base = run(worktree, {"merge-base", "HEAD", out.tip_sha}); base && is_full_sha(trim(*base)))
            {
                out.base_sha = trim(*base);
                out.base_ref = "merge-base(HEAD, " + out.tip_sha + ")";
            }
            else
            {
                why_fallback = "no merge-base of HEAD and the primary tip " + out.tip_sha;
            }
        }
        if (out.base_sha.empty())
        {
            const auto head = run(worktree, {"rev-parse", "HEAD"});
            if (!head || !is_full_sha(trim(*head)))
            {
                out.error = why_fallback + "; and HEAD of the worktree could not be read -- no changed paths";
                return out;
            }
            out.base_sha = trim(*head);
            out.base_ref = "HEAD";
            out.error = why_fallback + " -- fell back to HEAD (uncommitted changes only)";
        }

        const auto diff = run(worktree, {"diff", "--name-only", "--no-renames", "-z", out.base_sha, "--"});
        if (!diff)
        {
            out.error += std::string(out.error.empty() ? "" : "; ") + "git diff against " + out.base_sha + " failed";
            return out;
        }
        out.paths = split_z_paths(*diff);
        if (const auto untracked = run(worktree, {"ls-files", "--others", "--exclude-standard", "-z"}))
        {
            for (auto& path : split_z_paths(*untracked))
            {
                if (is_stray_conninfo_path(path))
                {
                    out.ignored_stray.push_back(std::move(path));
                    continue;
                }
                if (std::find(out.paths.begin(), out.paths.end(), path) == out.paths.end())
                {
                    out.paths.push_back(std::move(path));
                }
            }
        }
        std::sort(out.paths.begin(), out.paths.end());
        std::sort(out.ignored_stray.begin(), out.ignored_stray.end());
        return out;
    }

    nlohmann::json changed_paths_json(const ChangedPaths& changed)
    {
        nlohmann::json out{
            {"tip", changed.tip_sha.empty() ? nlohmann::json(nullptr) : nlohmann::json(changed.tip_sha)},
            {"base", changed.base_sha.empty() ? nlohmann::json(nullptr) : nlohmann::json(changed.base_sha)},
            {"baseRef", changed.base_ref},
            {"against", "working tree (committed + staged + unstaged) + untracked"},
            {"paths", changed.paths},
        };
        if (!changed.error.empty())
        {
            out["error"] = changed.error;
        }
        if (!changed.ignored_stray.empty())
        {
            out["ignoredStray"] = changed.ignored_stray;
        }
        return out;
    }
} // namespace kaarne::Mcp::Tools::TestScope
