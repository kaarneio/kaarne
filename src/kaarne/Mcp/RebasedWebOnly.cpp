// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Mcp/RebasedWebOnly.hpp"

#include "kaarne/Mcp/MergeAdmission.hpp"
#include "kaarne/Orchestrator/Worktree.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <expected>
#include <tuple>
#include <utility>
#include <vector>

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

        [[nodiscard]] std::string trimmed(std::string text)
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

        [[nodiscard]] RebasedWebOnlyCheck refused(RebasedWebOnlyCheck out, std::string failed, std::string reason)
        {
            out.ok = false;
            out.failed = std::move(failed);
            out.reason = std::move(reason);
            return out;
        }
    } // namespace

    RebasedWebOnlyCheck verify_rebased_web_only(
        const std::filesystem::path& repo_dir, std::string_view old_sha, std::string_view new_sha, int total_timeout_ms)
    {
        RebasedWebOnlyCheck out;
        out.old_sha = lower_copy(old_sha);
        out.new_sha = lower_copy(new_sha);
        if (!is_full_sha(out.old_sha) || !is_full_sha(out.new_sha))
        {
            return refused(std::move(out), "input",
                "the pre-rebase sha \"" + std::string(old_sha) + "\" and the new sha \"" + std::string(new_sha) +
                    "\" must both be full 40-character shas");
        }
        if (out.old_sha == out.new_sha)
        {
            return refused(std::move(out), "input",
                "the full gate already ran on " + short_sha(out.new_sha) + " itself -- nothing was rebased (attest it the plain way)");
        }

        using Clock = std::chrono::steady_clock;
        const auto deadline = Clock::now() + std::chrono::milliseconds(std::max(0, total_timeout_ms));
        Orchestrator::ScopedGitLogLabel label("attest rebased-web-only " + short_sha(out.new_sha));
        const auto git = [&](const std::vector<std::string>& args) -> std::expected<std::pair<int, std::string>, std::string> {
            const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now()).count();
            if (remaining <= 0)
            {
                return std::unexpected("the check's git budget (" + std::to_string(total_timeout_ms) + " ms) ran out before `git " + args.front() + "`");
            }
            auto result = Orchestrator::run_git_bounded(repo_dir, args, static_cast<int>(remaining));
            if (!result)
            {
                return std::unexpected("`git " + args.front() + "` failed: " + result.error().message);
            }
            return std::move(*result);
        };
        const auto git_failed = [&](const std::string& why) {
            return refused(std::move(out), "git", "could not verify the rebase (" + why + ")");
        };

        // The two parents. A root commit has none: there is no base to compare.
        const auto first_parent = [&](const std::string& sha, std::string& parent) -> std::expected<bool, std::string> {
            auto resolved = git({"rev-parse", "--verify", "--quiet", sha + "^1^{commit}"});
            if (!resolved)
            {
                return std::unexpected(resolved.error());
            }
            if (resolved->first != 0)
            {
                return false;
            }
            parent = lower_copy(trimmed(resolved->second));
            if (!is_full_sha(parent))
            {
                return std::unexpected("`git rev-parse " + short_sha(sha) + "^1` printed \"" + trimmed(resolved->second) + "\"");
            }
            return true;
        };
        for (auto [sha, parent, what] : {std::tuple{&out.old_sha, &out.old_base_sha, "pre-rebase sha"},
                 std::tuple{&out.new_sha, &out.new_parent_sha, "new sha"}})
        {
            auto has_parent = first_parent(*sha, *parent);
            if (!has_parent)
            {
                return git_failed(has_parent.error());
            }
            if (!*has_parent)
            {
                return refused(std::move(out), "input",
                    std::string("the ") + what + " " + short_sha(*sha) + " has no parent commit (or is not a commit in this repository)");
            }
        }

        // (a) the non-web change, byte for byte.
        const auto non_web_diff = [&](const std::string& from, const std::string& to) {
            return git({"diff", "--no-color", "--no-ext-diff", "--no-textconv", "--no-renames", "--binary", "--full-index", from, to, "--",
                ":(top)", ":(top,exclude)" + std::string(kRebasedWebOnlyWebDir)});
        };
        auto old_diff = non_web_diff(out.old_base_sha, out.old_sha);
        if (!old_diff)
        {
            return git_failed(old_diff.error());
        }
        if (old_diff->first != 0)
        {
            return git_failed("`git diff " + short_sha(out.old_base_sha) + " " + short_sha(out.old_sha) + "` exited " + std::to_string(old_diff->first) +
                ": " + trimmed(old_diff->second));
        }
        auto new_diff = non_web_diff(out.new_parent_sha, out.new_sha);
        if (!new_diff)
        {
            return git_failed(new_diff.error());
        }
        if (new_diff->first != 0)
        {
            return git_failed("`git diff " + short_sha(out.new_parent_sha) + " " + short_sha(out.new_sha) + "` exited " +
                std::to_string(new_diff->first) + ": " + trimmed(new_diff->second));
        }
        const std::string& old_text = old_diff->second;
        const std::string& new_text = new_diff->second;
        if (old_text.empty() || new_text.empty())
        {
            return refused(std::move(out), "a",
                std::string("(a) the non-web diff (git diff <parent> <sha> -- . ':!web') is EMPTY for ") +
                    (old_text.empty() ? "the pre-rebase sha " + short_sha(out.old_sha) : "the new sha " + short_sha(out.new_sha)) +
                    " -- that is a web-only item: the web lane's own attestation is its path, not a rebased full gate");
        }
        if (old_text != new_text)
        {
            const auto mismatch = std::mismatch(old_text.begin(), old_text.end(), new_text.begin(), new_text.end());
            const std::size_t offset = static_cast<std::size_t>(mismatch.first - old_text.begin());
            return refused(std::move(out), "a",
                "(a) the non-web diff differs: git diff " + short_sha(out.old_base_sha) + " " + short_sha(out.old_sha) + " -- . ':!web' (" +
                    std::to_string(old_text.size()) + " bytes) != git diff " + short_sha(out.new_parent_sha) + " " + short_sha(out.new_sha) +
                    " -- . ':!web' (" + std::to_string(new_text.size()) + " bytes), first difference at byte " + std::to_string(offset) +
                    " -- the C++ change that was gated is not the one being attested; run the full gate on " + short_sha(out.new_sha));
        }
        out.non_web_diff_bytes = old_text.size();

        // (b) the tip moved web-only: B_old strictly before P_new, every changed path under web/.
        const std::string tip_move = short_sha(out.old_base_sha) + ".." + short_sha(out.new_parent_sha);
        if (out.old_base_sha == out.new_parent_sha)
        {
            return refused(std::move(out), "b",
                "(b) the tip did not move: the pre-rebase sha and the new sha share the parent " + short_sha(out.new_parent_sha) +
                    " -- there is no web-only tip move to carry the gate across");
        }
        auto ancestor = git({"merge-base", "--is-ancestor", out.old_base_sha, out.new_parent_sha});
        if (!ancestor)
        {
            return git_failed(ancestor.error());
        }
        if (ancestor->first == 1)
        {
            return refused(std::move(out), "b",
                "(b) not a tip move: the gate's base " + short_sha(out.old_base_sha) + " is not an ancestor of the new parent " +
                    short_sha(out.new_parent_sha));
        }
        if (ancestor->first != 0)
        {
            return git_failed("`git merge-base --is-ancestor` exited " + std::to_string(ancestor->first) + ": " + trimmed(ancestor->second));
        }
        auto moved = git({"diff-tree", "-r", "-z", "--no-renames", "--no-commit-id", "--ignore-submodules=none", out.old_base_sha, out.new_parent_sha});
        if (!moved)
        {
            return git_failed(moved.error());
        }
        if (moved->first != 0)
        {
            return git_failed("`git diff-tree` exited " + std::to_string(moved->first) + ": " + trimmed(moved->second));
        }
        auto entries = parse_raw_diff_z(moved->second);
        if (!entries)
        {
            return git_failed("`git diff-tree` output: " + entries.error());
        }
        const WebOnlyRules web_rules{.paths = {WebOnlyRuleEntry{.path = std::string(kRebasedWebOnlyWebDir), .dir_only = true}}, .exclude = {}};
        std::vector<std::string> offending;
        std::size_t offending_count = 0;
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
            else if (path_is_web(entry.path, web_rules))
            {
                continue;
            }
            ++offending_count;
            if (offending.size() < 3)
            {
                offending.push_back(entry.path + note);
            }
        }
        if (offending_count > 0)
        {
            std::string listed = offending.front();
            for (std::size_t i = 1; i < offending.size(); ++i)
            {
                listed += ", " + offending[i];
            }
            if (offending_count > offending.size())
            {
                listed += " and " + std::to_string(offending_count - offending.size()) + " more";
            }
            return refused(std::move(out), "b",
                "(b) the tip move " + tip_move + " is not web-only (" + listed +
                    ") -- a C++ change landed under the gate; rebase and run the full gate on " + short_sha(out.new_sha));
        }
        out.ok = true;
        out.failed.clear();
        out.reason.clear();
        return out;
    }
} // namespace kaarne::Mcp
