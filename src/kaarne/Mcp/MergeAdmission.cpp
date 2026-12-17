// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Mcp/MergeAdmission.hpp"

#include "kaarne/Env.hpp"
#include "kaarne/Orchestrator/LinkedWorktree.hpp"
#include "kaarne/Orchestrator/Worktree.hpp"
#include "kaarne/Storage/PathNormalize.hpp"
#include "kaarne/Utf8Path.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <mutex>
#include <utility>

namespace kaarne::Mcp
{
    namespace
    {
        [[nodiscard]] std::string lower_copy(std::string_view value)
        {
            std::string out(value);
            std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            return out;
        }

        [[nodiscard]] bool is_full_sha(std::string_view value)
        {
            return value.size() == 40 && std::all_of(value.begin(), value.end(), [](unsigned char c) { return std::isxdigit(c) != 0; });
        }

        [[nodiscard]] std::string short_sha(std::string_view sha) { return std::string(sha.substr(0, std::min<std::size_t>(sha.size(), 12))); }

        // Splits on '/' and checks every segment: none empty, none "." / "..".
        [[nodiscard]] bool segments_are_plain(std::string_view path)
        {
            std::size_t start = 0;
            for (;;)
            {
                const std::size_t slash = path.find('/', start);
                const std::string_view segment = path.substr(start, slash == std::string_view::npos ? std::string_view::npos : slash - start);
                if (segment.empty() || segment == "." || segment == "..")
                {
                    return false;
                }
                if (slash == std::string_view::npos)
                {
                    return true;
                }
                start = slash + 1;
            }
        }

        // A git path as diff-tree prints it: never empty, never '/'-led or
        // '/'-ended, no backslash (a literal byte in a git path, but never one
        // the web lane has a reason to see), no NUL, plain segments.
        [[nodiscard]] bool is_plain_git_path(std::string_view path)
        {
            return !path.empty() && path.front() != '/' && path.back() != '/' && path.find('\\') == std::string_view::npos &&
                path.find('\0') == std::string_view::npos && segments_are_plain(path);
        }

        [[nodiscard]] std::expected<WebOnlyRuleEntry, std::string> rule_entry_from(const nlohmann::json& value, std::string_view field)
        {
            if (!value.is_string())
            {
                return std::unexpected("webTest." + std::string(field) + " has a non-string entry (" + value.dump() + ")");
            }
            std::string text = value.get<std::string>();
            const std::string shown = "webTest." + std::string(field) + " entry \"" + text + "\"";
            WebOnlyRuleEntry entry;
            if (!text.empty() && text.back() == '/')
            {
                entry.dir_only = true;
                text.pop_back();
            }
            if (text.empty())
            {
                return std::unexpected(shown + " is empty (it would cover the whole repository)");
            }
            if (text.find_first_of("*?[]") != std::string::npos)
            {
                return std::unexpected(shown + " has a glob character; entries are plain path prefixes");
            }
            if (!is_plain_git_path(text))
            {
                return std::unexpected(shown + " is not a plain repo-relative path (leading '/', '\\', an empty, '.' or '..' segment)");
            }
            entry.path = std::move(text);
            return entry;
        }

        [[nodiscard]] std::expected<std::vector<WebOnlyRuleEntry>, std::string> rule_list_from(const nlohmann::json& block, std::string_view field)
        {
            std::vector<WebOnlyRuleEntry> out;
            const auto it = block.find(std::string(field));
            if (it == block.end())
            {
                return out;
            }
            if (!it->is_array())
            {
                return std::unexpected("webTest." + std::string(field) + " is not an array");
            }
            for (const auto& value : *it)
            {
                auto entry = rule_entry_from(value, field);
                if (!entry)
                {
                    return std::unexpected(entry.error());
                }
                out.push_back(std::move(*entry));
            }
            return out;
        }

        [[nodiscard]] bool is_octal_mode(std::string_view text)
        {
            return text.size() == 6 && std::all_of(text.begin(), text.end(), [](char c) { return c >= '0' && c <= '7'; });
        }

        [[nodiscard]] bool is_hex_id(std::string_view text)
        {
            return !text.empty() && std::all_of(text.begin(), text.end(), [](unsigned char c) { return std::isxdigit(c) != 0; });
        }

        [[nodiscard]] WebOnlyClassification not_web_only(WebOnlyClassification out, std::string reason)
        {
            out.web_only = false;
            out.reason = std::move(reason);
            return out;
        }
    } // namespace

    std::expected<WebOnlyRules, std::string> parse_web_only_rules(std::string_view build_json_text)
    {
        nlohmann::json root;
        try
        {
            root = nlohmann::json::parse(build_json_text.begin(), build_json_text.end());
        }
        catch (const nlohmann::json::exception& e)
        {
            return std::unexpected(std::string(".kaarne/build.json is not valid JSON: ") + e.what());
        }
        if (!root.is_object())
        {
            return std::unexpected(".kaarne/build.json is not a JSON object");
        }
        const auto block = root.find("webTest");
        if (block == root.end())
        {
            return std::unexpected(".kaarne/build.json has no webTest block (the repository has no web lane)");
        }
        if (!block->is_object())
        {
            return std::unexpected("webTest is not an object");
        }
        WebOnlyRules rules;
        const auto paths_it = block->find("paths");
        if (paths_it == block->end())
        {
            return std::unexpected("webTest has no paths");
        }
        auto paths = rule_list_from(*block, "paths");
        if (!paths)
        {
            return std::unexpected(paths.error());
        }
        if (paths->empty())
        {
            return std::unexpected("webTest.paths is empty");
        }
        auto exclude = rule_list_from(*block, "exclude");
        if (!exclude)
        {
            return std::unexpected(exclude.error());
        }
        rules.paths = std::move(*paths);
        rules.exclude = std::move(*exclude);
        return rules;
    }

    bool path_matches_rule(std::string_view path, const WebOnlyRuleEntry& entry)
    {
        if (entry.path.empty())
        {
            return false; // never constructed by the parser; refuse rather than match everything
        }
        if (!entry.dir_only && path == entry.path)
        {
            return true;
        }
        return path.size() > entry.path.size() + 1 && path.starts_with(entry.path) && path[entry.path.size()] == '/';
    }

    bool path_is_web(std::string_view path, const WebOnlyRules& rules)
    {
        if (!is_plain_git_path(path))
        {
            return false;
        }
        const auto matches = [&](const WebOnlyRuleEntry& entry) { return path_matches_rule(path, entry); };
        return std::any_of(rules.paths.begin(), rules.paths.end(), matches) && std::none_of(rules.exclude.begin(), rules.exclude.end(), matches);
    }

    std::expected<std::vector<RawDiffEntry>, std::string> parse_raw_diff_z(std::string_view output)
    {
        std::vector<RawDiffEntry> entries;
        std::size_t at = 0;
        while (at < output.size())
        {
            if (output[at] != ':')
            {
                return std::unexpected("unexpected output at byte " + std::to_string(at) + " (not a raw diff record)");
            }
            const std::size_t header_end = output.find('\0', at);
            if (header_end == std::string_view::npos)
            {
                return std::unexpected("a truncated raw diff record at byte " + std::to_string(at));
            }
            const std::string_view header = output.substr(at + 1, header_end - at - 1);
            // "<old mode> <new mode> <old id> <new id> <status>"
            std::vector<std::string_view> fields;
            std::size_t start = 0;
            for (;;)
            {
                const std::size_t space = header.find(' ', start);
                fields.push_back(header.substr(start, space == std::string_view::npos ? std::string_view::npos : space - start));
                if (space == std::string_view::npos)
                {
                    break;
                }
                start = space + 1;
            }
            if (fields.size() != 5 || !is_octal_mode(fields[0]) || !is_octal_mode(fields[1]) || !is_hex_id(fields[2]) || !is_hex_id(fields[3]) ||
                fields[4].empty())
            {
                return std::unexpected("a malformed raw diff header \"" + std::string(header) + "\"");
            }
            const char status = fields[4].front();
            if (std::string_view("ADMTUX").find(status) == std::string_view::npos ||
                !std::all_of(fields[4].begin() + 1, fields[4].end(), [](unsigned char c) { return std::isdigit(c) != 0; }))
            {
                // C / R carry two paths -- impossible under --no-renames, and
                // misreading one would skip a path: refuse the whole output.
                return std::unexpected("an unexpected raw diff status \"" + std::string(fields[4]) + "\"");
            }
            const std::size_t path_start = header_end + 1;
            const std::size_t path_end = output.find('\0', path_start);
            if (path_end == std::string_view::npos)
            {
                return std::unexpected("a raw diff record without a NUL-terminated path");
            }
            RawDiffEntry entry;
            entry.old_mode = std::string(fields[0]);
            entry.new_mode = std::string(fields[1]);
            entry.status = status;
            entry.path = std::string(output.substr(path_start, path_end - path_start));
            entries.push_back(std::move(entry));
            at = path_end + 1;
        }
        return entries;
    }

    WebOnlyClassification classify_web_only(
        const std::filesystem::path& repo_dir, std::string_view tip_sha, std::string_view sha, const ClassifyWebOnlyOptions& options)
    {
        WebOnlyClassification out;
        out.tip_sha = lower_copy(tip_sha);
        out.sha = lower_copy(sha);
        if (!is_full_sha(out.tip_sha) || !is_full_sha(out.sha))
        {
            return not_web_only(std::move(out), "not web-only: the primary tip \"" + std::string(tip_sha) + "\" and the commit \"" +
                    std::string(sha) + "\" must both be full 40-character shas");
        }
        if (out.tip_sha == out.sha)
        {
            return not_web_only(std::move(out), "not web-only: " + short_sha(out.sha) + " IS the primary tip -- there is no change to classify");
        }

        using Clock = std::chrono::steady_clock;
        const auto deadline = Clock::now() + std::chrono::milliseconds(std::max(0, options.total_timeout_ms));
        Orchestrator::ScopedGitLogLabel label("merge-admission classify " + short_sha(out.sha));
        const auto git = [&](const std::vector<std::string>& args) -> std::expected<std::pair<int, std::string>, std::string> {
            const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now()).count();
            if (remaining <= 0)
            {
                return std::unexpected("the classification's git budget (" + std::to_string(options.total_timeout_ms) + " ms) ran out before `git " +
                    args.front() + "`");
            }
            auto result = Orchestrator::run_git_bounded(repo_dir, args, static_cast<int>(remaining));
            if (!result)
            {
                return std::unexpected("`git " + args.front() + "` failed: " + result.error().message);
            }
            return std::move(*result);
        };
        const auto git_failed = [&](const std::string& why) {
            return not_web_only(std::move(out), "not web-only: could not classify the change (" + why + ") -- a full gate is required");
        };

        // 1. tip is an ancestor of sha.
        auto ancestor = git({"merge-base", "--is-ancestor", out.tip_sha, out.sha});
        if (!ancestor)
        {
            return git_failed(ancestor.error());
        }
        if (ancestor->first == 1)
        {
            return not_web_only(std::move(out), "not web-only: the primary tip " + short_sha(out.tip_sha) + " is not an ancestor of " +
                    short_sha(out.sha) + " -- rebase onto the tip first");
        }
        if (ancestor->first != 0)
        {
            return git_failed("`git merge-base --is-ancestor` exited " + std::to_string(ancestor->first) + ": " + ancestor->second);
        }

        // 2. The rules come from the TIP's tree, never from sha's.
        auto profile = git({"cat-file", "blob", out.tip_sha + ":.kaarne/build.json"});
        if (!profile)
        {
            return git_failed(profile.error());
        }
        // C2b-B10: the profile path above only; a tip without it defines no web lane.
        if (profile->first != 0)
        {
            return not_web_only(std::move(out), "not web-only: the primary tip " + short_sha(out.tip_sha) +
                    " has no readable .kaarne/build.json, so it defines no web lane");
        }
        auto rules = parse_web_only_rules(profile->second);
        if (!rules)
        {
            return not_web_only(std::move(out), "not web-only: the primary tip's webTest block cannot define web-only (" + rules.error() + ")");
        }

        // 3. The tree change, NUL-delimited, renames split into delete + add.
        auto diff = git({"diff-tree", "-r", "-z", "--no-renames", "--no-commit-id", "--ignore-submodules=none", out.tip_sha, out.sha});
        if (!diff)
        {
            return git_failed(diff.error());
        }
        if (diff->first != 0)
        {
            return git_failed("`git diff-tree` exited " + std::to_string(diff->first) + ": " + diff->second);
        }
        auto entries = parse_raw_diff_z(diff->second);
        if (!entries)
        {
            return git_failed("`git diff-tree` output: " + entries.error());
        }
        out.changed_count = entries->size();
        if (entries->empty())
        {
            return not_web_only(std::move(out), "not web-only: " + short_sha(out.sha) + " has the same tree as the primary tip " +
                    short_sha(out.tip_sha) + " -- an empty change is not a web-only change");
        }

        for (const auto& entry : *entries)
        {
            std::string note;
            if (entry.old_mode == "120000" || entry.new_mode == "120000")
            {
                note = " (a symlink)";
            }
            else if (entry.old_mode == "160000" || entry.new_mode == "160000")
            {
                note = " (a submodule/gitlink)";
            }
            else if (!path_is_web(entry.path, *rules))
            {
                note = is_plain_git_path(entry.path) ? "" : " (an unusual path)";
            }
            else
            {
                continue; // a web path
            }
            ++out.offending_count;
            if (out.offending_paths.size() < options.max_offending_paths)
            {
                out.offending_paths.push_back(entry.path + note);
            }
        }
        if (out.offending_count > 0)
        {
            std::string reason = "not web-only (" + out.offending_paths.front();
            if (out.offending_count > 1)
            {
                reason += " and " + std::to_string(out.offending_count - 1) + " more";
            }
            reason += ") -- a full gate is required";
            return not_web_only(std::move(out), std::move(reason));
        }
        out.web_only = true;
        out.reason.clear();
        return out;
    }

    std::expected<std::filesystem::path, std::string> merge_admission_primary_checkout()
    {
        auto root = kaarne::brand_env("PROJECT_ROOT");
        if (!root || root->empty())
        {
            return std::unexpected(std::string("KAARNE_PROJECT_ROOT is not set on this process -- cannot resolve the primary checkout"));
        }
        const std::filesystem::path candidate = kaarne::path_from_utf8(*root);
        // A Codex child's KAARNE_PROJECT_ROOT is its own LINKED worktree, never the
        // primary. A `.git` FILE marks that shape; map it to the main checkout. A
        // `.git` file that cannot be mapped (odd content, a gitdir outside
        // <main>/.git/worktrees/<name>, a missing main checkout) is an error --
        // never the worktree path taken for the primary, so nothing new is admitted.
        std::error_code ec;
        const auto dot_git = candidate / ".git";
        if (std::filesystem::is_regular_file(dot_git, ec) && !ec)
        {
            if (auto main_checkout = Orchestrator::linked_worktree_main_checkout(candidate))
            {
                return *main_checkout;
            }
            return std::unexpected("KAARNE_PROJECT_ROOT=\"" + *root +
                "\" has a .git file but is not a recognisable linked worktree of a main checkout -- cannot resolve the primary checkout");
        }
        return candidate;
    }

    namespace
    {
        std::mutex g_test_hooks_mutex;
        std::optional<MergeAdmissionTestHooks> g_test_hooks;

        [[nodiscard]] std::optional<MergeAdmissionTestHooks> current_test_hooks()
        {
            const std::lock_guard lock(g_test_hooks_mutex);
            return g_test_hooks;
        }

        constexpr std::string_view kFullGateHint = " Run the full gate (build action=test) on this sha.";

        // lane refs, read
        // in the primary checkout (refs are shared by every worktree). The
        // name grammar is the lane verbs' (design §2.1): kaarne/lane- then
        // [a-z0-9][a-z0-9-]{0,40}; any other ref under the prefix is skipped.
        // No other prefix is read.
        struct LaneTip
        {
            std::string name; // "kaarne/lane-x"
            std::string sha;  // lowercase 40-hex
        };

        [[nodiscard]] bool is_lane_branch_name(std::string_view name)
        {
            constexpr std::string_view kLanePrefix = "lane-";
            const std::string_view after_prefix = Brand::branch_name_after_prefix(name);
            if (!after_prefix.starts_with(kLanePrefix))
            {
                return false;
            }
            const std::string_view rest = after_prefix.substr(kLanePrefix.size());
            if (rest.empty() || rest.size() > 41 || rest.front() == '-')
            {
                return false;
            }
            return std::all_of(rest.begin(), rest.end(), [](char c) { return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-'; });
        }

        // Every git call of one lane lookup shares ONE deadline.
        class LaneGit
        {
        public:
            LaneGit(std::filesystem::path primary, int budget_ms, std::string label)
                : primary_(std::move(primary)), budget_ms_(budget_ms),
                  deadline_(std::chrono::steady_clock::now() + std::chrono::milliseconds(std::max(0, budget_ms))), label_(std::move(label))
            {
            }

            [[nodiscard]] std::expected<std::pair<int, std::string>, std::string> run(const std::vector<std::string>& args) const
            {
                const auto remaining =
                    std::chrono::duration_cast<std::chrono::milliseconds>(deadline_ - std::chrono::steady_clock::now()).count();
                if (remaining <= 0)
                {
                    return std::unexpected("the lane lookup's git budget (" + std::to_string(budget_ms_) + " ms) ran out before `git " +
                        args.front() + "`");
                }
                Orchestrator::ScopedGitLogLabel label(label_);
                auto result = Orchestrator::run_git_bounded(primary_, args, static_cast<int>(remaining));
                if (!result)
                {
                    return std::unexpected("`git " + args.front() + "` failed: " + result.error().message);
                }
                return std::move(*result);
            }

            // The primary checkout's HEAD, lowercase 40-hex.
            [[nodiscard]] std::expected<std::string, std::string> head() const
            {
                auto out = run({"rev-parse", "--verify", "--quiet", "HEAD^{commit}"});
                if (!out)
                {
                    return std::unexpected(out.error());
                }
                std::string text = out->second;
                while (!text.empty() && (text.back() == '\n' || text.back() == '\r'))
                {
                    text.pop_back();
                }
                if (out->first != 0 || !is_full_sha(text))
                {
                    return std::unexpected("`git rev-parse HEAD` exited " + std::to_string(out->first) + " without exactly one full sha");
                }
                return lower_copy(text);
            }

            // Every lane branch under kaarne/ (C2b-B9), sorted by name (git's
            // order). Strict: an output line that is not "<40-hex>
            // refs/heads/<name>" is an error (stdout and stderr arrive
            // together, so a warning must not be misread as a lane).
            [[nodiscard]] std::expected<std::vector<LaneTip>, std::string> lanes() const
            {
                auto out = run({"for-each-ref", "--format=%(objectname) %(refname)", "refs/heads/kaarne/lane-*"});
                if (!out)
                {
                    return std::unexpected(out.error());
                }
                if (out->first != 0)
                {
                    return std::unexpected("`git for-each-ref` exited " + std::to_string(out->first));
                }
                std::vector<LaneTip> tips;
                std::size_t at = 0;
                const std::string& text = out->second;
                while (at < text.size())
                {
                    std::size_t end = text.find('\n', at);
                    if (end == std::string::npos)
                    {
                        end = text.size();
                    }
                    std::string line = text.substr(at, end - at);
                    at = end + 1;
                    if (!line.empty() && line.back() == '\r')
                    {
                        line.pop_back();
                    }
                    if (line.empty())
                    {
                        continue;
                    }
                    constexpr std::string_view kHeads = "refs/heads/";
                    if (line.size() < 42 || line[40] != ' ' || !is_full_sha(std::string_view(line).substr(0, 40)) ||
                        !std::string_view(line).substr(41).starts_with(kHeads))
                    {
                        return std::unexpected("unexpected `git for-each-ref` output \"" + line + "\"");
                    }
                    std::string name = line.substr(41 + kHeads.size());
                    if (is_lane_branch_name(name))
                    {
                        tips.push_back(LaneTip{.name = std::move(name), .sha = lower_copy(std::string_view(line).substr(0, 40))});
                    }
                }
                return tips;
            }

            // `ancestor` is `descendant` or one of its ancestors.
            [[nodiscard]] std::expected<bool, std::string> is_ancestor_or_equal(const std::string& ancestor, const std::string& descendant) const
            {
                if (ancestor == descendant)
                {
                    return true;
                }
                auto out = run({"merge-base", "--is-ancestor", ancestor, descendant});
                if (!out)
                {
                    return std::unexpected(out.error());
                }
                if (out->first == 0 || out->first == 1)
                {
                    return out->first == 0;
                }
                return std::unexpected("`git merge-base --is-ancestor` exited " + std::to_string(out->first));
            }

        private:
            std::filesystem::path primary_;
            int budget_ms_;
            std::chrono::steady_clock::time_point deadline_;
            std::string label_;
        };

        // The lane a lane row's sha belongs to, for the refusal text only:
        // the lane holding `sha` (tip == sha or a descendant of it), else the
        // lane whose tip is the row's base_sha (gated, not merged yet).
        // "" when none (or on any git failure) -- the caller words it
        // without a name.
        [[nodiscard]] std::string resolve_lane_name(
            const std::filesystem::path& primary, const Storage::GateAttestationRow& lane_row, const std::string& sha, int budget_ms)
        {
            LaneGit git(primary, budget_ms, "merge-admission lane " + short_sha(sha));
            auto tips = git.lanes();
            if (!tips || tips->empty())
            {
                return {};
            }
            for (const auto& tip : *tips)
            {
                auto holds = git.is_ancestor_or_equal(sha, tip.sha);
                if (!holds)
                {
                    break; // budget or git failure: stop asking, fall through to the base match
                }
                if (*holds)
                {
                    return tip.name;
                }
            }
            const std::string base = lower_copy(lane_row.base_sha);
            for (const auto& tip : *tips)
            {
                if (tip.sha == base)
                {
                    return tip.name;
                }
            }
            return {};
        }
        constexpr std::string_view kWebLaneHint = " For a change entirely under web/, `build action=webtest` is enough.";

        // The web path's git work: the primary's HEAD now, then the
        // classifier, under ONE deadline. Touches no DB and no mutex -- it is
        // what a caller runs with dispatch_mutex_ released. Leaves
        // out.reason non-empty when it could not get as far as a
        // classification.
        void classify_against_primary_head(MergeAdmission& out, const std::filesystem::path& primary, const std::string& sha, int budget_ms,
            const std::function<void()>& before_git)
        {
            using Clock = std::chrono::steady_clock;
            const auto deadline = Clock::now() + std::chrono::milliseconds(std::max(0, budget_ms));
            if (before_git)
            {
                before_git();
            }
            const auto remaining = [&] {
                return static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now()).count());
            };
            if (remaining() <= 0)
            {
                out.reason = "the merge-admission git budget (" + std::to_string(budget_ms) + " ms) ran out before the primary checkout's HEAD was read";
                return;
            }
            {
                Orchestrator::ScopedGitLogLabel label("merge-admission head " + short_sha(sha));
                auto head = Orchestrator::run_git_bounded(primary, {"rev-parse", "--verify", "--quiet", "HEAD^{commit}"}, remaining());
                if (!head)
                {
                    out.reason = "`git rev-parse HEAD` in the primary checkout failed: " + head.error().message;
                    return;
                }
                std::string text = head->second;
                while (!text.empty() && (text.back() == '\n' || text.back() == '\r'))
                {
                    text.pop_back();
                }
                if (head->first != 0 || !is_full_sha(text))
                {
                    out.reason = "`git rev-parse HEAD` in the primary checkout exited " + std::to_string(head->first) + " without exactly one full sha";
                    return;
                }
                out.primary_tip = lower_copy(text);
            }
            const int left = remaining();
            if (left <= 0)
            {
                out.reason = "the merge-admission git budget (" + std::to_string(budget_ms) + " ms) ran out after the primary checkout's HEAD was read";
                return;
            }
            out.classification = classify_web_only(primary, out.primary_tip, sha, ClassifyWebOnlyOptions{.total_timeout_ms = left});
        }
    } // namespace

    void set_merge_admission_test_hooks_for_test(std::optional<MergeAdmissionTestHooks> hooks)
    {
        const std::lock_guard lock(g_test_hooks_mutex);
        g_test_hooks = std::move(hooks);
    }

    std::expected<MergeAdmission, Error> check_merge_admission(Storage::Database& db,
        const std::expected<std::filesystem::path, std::string>& primary_root, std::string_view sha, std::string_view session_id,
        const MergeAdmissionOptions& options)
    {
        MergeAdmission out;

        // 1. A full row: today's verdict, byte for byte, and no git at all.
        auto full = Storage::check_gate_attestation(db, sha, session_id);
        if (!full)
        {
            return std::unexpected(full.error());
        }
        if (full->allowed)
        {
            out.allowed = true;
            out.scope = "full";
            out.matching = std::move(full->matching);
            return out;
        }

        // 2. A web row for EXACTLY (sha, session) -- no other row counts.
        auto web = Storage::find_web_attestation(db, sha, session_id);
        if (!web)
        {
            return std::unexpected(web.error());
        }
        if (!web->has_value())
        {
            // 3a. v109: only lane rows for (sha, session) -- refused, and
            // the reason names the lane (the verdict is check_gate_
            // attestation's, unchanged). The name lookup is read-only git in
            // the primary, with dispatch_mutex_ released like the web path.
            if (full->lane)
            {
                std::string lane_name;
                if (primary_root)
                {
                    const auto hooks = current_test_hooks();
                    const int budget_ms = hooks && hooks->total_timeout_ms ? *hooks->total_timeout_ms : options.total_timeout_ms;
                    const std::string lowered = lower_copy(sha);
                    const std::function<void()> work = [&] { lane_name = resolve_lane_name(*primary_root, *full->lane, lowered, budget_ms); };
                    if (options.run_slow_io)
                    {
                        options.run_slow_io(work);
                    }
                    else
                    {
                        work();
                    }
                }
                out.reason = Storage::lane_attestation_refusal(*full->lane, lane_name);
                return out;
            }
            // 3. Today's refusal, plus the web lane. Two of today's reasons
            // (malformed sha, no session) end without a full stop.
            out.reason = full->reason;
            if (!out.reason.empty() && out.reason.back() != '.')
            {
                out.reason += '.';
            }
            out.reason += kWebLaneHint;
            return out;
        }
        out.matching = std::move(**web);
        const std::string lowered = lower_copy(sha); // find_web_attestation only matches a full 40-hex sha
        const std::string green = "web tests are green for " + lowered + ", but ";
        if (!primary_root)
        {
            out.reason = green + "the primary checkout to classify this merge against cannot be resolved (" + primary_root.error() + ")." +
                std::string(kFullGateHint);
            return out;
        }

        const auto hooks = current_test_hooks();
        const int budget_ms = hooks && hooks->total_timeout_ms ? *hooks->total_timeout_ms : options.total_timeout_ms;
        const std::function<void()> before_git = hooks ? hooks->before_web_git : std::function<void()>{};
        out.web_path_ran = true;
        bool ran = false;
        const std::function<void()> work = [&] {
            ran = true;
            classify_against_primary_head(out, *primary_root, lowered, budget_ms, before_git);
        };
        if (options.run_slow_io)
        {
            options.run_slow_io(work);
        }
        else
        {
            work();
        }
        if (!ran)
        {
            out.reason = green + "the web-only check did not run." + std::string(kFullGateHint);
            return out;
        }
        if (!out.reason.empty()) // HEAD unreadable, or the budget spent before the classifier ran
        {
            out.reason = green + "this merge cannot be classified as web-only: " + out.reason + "." + std::string(kFullGateHint);
            return out;
        }
        const WebOnlyClassification& c = out.classification;
        if (c.web_only && c.tip_sha == out.primary_tip && c.sha == lowered)
        {
            out.allowed = true;
            out.scope = "web";
            return out;
        }
        if (!c.offending_paths.empty())
        {
            std::string listed = c.offending_paths.front();
            if (c.offending_count > 1)
            {
                listed += " (and " + std::to_string(c.offending_count - 1) + " more)";
            }
            out.reason = green + "this merge is not web-only: " + listed + "." + std::string(kFullGateHint);
            return out;
        }
        out.reason = green + "this merge onto the primary tip " + short_sha(out.primary_tip) + " cannot be admitted as web-only (" +
            (c.reason.empty() ? std::string("no classification") : c.reason) + ")." + std::string(kFullGateHint);
        return out;
    }

    std::expected<Storage::GateAttestationVerdict, Error> check_report_gate_attestation(
        Storage::Database& db, std::string_view sha, std::string_view session_id, const ReportGateAttestationOptions& options)
    {
        auto full = Storage::check_gate_attestation(db, sha, session_id);
        if (!full)
        {
            return std::unexpected(full.error());
        }
        if (full->allowed)
        {
            return full;
        }
        auto web = Storage::find_web_attestation(db, sha, session_id);
        if (!web)
        {
            return std::unexpected(web.error());
        }
        if (web->has_value())
        {
            Storage::GateAttestationVerdict verdict;
            verdict.allowed = true;
            verdict.matching = std::move(**web);
            return verdict;
        }

        // v109: a lane row backs the report only when `sha` is a lane tip
        // (equal to or an ancestor of a kaarne/lane-* tip) and not main's tip.
        // Every DB read is above; git only from here, and only for a lane row.
        auto lane = Storage::find_lane_attestation(db, sha, session_id);
        if (!lane)
        {
            return std::unexpected(lane.error());
        }
        if (!lane->has_value())
        {
            return full;
        }
        const std::expected<std::filesystem::path, std::string> primary =
            options.primary_root ? *options.primary_root : merge_admission_primary_checkout();
        if (!primary)
        {
            full->reason += " (the lane check could not run: " + primary.error() + ")";
            return full;
        }
        const std::string lowered = lower_copy(sha);
        bool ran = false;
        std::string landed_in;   // the lane holding `sha`
        std::string not_backed; // why not, when no lane holds it
        const std::function<void()> work = [&] {
            ran = true;
            LaneGit git(*primary, options.total_timeout_ms, "report-gate lane " + short_sha(lowered));
            auto head = git.head();
            if (!head)
            {
                not_backed = head.error();
                return;
            }
            if (*head == lowered)
            {
                not_backed = short_sha(lowered) + " is the primary checkout's own HEAD -- a lane attestation never stands for main";
                return;
            }
            auto tips = git.lanes();
            if (!tips)
            {
                not_backed = tips.error();
                return;
            }
            for (const auto& tip : *tips)
            {
                auto holds = git.is_ancestor_or_equal(lowered, tip.sha);
                if (!holds)
                {
                    not_backed = holds.error();
                    return;
                }
                if (*holds)
                {
                    landed_in = tip.name;
                    return;
                }
            }
            not_backed = "no refs/heads/kaarne/lane-* tip is " + short_sha(lowered) + " or descends from it";
        };
        if (options.run_slow_io)
        {
            options.run_slow_io(work);
        }
        else
        {
            work();
        }
        if (!landed_in.empty())
        {
            Storage::GateAttestationVerdict verdict;
            verdict.allowed = true;
            verdict.matching = std::move(**lane);
            return verdict;
        }
        full->reason += " (a scope=lane attestation backs a done report only for a lane tip: " +
            (ran ? (not_backed.empty() ? std::string("no lane holds it") : not_backed) : std::string("the lane check did not run")) + ")";
        return full;
    }
} // namespace kaarne::Mcp
