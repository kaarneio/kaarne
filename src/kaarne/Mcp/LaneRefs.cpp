// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Mcp/LaneRefs.hpp"

#include "kaarne/Brand.hpp"
#include "kaarne/Mcp/RoleBinding.hpp"
#include "kaarne/Mcp/Tools/ToolsBuildTestScope.hpp"
#include "kaarne/Orchestrator/PolicyGates.hpp"
#include "kaarne/Orchestrator/Worktree.hpp"
#include "kaarne/Storage/AgentSessionStore.hpp"
#include "kaarne/Storage/PathNormalize.hpp"
#include "kaarne/Storage/WorkStore.hpp"
#include "kaarne/Utf8Path.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <mutex>

namespace kaarne::Mcp
{
    namespace
    {
        [[nodiscard]] bool is_hex40(std::string_view value)
        {
            return value.size() == 40 &&
                std::all_of(value.begin(), value.end(), [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'); });
        }

        [[nodiscard]] std::string lower(std::string_view value)
        {
            std::string out(value);
            std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) { return static_cast<char>(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c); });
            return out;
        }

        [[nodiscard]] std::vector<std::string> lines_of(std::string_view text)
        {
            std::vector<std::string> out;
            std::size_t at = 0;
            while (at < text.size())
            {
                std::size_t end = text.find('\n', at);
                if (end == std::string_view::npos)
                {
                    end = text.size();
                }
                std::string line(text.substr(at, end - at));
                if (!line.empty() && line.back() == '\r')
                {
                    line.pop_back();
                }
                out.push_back(std::move(line));
                at = end + 1;
            }
            return out;
        }

        // The last line that is exactly one 40-hex sha (stderr noise, if
        // any, arrives in the same stream before it).
        [[nodiscard]] std::optional<std::string> last_sha_line(std::string_view text)
        {
            std::optional<std::string> sha;
            for (const auto& line : lines_of(text))
            {
                if (is_hex40(line))
                {
                    sha = lower(line);
                }
            }
            return sha;
        }

        [[nodiscard]] std::string tail(std::string_view text)
        {
            std::string trimmed(text);
            while (!trimmed.empty() && (trimmed.back() == '\n' || trimmed.back() == '\r' || trimmed.back() == ' '))
            {
                trimmed.pop_back();
            }
            constexpr std::size_t kMax = 600;
            if (trimmed.size() > kMax)
            {
                trimmed = "..." + trimmed.substr(trimmed.size() - kMax);
            }
            return trimmed;
        }

        [[nodiscard]] std::string iso_utc(std::int64_t unix_seconds)
        {
            const std::chrono::sys_seconds at{std::chrono::seconds{unix_seconds}};
            const auto day = std::chrono::floor<std::chrono::days>(at);
            const std::chrono::year_month_day ymd{day};
            const std::int64_t secs = (at - day).count();
            char buffer[32];
            std::snprintf(buffer, sizeof(buffer), "%04d-%02u-%02uT%02lld:%02lld:%02lldZ", static_cast<int>(ymd.year()),
                static_cast<unsigned>(ymd.month()), static_cast<unsigned>(ymd.day()), static_cast<long long>(secs / 3600),
                static_cast<long long>((secs / 60) % 60), static_cast<long long>(secs % 60));
            return buffer;
        }

        [[nodiscard]] nlohmann::json attestation_json(const Storage::GateAttestationRow& row)
        {
            return nlohmann::json{
                {"attestationId", row.attestation_id},
                {"sessionId", row.session_id},
                {"commit", row.commit_sha},
                {"scope", row.scope},
                {"source", row.source},
                {"baseSha", row.base_sha.empty() ? nlohmann::json(nullptr) : nlohmann::json(row.base_sha)},
                {"casesTotal", row.cases_total ? nlohmann::json(*row.cases_total) : nlohmann::json(nullptr)},
                {"buildJobId", row.build_job_id.empty() ? nlohmann::json(nullptr) : nlohmann::json(row.build_job_id)},
                {"createdAt", row.created_at},
            };
        }
    } // namespace

    bool is_lane_branch_name(std::string_view name)
    {
        const std::string_view after_prefix = Brand::branch_name_after_prefix(name);
        if (!after_prefix.starts_with(kLaneNamePrefix))
        {
            return false;
        }
        const std::string_view rest = after_prefix.substr(kLaneNamePrefix.size());
        if (rest.empty() || rest.size() > 41 || rest.front() == '-')
        {
            return false;
        }
        return std::all_of(rest.begin(), rest.end(), [](char c) { return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-'; });
    }

    std::string lane_name_refusal(std::string_view name)
    {
        if (is_lane_branch_name(name))
        {
            return {};
        }
        // One prefix; a name under any other prefix gets the same sentence, which names the one this binary reads.
        return "\"" + std::string(name) +
            "\" is not a lane name: a lane is exactly kaarne/lane-<name> with <name> 1-41 "
            "characters of a-z, 0-9 and '-', not starting with '-' (never main, master or a session branch).";
    }

    std::string lane_create_name_refusal(std::string_view name)
    {
        // The recogniser and the creator take the same single prefix (Brand::kActiveBranchPrefix), so a recognised
        // lane name is exactly a name a new lane may take.
        return lane_name_refusal(name);
    }

    std::string lane_ref(std::string_view name)
    {
        return "refs/heads/" + std::string(name);
    }

    LaneGitRunner make_bounded_lane_git_runner(std::filesystem::path cwd, int budget_ms, std::string label)
    {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(std::max(0, budget_ms));
        return [cwd = std::move(cwd), budget_ms, deadline, label = std::move(label)](
                   const std::vector<std::string>& args) -> std::expected<std::pair<int, std::string>, std::string> {
            const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count();
            if (remaining <= 0)
            {
                return std::unexpected("the lane git budget (" + std::to_string(budget_ms) + " ms) ran out before `git " +
                    (args.empty() ? std::string() : args.front()) + "`");
            }
            std::vector<std::string> full{"--no-optional-locks", "-c", "core.fsmonitor=false", "-c", "gc.auto=0", "-c", "core.editor=true",
                "-c", "color.ui=false", "-c", "core.quotepath=false"};
            full.insert(full.end(), args.begin(), args.end());
            Orchestrator::ScopedGitLogLabel scoped(label);
            auto result = Orchestrator::run_git_bounded(cwd, full, static_cast<int>(remaining));
            if (!result)
            {
                return std::unexpected("`git " + (args.empty() ? std::string() : args.front()) + "` failed: " + result.error().message);
            }
            return std::move(*result);
        };
    }

    std::expected<std::optional<std::string>, std::string> lane_git_resolve(const LaneGitRunner& git, const std::string& rev)
    {
        auto out = git({"rev-parse", "--verify", "--quiet", rev + "^{commit}"});
        if (!out)
        {
            return std::unexpected(out.error());
        }
        if (out->first != 0)
        {
            return std::optional<std::string>{};
        }
        return last_sha_line(out->second);
    }

    std::expected<std::string, std::string> lane_git_head(const LaneGitRunner& git)
    {
        auto sha = lane_git_resolve(git, "HEAD");
        if (!sha)
        {
            return std::unexpected(sha.error());
        }
        if (!sha->has_value())
        {
            return std::unexpected(std::string("`git rev-parse HEAD` did not yield a commit"));
        }
        return **sha;
    }

    std::expected<std::optional<std::string>, std::string> lane_git_tip(const LaneGitRunner& git, std::string_view lane)
    {
        return lane_git_resolve(git, lane_ref(lane));
    }

    std::expected<bool, std::string> lane_git_is_ancestor(const LaneGitRunner& git, const std::string& ancestor, const std::string& descendant)
    {
        if (lower(ancestor) == lower(descendant))
        {
            return true;
        }
        auto out = git({"merge-base", "--is-ancestor", ancestor, descendant});
        if (!out)
        {
            return std::unexpected(out.error());
        }
        if (out->first == 0 || out->first == 1)
        {
            return out->first == 0;
        }
        return std::unexpected("`git merge-base --is-ancestor` exited " + std::to_string(out->first) + ": " + tail(out->second));
    }

    std::expected<std::int64_t, std::string> lane_git_count(const LaneGitRunner& git, const std::string& from, const std::string& to)
    {
        auto out = git({"rev-list", "--count", from + ".." + to, "--"});
        if (!out)
        {
            return std::unexpected(out.error());
        }
        if (out->first != 0)
        {
            return std::unexpected("`git rev-list --count` exited " + std::to_string(out->first) + ": " + tail(out->second));
        }
        const auto lines = lines_of(out->second);
        for (auto it = lines.rbegin(); it != lines.rend(); ++it)
        {
            if (!it->empty() && std::all_of(it->begin(), it->end(), [](char c) { return c >= '0' && c <= '9'; }))
            {
                return std::stoll(*it);
            }
        }
        return std::unexpected("`git rev-list --count` printed no count: " + tail(out->second));
    }

    std::expected<std::optional<std::string>, std::string> lane_git_merge_base(const LaneGitRunner& git, const std::string& a, const std::string& b)
    {
        auto out = git({"merge-base", a, b});
        if (!out)
        {
            return std::unexpected(out.error());
        }
        if (out->first == 1)
        {
            return std::optional<std::string>{};
        }
        if (out->first != 0)
        {
            return std::unexpected("`git merge-base` exited " + std::to_string(out->first) + ": " + tail(out->second));
        }
        return last_sha_line(out->second);
    }

    std::expected<std::string, std::string> lane_git_common_dir_key(const LaneGitRunner& git, const std::filesystem::path& cwd)
    {
        auto out = git({"rev-parse", "--git-common-dir"});
        if (!out)
        {
            return std::unexpected(out.error());
        }
        if (out->first != 0)
        {
            return std::unexpected("`git rev-parse --git-common-dir` exited " + std::to_string(out->first) + ": " + tail(out->second));
        }
        const auto lines = lines_of(out->second);
        std::string raw;
        for (auto it = lines.rbegin(); it != lines.rend(); ++it)
        {
            if (!it->empty())
            {
                raw = *it;
                break;
            }
        }
        if (raw.empty())
        {
            return std::unexpected(std::string("`git rev-parse --git-common-dir` printed nothing"));
        }
        std::filesystem::path path = kaarne::path_from_utf8(raw);
        if (path.is_relative())
        {
            path = cwd / path;
        }
        std::error_code ec;
        const std::filesystem::path canonical = std::filesystem::weakly_canonical(path, ec);
        std::string key = kaarne::utf8_string(ec ? path.lexically_normal() : canonical);
        std::replace(key.begin(), key.end(), '\\', '/');
        while (key.size() > 1 && key.back() == '/')
        {
            key.pop_back();
        }
        return lower(key);
    }

    std::expected<std::vector<std::string>, std::string> lane_git_list(const LaneGitRunner& git)
    {
        auto out = git({"for-each-ref", "--format=%(refname)", "refs/heads/kaarne/lane-*"}); // the new prefix only
        if (!out)
        {
            return std::unexpected(out.error());
        }
        if (out->first != 0)
        {
            return std::unexpected("`git for-each-ref` exited " + std::to_string(out->first) + ": " + tail(out->second));
        }
        std::vector<std::string> names;
        constexpr std::string_view kHeads = "refs/heads/";
        for (const auto& line : lines_of(out->second))
        {
            if (line.starts_with(kHeads) && is_lane_branch_name(std::string_view(line).substr(kHeads.size())))
            {
                names.push_back(line.substr(kHeads.size()));
            }
        }
        std::sort(names.begin(), names.end());
        return names;
    }

    std::expected<std::string, std::string> lane_holding_commit(const LaneGitRunner& git, const std::string& sha, const std::string& primary_head)
    {
        const std::string wanted = lower(sha);
        if (!is_hex40(wanted) || !is_hex40(primary_head))
        {
            return std::unexpected(std::string("the lane lookup needs two full 40-hex shas"));
        }
        auto on_main = lane_git_is_ancestor(git, wanted, lower(primary_head));
        if (!on_main)
        {
            return std::unexpected(on_main.error());
        }
        if (*on_main)
        {
            return std::string{}; // already part of main: a lane never stands for it
        }
        auto names = lane_git_list(git);
        if (!names)
        {
            return std::unexpected(names.error());
        }
        for (const auto& name : *names)
        {
            auto tip = lane_git_tip(git, name);
            if (!tip)
            {
                return std::unexpected(tip.error());
            }
            if (!tip->has_value())
            {
                continue;
            }
            auto holds = lane_git_is_ancestor(git, wanted, **tip);
            if (!holds)
            {
                return std::unexpected(holds.error());
            }
            if (*holds)
            {
                return name;
            }
        }
        return std::string{};
    }

    std::string LaneLedgerEntry::field(std::string_view key) const
    {
        for (const auto& [k, v] : fields)
        {
            if (k == key)
            {
                return v;
            }
        }
        return {};
    }

    std::vector<LaneLedgerEntry> parse_lane_reflog(std::string_view output)
    {
        std::vector<LaneLedgerEntry> newest_first;
        for (const auto& line : lines_of(output))
        {
            // "<short ref>@{<unix>}\x1f<sha>\x1f<message>"
            const auto first = line.find('\x1f');
            if (first == std::string::npos)
            {
                continue;
            }
            const auto second = line.find('\x1f', first + 1);
            if (second == std::string::npos)
            {
                continue;
            }
            const std::string selector = line.substr(0, first);
            const std::string sha = line.substr(first + 1, second - first - 1);
            const auto open = selector.rfind("@{");
            if (open == std::string::npos || selector.back() != '}' || !is_hex40(sha))
            {
                continue;
            }
            const std::string stamp = selector.substr(open + 2, selector.size() - open - 3);
            if (stamp.empty() || !std::all_of(stamp.begin(), stamp.end(), [](char c) { return c >= '0' && c <= '9'; }))
            {
                continue;
            }
            LaneLedgerEntry entry;
            entry.sha = lower(sha);
            entry.at_unix = std::stoll(stamp);
            entry.line = line.substr(second + 1);
            std::size_t at = 0;
            bool first_word = true;
            while (at < entry.line.size())
            {
                while (at < entry.line.size() && entry.line[at] == ' ')
                {
                    ++at;
                }
                if (at >= entry.line.size())
                {
                    break;
                }
                std::size_t end = entry.line.find(' ', at);
                if (end == std::string::npos)
                {
                    end = entry.line.size();
                }
                const std::string word = entry.line.substr(at, end - at);
                at = end;
                const auto eq = word.find('=');
                if (first_word && eq == std::string::npos)
                {
                    entry.verb = word;
                }
                else if (eq != std::string::npos && eq > 0)
                {
                    entry.fields.emplace_back(word.substr(0, eq), word.substr(eq + 1));
                }
                first_word = false;
            }
            newest_first.push_back(std::move(entry));
        }
        std::reverse(newest_first.begin(), newest_first.end());
        return newest_first;
    }

    std::expected<std::vector<LaneLedgerEntry>, std::string> lane_git_ledger(const LaneGitRunner& git, std::string_view lane)
    {
        auto out = git({"reflog", "show", "--date=unix", "--format=%gd%x1f%H%x1f%gs", lane_ref(lane), "--"});
        if (!out)
        {
            return std::unexpected(out.error());
        }
        if (out->first != 0)
        {
            // No reflog for the ref (created without one, or expired): an
            // empty ledger, not an error.
            return std::vector<LaneLedgerEntry>{};
        }
        return parse_lane_reflog(out->second);
    }

    LaneDue lane_due(const std::vector<LaneLedgerEntry>& oldest_first, std::int64_t now_unix)
    {
        LaneDue due;
        for (const auto& entry : oldest_first)
        {
            if (entry.verb == "lane_merge")
            {
                ++due.merges;
            }
            // A merge undone because a sweep was registered on the
            // prior tip while it was in flight did not land a task.
            if (entry.verb == kLaneRollbackVerb && entry.field("of") == "lane_merge" && due.merges > 0)
            {
                --due.merges;
            }
            if (entry.verb == "lane_create" && !due.created_at)
            {
                due.created_at = entry.at_unix;
            }
        }
        if (!due.created_at && !oldest_first.empty())
        {
            due.created_at = oldest_first.front().at_unix;
        }
        if (due.created_at)
        {
            const std::int64_t age = std::max<std::int64_t>(0, now_unix - *due.created_at);
            due.age_hours = static_cast<double>(age) / 3600.0;
            due.age = age >= kLaneDueAgeSeconds;
        }
        due.tasks = due.merges >= kLaneDueTasks;
        return due;
    }

    std::string lane_ledger_line_refusal(std::string_view line)
    {
        if (line.empty())
        {
            return "the lane ledger line is empty.";
        }
        if (line.find_first_of("\r\n\"\\") != std::string_view::npos || line.find('\0') != std::string_view::npos)
        {
            return "the lane ledger line contains a newline, a quote or a backslash.";
        }
        return {};
    }

    std::expected<LaneCasResult, std::string> lane_cas_update(const LaneGitRunner& own_worktree_git, std::string_view lane, const std::string& new_sha,
        const std::string& old_sha, const std::string& ledger_line)
    {
        if (!is_lane_branch_name(lane))
        {
            return std::unexpected(lane_name_refusal(lane));
        }
        if (!is_hex40(new_sha) || !is_hex40(old_sha))
        {
            return std::unexpected(std::string("a lane compare-and-swap needs two full 40-hex shas"));
        }
        if (auto refused = lane_ledger_line_refusal(ledger_line); !refused.empty())
        {
            return std::unexpected(refused);
        }
        auto out = own_worktree_git({"update-ref", "--create-reflog", "-m", ledger_line, lane_ref(lane), lower(new_sha), lower(old_sha)});
        if (!out)
        {
            return std::unexpected(out.error());
        }
        return LaneCasResult{.applied = out->first == 0, .exit_code = out->first, .output = tail(out->second)};
    }

    namespace
    {
        std::mutex& lane_cas_window_hook_mutex()
        {
            static std::mutex mutex;
            return mutex;
        }

        LaneCasWindowHook& lane_cas_window_hook()
        {
            static LaneCasWindowHook hook;
            return hook;
        }
    } // namespace

    void set_lane_cas_window_hook_for_testing(LaneCasWindowHook hook)
    {
        const std::lock_guard lock(lane_cas_window_hook_mutex());
        lane_cas_window_hook() = std::move(hook);
    }

    void run_lane_cas_window_hook(std::string_view phase, std::string_view action, std::string_view lane, const std::string& tip)
    {
        LaneCasWindowHook hook;
        {
            const std::lock_guard lock(lane_cas_window_hook_mutex());
            hook = lane_cas_window_hook();
        }
        if (hook)
        {
            hook(phase, action, lane, tip);
        }
    }

    std::expected<LaneCasResult, std::string> lane_cas_delete(const LaneGitRunner& own_worktree_git, std::string_view lane, const std::string& old_sha)
    {
        if (!is_lane_branch_name(lane))
        {
            return std::unexpected(lane_name_refusal(lane));
        }
        if (!is_hex40(old_sha))
        {
            return std::unexpected(std::string("a lane delete needs the full 40-hex sha the ref must still hold"));
        }
        auto out = own_worktree_git({"update-ref", "-d", lane_ref(lane), lower(old_sha)});
        if (!out)
        {
            return std::unexpected(out.error());
        }
        return LaneCasResult{.applied = out->first == 0, .exit_code = out->first, .output = tail(out->second)};
    }

    std::expected<std::vector<LaneStatus>, std::string> read_lane_git_status(
        const LaneGitRunner& git, const std::optional<std::string>& lane, std::int64_t now_unix)
    {
        std::vector<std::string> names;
        if (lane)
        {
            if (!is_lane_branch_name(*lane))
            {
                return std::unexpected(lane_name_refusal(*lane));
            }
            names.push_back(*lane);
        }
        else
        {
            auto listed = lane_git_list(git);
            if (!listed)
            {
                return std::unexpected(listed.error());
            }
            names = std::move(*listed);
        }
        auto primary_tip = lane_git_head(git);
        if (!primary_tip)
        {
            return std::unexpected(primary_tip.error());
        }

        std::vector<LaneStatus> out;
        for (const auto& name : names)
        {
            LaneStatus status;
            status.name = name;
            status.primary_tip = *primary_tip;
            auto tip = lane_git_tip(git, name);
            if (!tip)
            {
                return std::unexpected(tip.error());
            }
            if (!tip->has_value())
            {
                if (lane)
                {
                    return std::unexpected("lane " + name + " does not exist (no " + lane_ref(name) + ").");
                }
                continue; // deleted between the listing and this read
            }
            status.tip = **tip;
            auto base = lane_git_merge_base(git, status.tip, status.primary_tip);
            if (!base)
            {
                return std::unexpected(base.error());
            }
            status.merge_base = base->value_or(std::string{});
            auto counts = git({"rev-list", "--left-right", "--count", status.primary_tip + "..." + status.tip, "--"});
            if (!counts)
            {
                return std::unexpected(counts.error());
            }
            if (counts->first != 0)
            {
                return std::unexpected("`git rev-list --left-right --count` exited " + std::to_string(counts->first) + ": " + tail(counts->second));
            }
            for (const auto& line : lines_of(counts->second))
            {
                const auto tab = line.find('\t');
                if (tab == std::string::npos)
                {
                    continue;
                }
                const std::string left = line.substr(0, tab);
                const std::string right = line.substr(tab + 1);
                const auto digits = [](const std::string& s) {
                    return !s.empty() && std::all_of(s.begin(), s.end(), [](char c) { return c >= '0' && c <= '9'; });
                };
                if (digits(left) && digits(right))
                {
                    status.behind = std::stoll(left);
                    status.ahead = std::stoll(right);
                }
            }
            auto log = git({"log", "--no-decorate", "--format=%x1e%H%x1f%s", "-n", std::to_string(kLaneStatusCommitCap + 1),
                status.primary_tip + ".." + status.tip, "--"});
            if (!log)
            {
                return std::unexpected(log.error());
            }
            if (log->first != 0)
            {
                return std::unexpected("`git log` exited " + std::to_string(log->first) + ": " + tail(log->second));
            }
            for (const auto& line : lines_of(log->second))
            {
                const auto marker = line.find('\x1e');
                if (marker == std::string::npos)
                {
                    continue;
                }
                const auto sep = line.find('\x1f', marker + 1);
                if (sep == std::string::npos)
                {
                    continue;
                }
                const std::string sha = line.substr(marker + 1, sep - marker - 1);
                if (!is_hex40(sha))
                {
                    continue;
                }
                if (static_cast<int>(status.commits.size()) >= kLaneStatusCommitCap)
                {
                    status.commits_truncated = true;
                    break;
                }
                status.commits.push_back(LaneCommit{.sha = lower(sha), .subject = line.substr(sep + 1), .lane_rows = {}});
            }
            auto ledger = lane_git_ledger(git, name);
            if (!ledger)
            {
                return std::unexpected(ledger.error());
            }
            status.ledger = std::move(*ledger);
            status.due = lane_due(status.ledger, now_unix);
            out.push_back(std::move(status));
        }
        return out;
    }

    namespace
    {
        // Who a lane belongs to, read from its ledger (oldest first): the
        // lane_create line's owner= and its origin (task=<id>, or
        // origin=<kind>:<id>; "task=-" / "origin=operator" = none), plus
        // every session= and task= any ledger line names.
        struct LaneOwnership
        {
            std::string owner;
            std::string origin_kind;
            std::string origin_id;
            std::vector<std::string> sessions;
            std::vector<std::string> tasks;
        };

        void push_unique(std::vector<std::string>& into, std::string value)
        {
            if (std::find(into.begin(), into.end(), value) == into.end())
            {
                into.push_back(std::move(value));
            }
        }

        [[nodiscard]] bool contains_id(const std::vector<std::string>& ids, std::string_view id)
        {
            return std::find(ids.begin(), ids.end(), id) != ids.end();
        }

        [[nodiscard]] LaneOwnership lane_ownership(const std::vector<LaneLedgerEntry>& ledger)
        {
            LaneOwnership out;
            bool created = false;
            for (const auto& entry : ledger)
            {
                if (!created && entry.verb == "lane_create")
                {
                    created = true;
                    out.owner = entry.field("owner");
                    const std::string task = entry.field("task");
                    const std::string origin = entry.field("origin");
                    const auto colon = origin.find(':');
                    if (!task.empty() && task != "-")
                    {
                        out.origin_kind = "task";
                        out.origin_id = task;
                    }
                    else if (colon != std::string::npos && colon > 0 && colon + 1 < origin.size())
                    {
                        out.origin_kind = origin.substr(0, colon);
                        out.origin_id = origin.substr(colon + 1);
                    }
                }
                if (std::string session = entry.field("session"); !session.empty() && session != "operator")
                {
                    push_unique(out.sessions, std::move(session));
                }
                if (std::string task = entry.field("task"); !task.empty() && task != "-")
                {
                    push_unique(out.tasks, std::move(task));
                }
            }
            return out;
        }

        // A worktree path as the lane rule compares it: Storage::
        // normalize_path's spelling, lower-cased (Windows paths), no
        // trailing separator. "" stays "".
        [[nodiscard]] std::string worktree_key(std::string_view path)
        {
            if (path.empty())
            {
                return {};
            }
            std::string key = lower(Storage::normalize_path(path));
            while (key.size() > 1 && key.back() == '/')
            {
                key.pop_back();
            }
            return key;
        }

        // An operator (sessionless) job on a session-owned
        // lane counts only when it runs in the lane's sweep worktree -- the
        // recorded working_dir of a session the ledger names as a mover
        // (session=: the Verifiers that merged into / rebased the lane).
        // nullopt = not the lane's.
        [[nodiscard]] std::expected<std::optional<std::string>, Error> operator_job_in_sweep_worktree(
            Storage::Database& db, const Storage::BuildJobRow& job, const LaneOwnership& own)
        {
            const std::string job_dir = worktree_key(job.working_dir);
            if (job_dir.empty())
            {
                return std::optional<std::string>{};
            }
            for (const auto& mover : own.sessions)
            {
                auto row = Storage::get_agent_session(db, mover);
                if (!row)
                {
                    return std::unexpected(row.error());
                }
                if (row->has_value() && worktree_key((*row)->working_dir) == job_dir)
                {
                    return std::optional<std::string>{"an operator job in the lane's sweep worktree " + (*row)->working_dir + " (the checkout of " +
                        mover + ", named in the lane ledger)"};
                }
            }
            return std::optional<std::string>{};
        }
    } // namespace

    std::expected<std::optional<std::string>, Error> lane_sweep_job_belongs(
        Storage::Database& db, const Storage::BuildJobRow& job, const std::vector<LaneLedgerEntry>& ledger)
    {
        using Reason = std::optional<std::string>;
        const LaneOwnership own = lane_ownership(ledger);
        if (own.owner.empty() || own.owner == "operator" || own.owner == "-")
        {
            return Reason{"the lane's ledger names no owning session, so every running sweep on its tip counts"};
        }
        if (job.session_id.empty())
        {
            // An operator/stdio job is not the lane's merely
            // because it has no session to place.
            return operator_job_in_sweep_worktree(db, job, own);
        }
        if (job.session_id == own.owner)
        {
            return Reason{"the lane owner's own job"};
        }
        if (contains_id(own.sessions, job.session_id))
        {
            return Reason{"its session moved this lane (named in the lane ledger)"};
        }
        auto owner_row = Storage::get_agent_session(db, own.owner);
        if (!owner_row)
        {
            return std::unexpected(owner_row.error());
        }
        const bool owner_reaped = !owner_row->has_value();
        auto job_row = Storage::get_agent_session(db, job.session_id);
        if (!job_row)
        {
            return std::unexpected(job_row.error());
        }
        if (!job_row->has_value())
        {
            // No role, lineage or origin left to judge it by: fail safe.
            return Reason{"its session row is gone, so its place in the lane owner's subtree cannot be computed"};
        }

        // The owner's delegation subtree, across a context rotation: a
        // rotation reparents the predecessor's running children onto the
        // successor (reparent_running_children) and links the successor
        // spawned_by the predecessor's parent, so every member of the
        // owner's lineage is a root of the lane's subtree.
        // once the owner's row is reaped (24 h after it exited) its own
        // lineage_id is unreadable, but delete_agent_session keeps every
        // other member's lineage_id and hands the owner's children to its
        // rotation successor (else its parent) -- so the members of a
        // lineage the owner ROOTED (lineage_id == owner) are still roots.
        // An owner that was itself a successor leaves only the origin rule.
        const std::string reaped = owner_reaped ? " (owner row reaped)" : "";
        std::vector<std::string> roots{own.owner};
        const std::string lineage = owner_reaped ? own.owner : (*owner_row)->lineage_id.value_or("");
        if (!lineage.empty())
        {
            auto members = Storage::list_lineage(db, lineage);
            if (!members)
            {
                return std::unexpected(members.error());
            }
            for (const auto& member : *members)
            {
                push_unique(roots, member.session_id);
            }
        }
        for (const auto& root : roots)
        {
            if (root == job.session_id)
            {
                return Reason{"a rotation of the lane owner " + own.owner + reaped};
            }
            auto descendants = Storage::list_session_descendant_ids(db, root);
            if (!descendants)
            {
                return std::unexpected(descendants.error());
            }
            if (contains_id(*descendants, job.session_id))
            {
                return Reason{"in the lane owner " + root + "'s delegation subtree" + reaped};
            }
        }

        // A Verifier from outside the subtree (e.g. launched by a fresh
        // Overseer after the owner exited, or after its row was reaped)
        // whose job origin -- copied from its session's 'spawned' link --
        // is the lane's. An unresolvable binding may be a Verifier: it
        // counts. Anything else is not the lane's, owner row or not.
        const std::string matched = owner_reaped ? "origin-matched Verifier, owner row reaped: " : "";
        auto authority = session_authority(db, **job_row);
        if (!authority)
        {
            return std::unexpected(authority.error());
        }
        const bool verifier_like = authority->unresolved() ||
            (authority->resolved() &&
                ((authority->gate_bits & static_cast<std::uint32_t>(Orchestrator::kRoleCapPrimaryMergeFfGated)) != 0 || authority->report_gate_applies()));
        if (verifier_like && !job.origin_id.empty())
        {
            if (!own.origin_id.empty() && job.origin_kind == own.origin_kind && job.origin_id == own.origin_id)
            {
                return Reason{matched + "a Verifier spawned from the lane's own origin " + own.origin_kind + ":" + own.origin_id};
            }
            if (job.origin_kind == "task")
            {
                if (contains_id(own.tasks, job.origin_id))
                {
                    return Reason{matched + "a Verifier of task " + job.origin_id + ", named in the lane ledger"};
                }
                if (own.origin_kind == "plan")
                {
                    auto task = Storage::get_task(db, job.origin_id);
                    if (!task)
                    {
                        return std::unexpected(task.error());
                    }
                    if (task->has_value() && (*task)->plan_id == own.origin_id)
                    {
                        return Reason{matched + "a Verifier of task " + job.origin_id + " of the lane's origin plan " + own.origin_id};
                    }
                }
            }
        }
        return Reason{};
    }

    std::expected<std::optional<LaneSweepJob>, Error> find_lane_sweep_job(
        Storage::Database& db, std::string_view tip, const std::vector<LaneLedgerEntry>& ledger)
    {
        const std::string wanted = lower(tip);
        if (!is_hex40(wanted))
        {
            return std::optional<LaneSweepJob>{};
        }
        // A web-only lane tip is
        // swept by a plain `webtest` job, so one on the tip freezes the lane
        // too. A scope=browser webtest is advisory (never an attestation),
        // so it is no sweep.
        const auto is_sweep_action = [](const Storage::BuildJobRow& row) {
            if (row.action == "test" || row.action == "all")
            {
                return true;
            }
            return row.action == "webtest" && row.targets_json.find("\"scope=browser\"") == std::string::npos;
        };
        // A light job never attests a lane tip full: an Implementer's
        // self-check on a worktree still at the tip is no sweep. Light = the
        // scope kind the runner and the attestation read from the row is not
        // Full (ToolsBuild.cpp record_build_job_attestation: light_job = test
        // && scope != Full), so quick, touched, cases, area
        // and any later kind follow without a list here. PARSED, never a
        // substring: malformed or crafted targets_json (a plain test's target
        // `x","scope=...`) decodes to Full, so it stays a sweep.
        const auto is_light = [](const Storage::BuildJobRow& row) {
            return Tools::TestScope::kind_from_targets_json(row.action, row.targets_json) != Tools::TestScope::Kind::Full;
        };
        const auto matches = [&](const Storage::BuildJobRow& row) {
            return row.attempt_of.empty() && is_sweep_action(row) && !is_light(row) && lower(row.head_sha) == wanted;
        };
        // RUNNING only: a queued job has not started a sweep. The
        // post-CAS re-check (ToolsGit lane_move_unless_frozen) still holds
        // with "starts" = the row turns running: a job running before the
        // re-check is caught and the move rolled back; one that starts later
        // gates a sha that is no longer the tip.
        auto running = Storage::list_running_build_jobs(db);
        if (!running)
        {
            return std::unexpected(running.error());
        }
        for (auto& row : *running)
        {
            if (!matches(row))
            {
                continue;
            }
            auto belongs = lane_sweep_job_belongs(db, row, ledger);
            if (!belongs)
            {
                return std::unexpected(belongs.error());
            }
            if (belongs->has_value())
            {
                return std::optional<LaneSweepJob>{LaneSweepJob{.job = std::move(row), .why = std::move(**belongs)}};
            }
        }
        return std::optional<LaneSweepJob>{};
    }

    std::expected<void, Error> attach_lane_db_facts(Storage::Database& db, std::vector<LaneStatus>& lanes)
    {
        for (auto& lane : lanes)
        {
            auto on_tip = Storage::list_gate_attestations_for_commit(db, lane.tip);
            if (!on_tip)
            {
                return std::unexpected(on_tip.error());
            }
            lane.full_rows.clear();
            for (auto& row : *on_tip)
            {
                if (row.scope == "full")
                {
                    lane.full_rows.push_back(std::move(row));
                }
            }
            for (auto& commit : lane.commits)
            {
                auto rows = Storage::list_gate_attestations_for_commit(db, commit.sha);
                if (!rows)
                {
                    return std::unexpected(rows.error());
                }
                commit.lane_rows.clear();
                for (auto& row : *rows)
                {
                    // A web row admits a lane merge of a
                    // web-only commit, so it is listed beside the lane rows
                    // (each row carries its `scope`).
                    if (row.scope == "lane" || row.scope == "web")
                    {
                        commit.lane_rows.push_back(std::move(row));
                    }
                }
            }
            auto sweep = find_lane_sweep_job(db, lane.tip, lane.ledger);
            if (!sweep)
            {
                return std::unexpected(sweep.error());
            }
            lane.sweep_job.reset();
            lane.sweep_why.clear();
            if (sweep->has_value())
            {
                lane.sweep_job = std::move((*sweep)->job);
                lane.sweep_why = std::move((*sweep)->why);
            }
        }
        return {};
    }

    nlohmann::json lane_ledger_json(const std::vector<LaneLedgerEntry>& ledger)
    {
        nlohmann::json out = nlohmann::json::array();
        for (const auto& entry : ledger)
        {
            nlohmann::json fields = nlohmann::json::object();
            for (const auto& [k, v] : entry.fields)
            {
                fields[k] = v;
            }
            out.push_back(nlohmann::json{
                {"at", iso_utc(entry.at_unix)},
                {"atUnix", entry.at_unix},
                {"sha", entry.sha},
                {"verb", entry.verb},
                {"fields", std::move(fields)},
                {"line", entry.line},
            });
        }
        return out;
    }

    nlohmann::json lane_status_json(const LaneStatus& lane)
    {
        nlohmann::json commits = nlohmann::json::array();
        for (const auto& commit : lane.commits)
        {
            nlohmann::json rows = nlohmann::json::array();
            for (const auto& row : commit.lane_rows)
            {
                rows.push_back(attestation_json(row));
            }
            commits.push_back(nlohmann::json{{"sha", commit.sha}, {"subject", commit.subject}, {"laneAttestations", std::move(rows)}});
        }
        nlohmann::json full = nlohmann::json::array();
        for (const auto& row : lane.full_rows)
        {
            full.push_back(attestation_json(row));
        }
        nlohmann::json sweep = nullptr;
        if (lane.sweep_job)
        {
            sweep = nlohmann::json{{"jobId", lane.sweep_job->job_id}, {"sessionId", lane.sweep_job->session_id},
                {"action", lane.sweep_job->action}, {"status", lane.sweep_job->status}, {"headSha", lane.sweep_job->head_sha}};
        }
        return nlohmann::json{
            {"lane", lane.name},
            {"ref", lane_ref(lane.name)},
            {"tip", lane.tip},
            {"primaryTip", lane.primary_tip},
            {"mergeBase", lane.merge_base.empty() ? nlohmann::json(nullptr) : nlohmann::json(lane.merge_base)},
            {"ahead", lane.ahead},
            {"behind", lane.behind},
            {"landed", lane.ahead == 0},
            {"commits", std::move(commits)},
            {"commitsTruncated", lane.commits_truncated},
            {"ledger", lane_ledger_json(lane.ledger)},
            {"fullAttestations", std::move(full)},
            {"sweepJob", std::move(sweep)},
            {"frozen", lane.sweep_job.has_value()},
            {"due",
                nlohmann::json{{"tasks", lane.due.tasks}, {"age", lane.due.age}, {"any", lane.due.any()}, {"merges", lane.due.merges},
                    {"ageHours", lane.due.age_hours},
                    {"createdAt", lane.due.created_at ? nlohmann::json(iso_utc(*lane.due.created_at)) : nlohmann::json(nullptr)},
                    {"taskCap", kLaneDueTasks}, {"ageCapHours", kLaneDueAgeSeconds / 3600}}},
        };
    }
} // namespace kaarne::Mcp
