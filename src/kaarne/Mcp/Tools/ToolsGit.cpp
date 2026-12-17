// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Mcp/Tools/ToolsGit.hpp"

#include "kaarne/Env.hpp"
#include "kaarne/Json.hpp"
#include "kaarne/KaarneInitMcpJson.hpp"
#include "kaarne/Mcp/LaneRefs.hpp"
#include "kaarne/Mcp/MergeAdmission.hpp"
#include "kaarne/Mcp/RoleBinding.hpp"
#include "kaarne/Mcp/RoleCapabilities.hpp"
#include "kaarne/Mcp/ToolDeps.hpp"
#include "kaarne/Mcp/Tools/ToolHelpers.hpp"
#include "kaarne/Mcp/Tools/WakeProducers.hpp"
#include "kaarne/Mcp/Tools/ResultBudget.hpp"
#include "kaarne/Platform/Paths.hpp"
#include "kaarne/Orchestrator/Worktree.hpp"
#include "kaarne/Storage/AgentSessionStore.hpp"
#include "kaarne/Storage/ChangeStore.hpp"
#include "kaarne/Storage/GateAttestationStore.hpp"
#include "kaarne/Storage/PathNormalize.hpp"
#include "kaarne/Storage/WorkStore.hpp"
#include "kaarne/Storage/WorkspaceStore.hpp"
#include "kaarne/TextUtils.hpp"
#include "kaarne/Utf8Path.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <iostream>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace kaarne::Mcp::Tools
{
    namespace
    {
        // Every action below takes `repoRoot` — the main checkout `git
        // worktree add`/`git worktree list`/`git worktree remove` runs
        // against, exactly Worktree.hpp's own `repo_root` parameter. A
        // raw filesystem path, deliberately NOT Kaarne's own canonical
        // "workspace_slug/repo_key" `repo` argument the index/journal/
        // work tools use: this tool operates on a real git checkout on
        // disk, which may or may not be one Kaarne has ever indexed —
        // requiring it to already be a registered repo first would make
        // this tool unusable for exactly the case it exists to help with
        // (setting up an isolated worktree BEFORE anything has indexed
        // it). ErrorCode::InvalidParams (not a filesystem-level error)
        // when it's missing/empty — a mistake in the call, not something
        // git or the filesystem can report more specifically.
        [[nodiscard]] std::expected<std::filesystem::path, Error> require_repo_root(const nlohmann::json& arguments, std::string_view action)
        {
            auto repo_root = require_field<std::string>(arguments, "repoRoot");
            if (!repo_root)
            {
                return std::unexpected(Error{
                    .code = ErrorCode::InvalidParams,
                    .message = "git action=\"" + std::string(action) + "\" requires a string `repoRoot` (the main checkout's path)",
                });
            }
            return kaarne::path_from_utf8(*repo_root);
        }

        [[nodiscard]] nlohmann::json worktree_info_json(const Orchestrator::WorktreeInfo& info)
        {
            return nlohmann::json{
                {"path", kaarne::utf8_string(info.path)},
                {"branch", info.branch},
                {"baseCommit", info.base_commit},
            };
        }

        // ==================================================================
        // Agents ran raw `git` for hundreds of reads and writes a day
        // because this tool only knew worktree lifecycle. Everything
        // below adds the read verbs agents actually run (log/status/diff/
        // show/rev-parse/branch --contains/rev-list --count) and the write
        // verbs (add/commit/rebase/cherry-pick in the caller's OWN
        // worktree; merge --ff-only into the primary checkout only for the
        // gated merging role).
        //
        // WHY THE TOOL ENFORCES THE TABLE ITSELF: the kaarne-guard-git
        // hooks (packaging/hooks/) are PreToolUse hooks on the Bash tool —
        // a git write this tool performs in-process never passes through
        // them. So every write here is decided against the SAME
        // RoleCapabilities.hpp grant table the hooks are drift-tested
        // against (tests/guard_git_script_test.cpp), with the SAME
        // gate attestation verdict (Storage::check_gate_
        // attestation — the function behind /internal/gate-attestations
        // the hook asks). Hook and tool cannot disagree about who may
        // write where.
        //
        // IDENTITY never comes from a tool argument: the calling session's
        // role and own worktree are its own agent_session row
        // (deps.own_agent_session_id — the same lookup ToolsBuild.cpp's
        // resolve_build_caller_context does). No owning session = the bare
        // operator (the human at the keyboard; the hooks are never
        // installed on a human's own primary checkout either), who is not
        // constrained here and must name the checkout explicitly (`path`).
        //
        // "PRIMARY CHECKOUT" is KAARNE_PROJECT_ROOT verbatim — the same env
        // var the hooks, ReportGate.cpp and the build tool treat as the one
        // checkout an operator's IDE opens.
        //
        // LOCK DISCIPLINE: every git subprocess runs inside its own
        // UnlockForSlowIo (run_git_tool below); every DB read (the session
        // row, the attestation verdict) runs on this dispatching thread
        // with dispatch_mutex_ held, never inside a write_queue job, and
        // nothing here touches AgentSessionRegistry.
        //
        // OUTPUT is bounded: every
        // new action enforces a hard byte budget (`maxChars`, default
        // 24 KB, max 96 KB) with the same shrink-to-fit backstop and
        // `truncated` marker; lists default small (log 20, status/diff
        // files 200, branches 50); diff/show default to a per-file stat,
        // a full patch is opt-in (`mode: "patch"`) and budget-clamped.
        // ==================================================================

        constexpr int kGitReadTimeoutMs = 30000;
        constexpr int kGitWriteTimeoutMs = 120000;
        constexpr std::size_t kGitOutputTailBytes = 2000;

        // Same budget pair + backstop as ToolsWork.cpp/ToolsOrchestrator.cpp —
        // duplicated per file rather than shared through ToolHelpers.*.
        inline constexpr std::size_t kDefaultResultByteBudget = 24 * 1024; // 24 KB
        inline constexpr std::size_t kMaxResultByteBudget = 96 * 1024;     // 96 KB

        [[nodiscard]] std::expected<std::size_t, Error> resolve_result_byte_budget(const nlohmann::json& arguments)
        {
            if (!arguments.is_object() || !arguments.contains("maxChars"))
            {
                return kDefaultResultByteBudget;
            }
            auto max_chars = invalid_params(
                require_field<int>(arguments, "maxChars"), "`maxChars` must be an integer, in (0, " + std::to_string(kMaxResultByteBudget) + "]");
            if (!max_chars)
            {
                return std::unexpected(std::move(max_chars).error());
            }
            if (*max_chars <= 0 || static_cast<std::size_t>(*max_chars) > kMaxResultByteBudget)
            {
                return std::unexpected(make_invalid_params(
                    "`maxChars` must be in (0, " + std::to_string(kMaxResultByteBudget) + "] (96 KB) — got " + std::to_string(*max_chars)));
            }
            return static_cast<std::size_t>(*max_chars);
        }

        void enforce_result_byte_budget(nlohmann::json& envelope, std::size_t budget_bytes, const std::string& hint)
        {
            auto total_size = [&]() { return envelope.dump().size(); };
            const std::size_t initial_size = total_size();
            if (initial_size <= budget_bytes)
            {
                return;
            }

            nlohmann::json* structured = envelope.contains("structuredContent") && envelope.at("structuredContent").is_object()
                ? &envelope.at("structuredContent")
                : nullptr;

            nlohmann::json dropped_counts = nlohmann::json::object();
            if (structured != nullptr)
            {
                // Linear replay of the old
                // drop-one-element-and-re-dump-everything loop (was
                // O(dropped x envelope bytes)). Same decisions, byte-identical result; see
                // ResultBudget.hpp. The marker is still written on every
                // drop in the old loop so its own bytes count toward the
                // budget check -- the helper keeps
                // that accounting and writes the final marker once.
                dropped_counts = detail::shrink_largest_arrays_to_budget(*structured, initial_size, budget_bytes, hint);
            }

            const bool has_text_content = envelope.contains("content") && envelope.at("content").is_array() &&
                !envelope.at("content").empty() && envelope.at("content").at(0).contains("text");
            if (!dropped_counts.empty() && has_text_content)
            {
                envelope.at("content").at(0).at("text").get_ref<std::string&>() += "\n…truncated: " + dropped_counts.dump() + "; " + hint + "\n";
            }

            if (total_size() > budget_bytes && has_text_content)
            {
                const std::string original_text = envelope.at("content").at(0).at("text").get<std::string>();
                const std::string marker = "\n…truncated: response exceeds " + std::to_string(budget_bytes) + " bytes; " + hint + "\n";
                std::string& text_ref = envelope.at("content").at(0).at("text").get_ref<std::string&>();
                std::size_t keep = original_text.size();
                int clamp_guard = 0;
                while (clamp_guard++ < 64)
                {
                    text_ref = (keep > 0 ? kaarne::truncate_utf8_safe(original_text, keep) : std::string()) + marker;
                    if (total_size() <= budget_bytes || keep == 0)
                    {
                        break;
                    }
                    const std::size_t overage = total_size() - budget_bytes;
                    keep = overage < keep ? keep - overage : 0;
                }
                if (structured != nullptr)
                {
                    (*structured)["truncated"] = nlohmann::json{{"dropped", dropped_counts}, {"textClamped", true}, {"hint", hint}};
                    // The marker itself adds bytes; one more clamp pass
                    // keeps the invariant (never over budget) honest.
                    while (total_size() > budget_bytes && keep > 0)
                    {
                        const std::size_t overage = total_size() - budget_bytes;
                        keep = overage < keep ? keep - overage : 0;
                        text_ref = (keep > 0 ? kaarne::truncate_utf8_safe(original_text, keep) : std::string()) + marker;
                    }
                }
            }
        }

        // ------------------------------------------------------------------
        // Small string helpers
        // ------------------------------------------------------------------

        [[nodiscard]] std::string rtrim(std::string s)
        {
            while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ' || s.back() == '\t'))
            {
                s.pop_back();
            }
            return s;
        }

        [[nodiscard]] std::vector<std::string> split_lines(const std::string& text)
        {
            std::vector<std::string> lines;
            std::string current;
            for (char c : text)
            {
                if (c == '\n')
                {
                    if (!current.empty() && current.back() == '\r')
                    {
                        current.pop_back();
                    }
                    lines.push_back(std::move(current));
                    current.clear();
                }
                else
                {
                    current += c;
                }
            }
            if (!current.empty())
            {
                if (current.back() == '\r')
                {
                    current.pop_back();
                }
                lines.push_back(std::move(current));
            }
            return lines;
        }

        [[nodiscard]] std::vector<std::string> split_on(const std::string& text, char separator)
        {
            std::vector<std::string> parts;
            std::string current;
            for (char c : text)
            {
                if (c == separator)
                {
                    parts.push_back(std::move(current));
                    current.clear();
                }
                else
                {
                    current += c;
                }
            }
            parts.push_back(std::move(current));
            return parts;
        }

        [[nodiscard]] bool all_digits(const std::string& s)
        {
            return !s.empty() && std::all_of(s.begin(), s.end(), [](unsigned char c) { return std::isdigit(c) != 0; });
        }

        [[nodiscard]] std::string lowercase(std::string s)
        {
            std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            return s;
        }

        // A comparison key for a directory path: normalized, forward
        // slashes, no trailing slash, case-folded only where the OS folds
        // (Platform::path_key: Windows paths are
        // case-insensitive; on POSIX /x/Repo and /x/repo are two different
        // checkouts and must never compare equal in the own-worktree /
        // primary-checkout guards below).
        [[nodiscard]] std::string path_key(const std::string& raw)
        {
            std::string key = Platform::path_key(Storage::normalize_path(raw));
            while (key.size() > 1 && key.back() == '/')
            {
                key.pop_back();
            }
            return key;
        }

        [[nodiscard]] bool key_equal_or_under(const std::string& candidate, const std::string& root)
        {
            if (root.empty() || candidate.empty())
            {
                return false;
            }
            if (candidate == root)
            {
                return true;
            }
            return candidate.size() > root.size() && candidate.starts_with(root) && candidate[root.size()] == '/';
        }

        [[nodiscard]] bool same_directory(const std::string& a, const std::string& b)
        {
            if (path_key(a) == path_key(b))
            {
                return true;
            }
            std::error_code ec;
            const bool equivalent = std::filesystem::equivalent(kaarne::path_from_utf8(a), kaarne::path_from_utf8(b), ec);
            return !ec && equivalent;
        }

        // path_key above is deliberately lexical-only (same
        // reasoning as Storage::normalize_path's own header comment — it
        // must work on paths that don't exist on this machine at all), so
        // two spellings of the SAME real directory that differ by more than
        // case/slash-direction/trailing-separator — a subst'd drive letter,
        // a junction/symlinked checkout, an 8.3 short-name spelling — still
        // come out lexically unequal even after path_key's own
        // normalization. weakly_canonical resolves those against the real
        // filesystem (it only requires the longest EXISTING ancestor of the
        // path to resolve, unlike canonical, which requires the whole path
        // to exist) — used here, on top of path_key's existing lexical
        // normalization, for the primary-checkout `key_equal_or_under`
        // comparisons in resolve_git_target below (same_directory already
        // has its own filesystem::equivalent fallback for the exact-match
        // case; key_equal_or_under's "target is nested under primary, or
        // primary is nested under target" case had no such fallback until
        // now). Falls back to the plain path_key on ANY resolution failure
        // (a deleted/unreachable root, a permissions error, or simply a
        // path that doesn't exist) — this can only ever make two paths
        // compare LESS equal than the lexical key would, never more, so it
        // never weakens the existing refusal behavior.
        [[nodiscard]] std::string canonical_path_key(const std::string& raw)
        {
            std::error_code ec;
            const std::filesystem::path canonical = std::filesystem::weakly_canonical(kaarne::path_from_utf8(raw), ec);
            if (ec || canonical.empty())
            {
                return path_key(raw);
            }
            return path_key(kaarne::utf8_string(canonical));
        }

        // ------------------------------------------------------------------
        // Argument parsing / validation
        // ------------------------------------------------------------------

        [[nodiscard]] std::expected<std::optional<std::string>, Error> optional_string(const nlohmann::json& arguments, const char* key)
        {
            if (!arguments.is_object() || !arguments.contains(key) || arguments.at(key).is_null())
            {
                return std::optional<std::string>{};
            }
            if (!arguments.at(key).is_string())
            {
                return std::unexpected(make_invalid_params(std::string("`") + key + "` must be a string"));
            }
            return std::optional<std::string>{arguments.at(key).get<std::string>()};
        }

        [[nodiscard]] std::expected<bool, Error> optional_bool(const nlohmann::json& arguments, const char* key)
        {
            if (!arguments.is_object() || !arguments.contains(key) || arguments.at(key).is_null())
            {
                return false;
            }
            if (!arguments.at(key).is_boolean())
            {
                return std::unexpected(make_invalid_params(std::string("`") + key + "` must be a boolean"));
            }
            return arguments.at(key).get<bool>();
        }

        // A string, or an array of strings. Absent = empty vector.
        [[nodiscard]] std::expected<std::vector<std::string>, Error> optional_string_list(const nlohmann::json& arguments, const char* key)
        {
            std::vector<std::string> values;
            if (!arguments.is_object() || !arguments.contains(key) || arguments.at(key).is_null())
            {
                return values;
            }
            const auto& value = arguments.at(key);
            if (value.is_string())
            {
                values.push_back(value.get<std::string>());
                return values;
            }
            if (!value.is_array())
            {
                return std::unexpected(make_invalid_params(std::string("`") + key + "` must be an array of strings"));
            }
            for (const auto& entry : value)
            {
                if (!entry.is_string())
                {
                    return std::unexpected(make_invalid_params(std::string("`") + key + "` must be an array of strings"));
                }
                values.push_back(entry.get<std::string>());
            }
            return values;
        }

        [[nodiscard]] std::expected<int, Error> bounded_int(const nlohmann::json& arguments, const char* key, int fallback, int min_value, int max_value)
        {
            if (!arguments.is_object() || !arguments.contains(key) || arguments.at(key).is_null())
            {
                return fallback;
            }
            if (!arguments.at(key).is_number_integer())
            {
                return std::unexpected(make_invalid_params(std::string("`") + key + "` must be an integer"));
            }
            const auto value = arguments.at(key).get<std::int64_t>();
            if (value < min_value || value > max_value)
            {
                return std::unexpected(make_invalid_params(
                    std::string("`") + key + "` must be in [" + std::to_string(min_value) + ", " + std::to_string(max_value) + "] — got " +
                    std::to_string(value)));
            }
            return static_cast<int>(value);
        }

        // A revision/ref/range argument. Never starts with '-' (it would be
        // read as an OPTION — `--output=<file>` is a write), never contains
        // whitespace/quotes/shell punctuation; the character set covers
        // every real rev spelling (names, shas, a..b, a...b, HEAD~2, x^{commit},
        // @{u}, HEAD:path).
        [[nodiscard]] std::expected<std::string, Error> validate_rev(const std::string& value, std::string_view field)
        {
            if (value.empty())
            {
                return std::unexpected(make_invalid_params("`" + std::string(field) + "` must not be empty"));
            }
            if (value.front() == '-')
            {
                return std::unexpected(make_invalid_params(
                    "`" + std::string(field) + "` \"" + value + "\" starts with '-' — refused (it would be parsed as a git option, not a revision)"));
            }
            for (char c : value)
            {
                const auto u = static_cast<unsigned char>(c);
                const bool ok = std::isalnum(u) != 0 || c == '.' || c == '_' || c == '/' || c == '-' || c == '@' || c == '{' || c == '}' ||
                    c == '~' || c == '^' || c == ':' || c == '+';
                if (!ok)
                {
                    return std::unexpected(make_invalid_params(
                        "`" + std::string(field) + "` \"" + value + "\" contains a character that is not valid in a git revision here"));
                }
            }
            return value;
        }

        // A read-side pathspec filter (log/diff `paths`). Passed after `--`
        // so it can never be an option; forward slashes; no quotes.
        [[nodiscard]] std::expected<std::vector<std::string>, Error> validate_filter_paths(std::vector<std::string> paths)
        {
            for (auto& path : paths)
            {
                if (path.empty() || path.front() == '-' || path.find_first_of("\"\r\n") != std::string::npos)
                {
                    return std::unexpected(make_invalid_params("`paths` entry \"" + path + "\" is not a valid path filter"));
                }
                std::replace(path.begin(), path.end(), '\\', '/');
            }
            return paths;
        }

        // ------------------------------------------------------------------
        // Running git
        // ------------------------------------------------------------------

        struct GitRun
        {
            int exit_code = 0;
            std::string output; // combined stdout+stderr
        };

        // One bounded `git` subprocess, with dispatch_mutex_ released for
        // its whole duration (slow I/O never holds it).
        // The `-c` prefixes are per-invocation only (never `git config`):
        // no fsmonitor daemon or auto-gc child outliving the call, no
        // editor ever opened (rebase/cherry-pick --continue), no colour,
        // unicode paths unquoted. --no-optional-locks: a READ (status,
        // diff) never takes .git/index.lock to opportunistically refresh
        // the index — so a read of the primary checkout is genuinely
        // read-only and never contends with the operator's own IDE/git.
        [[nodiscard]] std::expected<GitRun, Error> run_git_tool(
            ToolDeps& deps, const std::filesystem::path& cwd, const std::vector<std::string>& args, int timeout_ms)
        {
            std::vector<std::string> full{"--no-optional-locks", "-c", "core.fsmonitor=false", "-c", "gc.auto=0", "-c", "core.editor=true",
                "-c", "sequence.editor=true", "-c", "color.ui=false", "-c", "core.quotepath=false"};
            full.insert(full.end(), args.begin(), args.end());
            Orchestrator::ScopedGitLogLabel label("git-tool");
            UnlockForSlowIo unlocked(deps.dispatch_mutex_held_by_caller, deps.note_dispatch_unlocked_ms, deps.dispatch_holder_for_caller);
            auto result = Orchestrator::run_git_bounded(cwd, full, timeout_ms);
            if (!result)
            {
                return std::unexpected(make_internal_error("git: " + result.error().message));
            }
            return GitRun{.exit_code = result->first, .output = std::move(result->second)};
        }

        [[nodiscard]] std::string output_tail(const std::string& output)
        {
            std::string trimmed = rtrim(output);
            if (trimmed.size() <= kGitOutputTailBytes)
            {
                return trimmed;
            }
            // Keep the END (git's actual error is usually last).
            std::size_t start = trimmed.size() - kGitOutputTailBytes;
            while (start < trimmed.size() && (static_cast<unsigned char>(trimmed[start]) & 0xC0) == 0x80)
            {
                ++start;
            }
            return "…" + trimmed.substr(start);
        }

        [[nodiscard]] Error git_failed(std::string_view action, const GitRun& run)
        {
            return make_invalid_params(
                "git action=\"" + std::string(action) + "\": git exited " + std::to_string(run.exit_code) + ": " + output_tail(run.output));
        }

        // `git <args>` that must succeed; its combined output on success.
        [[nodiscard]] std::expected<std::string, Error> git_ok(
            ToolDeps& deps, std::string_view action, const std::filesystem::path& cwd, const std::vector<std::string>& args, int timeout_ms = kGitReadTimeoutMs)
        {
            auto run = run_git_tool(deps, cwd, args, timeout_ms);
            if (!run)
            {
                return std::unexpected(std::move(run).error());
            }
            if (run->exit_code != 0)
            {
                return std::unexpected(git_failed(action, *run));
            }
            return std::move(run->output);
        }

        // Full 40-hex sha of `rev^{commit}` in `cwd`, or nullopt.
        [[nodiscard]] std::expected<std::optional<std::string>, Error> resolve_sha(ToolDeps& deps, const std::filesystem::path& cwd, const std::string& rev)
        {
            auto run = run_git_tool(deps, cwd, {"rev-parse", "--verify", "--quiet", rev + "^{commit}"}, kGitReadTimeoutMs);
            if (!run)
            {
                return std::unexpected(std::move(run).error());
            }
            if (run->exit_code != 0)
            {
                return std::optional<std::string>{};
            }
            // The sha is the last non-empty line (stderr noise, if any,
            // comes before it in the combined stream).
            std::string sha;
            for (const auto& line : split_lines(run->output))
            {
                if (Storage::is_full_commit_sha(line))
                {
                    sha = lowercase(line);
                }
            }
            if (sha.empty())
            {
                return std::optional<std::string>{};
            }
            return std::optional<std::string>{sha};
        }

        [[nodiscard]] std::expected<std::optional<std::string>, Error> show_toplevel(ToolDeps& deps, const std::filesystem::path& dir)
        {
            std::error_code ec;
            if (!std::filesystem::is_directory(dir, ec) || ec)
            {
                return std::optional<std::string>{};
            }
            auto run = run_git_tool(deps, dir, {"rev-parse", "--show-toplevel"}, kGitReadTimeoutMs);
            if (!run)
            {
                return std::unexpected(std::move(run).error());
            }
            if (run->exit_code != 0)
            {
                return std::optional<std::string>{};
            }
            const auto lines = split_lines(run->output);
            for (auto it = lines.rbegin(); it != lines.rend(); ++it)
            {
                if (!it->empty())
                {
                    return std::optional<std::string>{*it};
                }
            }
            return std::optional<std::string>{};
        }

        // ------------------------------------------------------------------
        // Caller + target resolution, and the one policy table
        // ------------------------------------------------------------------

        struct GitCaller
        {
            bool is_operator = true; // no owning agent session
            std::string session_id;
            std::string role;        // agent_session.role — "" = ad-hoc (no capability)
            std::string working_dir; // the caller's own checkout
            // The caller's gate bits from its
            // own immutable launch binding (policy key x harness family) --
            // never its name. 0 for an ad-hoc or unresolvable session.
            std::uint32_t gate_bits = 0;
            std::string authority_label;

            [[nodiscard]] bool has_gate(RoleCapability capability) const
            {
                return (gate_bits & static_cast<std::uint32_t>(capability)) != 0;
            }
        };

        [[nodiscard]] std::expected<GitCaller, Error> resolve_git_caller(ToolDeps& deps, std::string_view action)
        {
            GitCaller caller;
            if (!deps.own_agent_session_id)
            {
                return caller;
            }
            caller.is_operator = false;
            caller.session_id = *deps.own_agent_session_id;
            auto row = Storage::get_agent_session(deps.db, caller.session_id);
            if (!row)
            {
                return std::unexpected(make_internal_error(row.error().message));
            }
            if (!row->has_value())
            {
                // Fail closed: a session we can't identify gets no
                // capabilities and no "own worktree".
                return std::unexpected(make_forbidden(
                    "git action=\"" + std::string(action) + "\": refused — no agent_session row for the calling session \"" + caller.session_id +
                    "\", so its role and own worktree cannot be verified"));
            }
            caller.role = (*row)->role;
            caller.working_dir = (*row)->working_dir;
            auto authority = session_authority(deps.db, **row);
            if (!authority)
            {
                return std::unexpected(make_internal_error(authority.error().message));
            }
            caller.gate_bits = authority->resolved() ? Orchestrator::harness_enforced_capabilities(authority->gate_bits, authority->harness) : 0u;
            caller.authority_label = authority->describe();
            return caller;
        }

        // Which env var actually supplied the value, so a refusal message
        // can say what the tool believes the primary root is AND where it
        // got that belief from, instead of silently going with whichever
        // candidate won. A third possible `env_var` value is
        // "daemon-coords sidecar" — see primary_checkout_root()'s own doc
        // comment below.
        struct PrimaryRootInfo
        {
            std::string path;
            std::string_view env_var; // "KAARNE_PROJECT_ROOT" | "KAARNE_REPO_ROOT" | "daemon-coords sidecar"
            // non-empty when `env_var` named a LINKED worktree (its value is
            // kept here verbatim) and `path` is that worktree's main checkout.
            std::string linked_worktree;
        };

        // primary_checkout_root()
        // below now needs to explain ITSELF when it fails: "unset" and "set
        // but not a real checkout" (the quick-chat scratch-dir shape)
        // are two materially different facts for
        // whoever reads the refusal, so a bare `optional<PrimaryRootInfo>`
        // can no longer carry the whole answer on its own —
        // `unresolved_reason` holds the "why not" prose, populated only
        // when `resolved` is nullopt.
        struct PrimaryRootLookup
        {
            std::optional<PrimaryRootInfo> resolved;
            std::string unresolved_reason;
        };

        struct GitTarget
        {
            std::filesystem::path toplevel;
            std::string toplevel_text;
            bool is_primary = false;
            bool is_own = false;
            PrimaryRootLookup primary_lookup; // resolved via primary_checkout_root(), when available
        };

        // Why KAARNE_REPO_ROOT is a candidate at all: `git
        // action="log" path="C:/Projects/app"` (and the backslash spelling)
        // was refused for a quick-chat session (cwd a repo-agnostic scratch
        // dir, "not a checkout") even though the SAME env var, read by the
        // real dashboard/HTTP daemon process at startup, correctly named
        // the primary (server.log "startup build-presets write ... for
        // C:\Projects\app\"). The handler below always runs in WHICHEVER
        // process received the call — for an orchestrator-launched
        // worktree session that's a nested per-session kaarne.exe that
        // normally DOES inherit the real primary's KAARNE_PROJECT_ROOT
        // ambiently (ToolsOrchestrator.cpp's launch action sets/reapplies
        // it on every spawned child, same as KAARNE_AGENT_ROLE —
        // kaarne-guard-git.sh's own IDENTITY comment documents exactly this
        // for the hook side), but a session launched outside that path (the
        // user's own `kaarne --detach`, which quick-chat sessions go
        // through) is not guaranteed to carry it forward — and then this
        // function returned nullopt no matter how `path` was spelled,
        // which rules out a pure path-FORMATTING bug (the backslash
        // form failed the same way). KAARNE_REPO_ROOT is the one other env var this codebase
        // already documents as naming the SAME primary checkout whenever a
        // worktree was actually created from one (Worktree.cpp's
        // provision_worktree: "repo_root's (the PRIMARY checkout's, never
        // worktree_path's) ..." — the value that becomes KAARNE_REPO_ROOT is
        // derived from that exact `repo_root` parameter) — trying it SECOND
        // costs nothing for a caller whose KAARNE_PROJECT_ROOT is already
        // correct, and recovers this exact class of session whenever
        // KAARNE_REPO_ROOT happens to still be ambient.
        //
        // Also, in a
        // quick-chat session's process KAARNE_PROJECT_ROOT can be not
        // unset but set WRONG, to the quick-chat scratch dir itself
        // (e.g. "C:\Users\...\.kaarne\quick-chat\session-..."). Cause:
        // Orchestrator::ensure_quick_chat_scratch_dir's own
        // write_mcp_json_stdio call always writes the scratch dir itself as
        // `project_root` (correct for tool discovery — Claude Code needs
        // SOME project_root — but wrong for "which checkout is primary").
        // Blindly trusting the first non-empty env var (the pre-existing
        // behavior above) meant this function returned the scratch dir with
        // total confidence and never even looked at KAARNE_REPO_ROOT, which
        // may have been valid all along. Two changes close this gap:
        //
        // 1. Every env-var candidate is now VALIDATED
        //    (resolves_to_real_git_checkout, below) before being trusted —
        //    "set" is no longer enough, it must actually be a git checkout
        //    on disk. A quick-chat scratch dir (a bare directory, no
        //    `.git`) fails this cheaply and falls through to the next
        //    candidate instead of being returned as-is.
        // 2. A third tier, tried only when BOTH env vars are absent or
        //    invalid: the daemon-coords sidecar
        //    (`<caller's own working_dir>/.kaarne/daemon.json`,
        //    KaarneInitMcpJson.hpp's read_daemon_sidecar) this exact scratch
        //    dir already gets written into (write_daemon_sidecar, called
        //    from ApiRoutes.cpp's own quick-chat launch site) now carries
        //    an OPTIONAL `primary_checkout_root` field — this daemon's own
        //    KAARNE_PROJECT_ROOT at the moment it minted the scratch dir,
        //    read back directly from disk, independent of whatever THIS
        //    (possibly different, possibly restarted) process's own
        //    environment says. This is the one piece of state genuinely
        //    outside this file's own process env, so it is the only
        //    candidate that survives "a process with neither var set, or
        //    both wrong" — exactly such a quick-chat session.
        //
        // Fails closed (nullopt, with `unresolved_reason` explaining why —
        // "unset" and "set but not a checkout" are reported distinctly) when
        // none of the three resolve — still true for a bare `kaarne
        // --detach` with no ambient environment AND no sidecar to consult
        // (e.g. an operator-run process outside any working_dir this daemon
        // ever provisioned), same fail-closed posture.
        [[nodiscard]] bool resolves_to_real_git_checkout(ToolDeps& deps, const std::string& path)
        {
            if (path.empty())
            {
                return false;
            }
            auto toplevel = show_toplevel(deps, kaarne::path_from_utf8(path));
            // A subprocess-spawn failure (deps.exec itself erroring, not
            // just git exiting nonzero — show_toplevel already folds a
            // nonzero git exit into `std::optional<std::string>{}`) is
            // treated the same as "not a checkout": fail closed, never
            // crash or silently trust an unvalidated candidate.
            return toplevel.has_value() && toplevel->has_value();
        }

        // A
        // Codex session's nested kaarne.exe is provisioned with
        // KAARNE_PROJECT_ROOT = its OWN linked worktree (docs/codex-mcp.md:
        // "for a linked worktree, cwd and KAARNE_PROJECT_ROOT are the worktree
        // path"; KaarneInitMcpJson.cpp write_codex_config_stdio,
        // CodexLaunchOverrides.cpp), which IS a real git checkout, so the
        // validation above accepted it and the worktree was taken for the
        // primary: path=<the real primary> was refused as "neither own nor
        // primary", and the session's own worktree was refused writes as
        // "the primary". A linked worktree is never the primary checkout by
        // definition; its main checkout is (Orchestrator::
        // linked_worktree_main_checkout, shared by the build tool and merge
        // admission, makes the same mapping from the on-disk metadata; this
        // read path asks git instead and is deliberately left as is).
        // Asks git in `path` for --git-dir and
        // --git-common-dir: equal = a main checkout (nullopt, `path` stands);
        // different = a linked worktree whose common dir must be named
        // `.git` and whose parent must itself answer --show-toplevel as a
        // real checkout, else nullopt (the caller then keeps the unmapped
        // value -- never a guess).
        [[nodiscard]] std::optional<std::string> main_checkout_of_linked_worktree(ToolDeps& deps, const std::string& path)
        {
            auto run = run_git_tool(deps, kaarne::path_from_utf8(path), {"rev-parse", "--path-format=absolute", "--git-dir", "--git-common-dir"},
                kGitReadTimeoutMs);
            if (!run || run->exit_code != 0)
            {
                return std::nullopt;
            }
            std::vector<std::string> lines;
            for (const auto& line : split_lines(run->output))
            {
                if (!rtrim(line).empty())
                {
                    lines.push_back(rtrim(line));
                }
            }
            if (lines.size() < 2)
            {
                return std::nullopt;
            }
            const std::string& git_dir = lines[lines.size() - 2];
            const std::string& common_dir = lines[lines.size() - 1];
            if (canonical_path_key(git_dir) == canonical_path_key(common_dir))
            {
                return std::nullopt; // a main checkout
            }
            const std::filesystem::path common = kaarne::path_from_utf8(common_dir);
            if (common.filename() != ".git")
            {
                return std::nullopt; // a bare repository's worktree: no main checkout to name
            }
            auto main_top = show_toplevel(deps, common.parent_path());
            if (!main_top || !main_top->has_value() || !same_directory(**main_top, kaarne::utf8_string(common.parent_path())))
            {
                return std::nullopt;
            }
            return **main_top;
        }

        [[nodiscard]] PrimaryRootLookup primary_checkout_root(ToolDeps& deps, const std::string& caller_working_dir)
        {
            std::vector<std::string> present_but_invalid;

            auto try_env = [&](const char* name) -> std::optional<PrimaryRootInfo> {
                auto value = kaarne::getenv_string(name);
                if (!value || value->empty())
                {
                    return std::nullopt;
                }
                if (resolves_to_real_git_checkout(deps, *value))
                {
                    if (auto main_checkout = main_checkout_of_linked_worktree(deps, *value))
                    {
                        return PrimaryRootInfo{.path = *main_checkout, .env_var = std::string_view(name), .linked_worktree = *value};
                    }
                    return PrimaryRootInfo{.path = *value, .env_var = std::string_view(name)};
                }
                present_but_invalid.push_back(
                    std::string(name) + "=\"" + *value + "\" is set but is not a real git checkout (e.g. a quick-chat scratch directory)");
                return std::nullopt;
            };

            if (auto found = try_env("KAARNE_PROJECT_ROOT"))
            {
                return PrimaryRootLookup{.resolved = found, .unresolved_reason = ""};
            }
            if (auto found = try_env("KAARNE_REPO_ROOT"))
            {
                return PrimaryRootLookup{.resolved = found, .unresolved_reason = ""};
            }

            if (!caller_working_dir.empty())
            {
                auto sidecar = kaarne::read_daemon_sidecar(caller_working_dir);
                if (sidecar.primary_checkout_root && !sidecar.primary_checkout_root->empty())
                {
                    if (resolves_to_real_git_checkout(deps, *sidecar.primary_checkout_root))
                    {
                        return PrimaryRootLookup{
                            .resolved = PrimaryRootInfo{.path = *sidecar.primary_checkout_root, .env_var = "daemon-coords sidecar"},
                            .unresolved_reason = ""};
                    }
                    present_but_invalid.push_back("the daemon-coords sidecar (\"" + caller_working_dir +
                        "/.kaarne/daemon.json\") names \"" + *sidecar.primary_checkout_root + "\" but it is not a real git checkout either");
                }
            }

            std::string reason;
            if (present_but_invalid.empty())
            {
                reason =
                    "no primary checkout is configured on this process (KAARNE_PROJECT_ROOT and KAARNE_REPO_ROOT are both unset/empty, "
                    "and no daemon-coords sidecar names one either)";
            }
            else
            {
                reason = "this process cannot identify a primary checkout: ";
                for (std::size_t i = 0; i < present_but_invalid.size(); ++i)
                {
                    reason += (i == 0 ? "" : "; ") + present_but_invalid[i];
                }
            }
            return PrimaryRootLookup{.resolved = std::nullopt, .unresolved_reason = reason};
        }

        // "this process believes the primary checkout is: ..." — the exact
        // phrase every refusal message below now includes verbatim (the
        // requirement: "error message must state which root the tool
        // believes is primary").
        // When nothing resolved,
        // prints `lookup.unresolved_reason` instead of a fixed generic
        // string, so a refusal distinguishes "unset" from "set but not a
        // checkout" (the live quick-chat failure mode) rather than
        // collapsing both into the same sentence.
        [[nodiscard]] std::string describe_primary_root(const PrimaryRootLookup& lookup)
        {
            if (!lookup.resolved)
            {
                return lookup.unresolved_reason;
            }
            if (!lookup.resolved->linked_worktree.empty())
            {
                return "\"" + lookup.resolved->path + "\", the main checkout of the linked worktree " + std::string(lookup.resolved->env_var) +
                    "=\"" + lookup.resolved->linked_worktree + "\"";
            }
            return std::string(lookup.resolved->env_var) + "=\"" + lookup.resolved->path + "\"";
        }

        // Every refusal names the resolved primary AND the caller's own
        // working_dir, so it is diagnosable from the error text alone.
        [[nodiscard]] std::string describe_resolution(const GitCaller& caller, const PrimaryRootLookup& lookup)
        {
            return "this process believes the primary checkout is: " + describe_primary_root(lookup) + "; your working_dir is \"" +
                (caller.working_dir.empty() ? std::string("<none>") : caller.working_dir) + "\"";
        }

        // Resolves the checkout a call operates on. `path` (alias
        // `repoRoot`) is any directory inside it; omitted, a session caller
        // gets its OWN working_dir (or, for `default_primary`, the primary
        // checkout), the operator must name one. Git itself answers "which
        // checkout is this" (rev-parse --show-toplevel), then that
        // toplevel is classified against the primary and the caller's own.
        [[nodiscard]] std::expected<GitTarget, Error> resolve_git_target(
            ToolDeps& deps, const GitCaller& caller, const nlohmann::json& arguments, std::string_view action, bool default_primary = false)
        {
            GitTarget target;
            target.primary_lookup = primary_checkout_root(deps, caller.working_dir);

            auto path_arg = optional_string(arguments, "path");
            if (!path_arg)
            {
                return std::unexpected(std::move(path_arg).error());
            }
            if (!path_arg->has_value())
            {
                auto repo_root_arg = optional_string(arguments, "repoRoot");
                if (!repo_root_arg)
                {
                    return std::unexpected(std::move(repo_root_arg).error());
                }
                *path_arg = *repo_root_arg;
            }

            std::string requested;
            bool defaulted_to_own = false;
            if (path_arg->has_value() && !(*path_arg)->empty())
            {
                requested = **path_arg;
            }
            else if (default_primary && target.primary_lookup.resolved)
            {
                requested = target.primary_lookup.resolved->path;
            }
            else if (!caller.is_operator && !caller.working_dir.empty())
            {
                requested = caller.working_dir;
                defaulted_to_own = true;
            }
            else
            {
                return std::unexpected(make_invalid_params(
                    "git action=\"" + std::string(action) + "\" needs `path` (a directory inside the checkout to run in)" +
                    (caller.is_operator ? " — the bare operator has no own worktree to default to" : " — the calling session has no recorded working_dir")));
            }

            auto toplevel = show_toplevel(deps, kaarne::path_from_utf8(requested));
            if (!toplevel)
            {
                return std::unexpected(std::move(toplevel).error());
            }
            if (!toplevel->has_value())
            {
                return std::unexpected(make_invalid_params(
                    "git action=\"" + std::string(action) + "\": \"" + requested + "\" is not a directory inside a git checkout"));
            }
            target.toplevel_text = **toplevel;
            target.toplevel = kaarne::path_from_utf8(target.toplevel_text);

            // canonical_path_key (weakly_canonical, on top of path_key's
            // own lexical normalize/lowercase/trailing-separator-strip) —
            // hypothesis (b): a
            // subst'd drive, a junction/symlinked checkout, or an 8.3
            // short-name spelling must still compare equal here.
            const std::string top_key = canonical_path_key(target.toplevel_text);
            if (target.primary_lookup.resolved)
            {
                const std::string primary_key = canonical_path_key(target.primary_lookup.resolved->path);
                // Equal, or nested either way — the hook's own substring
                // match and the build tool's path_equal_or_under are both
                // at least this broad; a checkout under the primary's
                // directory is treated as the primary (conservative).
                target.is_primary = same_directory(target.toplevel_text, target.primary_lookup.resolved->path) ||
                    key_equal_or_under(top_key, primary_key) || key_equal_or_under(primary_key, top_key);
            }

            if (!caller.is_operator && !caller.working_dir.empty())
            {
                if (defaulted_to_own)
                {
                    target.is_own = true;
                }
                else if (same_directory(target.toplevel_text, caller.working_dir))
                {
                    target.is_own = true;
                }
                else
                {
                    auto own_top = show_toplevel(deps, kaarne::path_from_utf8(caller.working_dir));
                    if (!own_top)
                    {
                        return std::unexpected(std::move(own_top).error());
                    }
                    target.is_own = own_top->has_value() && same_directory(target.toplevel_text, **own_top);
                }
            }
            return target;
        }

        // "chief (any variant)" — the policies holding `capability`,
        // derived from the code table (Orchestrator/PolicyGates.hpp).
        [[nodiscard]] std::string holders_of(RoleCapability capability)
        {
            std::string out;
            for (const auto& grant : kPolicyGateGrants)
            {
                if ((grant.capabilities & static_cast<std::uint32_t>(capability)) != 0)
                {
                    out += (out.empty() ? "" : ", ") + std::string(grant.policy_key) + " (any variant)";
                }
            }
            return out;
        }

        [[nodiscard]] std::string describe_caller(const GitCaller& caller)
        {
            return "role=\"" + (caller.role.empty() ? std::string("<none>") : caller.role) + "\" (session " + caller.session_id +
                (caller.role.empty() ? std::string() : ", binding " + caller.authority_label) + ")";
        }

        // Reads: any role, but only its OWN worktree or the primary
        // checkout (read-only). The operator: anywhere.
        [[nodiscard]] std::optional<Error> read_refusal(const GitCaller& caller, const GitTarget& target, std::string_view action)
        {
            if (caller.is_operator || target.is_own || target.is_primary)
            {
                return std::nullopt;
            }
            return make_forbidden(
                "git action=\"" + std::string(action) + "\": refused for " + describe_caller(caller) + " — \"" + target.toplevel_text +
                "\" is neither your own worktree nor the primary checkout (" + describe_resolution(caller, target.primary_lookup) +
                "); reads are scoped to those two. To read another session's branch, run the read against the "
                "primary checkout instead (path=<primary checkout>, ref=\"kaarne/<name>\") — "
                "branches are shared by every worktree.");
        }

        // add/commit/rebase/cherry_pick: the caller's OWN worktree only; the
        // primary checkout only for a role holding kRoleCapPrimaryWriteAny
        // (the hook's KAARNE_ROLES_PRIMARY_WRITE_ANY) — the SAME table the
        // hook enforces on the Bash path.
        [[nodiscard]] std::optional<Error> write_refusal(const GitCaller& caller, const GitTarget& target, std::string_view action)
        {
            if (caller.is_operator)
            {
                return std::nullopt;
            }
            if (target.is_primary)
            {
                if (caller.has_gate(kRoleCapPrimaryWriteAny))
                {
                    return std::nullopt;
                }
                return make_forbidden(
                    "git action=\"" + std::string(action) + "\": refused for " + describe_caller(caller) + " — \"" + target.toplevel_text +
                    "\" is the primary checkout (" + describe_resolution(caller, target.primary_lookup) +
                    "). Only a role with primary write authority (RoleCapabilities.hpp kRoleCapPrimaryWriteAny: " +
                    holders_of(kRoleCapPrimaryWriteAny) +
                    ") may write there; the Verifier's only primary write is action=\"merge\" (ff-only, attested). Commit in your own worktree "
                    "and submit it via orchestrator(report).");
            }
            if (target.is_own)
            {
                return std::nullopt;
            }
            return make_forbidden(
                "git action=\"" + std::string(action) + "\": refused for " + describe_caller(caller) + " — \"" + target.toplevel_text +
                "\" is not your own worktree (" + describe_resolution(caller, target.primary_lookup) +
                "). Writes are confined to the calling session's own worktree.");
        }

        // ------------------------------------------------------------------
        // Read actions
        // ------------------------------------------------------------------

        struct ReadContext
        {
            GitCaller caller;
            GitTarget target;
            std::size_t budget = kDefaultResultByteBudget;
        };

        [[nodiscard]] std::expected<ReadContext, Error> begin_read(ToolDeps& deps, const nlohmann::json& arguments, std::string_view action)
        {
            ReadContext ctx;
            auto budget = resolve_result_byte_budget(arguments);
            if (!budget)
            {
                return std::unexpected(std::move(budget).error());
            }
            ctx.budget = *budget;
            auto caller = resolve_git_caller(deps, action);
            if (!caller)
            {
                return std::unexpected(std::move(caller).error());
            }
            ctx.caller = std::move(*caller);
            auto target = resolve_git_target(deps, ctx.caller, arguments, action);
            if (!target)
            {
                return std::unexpected(std::move(target).error());
            }
            ctx.target = std::move(*target);
            if (auto refused = read_refusal(ctx.caller, ctx.target, action))
            {
                return std::unexpected(std::move(*refused));
            }
            return ctx;
        }

        [[nodiscard]] nlohmann::json finish(std::string text, nlohmann::json structured, const ReadContext& ctx, const std::string& hint)
        {
            structured["checkout"] = ctx.target.toplevel_text;
            auto envelope = tool_result(std::move(text), std::move(structured));
            enforce_result_byte_budget(envelope, ctx.budget, hint);
            return envelope;
        }

        std::expected<nlohmann::json, Error> handle_git_log_action(ToolDeps& deps, const nlohmann::json& arguments, const CallContext&)
        {
            auto ctx = begin_read(deps, arguments, "log");
            if (!ctx)
            {
                return std::unexpected(std::move(ctx).error());
            }
            auto ref_arg = optional_string(arguments, "ref");
            if (!ref_arg)
            {
                return std::unexpected(std::move(ref_arg).error());
            }
            auto ref = validate_rev(ref_arg->value_or("HEAD"), "ref");
            if (!ref)
            {
                return std::unexpected(std::move(ref).error());
            }
            auto limit = bounded_int(arguments, "limit", 20, 1, 200);
            if (!limit)
            {
                return std::unexpected(std::move(limit).error());
            }
            auto offset = bounded_int(arguments, "offset", 0, 0, 1000000);
            if (!offset)
            {
                return std::unexpected(std::move(offset).error());
            }
            auto paths = optional_string_list(arguments, "paths");
            if (!paths)
            {
                return std::unexpected(std::move(paths).error());
            }
            auto filter = validate_filter_paths(std::move(*paths));
            if (!filter)
            {
                return std::unexpected(std::move(filter).error());
            }

            std::vector<std::string> args{"log", "--no-decorate", "--date=short", "--format=%x1e%H%x1f%h%x1f%ad%x1f%an%x1f%s",
                "-n", std::to_string(*limit + 1)};
            if (*offset > 0)
            {
                args.push_back("--skip=" + std::to_string(*offset));
            }
            args.push_back(*ref);
            args.push_back("--");
            args.insert(args.end(), filter->begin(), filter->end());
            auto output = git_ok(deps, "log", ctx->target.toplevel, args);
            if (!output)
            {
                return std::unexpected(std::move(output).error());
            }

            nlohmann::json commits = nlohmann::json::array();
            std::string text;
            bool has_more = false;
            for (const auto& line : split_lines(*output))
            {
                const auto marker = line.find('\x1e');
                if (marker == std::string::npos)
                {
                    continue; // stderr noise
                }
                const auto fields = split_on(line.substr(marker + 1), '\x1f');
                if (fields.size() < 5)
                {
                    continue;
                }
                if (static_cast<int>(commits.size()) >= *limit)
                {
                    has_more = true;
                    break;
                }
                commits.push_back(nlohmann::json{{"sha", fields[0]}, {"date", fields[2]}, {"author", fields[3]}, {"subject", fields[4]}});
                text += fields[1] + " " + fields[2] + " " + fields[3] + ": " + fields[4] + "\n";
            }
            if (commits.empty())
            {
                text = "no commits\n";
            }
            if (has_more)
            {
                text += "… more — pass offset=" + std::to_string(*offset + *limit) + " for the next page\n";
            }
            return finish(std::move(text),
                nlohmann::json{{"ref", *ref}, {"commits", std::move(commits)}, {"hasMore", has_more}, {"offset", *offset}}, *ctx,
                "narrow with a smaller `limit`, `paths`, or page with `offset`");
        }

        std::expected<nlohmann::json, Error> handle_git_status_action(ToolDeps& deps, const nlohmann::json& arguments, const CallContext&)
        {
            auto ctx = begin_read(deps, arguments, "status");
            if (!ctx)
            {
                return std::unexpected(std::move(ctx).error());
            }
            auto limit = bounded_int(arguments, "limit", 200, 1, 5000);
            if (!limit)
            {
                return std::unexpected(std::move(limit).error());
            }
            auto output = git_ok(deps, "status", ctx->target.toplevel, {"status", "--porcelain=v1", "-b", "--untracked-files=normal"});
            if (!output)
            {
                return std::unexpected(std::move(output).error());
            }

            std::string branch_line;
            std::string branch;
            std::string upstream;
            int ahead = 0;
            int behind = 0;
            nlohmann::json entries = nlohmann::json::array();
            std::string text;
            int total = 0;
            for (const auto& line : split_lines(*output))
            {
                if (line.starts_with("## "))
                {
                    branch_line = line;
                    std::string rest = line.substr(3);
                    std::string tracking;
                    if (const auto bracket = rest.find(" ["); bracket != std::string::npos)
                    {
                        tracking = rest.substr(bracket + 2);
                        rest = rest.substr(0, bracket);
                    }
                    if (const auto dots = rest.find("..."); dots != std::string::npos)
                    {
                        branch = rest.substr(0, dots);
                        upstream = rest.substr(dots + 3);
                    }
                    else
                    {
                        branch = rest;
                    }
                    auto read_count = [&](const std::string& word) {
                        const auto at = tracking.find(word);
                        return at == std::string::npos ? 0 : std::atoi(tracking.c_str() + at + word.size());
                    };
                    ahead = read_count("ahead ");
                    behind = read_count("behind ");
                    continue;
                }
                if (line.size() < 4 || line[2] != ' ')
                {
                    continue; // stderr noise
                }
                ++total;
                if (static_cast<int>(entries.size()) < *limit)
                {
                    entries.push_back(nlohmann::json{{"xy", line.substr(0, 2)}, {"path", line.substr(3)}});
                    text += line + "\n";
                }
            }
            const bool has_more = total > static_cast<int>(entries.size());
            std::string header = (branch_line.empty() ? std::string("## (unknown branch)") : branch_line) + "\n";
            if (total == 0)
            {
                header += "clean\n";
            }
            if (has_more)
            {
                text += "… " + std::to_string(total - static_cast<int>(entries.size())) + " more entries (raise `limit`)\n";
            }
            return finish(header + text,
                nlohmann::json{{"branch", branch}, {"upstream", upstream}, {"ahead", ahead}, {"behind", behind}, {"clean", total == 0},
                    {"total", total}, {"entries", std::move(entries)}, {"hasMore", has_more}},
                *ctx, "narrow with a smaller `limit`");
        }

        // Shared by diff/show: parse `--numstat` or `--name-status` lines.
        struct FileListing
        {
            nlohmann::json files = nlohmann::json::array();
            std::string text;
            int total = 0;
            std::int64_t insertions = 0;
            std::int64_t deletions = 0;
        };

        [[nodiscard]] FileListing parse_file_listing(const std::string& output, const std::string& mode, int limit)
        {
            FileListing listing;
            for (const auto& line : split_lines(output))
            {
                const auto fields = split_on(line, '\t');
                if (mode == "stat")
                {
                    if (fields.size() < 3)
                    {
                        continue;
                    }
                    const bool binary = fields[0] == "-";
                    const bool numeric = binary || (!fields[0].empty() && all_digits(fields[0]));
                    if (!numeric)
                    {
                        continue;
                    }
                    std::string path = fields[2];
                    for (std::size_t i = 3; i < fields.size(); ++i)
                    {
                        path += " -> " + fields[i];
                    }
                    const std::int64_t added = binary ? 0 : std::atoll(fields[0].c_str());
                    const std::int64_t removed = binary ? 0 : std::atoll(fields[1].c_str());
                    listing.insertions += added;
                    listing.deletions += removed;
                    ++listing.total;
                    if (static_cast<int>(listing.files.size()) < limit)
                    {
                        listing.files.push_back(nlohmann::json{{"path", path}, {"added", added}, {"removed", removed}, {"binary", binary}});
                        listing.text += (binary ? std::string("  bin") : "  +" + std::to_string(added) + " -" + std::to_string(removed)) + "  " + path + "\n";
                    }
                }
                else // name-status
                {
                    if (fields.size() < 2 || fields[0].empty() || !std::isalpha(static_cast<unsigned char>(fields[0][0])))
                    {
                        continue;
                    }
                    std::string path = fields[1];
                    for (std::size_t i = 2; i < fields.size(); ++i)
                    {
                        path += " -> " + fields[i];
                    }
                    ++listing.total;
                    if (static_cast<int>(listing.files.size()) < limit)
                    {
                        listing.files.push_back(nlohmann::json{{"status", fields[0]}, {"path", path}});
                        listing.text += fields[0] + "\t" + path + "\n";
                    }
                }
            }
            if (listing.total > static_cast<int>(listing.files.size()))
            {
                listing.text += "… " + std::to_string(listing.total - static_cast<int>(listing.files.size())) + " more files (raise `limit`)\n";
            }
            if (mode == "stat")
            {
                listing.text += std::to_string(listing.total) + " file(s) changed, +" + std::to_string(listing.insertions) + " -" +
                    std::to_string(listing.deletions) + "\n";
            }
            return listing;
        }

        [[nodiscard]] std::expected<std::string, Error> parse_mode(const nlohmann::json& arguments)
        {
            auto mode = require_string_enum(arguments, "mode", {"stat", "name-status", "patch"}, "stat");
            if (!mode)
            {
                return std::unexpected(make_invalid_params("`mode` must be one of \"stat\" (default), \"name-status\", \"patch\""));
            }
            return *mode;
        }

        std::expected<nlohmann::json, Error> handle_git_diff_action(ToolDeps& deps, const nlohmann::json& arguments, const CallContext&)
        {
            auto ctx = begin_read(deps, arguments, "diff");
            if (!ctx)
            {
                return std::unexpected(std::move(ctx).error());
            }
            auto mode = parse_mode(arguments);
            if (!mode)
            {
                return std::unexpected(std::move(mode).error());
            }
            auto base_arg = optional_string(arguments, "base");
            auto head_arg = optional_string(arguments, "head");
            auto staged = optional_bool(arguments, "staged");
            auto merge_base = optional_bool(arguments, "mergeBase");
            auto limit = bounded_int(arguments, "limit", 200, 1, 5000);
            auto paths = optional_string_list(arguments, "paths");
            if (!base_arg || !head_arg || !staged || !merge_base || !limit || !paths)
            {
                return std::unexpected(!base_arg ? base_arg.error()
                        : !head_arg              ? head_arg.error()
                        : !staged                ? staged.error()
                        : !merge_base            ? merge_base.error()
                        : !limit                 ? limit.error()
                                                 : paths.error());
            }
            auto filter = validate_filter_paths(std::move(*paths));
            if (!filter)
            {
                return std::unexpected(std::move(filter).error());
            }

            std::vector<std::string> args{"diff", "--no-ext-diff", "--no-textconv"};
            if (*mode == "stat")
            {
                args.push_back("--numstat");
            }
            else if (*mode == "name-status")
            {
                args.push_back("--name-status");
            }
            if (*staged)
            {
                args.push_back("--cached");
            }
            std::string spec = *staged ? "index" : "working tree";
            if (head_arg->has_value() && !base_arg->has_value())
            {
                return std::unexpected(make_invalid_params("git action=\"diff\": `head` needs `base` (diff base..head)"));
            }
            if (head_arg->has_value() && *staged)
            {
                return std::unexpected(make_invalid_params("git action=\"diff\": `staged` compares the index — it cannot be combined with `head`"));
            }
            if (base_arg->has_value())
            {
                auto base = validate_rev(**base_arg, "base");
                if (!base)
                {
                    return std::unexpected(std::move(base).error());
                }
                if (head_arg->has_value())
                {
                    auto head = validate_rev(**head_arg, "head");
                    if (!head)
                    {
                        return std::unexpected(std::move(head).error());
                    }
                    spec = *base + (*merge_base ? "..." : "..") + *head;
                    args.push_back(spec);
                }
                else
                {
                    spec = *base + " vs " + spec;
                    args.push_back(*base);
                }
            }
            args.push_back("--");
            args.insert(args.end(), filter->begin(), filter->end());

            auto output = git_ok(deps, "diff", ctx->target.toplevel, args);
            if (!output)
            {
                return std::unexpected(std::move(output).error());
            }
            if (*mode == "patch")
            {
                std::string patch = rtrim(*output);
                const std::size_t bytes = patch.size();
                if (patch.empty())
                {
                    patch = "no differences";
                }
                return finish(std::move(patch) + "\n", nlohmann::json{{"mode", *mode}, {"spec", spec}, {"bytes", bytes}}, *ctx,
                    "patch clamped — use mode=\"stat\" to see which files changed, then diff them one at a time via `paths`");
            }
            auto listing = parse_file_listing(*output, *mode, *limit);
            std::string text = "diff " + spec + ":\n" + (listing.total == 0 ? std::string("no differences\n") : listing.text);
            return finish(std::move(text),
                nlohmann::json{{"mode", *mode}, {"spec", spec}, {"files", std::move(listing.files)}, {"totalFiles", listing.total},
                    {"insertions", listing.insertions}, {"deletions", listing.deletions}},
                *ctx, "narrow with `paths` or a smaller `limit`");
        }

        std::expected<nlohmann::json, Error> handle_git_show_action(ToolDeps& deps, const nlohmann::json& arguments, const CallContext&)
        {
            auto ctx = begin_read(deps, arguments, "show");
            if (!ctx)
            {
                return std::unexpected(std::move(ctx).error());
            }
            auto mode = parse_mode(arguments);
            if (!mode)
            {
                return std::unexpected(std::move(mode).error());
            }
            auto ref_arg = optional_string(arguments, "ref");
            auto limit = bounded_int(arguments, "limit", 200, 1, 5000);
            if (!ref_arg || !limit)
            {
                return std::unexpected(!ref_arg ? ref_arg.error() : limit.error());
            }
            auto ref = validate_rev(ref_arg->value_or("HEAD"), "ref");
            if (!ref)
            {
                return std::unexpected(std::move(ref).error());
            }

            std::vector<std::string> args{"show", "--no-ext-diff", "--no-textconv", "--date=iso-strict",
                "--format=%x1d%H%x1f%an%x1f%ad%x1f%P%x1f%s%x1f%b%x1e"};
            if (*mode == "stat")
            {
                args.push_back("--numstat");
            }
            else if (*mode == "name-status")
            {
                args.push_back("--name-status");
            }
            args.push_back(*ref);
            args.push_back("--");
            auto output = git_ok(deps, "show", ctx->target.toplevel, args);
            if (!output)
            {
                return std::unexpected(std::move(output).error());
            }
            const auto start = output->find('\x1d');
            const auto end = output->find('\x1e', start == std::string::npos ? 0 : start);
            if (start == std::string::npos || end == std::string::npos)
            {
                return std::unexpected(make_invalid_params("git action=\"show\": \"" + *ref + "\" is not a commit: " + output_tail(*output)));
            }
            const auto fields = split_on(output->substr(start + 1, end - start - 1), '\x1f');
            if (fields.size() < 6)
            {
                return std::unexpected(make_internal_error("git action=\"show\": unexpected header shape"));
            }
            std::string body = rtrim(fields[5]);
            constexpr std::size_t kBodyCap = 2000;
            if (body.size() > kBodyCap)
            {
                body = kaarne::truncate_utf8_safe(body, kBodyCap) + "…";
            }
            const std::string rest = output->substr(end + 1);
            std::string text = "commit " + fields[0] + "\nAuthor: " + fields[1] + "\nDate:   " + fields[2] + "\n\n    " + fields[4] + "\n";
            if (!body.empty())
            {
                text += "\n" + body + "\n";
            }
            nlohmann::json structured{{"sha", fields[0]}, {"author", fields[1]}, {"date", fields[2]},
                {"parents", fields[3].empty() ? std::vector<std::string>{} : split_on(fields[3], ' ')}, {"subject", fields[4]}, {"body", body}, {"mode", *mode}};
            if (*mode == "patch")
            {
                text += "\n" + rtrim(rest) + "\n";
                structured["bytes"] = rest.size();
            }
            else
            {
                auto listing = parse_file_listing(rest, *mode, *limit);
                text += "\n" + listing.text;
                structured["files"] = std::move(listing.files);
                structured["totalFiles"] = listing.total;
                structured["insertions"] = listing.insertions;
                structured["deletions"] = listing.deletions;
            }
            return finish(std::move(text), std::move(structured), *ctx,
                "use mode=\"stat\" (default) or narrow a patch with action=\"diff\" base=<sha>~1 head=<sha> paths=[...]");
        }

        std::expected<nlohmann::json, Error> handle_git_rev_parse_action(ToolDeps& deps, const nlohmann::json& arguments, const CallContext&)
        {
            auto ctx = begin_read(deps, arguments, "rev_parse");
            if (!ctx)
            {
                return std::unexpected(std::move(ctx).error());
            }
            auto refs = optional_string_list(arguments, "refs");
            auto ref = optional_string(arguments, "ref");
            auto abbrev = optional_bool(arguments, "abbrevRef");
            if (!refs || !ref || !abbrev)
            {
                return std::unexpected(!refs ? refs.error() : !ref ? ref.error() : abbrev.error());
            }
            if (ref->has_value())
            {
                refs->insert(refs->begin(), **ref);
            }
            if (refs->empty())
            {
                refs->push_back("HEAD");
            }
            constexpr std::size_t kMaxRefs = 20;
            if (refs->size() > kMaxRefs)
            {
                return std::unexpected(make_invalid_params("git action=\"rev_parse\": at most 20 refs per call"));
            }

            nlohmann::json results = nlohmann::json::array();
            std::string text;
            for (const auto& raw : *refs)
            {
                auto valid = validate_rev(raw, "ref");
                if (!valid)
                {
                    return std::unexpected(std::move(valid).error());
                }
                if (*abbrev)
                {
                    auto run = run_git_tool(deps, ctx->target.toplevel, {"rev-parse", "--abbrev-ref", *valid}, kGitReadTimeoutMs);
                    if (!run)
                    {
                        return std::unexpected(std::move(run).error());
                    }
                    const auto lines = split_lines(run->output);
                    const std::string name = run->exit_code == 0 && !lines.empty() ? lines.back() : std::string{};
                    results.push_back(nlohmann::json{{"ref", *valid}, {"name", name.empty() ? nlohmann::json(nullptr) : nlohmann::json(name)}});
                    text += *valid + " -> " + (name.empty() ? std::string("(unresolved)") : name) + "\n";
                    continue;
                }
                auto sha = resolve_sha(deps, ctx->target.toplevel, *valid);
                if (!sha)
                {
                    return std::unexpected(std::move(sha).error());
                }
                results.push_back(nlohmann::json{{"ref", *valid}, {"sha", sha->has_value() ? nlohmann::json(**sha) : nlohmann::json(nullptr)}});
                text += *valid + " " + (sha->has_value() ? **sha : std::string("(does not resolve to a commit)")) + "\n";
            }
            return finish(std::move(text), nlohmann::json{{"results", std::move(results)}}, *ctx, "ask for fewer refs");
        }

        std::expected<nlohmann::json, Error> handle_git_branch_contains_action(ToolDeps& deps, const nlohmann::json& arguments, const CallContext&)
        {
            auto ctx = begin_read(deps, arguments, "branch_contains");
            if (!ctx)
            {
                return std::unexpected(std::move(ctx).error());
            }
            auto commit_arg = optional_string(arguments, "commit");
            auto all = optional_bool(arguments, "all");
            auto limit = bounded_int(arguments, "limit", 50, 1, 1000);
            if (!commit_arg || !all || !limit)
            {
                return std::unexpected(!commit_arg ? commit_arg.error() : !all ? all.error() : limit.error());
            }
            if (!commit_arg->has_value())
            {
                return std::unexpected(make_invalid_params("git action=\"branch_contains\" requires `commit`"));
            }
            auto commit = validate_rev(**commit_arg, "commit");
            if (!commit)
            {
                return std::unexpected(std::move(commit).error());
            }
            std::vector<std::string> args{"branch", "--format=%(refname:short)", "--contains", *commit};
            if (*all)
            {
                args.push_back("-a");
            }
            auto output = git_ok(deps, "branch_contains", ctx->target.toplevel, args);
            if (!output)
            {
                return std::unexpected(std::move(output).error());
            }
            nlohmann::json branches = nlohmann::json::array();
            std::string text;
            int total = 0;
            for (const auto& line : split_lines(*output))
            {
                if (line.empty() || line.find(' ') != std::string::npos)
                {
                    continue; // blank / stderr noise / "(HEAD detached at ...)"
                }
                ++total;
                if (static_cast<int>(branches.size()) < *limit)
                {
                    branches.push_back(line);
                    text += line + "\n";
                }
            }
            if (total == 0)
            {
                text = "no branch contains " + *commit + "\n";
            }
            else if (total > static_cast<int>(branches.size()))
            {
                text += "… " + std::to_string(total - static_cast<int>(branches.size())) + " more (raise `limit`)\n";
            }
            return finish(std::move(text),
                nlohmann::json{{"commit", *commit}, {"branches", std::move(branches)}, {"total", total},
                    {"hasMore", total > *limit}},
                *ctx, "narrow with a smaller `limit`");
        }

        std::expected<nlohmann::json, Error> handle_git_rev_list_count_action(ToolDeps& deps, const nlohmann::json& arguments, const CallContext&)
        {
            auto ctx = begin_read(deps, arguments, "rev_list_count");
            if (!ctx)
            {
                return std::unexpected(std::move(ctx).error());
            }
            auto base_arg = optional_string(arguments, "base");
            auto head_arg = optional_string(arguments, "head");
            if (!base_arg || !head_arg)
            {
                return std::unexpected(!base_arg ? base_arg.error() : head_arg.error());
            }
            if (!base_arg->has_value())
            {
                return std::unexpected(make_invalid_params("git action=\"rev_list_count\" requires `base` (and optional `head`, default HEAD)"));
            }
            auto base = validate_rev(**base_arg, "base");
            if (!base)
            {
                return std::unexpected(std::move(base).error());
            }
            auto head = validate_rev(head_arg->value_or("HEAD"), "head");
            if (!head)
            {
                return std::unexpected(std::move(head).error());
            }
            auto output = git_ok(deps, "rev_list_count", ctx->target.toplevel, {"rev-list", "--left-right", "--count", *base + "..." + *head, "--"});
            if (!output)
            {
                return std::unexpected(std::move(output).error());
            }
            std::int64_t behind = -1;
            std::int64_t ahead = -1;
            for (const auto& line : split_lines(*output))
            {
                const auto fields = split_on(line, '\t');
                if (fields.size() == 2 && !fields[0].empty() && !fields[1].empty() &&
                    all_digits(fields[0]) && all_digits(fields[1]))
                {
                    behind = std::atoll(fields[0].c_str());
                    ahead = std::atoll(fields[1].c_str());
                }
            }
            if (ahead < 0)
            {
                return std::unexpected(make_internal_error("git action=\"rev_list_count\": unexpected output: " + output_tail(*output)));
            }
            std::string text = *head + " is " + std::to_string(ahead) + " ahead / " + std::to_string(behind) + " behind " + *base +
                (behind == 0 ? " (fast-forwardable: " + *base + " is an ancestor of " + *head + ")" : "") + "\n";
            return finish(std::move(text),
                nlohmann::json{{"base", *base}, {"head", *head}, {"ahead", ahead}, {"behind", behind}, {"baseIsAncestorOfHead", behind == 0}},
                *ctx, "");
        }

        // ------------------------------------------------------------------
        // Write actions (own worktree)
        // ------------------------------------------------------------------

        struct WriteContext
        {
            GitCaller caller;
            GitTarget target;
            std::size_t budget = kDefaultResultByteBudget;
        };

        [[nodiscard]] std::expected<WriteContext, Error> begin_write(ToolDeps& deps, const nlohmann::json& arguments, std::string_view action)
        {
            WriteContext ctx;
            auto budget = resolve_result_byte_budget(arguments);
            if (!budget)
            {
                return std::unexpected(std::move(budget).error());
            }
            ctx.budget = *budget;
            auto caller = resolve_git_caller(deps, action);
            if (!caller)
            {
                return std::unexpected(std::move(caller).error());
            }
            ctx.caller = std::move(*caller);
            auto target = resolve_git_target(deps, ctx.caller, arguments, action);
            if (!target)
            {
                return std::unexpected(std::move(target).error());
            }
            ctx.target = std::move(*target);
            if (auto refused = write_refusal(ctx.caller, ctx.target, action))
            {
                return std::unexpected(std::move(*refused));
            }
            return ctx;
        }

        [[nodiscard]] nlohmann::json finish_write(std::string text, nlohmann::json structured, const WriteContext& ctx, bool is_error = false)
        {
            structured["checkout"] = ctx.target.toplevel_text;
            auto envelope = tool_result(std::move(text), std::move(structured));
            if (is_error)
            {
                envelope["isError"] = true;
            }
            enforce_result_byte_budget(envelope, ctx.budget, "the operation itself completed; only this report was shortened");
            return envelope;
        }

        [[nodiscard]] std::expected<std::string, Error> head_sha(ToolDeps& deps, const std::filesystem::path& top)
        {
            auto sha = resolve_sha(deps, top, "HEAD");
            if (!sha)
            {
                return std::unexpected(std::move(sha).error());
            }
            return sha->value_or(std::string{});
        }

        // `git add` pathspecs: EXPLICIT paths only. Refuses every form that
        // stages "everything" — `-A`/`--all`/`-u`/any option (leading '-'),
        // `.`/`./`/``/anything that normalizes to the checkout root or
        // escapes it (`src/..`, `../x`), pathspec magic (`:/`, `:(glob)`),
        // glob characters, and directories (name the files). Returns
        // checkout-root-relative, forward-slash paths.
        [[nodiscard]] std::expected<std::vector<std::string>, Error> validate_add_paths(const std::vector<std::string>& raw_paths, const GitTarget& target)
        {
            if (raw_paths.empty())
            {
                return std::unexpected(make_invalid_params(
                    "git action=\"add\" requires `paths` — an explicit list of files (never -A/--all/./a glob: stage exactly what you changed)"));
            }
            constexpr std::size_t kMaxAddPaths = 500;
            if (raw_paths.size() > kMaxAddPaths)
            {
                return std::unexpected(make_invalid_params("git action=\"add\": at most 500 paths per call"));
            }
            const std::string top_key = path_key(target.toplevel_text);
            std::vector<std::string> out;
            for (const auto& raw : raw_paths)
            {
                const auto refuse = [&](const std::string& why) {
                    return std::unexpected(make_invalid_params("git action=\"add\": path \"" + raw + "\" refused — " + why));
                };
                if (raw.empty())
                {
                    return refuse("empty path");
                }
                if (raw.front() == '-')
                {
                    return refuse("options (-A/--all/-u/…) are never accepted; list the files explicitly");
                }
                if (raw.front() == ':')
                {
                    return refuse("pathspec magic (\":/\", \":(glob)\", …) is not accepted; list the files explicitly");
                }
                if (raw.find_first_of("*?[]\"\r\n") != std::string::npos)
                {
                    return refuse("glob/quote characters are not accepted; list the files explicitly");
                }
                std::string spelled = raw;
                std::replace(spelled.begin(), spelled.end(), '\\', '/');
                std::filesystem::path candidate = kaarne::path_from_utf8(spelled);
                std::string relative;
                if (candidate.is_absolute() || (spelled.size() >= 2 && spelled[1] == ':'))
                {
                    const std::string candidate_key = path_key(spelled);
                    if (!(candidate_key.size() > top_key.size() && candidate_key.starts_with(top_key) && candidate_key[top_key.size()] == '/'))
                    {
                        return refuse("it is not strictly inside the checkout \"" + target.toplevel_text + "\"");
                    }
                    relative = Storage::normalize_path(spelled).substr(top_key.size() + 1);
                }
                else
                {
                    relative = kaarne::utf8_string(candidate.lexically_normal());
                    std::replace(relative.begin(), relative.end(), '\\', '/');
                }
                while (!relative.empty() && relative.back() == '/')
                {
                    relative.pop_back();
                }
                if (relative.empty() || relative == "." || relative == ".." || relative.starts_with("../") || relative.starts_with("./"))
                {
                    return refuse("it names the checkout root (or escapes it) — that would stage everything; list the files explicitly");
                }
                std::error_code ec;
                if (std::filesystem::is_directory(target.toplevel / kaarne::path_from_utf8(relative), ec) && !ec)
                {
                    return refuse("it is a directory (that would stage everything under it); list the files explicitly");
                }
                out.push_back(std::move(relative));
            }
            return out;
        }

        std::expected<nlohmann::json, Error> handle_git_add_action(ToolDeps& deps, const nlohmann::json& arguments, const CallContext&)
        {
            auto raw_paths = optional_string_list(arguments, "paths");
            if (!raw_paths)
            {
                return std::unexpected(std::move(raw_paths).error());
            }
            auto ctx = begin_write(deps, arguments, "add");
            if (!ctx)
            {
                return std::unexpected(std::move(ctx).error());
            }
            auto paths = validate_add_paths(*raw_paths, ctx->target);
            if (!paths)
            {
                return std::unexpected(std::move(paths).error());
            }
            std::vector<std::string> args{"add", "--"};
            for (const auto& path : *paths)
            {
                args.push_back(path); // an argv element: run_git quotes it once, per OS (CommandSpec)
            }
            auto added = git_ok(deps, "add", ctx->target.toplevel, args, kGitWriteTimeoutMs);
            if (!added)
            {
                return std::unexpected(std::move(added).error());
            }
            auto staged = git_ok(deps, "add", ctx->target.toplevel, {"diff", "--cached", "--name-status", "--no-ext-diff"});
            if (!staged)
            {
                return std::unexpected(std::move(staged).error());
            }
            auto listing = parse_file_listing(*staged, "name-status", 200);
            std::string text = "staged " + std::to_string(paths->size()) + " path(s); index now has " + std::to_string(listing.total) +
                " staged change(s):\n" + listing.text;
            return finish_write(std::move(text), nlohmann::json{{"added", *paths}, {"staged", std::move(listing.files)}, {"stagedTotal", listing.total}}, *ctx);
        }

        std::expected<nlohmann::json, Error> handle_git_commit_action(ToolDeps& deps, const nlohmann::json& arguments, const CallContext&)
        {
            auto message = optional_string(arguments, "message");
            if (!message)
            {
                return std::unexpected(std::move(message).error());
            }
            if (!message->has_value() || rtrim(**message).empty())
            {
                return std::unexpected(make_invalid_params("git action=\"commit\" requires a non-empty `message`"));
            }
            if ((*message)->find('\0') != std::string::npos)
            {
                return std::unexpected(make_invalid_params("git action=\"commit\": `message` contains a NUL byte"));
            }
            auto ctx = begin_write(deps, arguments, "commit");
            if (!ctx)
            {
                return std::unexpected(std::move(ctx).error());
            }
            // Nothing staged → refuse honestly rather than letting `git
            // commit` fail with a pager-shaped status dump.
            auto staged = run_git_tool(deps, ctx->target.toplevel, {"diff", "--cached", "--quiet", "--no-ext-diff"}, kGitReadTimeoutMs);
            if (!staged)
            {
                return std::unexpected(std::move(staged).error());
            }
            if (staged->exit_code == 0)
            {
                return std::unexpected(make_invalid_params(
                    "git action=\"commit\": nothing is staged in \"" + ctx->target.toplevel_text + "\" — stage explicit files with action=\"add\" first"));
            }
            // Never --no-verify, never --amend: hooks run, history is only
            // ever appended to.
            auto committed = git_ok(deps, "commit", ctx->target.toplevel,
                {"commit", "-q", "--cleanup=whitespace", "-m", **message}, kGitWriteTimeoutMs);
            if (!committed)
            {
                return std::unexpected(std::move(committed).error());
            }
            auto sha = head_sha(deps, ctx->target.toplevel);
            if (!sha)
            {
                return std::unexpected(std::move(sha).error());
            }
            auto numstat = git_ok(deps, "commit", ctx->target.toplevel, {"show", "--format=", "--numstat", "--no-ext-diff", "HEAD", "--"});
            if (!numstat)
            {
                return std::unexpected(std::move(numstat).error());
            }
            auto listing = parse_file_listing(*numstat, "stat", 200);
            std::string subject = rtrim(**message);
            if (const auto newline = subject.find('\n'); newline != std::string::npos)
            {
                subject = rtrim(subject.substr(0, newline));
            }
            std::string text = "committed " + sha->substr(0, 12) + " " + subject + "\n" + listing.text;
            return finish_write(std::move(text),
                nlohmann::json{{"sha", *sha}, {"subject", subject}, {"files", std::move(listing.files)}, {"totalFiles", listing.total}}, *ctx);
        }

        // rebase/cherry_pick share one shape: start (onto / commits), or
        // exactly one of abort/continue/skip for an operation in progress.
        struct SequencerMode
        {
            bool abort = false;
            bool resume = false; // --continue
            bool skip = false;
        };

        [[nodiscard]] std::expected<SequencerMode, Error> parse_sequencer_mode(const nlohmann::json& arguments)
        {
            auto abort = optional_bool(arguments, "abort");
            auto resume = optional_bool(arguments, "continue");
            auto skip = optional_bool(arguments, "skip");
            if (!abort || !resume || !skip)
            {
                return std::unexpected(!abort ? abort.error() : !resume ? resume.error() : skip.error());
            }
            if ((*abort ? 1 : 0) + (*resume ? 1 : 0) + (*skip ? 1 : 0) > 1)
            {
                return std::unexpected(make_invalid_params("pass at most one of `abort`, `continue`, `skip`"));
            }
            return SequencerMode{.abort = *abort, .resume = *resume, .skip = *skip};
        }

        [[nodiscard]] bool git_path_exists(ToolDeps& deps, const GitTarget& target, const std::string& name)
        {
            auto run = run_git_tool(deps, target.toplevel, {"rev-parse", "--git-path", name}, kGitReadTimeoutMs);
            if (!run || run->exit_code != 0)
            {
                return false;
            }
            const auto lines = split_lines(run->output);
            if (lines.empty())
            {
                return false;
            }
            std::filesystem::path path = kaarne::path_from_utf8(lines.back());
            if (path.is_relative())
            {
                path = target.toplevel / path;
            }
            std::error_code ec;
            return std::filesystem::exists(path, ec) && !ec;
        }

        [[nodiscard]] std::vector<std::string> conflicted_files(ToolDeps& deps, const GitTarget& target)
        {
            std::vector<std::string> files;
            auto run = run_git_tool(deps, target.toplevel, {"diff", "--name-only", "--diff-filter=U"}, kGitReadTimeoutMs);
            if (run && run->exit_code == 0)
            {
                for (const auto& line : split_lines(run->output))
                {
                    if (!line.empty() && line.find(':') == std::string::npos)
                    {
                        files.push_back(line);
                    }
                }
            }
            return files;
        }

        // A stopped rebase/cherry-pick is reported as a RESULT with
        // isError=true (not an Error), so the caller gets the structured
        // conflict list and the exact next calls.
        [[nodiscard]] nlohmann::json stopped_result(
            ToolDeps& deps, const WriteContext& ctx, std::string_view action, const GitRun& run, bool in_progress)
        {
            const auto conflicts = conflicted_files(deps, ctx.target);
            std::string text = "git action=\"" + std::string(action) + "\" stopped (git exited " + std::to_string(run.exit_code) + ")";
            if (!conflicts.empty())
            {
                text += " — CONFLICTS in " + std::to_string(conflicts.size()) + " file(s):\n";
                for (const auto& file : conflicts)
                {
                    text += "  " + file + "\n";
                }
            }
            else
            {
                text += ":\n";
            }
            text += output_tail(run.output) + "\n";
            if (in_progress)
            {
                text += "Still in progress in your worktree. Resolve the files, stage them with action=\"add\", then call action=\"" +
                    std::string(action) + "\" with continue=true — or abort=true to return to where you started (skip=true drops the current commit).\n";
            }
            return finish_write(std::move(text),
                nlohmann::json{{"status", in_progress ? "conflict" : "failed"}, {"inProgress", in_progress}, {"conflicts", conflicts},
                    {"exitCode", run.exit_code}},
                ctx, /*is_error=*/true);
        }

        std::expected<nlohmann::json, Error> handle_git_rebase_action(ToolDeps& deps, const nlohmann::json& arguments, const CallContext&)
        {
            auto mode = parse_sequencer_mode(arguments);
            auto onto_arg = optional_string(arguments, "onto");
            if (!mode || !onto_arg)
            {
                return std::unexpected(!mode ? mode.error() : onto_arg.error());
            }
            const bool starting = !mode->abort && !mode->resume && !mode->skip;
            if (starting && !onto_arg->has_value())
            {
                return std::unexpected(make_invalid_params(
                    "git action=\"rebase\" requires `onto` (the tip to rebase onto), or one of abort/continue/skip for a rebase in progress"));
            }
            if (!starting && onto_arg->has_value())
            {
                return std::unexpected(make_invalid_params("git action=\"rebase\": `onto` cannot be combined with abort/continue/skip"));
            }
            std::string onto;
            if (starting)
            {
                auto valid = validate_rev(**onto_arg, "onto");
                if (!valid)
                {
                    return std::unexpected(std::move(valid).error());
                }
                onto = *valid;
            }
            auto ctx = begin_write(deps, arguments, "rebase");
            if (!ctx)
            {
                return std::unexpected(std::move(ctx).error());
            }
            auto before = head_sha(deps, ctx->target.toplevel);
            if (!before)
            {
                return std::unexpected(std::move(before).error());
            }
            std::vector<std::string> args{"rebase"};
            if (starting)
            {
                args.push_back(onto);
            }
            else
            {
                args.push_back(mode->abort ? "--abort" : mode->resume ? "--continue" : "--skip");
            }
            auto run = run_git_tool(deps, ctx->target.toplevel, args, kGitWriteTimeoutMs);
            if (!run)
            {
                return std::unexpected(std::move(run).error());
            }
            const bool in_progress = git_path_exists(deps, ctx->target, "rebase-merge") || git_path_exists(deps, ctx->target, "rebase-apply");
            if (run->exit_code != 0 || (in_progress && !mode->abort))
            {
                return stopped_result(deps, *ctx, "rebase", *run, in_progress);
            }
            auto after = head_sha(deps, ctx->target.toplevel);
            if (!after)
            {
                return std::unexpected(std::move(after).error());
            }
            std::string text;
            nlohmann::json structured{{"status", mode->abort ? "aborted" : "rebased"}, {"before", *before}, {"head", *after}};
            if (mode->abort)
            {
                text = "rebase aborted; HEAD " + after->substr(0, 12) + "\n";
            }
            else
            {
                std::string count_text;
                if (starting)
                {
                    auto counted = git_ok(deps, "rebase", ctx->target.toplevel, {"rev-list", "--count", onto + "..HEAD", "--"});
                    if (counted)
                    {
                        const auto lines = split_lines(*counted);
                        count_text = lines.empty() ? std::string{} : lines.back();
                        structured["onto"] = onto;
                        structured["commitsOnTop"] = std::atoi(count_text.c_str());
                    }
                }
                text = (*before == *after ? std::string("already up to date; HEAD ") : std::string("rebased; HEAD ")) + before->substr(0, 12) +
                    " -> " + after->substr(0, 12) + (count_text.empty() ? std::string{} : " (" + count_text + " commit(s) on top of " + onto + ")") + "\n";
            }
            return finish_write(std::move(text), std::move(structured), *ctx);
        }

        std::expected<nlohmann::json, Error> handle_git_cherry_pick_action(ToolDeps& deps, const nlohmann::json& arguments, const CallContext&)
        {
            auto mode = parse_sequencer_mode(arguments);
            auto commits = optional_string_list(arguments, "commits");
            auto record_origin = optional_bool(arguments, "recordOrigin");
            if (!mode || !commits || !record_origin)
            {
                return std::unexpected(!mode ? mode.error() : !commits ? commits.error() : record_origin.error());
            }
            const bool starting = !mode->abort && !mode->resume && !mode->skip;
            if (starting && commits->empty())
            {
                return std::unexpected(make_invalid_params(
                    "git action=\"cherry_pick\" requires `commits` (one or more), or one of abort/continue/skip for a cherry-pick in progress"));
            }
            if (!starting && !commits->empty())
            {
                return std::unexpected(make_invalid_params("git action=\"cherry_pick\": `commits` cannot be combined with abort/continue/skip"));
            }
            constexpr std::size_t kMaxPicks = 50;
            if (commits->size() > kMaxPicks)
            {
                return std::unexpected(make_invalid_params("git action=\"cherry_pick\": at most 50 commits per call"));
            }
            for (const auto& commit : *commits)
            {
                auto valid = validate_rev(commit, "commits");
                if (!valid)
                {
                    return std::unexpected(std::move(valid).error());
                }
            }
            auto ctx = begin_write(deps, arguments, "cherry_pick");
            if (!ctx)
            {
                return std::unexpected(std::move(ctx).error());
            }
            auto before = head_sha(deps, ctx->target.toplevel);
            if (!before)
            {
                return std::unexpected(std::move(before).error());
            }
            std::vector<std::string> args{"cherry-pick"};
            if (starting)
            {
                if (*record_origin)
                {
                    args.push_back("-x");
                }
                args.insert(args.end(), commits->begin(), commits->end());
            }
            else
            {
                args.push_back(mode->abort ? "--abort" : mode->resume ? "--continue" : "--skip");
            }
            auto run = run_git_tool(deps, ctx->target.toplevel, args, kGitWriteTimeoutMs);
            if (!run)
            {
                return std::unexpected(std::move(run).error());
            }
            const bool in_progress = git_path_exists(deps, ctx->target, "CHERRY_PICK_HEAD") || git_path_exists(deps, ctx->target, "sequencer");
            if (run->exit_code != 0 || (in_progress && !mode->abort))
            {
                return stopped_result(deps, *ctx, "cherry_pick", *run, in_progress);
            }
            auto after = head_sha(deps, ctx->target.toplevel);
            if (!after)
            {
                return std::unexpected(std::move(after).error());
            }
            std::string text = mode->abort ? "cherry-pick aborted; HEAD " + after->substr(0, 12) + "\n"
                                           : "cherry-picked; HEAD " + before->substr(0, 12) + " -> " + after->substr(0, 12) + "\n";
            return finish_write(std::move(text),
                nlohmann::json{{"status", mode->abort ? "aborted" : "picked"}, {"before", *before}, {"head", *after}}, *ctx);
        }

        // ------------------------------------------------------------------
        // merge --ff-only into the primary checkout (mirrors the gate attestation check)
        // ------------------------------------------------------------------

        std::expected<nlohmann::json, Error> handle_git_merge_action(ToolDeps& deps, const nlohmann::json& arguments, const CallContext&)
        {
            auto ref_arg = optional_string(arguments, "ref");
            if (!ref_arg)
            {
                return std::unexpected(std::move(ref_arg).error());
            }
            if (!ref_arg->has_value())
            {
                return std::unexpected(make_invalid_params("git action=\"merge\" requires `ref` (exactly one branch or sha to fast-forward to)"));
            }
            auto ref = validate_rev(**ref_arg, "ref");
            if (!ref)
            {
                return std::unexpected(std::move(ref).error());
            }
            auto budget = resolve_result_byte_budget(arguments);
            if (!budget)
            {
                return std::unexpected(std::move(budget).error());
            }
            auto caller = resolve_git_caller(deps, "merge");
            if (!caller)
            {
                return std::unexpected(std::move(caller).error());
            }
            const std::string prefix = "git action=\"merge\": refused for " + describe_caller(*caller) + " — ";

            // Fail closed: a session caller this process can't identify a
            // primary checkout for has nothing to verify it's merging into.
            auto early_primary_lookup = primary_checkout_root(deps, caller->working_dir);
            if (!caller->is_operator && !early_primary_lookup.resolved)
            {
                return std::unexpected(make_forbidden(prefix + describe_primary_root(early_primary_lookup) +
                    ", so the primary checkout cannot be identified. A merge is only allowed into a verified primary checkout."));
            }
            const bool write_any = caller->is_operator || caller->has_gate(kRoleCapPrimaryWriteAny);
            const bool merge_gated = caller->has_gate(kRoleCapPrimaryMergeFfGated);
            if (!write_any && !merge_gated)
            {
                const std::string holders = holders_of(kRoleCapPrimaryMergeFfGated);
                return std::unexpected(make_forbidden(prefix + "this role has no merge authority. Only a role holding kRoleCapPrimaryMergeFfGated (" +
                    holders + ", with a green gate attestation for the exact sha) or kRoleCapPrimaryWriteAny may merge into the primary "
                    "checkout (RoleCapabilities.hpp — the same table the kaarne-guard-git hooks enforce). Submit your work via "
                    "orchestrator(report) instead."));
            }

            auto target = resolve_git_target(deps, *caller, arguments, "merge", /*default_primary=*/true);
            if (!target)
            {
                return std::unexpected(std::move(target).error());
            }
            if (!caller->is_operator && !target->is_primary)
            {
                return std::unexpected(make_forbidden(prefix + "\"" + target->toplevel_text +
                    "\" is not the primary checkout (" + describe_resolution(*caller, target->primary_lookup) +
                    "). action=\"merge\" only fast-forwards the primary checkout; to bring your own worktree up to a tip use action=\"rebase\"."));
            }

            // Resolve the ref to its exact sha IN the target, then merge
            // THAT sha (never the ref name) — the ref can't move between
            // the attestation check and the merge.
            auto sha = resolve_sha(deps, target->toplevel, *ref);
            if (!sha)
            {
                return std::unexpected(std::move(sha).error());
            }
            if (!sha->has_value())
            {
                return std::unexpected(make_invalid_params(
                    "git action=\"merge\": \"" + *ref + "\" does not resolve to a commit in \"" + target->toplevel_text +
                    "\", so there is no exact sha to check a gate attestation against"));
            }
            const std::string merge_sha = **sha;

            std::optional<std::string> attestation_id;
            std::string admission_scope;
            if (!write_any)
            {
                // A green gate attestation taken by THIS
                // session on EXACTLY this sha.
                // The same verdict the
                // hook route gives (Mcp::check_merge_admission) -- a `full`
                // row as before (Storage reads on the dispatching thread,
                // dispatch_mutex_ held, no git), else this session's `web`
                // row, admitted only while the merge onto the primary's
                // HEAD is web-only. That path's git runs with
                // dispatch_mutex_ RELEASED (UnlockForSlowIo) under one
                // bounded budget; any doubt refuses.
                //
                // The web path classifies against merge_admission_primary_
                // checkout() (KAARNE_PROJECT_ROOT -- the resolution the web
                // attestation and the hook route use). Fail closed when
                // THIS merge's target was resolved some other way
                // (KAARNE_REPO_ROOT / the sidecar): the tip classified would
                // not provably be the checkout being fast-forwarded.
                // A primary MAPPED from a linked-worktree
                // KAARNE_PROJECT_ROOT is not KAARNE_PROJECT_ROOT verbatim
                // either (merge_admission_primary_checkout() would name the
                // worktree) -- same fail-closed refusal.
                std::expected<std::filesystem::path, std::string> web_primary = merge_admission_primary_checkout();
                if (web_primary && (!target->primary_lookup.resolved || target->primary_lookup.resolved->env_var != "KAARNE_PROJECT_ROOT" ||
                                       !target->primary_lookup.resolved->linked_worktree.empty()))
                {
                    web_primary = std::unexpected("this merge's target was not resolved through KAARNE_PROJECT_ROOT (" +
                        describe_primary_root(target->primary_lookup) + ")");
                }
                MergeAdmissionOptions admission_options;
                admission_options.run_slow_io = [&deps](const std::function<void()>& work) {
                    UnlockForSlowIo unlocked(deps.dispatch_mutex_held_by_caller, deps.note_dispatch_unlocked_ms);
                    work();
                };
                auto verdict = check_merge_admission(deps.db, web_primary, merge_sha, caller->session_id, admission_options);
                if (!verdict)
                {
                    return std::unexpected(make_forbidden(prefix + "the gate-attestation check for " + merge_sha +
                        " failed (" + verdict.error().message + "). A merge is only allowed with a verifiable green gate."));
                }
                if (!verdict->allowed)
                {
                    return std::unexpected(make_forbidden(prefix + "\"" + *ref + "\" is " + merge_sha + ": " +
                        (verdict->reason.empty() ? std::string("no matching gate attestation for this session") : verdict->reason) +
                        " Run the gate on exactly this sha (build action=test, or build action=attest over your own gate log; "
                        "build action=webtest for a web-only change) first."));
                }
                if (verdict->matching)
                {
                    attestation_id = verdict->matching->attestation_id;
                }
                admission_scope = verdict->scope;
            }

            auto before = head_sha(deps, target->toplevel);
            if (!before)
            {
                return std::unexpected(std::move(before).error());
            }
            auto merged = git_ok(deps, "merge", target->toplevel, {"merge", "--ff-only", "--no-edit", merge_sha}, kGitWriteTimeoutMs);
            if (!merged)
            {
                return std::unexpected(std::move(merged).error());
            }
            auto after = head_sha(deps, target->toplevel);
            if (!after)
            {
                return std::unexpected(std::move(after).error());
            }
            // The
            // fast-forward happened -- flip this session's 'gated' change row for
            // the merged sha to 'landed' (merged_tip = the primary's new tip).
            // ONE write_queue job, awaited only for the id the reply carries.
            // Best-effort: the merge is done, so a missing row (a Chief merge
            // has no attestation) or a failed write is logged and the reply
            // simply carries changeId null; it never changes the merge result.
            std::optional<std::string> change_id;
            if (!caller->is_operator && !caller->session_id.empty())
            {
                try
                {
                    auto landed = deps.write_queue
                                      .submit([&](Storage::Database& db) {
                                          return Storage::mark_change_landed(db, merge_sha, caller->session_id, *after);
                                      })
                                      .get();
                    if (!landed)
                    {
                        std::cerr << "Kaarne: git merge " << merge_sha << " fast-forwarded but its change row did not flip to landed: "
                                  << landed.error().message << std::endl;
                    }
                    else
                    {
                        change_id = *landed;
                    }
                }
                catch (const std::exception& error)
                {
                    std::cerr << "Kaarne: git merge " << merge_sha << " fast-forwarded but its change row write threw: " << error.what()
                              << std::endl;
                }
            }
            std::string count_text = "0";
            if (*before != *after && !before->empty())
            {
                if (auto counted = git_ok(deps, "merge", target->toplevel, {"rev-list", "--count", *before + ".." + *after, "--"}))
                {
                    const auto lines = split_lines(*counted);
                    count_text = lines.empty() ? "?" : lines.back();
                }
            }
            std::string text = (*before == *after ? std::string("already up to date at ") + after->substr(0, 12)
                                                  : "fast-forwarded " + before->substr(0, 12) + " -> " + after->substr(0, 12) + " (" + count_text +
                                                        " commit(s))") +
                " in " + target->toplevel_text +
                (attestation_id ? " [gate attestation " + *attestation_id + (admission_scope == "web" ? ", scope web" : "") + "]" : std::string{}) +
                "\n";
            auto envelope = tool_result(std::move(text),
                nlohmann::json{{"status", *before == *after ? "up_to_date" : "fast_forwarded"}, {"ref", *ref}, {"sha", merge_sha},
                    {"before", *before}, {"head", *after}, {"checkout", target->toplevel_text},
                    {"attestationId", attestation_id ? nlohmann::json(*attestation_id) : nlohmann::json(nullptr)},
                    {"scope", admission_scope.empty() ? nlohmann::json(nullptr) : nlohmann::json(admission_scope)},
                    {"changeId", change_id ? nlohmann::json(*change_id) : nlohmann::json(nullptr)}});
            enforce_result_byte_budget(envelope, *budget, "");
            return envelope;
        }

        // ------------------------------------------------------------------
        // Lane verbs
        //
        // A lane is the bare ref refs/heads/kaarne/lane-<name> (a name
        // under any other prefix is not managed by this binary). Every move is
        // a compare-and-swap `git update-ref -m <ledger line> <ref> <new>
        // <old>` (LaneRefs.hpp) whose cwd is the CALLER'S OWN worktree --
        // begin_lane refuses a caller whose own checkout is the primary or
        // belongs to another repository. In the primary checkout these verbs
        // only READ (rev-parse HEAD for main's tip; lane_status's reads).
        // Every git call goes through run_git_tool (dispatch_mutex_
        // released per call); every DB read (attestations, build jobs, the
        // session's origin link) runs on this thread with it held; nothing
        // here writes the database or touches AgentSessionRegistry.
        // ------------------------------------------------------------------

        // A LaneGitRunner over one checkout, through run_git_tool.
        [[nodiscard]] LaneGitRunner tool_lane_git(ToolDeps& deps, std::filesystem::path cwd, int timeout_ms)
        {
            return [&deps, cwd = std::move(cwd), timeout_ms](
                       const std::vector<std::string>& args) -> std::expected<std::pair<int, std::string>, std::string> {
                auto run = run_git_tool(deps, cwd, args, timeout_ms);
                if (!run)
                {
                    return std::unexpected(run.error().message);
                }
                return std::pair<int, std::string>{run->exit_code, std::move(run->output)};
            };
        }

        struct LaneContext
        {
            GitCaller caller;
            std::size_t budget = kDefaultResultByteBudget;
            std::string lane;
            std::filesystem::path primary; // READ-ONLY: main's tip is read here, nothing is written
            std::string primary_text;
            std::string primary_head;
            GitTarget own; // the caller's own worktree: every lane write runs here (set when `write`)
        };

        [[nodiscard]] Error lane_refused(std::string_view action, const std::string& reason)
        {
            return make_invalid_params("git action=\"" + std::string(action) + "\": refused — " + reason);
        }

        [[nodiscard]] std::string lane_refusal_prefix(std::string_view action, const GitCaller& caller)
        {
            return "git action=\"" + std::string(action) + "\": refused for " + describe_caller(caller) + " — ";
        }

        // `lane` (or, for lane_create, `name`) -> a validated lane name.
        [[nodiscard]] std::expected<std::optional<std::string>, Error> lane_argument(
            const nlohmann::json& arguments, std::string_view action, bool required, bool accept_name)
        {
            auto lane = optional_string(arguments, "lane");
            if (!lane)
            {
                return std::unexpected(std::move(lane).error());
            }
            if (!lane->has_value() && accept_name)
            {
                auto name = optional_string(arguments, "name");
                if (!name)
                {
                    return std::unexpected(std::move(name).error());
                }
                *lane = *name;
            }
            if (!lane->has_value() || (*lane)->empty())
            {
                if (required)
                {
                    return std::unexpected(make_invalid_params("git action=\"" + std::string(action) + "\" requires `" +
                        (accept_name ? std::string("name` (kaarne/lane-<name>)")
                                     : std::string("lane` (kaarne/lane-<name>)"))));
                }
                return std::optional<std::string>{};
            }
            if (auto refused = lane_name_refusal(**lane); !refused.empty())
            {
                return std::unexpected(lane_refused(action, refused));
            }
            return *lane;
        }

        // Caller, authority (`authorize` returns the refusal, if any), the
        // primary checkout (resolved, read: HEAD), and -- for a write -- the
        // caller's OWN worktree, which must not be the primary and must
        // share the primary's repository (refs are per repository).
        [[nodiscard]] std::expected<LaneContext, Error> begin_lane(ToolDeps& deps, const nlohmann::json& arguments, std::string_view action,
            std::string lane, const std::function<std::optional<Error>(const GitCaller&)>& authorize, bool write)
        {
            LaneContext ctx;
            ctx.lane = std::move(lane);
            auto budget = resolve_result_byte_budget(arguments);
            if (!budget)
            {
                return std::unexpected(std::move(budget).error());
            }
            ctx.budget = *budget;
            auto caller = resolve_git_caller(deps, action);
            if (!caller)
            {
                return std::unexpected(std::move(caller).error());
            }
            ctx.caller = std::move(*caller);
            if (authorize)
            {
                if (auto refused = authorize(ctx.caller))
                {
                    return std::unexpected(std::move(*refused));
                }
            }
            const std::string prefix = lane_refusal_prefix(action, ctx.caller);
            const auto lookup = primary_checkout_root(deps, ctx.caller.working_dir);
            if (!lookup.resolved)
            {
                return std::unexpected(make_forbidden(prefix + describe_primary_root(lookup) +
                    ", so main's tip cannot be read. Lane verbs measure every lane against the verified primary checkout."));
            }
            ctx.primary_text = lookup.resolved->path;
            ctx.primary = kaarne::path_from_utf8(ctx.primary_text);
            auto head = lane_git_head(tool_lane_git(deps, ctx.primary, kGitReadTimeoutMs));
            if (!head)
            {
                return std::unexpected(lane_refused(action, "main's tip could not be read in the primary checkout (" + ctx.primary_text + "): " + head.error()));
            }
            ctx.primary_head = *head;
            if (!write)
            {
                return ctx;
            }

            auto target = resolve_git_target(deps, ctx.caller, arguments, action);
            if (!target)
            {
                return std::unexpected(std::move(target).error());
            }
            if (target->is_primary)
            {
                return std::unexpected(make_forbidden(prefix + "\"" + target->toplevel_text +
                    "\" is the primary checkout (this process believes the primary checkout is: " + describe_primary_root(target->primary_lookup) +
                    "). A lane ref is moved from your OWN worktree only, never from the primary checkout — run this from a session with its own worktree. "
                    "By design there is no override for a session whose working_dir IS the primary checkout (a Chief or Overseer launched there): "
                    "delegate the lane verb to a session that has its own worktree — lane_create/lane_close to an Overseer launched with worktree=true "
                    "(kRoleCapLaneOwner), lane_merge/lane_rebase to the lane's Verifier — or, as the operator, pass `path` = a non-primary worktree of "
                    "this repository."));
            }
            if (!ctx.caller.is_operator && !target->is_own)
            {
                return std::unexpected(make_forbidden(prefix + "\"" + target->toplevel_text + "\" is not your own worktree (\"" +
                    ctx.caller.working_dir + "\"). A lane ref is moved from your OWN worktree only."));
            }
            auto own_dir = lane_git_common_dir_key(tool_lane_git(deps, target->toplevel, kGitReadTimeoutMs), target->toplevel);
            auto primary_dir = lane_git_common_dir_key(tool_lane_git(deps, ctx.primary, kGitReadTimeoutMs), ctx.primary);
            if (!own_dir || !primary_dir)
            {
                return std::unexpected(lane_refused(action, "the repository of your worktree or of the primary checkout could not be read: " +
                    (!own_dir ? own_dir.error() : primary_dir.error())));
            }
            if (*own_dir != *primary_dir)
            {
                return std::unexpected(make_forbidden(prefix + "\"" + target->toplevel_text + "\" is not a worktree of the primary checkout's repository (" +
                    *own_dir + " vs " + *primary_dir + "), so a ref written there would not be the lane."));
            }
            ctx.own = std::move(*target);
            return ctx;
        }

        // The caller's origin for a ledger line: "task=<id>" for a session
        // spawned from a task, "origin=<kind>:<id>" for any other spawn
        // link, "task=-" for none (the operator: "origin=operator").
        [[nodiscard]] std::string ledger_origin(ToolDeps& deps, const GitCaller& caller)
        {
            if (caller.is_operator)
            {
                return "origin=operator";
            }
            auto backlinks = Storage::list_backlinks(deps.db, "session", caller.session_id);
            if (backlinks)
            {
                for (const auto& link : *backlinks)
                {
                    if (link.relation == "spawned" && !link.owner_id.empty())
                    {
                        return link.owner_kind == "task" ? "task=" + link.owner_id : "origin=" + link.owner_kind + ":" + link.owner_id;
                    }
                }
            }
            return "task=-";
        }

        [[nodiscard]] std::string ledger_session(const GitCaller& caller)
        {
            return caller.is_operator ? std::string("operator") : caller.session_id;
        }

        // A lane ledger line (create / merge / rebase / close)
        // wakes the acting session's lead. Subject = the lane, payload = the
        // verb and the sha it left the lane at. Best-effort; the operator and
        // a root session record nothing.
        void wake_lane_lead(ToolDeps& deps, const GitCaller& caller, std::string_view verb, const std::string& lane, std::string_view sha)
        {
            if (caller.is_operator)
            {
                return;
            }
            record_wake_for_lead(deps, caller.session_id, "lane", lane,
                std::string(verb) + " " + lane + (sha.empty() ? std::string() : " sha=" + std::string(sha)) + " by " + caller.session_id);
        }

        [[nodiscard]] std::optional<Error> authorize_lane_owner(std::string_view action, const GitCaller& caller)
        {
            if (caller.is_operator || caller.has_gate(kRoleCapLaneOwner))
            {
                return std::nullopt;
            }
            return make_forbidden(lane_refusal_prefix(action, caller) + "this role does not own lanes. Only a role holding kRoleCapLaneOwner (" +
                holders_of(kRoleCapLaneOwner) + ") may create or close a lane (RoleCapabilities.hpp).");
        }

        [[nodiscard]] std::optional<Error> authorize_lane_mover(std::string_view action, const GitCaller& caller)
        {
            if (caller.is_operator || caller.has_gate(kRoleCapPrimaryMergeFfGated))
            {
                return std::nullopt;
            }
            return make_forbidden(lane_refusal_prefix(action, caller) + "this role does not move lanes. Only a role holding kRoleCapPrimaryMergeFfGated (" +
                holders_of(kRoleCapPrimaryMergeFfGated) + ") may merge into or rebase a lane, on its own gate evidence (RoleCapabilities.hpp).");
        }

        // The lane's current tip, or a refusal naming the missing lane.
        [[nodiscard]] std::expected<std::string, Error> require_lane_tip(const LaneGitRunner& git, std::string_view action, const std::string& lane)
        {
            auto tip = lane_git_tip(git, lane);
            if (!tip)
            {
                return std::unexpected(lane_refused(action, "the tip of " + lane + " could not be read: " + tip.error()));
            }
            if (!tip->has_value())
            {
                return std::unexpected(lane_refused(action, "lane " + lane + " does not exist (no " + lane_ref(lane) + "); create it with action=\"lane_create\"."));
            }
            return **tip;
        }

        [[nodiscard]] std::string describe_sweep_job(const LaneSweepJob& sweep)
        {
            const auto& job = sweep.job;
            return "build job " + job.job_id + " (" + job.action + ", " + job.status + ", session " +
                (job.session_id.empty() ? std::string("operator") : job.session_id) + "; the lane's sweep because: " + sweep.why + ")";
        }

        // The lane's ledger (git, through run_git_tool: dispatch_mutex_
        // released per call) -- the lane owner/origin the sweep rule keys on.
        [[nodiscard]] std::expected<std::vector<LaneLedgerEntry>, Error> read_lane_ledger_for_sweep(
            const LaneGitRunner& git, std::string_view action, const std::string& lane)
        {
            auto ledger = lane_git_ledger(git, lane);
            if (!ledger)
            {
                return std::unexpected(lane_refused(action, "the ledger of " + lane + " could not be read for the sweep check (" + ledger.error() +
                    "); a lane is never moved unchecked."));
            }
            return std::move(*ledger);
        }

        // "lane frozen during sweep": the lane's own RUNNING
        // full sweep on the tip (LaneRefs.hpp find_lane_sweep_job).
        [[nodiscard]] std::optional<Error> lane_frozen_refusal(
            ToolDeps& deps, std::string_view action, const std::string& lane, const std::string& tip, const std::vector<LaneLedgerEntry>& ledger)
        {
            auto sweep = find_lane_sweep_job(deps.db, tip, ledger);
            if (!sweep)
            {
                return lane_refused(action, "the sweep check for " + lane + " failed (" + sweep.error().message + "); a lane is never moved unchecked.");
            }
            if (!sweep->has_value())
            {
                return std::nullopt;
            }
            return lane_refused(action, "lane frozen during sweep: " + describe_sweep_job(**sweep) + " is gating " + lane + "'s tip " + tip +
                "; the lane may not move until that sweep ends.");
        }

        [[nodiscard]] Error lane_moved_refusal(const LaneGitRunner& git, std::string_view action, const std::string& lane, const std::string& expected,
            const LaneCasResult& cas)
        {
            auto now = lane_git_tip(git, lane);
            const std::string now_text = !now ? std::string("unreadable") : now->has_value() ? **now : std::string("deleted");
            return lane_refused(action, "lane moved: " + lane + " is at " + now_text + ", not " + expected +
                " (the compare-and-swap was refused: " + cas.output + "); nothing was written — rebase onto the lane's new tip and re-gate.");
        }

        // The ONE way a lane
        // ref moves off an existing tip (lane_merge, lane_rebase onto/to):
        //   1. "lane frozen" check on `tip` (a refusal, nothing written);
        //   2. CAS tip -> new_sha with `ledger`;
        //   3. the SAME check again, after the CAS;
        //   4. a sweep found in 3 (or a failed read: a lane is never left
        //      moved unchecked) -> CAS new_sha -> tip with a lane_rollback
        //      ledger line. old = new_sha, so a concurrent legitimate move
        //      made after ours is never overwritten.
        // Why a re-check and not a lock: build(action=test|all) registers
        // its job row with dispatch_mutex_ released (a write-queue insert)
        // and takes the gate lock only when it SPAWNS, while a merely
        // QUEUED row already freezes the lane; no lock spans registration.
        // A sweep "starts" when its row commits. Every row committed before
        // step 2 returned is visible to step 3; a row committed later is
        // ordered after the move and gates a sha that is no longer the tip.
        // So no sweep registered on `tip` before the move completed leaves
        // the lane moved. `worktree_note` (lane_rebase onto) is appended to
        // every refusal that leaves the ref at `tip`.
        // nullopt = the lane is at new_sha.
        [[nodiscard]] std::optional<Error> lane_move_unless_frozen(ToolDeps& deps, std::string_view action, const LaneContext& ctx,
            const LaneGitRunner& own, const std::string& tip, const std::string& new_sha, const std::string& ledger, const std::string& worktree_note)
        {
            const auto with_note = [&](Error error) {
                error.message += worktree_note;
                return error;
            };
            // Read once (before the CAS) and reused by the post-CAS re-check:
            // the lane's owner/origin (its lane_create line) never changes.
            auto lane_ledger = read_lane_ledger_for_sweep(own, action, ctx.lane);
            if (!lane_ledger)
            {
                return with_note(std::move(lane_ledger).error());
            }
            if (auto frozen = lane_frozen_refusal(deps, action, ctx.lane, tip, *lane_ledger))
            {
                return with_note(std::move(*frozen));
            }
            run_lane_cas_window_hook(kLaneHookBeforeCas, action, ctx.lane, tip);
            auto cas = lane_cas_update(own, ctx.lane, new_sha, tip, ledger);
            if (!cas)
            {
                return with_note(lane_refused(action, cas.error()));
            }
            if (!cas->applied)
            {
                return with_note(lane_moved_refusal(own, action, ctx.lane, tip, *cas));
            }
            run_lane_cas_window_hook(kLaneHookAfterCas, action, ctx.lane, tip);
            auto sweep = find_lane_sweep_job(deps.db, tip, *lane_ledger);
            if (sweep && !sweep->has_value())
            {
                wake_lane_lead(deps, ctx.caller, action, ctx.lane, new_sha);
                return std::nullopt;
            }
            const std::string why = sweep ? describe_sweep_job(**sweep) + " started on " + ctx.lane + "'s tip " + tip + " while this move was in flight"
                                          : "the post-move sweep check for " + ctx.lane + " failed (" + sweep.error().message + ")";
            const std::string rollback = std::string(kLaneRollbackVerb) + " of=" + std::string(action) + " from=" + new_sha + " to=" + tip +
                " sweep=" + (sweep ? (**sweep).job.job_id : std::string("check-failed")) + " session=" + ledger_session(ctx.caller);
            auto back = lane_cas_update(own, ctx.lane, tip, new_sha, rollback);
            if (!back)
            {
                return make_internal_error("git action=\"" + std::string(action) + "\": lane frozen during sweep: " + why + "; " + ctx.lane +
                    " was moved to " + new_sha + " and rolling it back to " + tip + " FAILED (" + back.error() + ") — the lane is at " + new_sha +
                    " while that sweep gates " + tip + "; report this, do not build on the lane.");
            }
            if (!back->applied)
            {
                auto now = lane_git_tip(own, ctx.lane);
                const std::string now_text = !now ? std::string("unreadable") : now->has_value() ? **now : std::string("deleted");
                return make_internal_error("git action=\"" + std::string(action) + "\": lane frozen during sweep: " + why + "; " + ctx.lane +
                    " was moved to " + new_sha + ", and the rollback to " + tip + " was refused because the lane has since moved again to " + now_text +
                    " (a concurrent move, not overwritten: " + back->output + ") — report this, do not build on the lane.");
            }
            return with_note(lane_refused(action, "lane frozen during sweep: " + why + "; the move " + tip + " -> " + new_sha +
                " was ROLLED BACK (ledger: " + rollback + "), so " + ctx.lane + " is at " + tip +
                " again — the lane may not move until that sweep ends."));
        }

        [[nodiscard]] nlohmann::json finish_lane(std::string text, nlohmann::json structured, const LaneContext& ctx)
        {
            structured["lane"] = ctx.lane;
            structured["ref"] = lane_ref(ctx.lane);
            structured["primaryTip"] = ctx.primary_head;
            if (!ctx.own.toplevel_text.empty())
            {
                structured["checkout"] = ctx.own.toplevel_text;
            }
            auto envelope = tool_result(std::move(text), std::move(structured));
            enforce_result_byte_budget(envelope, ctx.budget, "the lane operation itself completed; only this report was shortened");
            return envelope;
        }

        std::expected<nlohmann::json, Error> handle_git_lane_create_action(ToolDeps& deps, const nlohmann::json& arguments, const CallContext&)
        {
            constexpr std::string_view kAction = "lane_create";
            auto lane = lane_argument(arguments, kAction, /*required=*/true, /*accept_name=*/true);
            if (!lane)
            {
                return std::unexpected(std::move(lane).error());
            }
            if (auto refused = lane_create_name_refusal(**lane); !refused.empty())
            {
                return std::unexpected(lane_refused(kAction, refused));
            }
            auto base_arg = optional_string(arguments, "base");
            if (!base_arg)
            {
                return std::unexpected(std::move(base_arg).error());
            }
            if (base_arg->has_value())
            {
                if (auto valid = validate_rev(**base_arg, "base"); !valid)
                {
                    return std::unexpected(std::move(valid).error());
                }
            }
            auto ctx = begin_lane(deps, arguments, kAction, **lane,
                [](const GitCaller& caller) { return authorize_lane_owner("lane_create", caller); }, /*write=*/true);
            if (!ctx)
            {
                return std::unexpected(std::move(ctx).error());
            }
            const LaneGitRunner own = tool_lane_git(deps, ctx->own.toplevel, kGitWriteTimeoutMs);
            if (base_arg->has_value())
            {
                auto base = lane_git_resolve(own, **base_arg);
                if (!base)
                {
                    return std::unexpected(lane_refused(kAction, "`base` could not be resolved: " + base.error()));
                }
                if (!base->has_value() || **base != ctx->primary_head)
                {
                    return std::unexpected(lane_refused(kAction, "a lane starts at main's tip: `base` \"" + **base_arg + "\" is " +
                        (base->has_value() ? **base : std::string("not a commit")) + ", main's tip is " + ctx->primary_head + "."));
                }
            }
            auto existing = lane_git_tip(own, ctx->lane);
            if (!existing)
            {
                return std::unexpected(lane_refused(kAction, "could not check whether " + ctx->lane + " exists: " + existing.error()));
            }
            if (existing->has_value())
            {
                return std::unexpected(lane_refused(kAction, "lane " + ctx->lane + " already exists (tip " + **existing + "); pick a free name."));
            }
            const std::string ledger =
                "lane_create owner=" + ledger_session(ctx->caller) + " " + ledger_origin(deps, ctx->caller) + " base=" + ctx->primary_head;
            auto cas = lane_cas_update(own, ctx->lane, ctx->primary_head, std::string(kZeroSha), ledger);
            if (!cas)
            {
                return std::unexpected(lane_refused(kAction, cas.error()));
            }
            if (!cas->applied)
            {
                return std::unexpected(lane_refused(kAction, "git refused to create " + lane_ref(ctx->lane) + " (" + cas->output + "); nothing was written."));
            }
            wake_lane_lead(deps, ctx->caller, kAction, ctx->lane, ctx->primary_head);
            auto ledger_now = lane_git_ledger(own, ctx->lane);
            std::string text = "lane " + ctx->lane + " created at main's tip " + ctx->primary_head.substr(0, 12) + "\nledger: " + ledger + "\n";
            return finish_lane(std::move(text),
                nlohmann::json{{"status", "created"}, {"head", ctx->primary_head}, {"base", ctx->primary_head}, {"ledgerLine", ledger},
                    {"ledger", ledger_now ? lane_ledger_json(*ledger_now) : nlohmann::json::array()}},
                *ctx);
        }

        std::expected<nlohmann::json, Error> handle_git_lane_merge_action(ToolDeps& deps, const nlohmann::json& arguments, const CallContext&)
        {
            constexpr std::string_view kAction = "lane_merge";
            auto lane = lane_argument(arguments, kAction, /*required=*/true, /*accept_name=*/false);
            if (!lane)
            {
                return std::unexpected(std::move(lane).error());
            }
            auto ref_arg = optional_string(arguments, "ref");
            if (!ref_arg)
            {
                return std::unexpected(std::move(ref_arg).error());
            }
            if (!ref_arg->has_value())
            {
                return std::unexpected(make_invalid_params("git action=\"lane_merge\" requires `ref` (the task branch or sha to land in the lane)"));
            }
            auto ref = validate_rev(**ref_arg, "ref");
            if (!ref)
            {
                return std::unexpected(std::move(ref).error());
            }
            auto ctx = begin_lane(deps, arguments, kAction, **lane,
                [](const GitCaller& caller) { return authorize_lane_mover("lane_merge", caller); }, /*write=*/true);
            if (!ctx)
            {
                return std::unexpected(std::move(ctx).error());
            }
            const LaneGitRunner own = tool_lane_git(deps, ctx->own.toplevel, kGitWriteTimeoutMs);
            auto tip = require_lane_tip(own, kAction, ctx->lane);
            if (!tip)
            {
                return std::unexpected(std::move(tip).error());
            }
            auto resolved = lane_git_resolve(own, *ref);
            if (!resolved)
            {
                return std::unexpected(lane_refused(kAction, "`ref` could not be resolved: " + resolved.error()));
            }
            if (!resolved->has_value())
            {
                return std::unexpected(make_invalid_params("git action=\"lane_merge\": \"" + *ref +
                    "\" does not resolve to a commit, so there is no exact sha to check a gate attestation against"));
            }
            const std::string sha = **resolved;

            // Admission (DB, dispatch_mutex_ held, no git): this session's
            // own full row on exactly `sha`, else its own lane row on
            // exactly `sha` gated against exactly the current lane tip,
            // else its own web row
            // on exactly `sha` -- a CANDIDATE only: admitted below, after
            // the fast-forward check, when classify_web_only(lane tip, sha)
            // says web-only. The web row's base_sha (the primary HEAD when
            // the webtest ran) is reported, never the admit key: a webtest
            // has no `base`, so the merge-time classification is the check.
            std::string attestation_id;
            std::string scope = "operator";
            std::string web_base_sha;
            if (!ctx->caller.is_operator)
            {
                auto full = Storage::check_gate_attestation(deps.db, sha, ctx->caller.session_id);
                if (!full)
                {
                    return std::unexpected(lane_refused(kAction, "the gate-attestation check for " + sha + " failed (" + full.error().message + ")."));
                }
                if (full->allowed && full->matching)
                {
                    scope = "full";
                    attestation_id = full->matching->attestation_id;
                }
                else
                {
                    auto rows = Storage::list_gate_attestations_for_commit(deps.db, sha);
                    if (!rows)
                    {
                        return std::unexpected(lane_refused(kAction, "the gate-attestation read for " + sha + " failed (" + rows.error().message + ")."));
                    }
                    std::vector<const Storage::GateAttestationRow*> own_lane;
                    const Storage::GateAttestationRow* own_web = nullptr; // rows are newest first
                    std::vector<std::string> others;
                    bool own_other_scope = false;
                    for (const auto& row : *rows)
                    {
                        if (row.session_id != ctx->caller.session_id)
                        {
                            if (std::find(others.begin(), others.end(), row.session_id) == others.end())
                            {
                                others.push_back(row.session_id);
                            }
                            continue;
                        }
                        if (row.scope == "lane")
                        {
                            own_lane.push_back(&row);
                        }
                        else if (row.scope == "web")
                        {
                            if (own_web == nullptr)
                            {
                                own_web = &row;
                            }
                        }
                        else
                        {
                            own_other_scope = true;
                        }
                    }
                    const auto match = std::find_if(own_lane.begin(), own_lane.end(), [&](const Storage::GateAttestationRow* row) {
                        return lowercase(row->base_sha) == *tip;
                    });
                    if (match != own_lane.end())
                    {
                        scope = "lane";
                        attestation_id = (*match)->attestation_id;
                    }
                    else if (own_web != nullptr)
                    {
                        scope = "web";
                        attestation_id = own_web->attestation_id;
                        web_base_sha = lowercase(own_web->base_sha);
                    }
                    else if (!own_lane.empty())
                    {
                        const auto& newest = *own_lane.front();
                        return std::unexpected(lane_refused(kAction, "your scope=lane attestation " + newest.attestation_id + " for " + sha +
                            " was gated against lane tip " + lowercase(newest.base_sha) + ", but " + ctx->lane + " is now at " + *tip +
                            " — the lane moved since your gate; rebase onto the lane tip and run the lane gate again."));
                    }
                    else if (!others.empty() && !own_other_scope)
                    {
                        std::string listed;
                        for (const auto& other : others)
                        {
                            listed += (listed.empty() ? "" : ", ") + other;
                        }
                        return std::unexpected(lane_refused(kAction, sha + " is attested only by other session(s) (" + listed +
                            ") — another session's gate is not your gate; run the lane gate yourself on exactly this sha."));
                    }
                    else
                    {
                        return std::unexpected(lane_refused(kAction, "this session holds no scope=lane, scope=web (or full) gate attestation for " +
                            sha + " — run the lane gate on exactly this sha against lane tip " + *tip +
                            " first (build action=webtest for a change entirely under web/)."));
                    }
                }
            }

            if (sha == *tip)
            {
                return finish_lane(ctx->lane + " is already at " + sha.substr(0, 12) + "; nothing to merge\n",
                    nlohmann::json{{"status", "up_to_date"}, {"before", *tip}, {"head", *tip}, {"sha", sha},
                        {"attestationId", attestation_id.empty() ? nlohmann::json(nullptr) : nlohmann::json(attestation_id)}, {"scope", scope}},
                    *ctx);
            }
            auto ff = lane_git_is_ancestor(own, *tip, sha);
            if (!ff)
            {
                return std::unexpected(lane_refused(kAction, "the fast-forward check failed: " + ff.error()));
            }
            if (!*ff)
            {
                return std::unexpected(lane_refused(kAction, sha + " does not descend from " + ctx->lane + "'s tip " + *tip +
                    " (not a fast-forward) — rebase onto the lane tip and run the lane gate again."));
            }
            if (scope == "web")
            {
                // The SAME predicate the primary web merge uses (MergeAdmission
                // classify_web_only: tip a strict ancestor, non-empty diff,
                // every path under the TIP's webTest.paths and no exclude, no
                // symlink/gitlink, any git error = not web-only), with the
                // LANE tip as the tip, computed now. Read-only git in the
                // caller's own worktree (same object store), with
                // dispatch_mutex_ RELEASED; every DB read is above, nothing
                // here touches the registry or the write queue. The CAS below
                // moves the lane only from exactly `tip`, so the classified
                // tip..sha is the move that happens.
                WebOnlyClassification classified;
                {
                    UnlockForSlowIo unlocked(deps.dispatch_mutex_held_by_caller, deps.note_dispatch_unlocked_ms);
                    classified = classify_web_only(ctx->own.toplevel, *tip, sha);
                }
                if (!classified.web_only || classified.tip_sha != *tip || classified.sha != sha)
                {
                    std::string why;
                    if (!classified.offending_paths.empty())
                    {
                        why = "the change " + ctx->lane + "'s tip " + *tip + ".." + sha + " is not web-only: " + classified.offending_paths.front() +
                            (classified.offending_count > 1 ? " (and " + std::to_string(classified.offending_count - 1) + " more)" : std::string()) +
                            " is outside the lane tip's webTest.paths";
                    }
                    else
                    {
                        why = "the change " + ctx->lane + "'s tip " + *tip + ".." + sha + " cannot be admitted as web-only (" +
                            (classified.reason.empty() ? std::string("no classification") : classified.reason) + ")";
                    }
                    return std::unexpected(lane_refused(kAction, "your scope=web attestation " + attestation_id + " for " + sha +
                        " admits a lane merge only for a web-only change, and " + why +
                        " — a mixed change needs a scope=lane (build action=test scope=touched base=<lane tip>) or a full gate on this sha."));
                }
            }
            const std::string ledger = "lane_merge sha=" + sha + " session=" + ledger_session(ctx->caller) + " attestation=" +
                (attestation_id.empty() ? std::string("-") : attestation_id) + " scope=" + scope + " " + ledger_origin(deps, ctx->caller);
            if (auto refused = lane_move_unless_frozen(deps, kAction, *ctx, own, *tip, sha, ledger, std::string{}))
            {
                return std::unexpected(std::move(*refused));
            }
            auto counted = lane_git_count(own, *tip, sha);
            std::string text = "lane " + ctx->lane + " fast-forwarded " + tip->substr(0, 12) + " -> " + sha.substr(0, 12) +
                (counted ? " (" + std::to_string(*counted) + " commit(s))" : std::string()) +
                (attestation_id.empty() ? std::string() : " [gate attestation " + attestation_id + ", scope " + scope + "]") + "\nledger: " + ledger + "\n";
            return finish_lane(std::move(text),
                nlohmann::json{{"status", "merged"}, {"before", *tip}, {"head", sha}, {"sha", sha},
                    {"commits", counted ? nlohmann::json(*counted) : nlohmann::json(nullptr)},
                    {"attestationId", attestation_id.empty() ? nlohmann::json(nullptr) : nlohmann::json(attestation_id)}, {"scope", scope},
                    {"webBaseSha", web_base_sha.empty() ? nlohmann::json(nullptr) : nlohmann::json(web_base_sha)}, {"ledgerLine", ledger}},
                *ctx);
        }

        std::expected<nlohmann::json, Error> handle_git_lane_rebase_action(ToolDeps& deps, const nlohmann::json& arguments, const CallContext&)
        {
            constexpr std::string_view kAction = "lane_rebase";
            auto lane = lane_argument(arguments, kAction, /*required=*/true, /*accept_name=*/false);
            if (!lane)
            {
                return std::unexpected(std::move(lane).error());
            }
            auto onto_arg = optional_string(arguments, "onto");
            auto to_arg = optional_string(arguments, "to");
            if (!onto_arg || !to_arg)
            {
                return std::unexpected(!onto_arg ? onto_arg.error() : to_arg.error());
            }
            if (onto_arg->has_value() && to_arg->has_value())
            {
                return std::unexpected(make_invalid_params(
                    "git action=\"lane_rebase\": pass `onto` (rebase the lane in your worktree) OR `to` (adopt a resolved rebase), not both"));
            }
            for (const auto* arg : {&*onto_arg, &*to_arg})
            {
                if (arg->has_value())
                {
                    if (auto valid = validate_rev(**arg, arg == &*onto_arg ? "onto" : "to"); !valid)
                    {
                        return std::unexpected(std::move(valid).error());
                    }
                }
            }
            auto ctx = begin_lane(deps, arguments, kAction, **lane,
                [](const GitCaller& caller) { return authorize_lane_mover("lane_rebase", caller); }, /*write=*/true);
            if (!ctx)
            {
                return std::unexpected(std::move(ctx).error());
            }
            const LaneGitRunner own = tool_lane_git(deps, ctx->own.toplevel, kGitWriteTimeoutMs);
            auto tip = require_lane_tip(own, kAction, ctx->lane);
            if (!tip)
            {
                return std::unexpected(std::move(tip).error());
            }
            {
                auto ledger = read_lane_ledger_for_sweep(own, kAction, ctx->lane);
                if (!ledger)
                {
                    return std::unexpected(std::move(ledger).error());
                }
                if (auto frozen = lane_frozen_refusal(deps, kAction, ctx->lane, *tip, *ledger))
                {
                    return std::unexpected(std::move(*frozen));
                }
            }
            const std::string& main_tip = ctx->primary_head;

            if (to_arg->has_value())
            {
                // The conflict path: an Implementer resolved the rebase on
                // its own branch; the lane adopts that sha. The sweep that
                // follows is the real gate.
                auto to = lane_git_resolve(own, **to_arg);
                if (!to)
                {
                    return std::unexpected(lane_refused(kAction, "`to` could not be resolved: " + to.error()));
                }
                if (!to->has_value())
                {
                    return std::unexpected(lane_refused(kAction, "`to` \"" + **to_arg + "\" does not resolve to a commit."));
                }
                auto descends = lane_git_is_ancestor(own, main_tip, **to);
                if (!descends)
                {
                    return std::unexpected(lane_refused(kAction, "the ancestry check failed: " + descends.error()));
                }
                if (!*descends)
                {
                    return std::unexpected(lane_refused(kAction, "`to` " + **to + " does not descend from main's tip " + main_tip +
                        " — a rebased lane must sit on main's current tip."));
                }
                auto base = lane_git_merge_base(own, *tip, main_tip);
                if (!base || !base->has_value())
                {
                    return std::unexpected(lane_refused(kAction, "the lane and main share no merge-base" + (base ? std::string() : ": " + base.error()) + "."));
                }
                auto lane_count = lane_git_count(own, **base, *tip);
                auto to_count = lane_git_count(own, main_tip, **to);
                if (!lane_count || !to_count)
                {
                    return std::unexpected(lane_refused(kAction, "the commit count failed: " + (!lane_count ? lane_count.error() : to_count.error())));
                }
                if (*lane_count != *to_count)
                {
                    return std::unexpected(lane_refused(kAction, "`to` " + **to + " carries " + std::to_string(*to_count) +
                        " commit(s) on top of main's tip, but " + ctx->lane + " carries " + std::to_string(*lane_count) +
                        " on top of its merge-base with main — a resolved rebase must keep the lane's commits, no more, no fewer."));
                }
                if (**to == *tip)
                {
                    return finish_lane(ctx->lane + " is already at " + tip->substr(0, 12) + "\n",
                        nlohmann::json{{"status", "up_to_date"}, {"form", "to"}, {"before", *tip}, {"head", *tip}, {"onto", main_tip},
                            {"commitsOnTop", *to_count}},
                        *ctx);
                }
                const std::string ledger = "lane_rebase manual to=" + **to + " session=" + ledger_session(ctx->caller);
                if (auto refused = lane_move_unless_frozen(deps, kAction, *ctx, own, *tip, **to, ledger, std::string{}))
                {
                    return std::unexpected(std::move(*refused));
                }
                return finish_lane("lane " + ctx->lane + " moved " + tip->substr(0, 12) + " -> " + (*to)->substr(0, 12) + " (resolved rebase, " +
                        std::to_string(*to_count) + " commit(s) on main's tip " + main_tip.substr(0, 12) + "); sweep it next\nledger: " + ledger + "\n",
                    nlohmann::json{{"status", "rebased"}, {"form", "to"}, {"before", *tip}, {"head", **to}, {"onto", main_tip},
                        {"commitsOnTop", *to_count}, {"ledgerLine", ledger}},
                    *ctx);
            }

            // The mechanical path: rebase the lane in the caller's own
            // worktree, whose HEAD must BE the lane tip.
            auto own_head = lane_git_head(own);
            if (!own_head)
            {
                return std::unexpected(lane_refused(kAction, "your worktree's HEAD could not be read: " + own_head.error()));
            }
            if (*own_head != *tip)
            {
                return std::unexpected(lane_refused(kAction, "your worktree HEAD " + *own_head + " is not " + ctx->lane + "'s tip " + *tip +
                    " — take a worktree at the lane tip (worktree_create ref=" + ctx->lane + ") and rebase from there."));
            }
            std::string onto = main_tip;
            if (onto_arg->has_value())
            {
                auto resolved = lane_git_resolve(own, **onto_arg);
                if (!resolved)
                {
                    return std::unexpected(lane_refused(kAction, "`onto` could not be resolved: " + resolved.error()));
                }
                if (!resolved->has_value())
                {
                    return std::unexpected(lane_refused(kAction, "`onto` \"" + **onto_arg + "\" does not resolve to a commit."));
                }
                auto descends = lane_git_is_ancestor(own, main_tip, **resolved);
                if (!descends)
                {
                    return std::unexpected(lane_refused(kAction, "the ancestry check failed: " + descends.error()));
                }
                if (!*descends)
                {
                    return std::unexpected(lane_refused(kAction, "`onto` " + **resolved + " does not descend from main's tip " + main_tip +
                        " — a lane is rebased onto main's tip or onto a tip stacked on it, never onto older history."));
                }
                onto = **resolved;
            }
            auto run = run_git_tool(deps, ctx->own.toplevel, {"rebase", onto}, kGitWriteTimeoutMs);
            if (!run)
            {
                return std::unexpected(std::move(run).error());
            }
            const WriteContext wctx{.caller = ctx->caller, .target = ctx->own, .budget = ctx->budget};
            const bool in_progress = git_path_exists(deps, ctx->own, "rebase-merge") || git_path_exists(deps, ctx->own, "rebase-apply");
            if (run->exit_code != 0 || in_progress)
            {
                auto stopped = stopped_result(deps, wctx, "rebase", *run, in_progress);
                stopped["structuredContent"]["lane"] = ctx->lane;
                stopped["structuredContent"]["laneTip"] = *tip;
                stopped["structuredContent"]["laneMoved"] = false;
                stopped["content"][0]["text"] = stopped["content"][0]["text"].get<std::string>() + "The lane ref " + ctx->lane +
                    " was NOT moved (still " + *tip + "). A lane rebase conflict is report-blocked: abort with git(action=\"rebase\", abort=true) "
                    "and report; an Implementer resolves it and you adopt the result with lane_rebase to=<sha>.\n";
                return stopped;
            }
            auto after = lane_git_head(own);
            if (!after)
            {
                return std::unexpected(lane_refused(kAction, "your worktree's HEAD could not be read after the rebase: " + after.error()));
            }
            auto on_top = lane_git_count(own, onto, *after);
            const nlohmann::json commits_on_top = on_top ? nlohmann::json(*on_top) : nlohmann::json(nullptr);
            if (*after == *tip)
            {
                return finish_lane(ctx->lane + " already sits on " + onto.substr(0, 12) + "; nothing moved\n",
                    nlohmann::json{{"status", "up_to_date"}, {"form", "onto"}, {"before", *tip}, {"head", *tip}, {"onto", onto},
                        {"commitsOnTop", commits_on_top}},
                    *ctx);
            }
            const std::string ledger = "lane_rebase onto=" + onto + " session=" + ledger_session(ctx->caller);
            if (auto refused = lane_move_unless_frozen(deps, kAction, *ctx, own, *tip, *after, ledger,
                    " Your worktree is now at the rebased " + *after + "; the lane ref was not moved."))
            {
                return std::unexpected(std::move(*refused));
            }
            return finish_lane("lane " + ctx->lane + " rebased " + tip->substr(0, 12) + " -> " + after->substr(0, 12) + " onto " + onto.substr(0, 12) +
                    (on_top ? " (" + std::to_string(*on_top) + " commit(s) on top)" : std::string()) + "\nledger: " + ledger + "\n",
                nlohmann::json{{"status", "rebased"}, {"form", "onto"}, {"before", *tip}, {"head", *after}, {"onto", onto},
                    {"commitsOnTop", commits_on_top}, {"ledgerLine", ledger}},
                *ctx);
        }

        std::expected<nlohmann::json, Error> handle_git_lane_status_action(ToolDeps& deps, const nlohmann::json& arguments, const CallContext&)
        {
            constexpr std::string_view kAction = "lane_status";
            auto lane = lane_argument(arguments, kAction, /*required=*/false, /*accept_name=*/false);
            if (!lane)
            {
                return std::unexpected(std::move(lane).error());
            }
            auto ctx = begin_lane(deps, arguments, kAction, lane->value_or(std::string{}), {}, /*write=*/false);
            if (!ctx)
            {
                return std::unexpected(std::move(ctx).error());
            }
            // Reads only, in the primary checkout (--no-optional-locks).
            const auto now_unix = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
            auto lanes = read_lane_git_status(tool_lane_git(deps, ctx->primary, kGitReadTimeoutMs), *lane, now_unix);
            if (!lanes)
            {
                return std::unexpected(lane_refused(kAction, lanes.error()));
            }
            if (auto attached = attach_lane_db_facts(deps.db, *lanes); !attached)
            {
                return std::unexpected(make_internal_error("git action=\"lane_status\": " + attached.error().message));
            }
            nlohmann::json listed = nlohmann::json::array();
            std::string text;
            for (const auto& status : *lanes)
            {
                text += status.name + " tip " + status.tip.substr(0, 12) + ": " + std::to_string(status.ahead) + " ahead / " +
                    std::to_string(status.behind) + " behind main, " + std::to_string(status.due.merges) + " merge(s), age " +
                    std::to_string(static_cast<long long>(status.due.age_hours)) + " h" + (status.due.any() ? ", DUE" : "") +
                    (status.sweep_job ? ", sweep " + status.sweep_job->job_id + " (session " +
                            (status.sweep_job->session_id.empty() ? std::string("operator") : status.sweep_job->session_id) + "; " + status.sweep_why + ")"
                                      : std::string()) + "\n";
                listed.push_back(lane_status_json(status));
            }
            if (lanes->empty())
            {
                text = "no lanes (refs/heads/kaarne/lane-*)\n";
            }
            auto envelope = tool_result(std::move(text),
                nlohmann::json{{"primaryTip", ctx->primary_head}, {"lanes", std::move(listed)}, {"total", lanes->size()}, {"checkout", ctx->primary_text}});
            enforce_result_byte_budget(envelope, ctx->budget, "pass `lane` to read one lane, or raise `maxChars` (up to 96 KB)");
            return envelope;
        }

        std::expected<nlohmann::json, Error> handle_git_lane_close_action(ToolDeps& deps, const nlohmann::json& arguments, const CallContext&)
        {
            constexpr std::string_view kAction = "lane_close";
            auto lane = lane_argument(arguments, kAction, /*required=*/true, /*accept_name=*/false);
            if (!lane)
            {
                return std::unexpected(std::move(lane).error());
            }
            auto force = optional_bool(arguments, "force");
            if (!force)
            {
                return std::unexpected(std::move(force).error());
            }
            const bool forced = *force;
            auto ctx = begin_lane(deps, arguments, kAction, **lane,
                [forced](const GitCaller& caller) -> std::optional<Error> {
                    if (forced && !caller.is_operator && !caller.has_gate(kRoleCapPrimaryWriteAny))
                    {
                        return make_forbidden(lane_refusal_prefix("lane_close", caller) +
                            "`force` deletes a lane that has not landed and is DESTRUCTIVE: only a role with primary write authority "
                            "(kRoleCapPrimaryWriteAny: " + holders_of(kRoleCapPrimaryWriteAny) + "), acting on the owner's confirmation, may use it.");
                    }
                    return authorize_lane_owner("lane_close", caller);
                },
                /*write=*/true);
            if (!ctx)
            {
                return std::unexpected(std::move(ctx).error());
            }
            const LaneGitRunner own = tool_lane_git(deps, ctx->own.toplevel, kGitWriteTimeoutMs);
            auto tip = require_lane_tip(own, kAction, ctx->lane);
            if (!tip)
            {
                return std::unexpected(std::move(tip).error());
            }
            auto landed = lane_git_is_ancestor(own, *tip, ctx->primary_head);
            if (!landed)
            {
                return std::unexpected(lane_refused(kAction, "the landed check failed: " + landed.error()));
            }
            std::int64_t ahead = 0;
            if (!*landed)
            {
                auto counted = lane_git_count(own, ctx->primary_head, *tip);
                if (!counted)
                {
                    return std::unexpected(lane_refused(kAction, "the ahead count failed: " + counted.error()));
                }
                ahead = *counted;
                if (!forced)
                {
                    return std::unexpected(lane_refused(kAction, ctx->lane + " has not landed: its tip " + *tip + " is " + std::to_string(ahead) +
                        " commit(s) ahead of main's tip " + ctx->primary_head + " — sweep and merge it first (`force`, owner-confirmed, "
                        "deletes it anyway and is DESTRUCTIVE)."));
                }
            }
            // The reflog goes with the ref: read the ledger first so the
            // reply keeps the lane's record.
            auto ledger = lane_git_ledger(own, ctx->lane);
            auto cas = lane_cas_delete(own, ctx->lane, *tip);
            if (!cas)
            {
                return std::unexpected(lane_refused(kAction, cas.error()));
            }
            if (!cas->applied)
            {
                return std::unexpected(lane_moved_refusal(own, kAction, ctx->lane, *tip, *cas));
            }
            wake_lane_lead(deps, ctx->caller, kAction, ctx->lane, *tip);
            const bool destructive = !*landed;
            std::string text = destructive
                ? "DESTRUCTIVE: lane " + ctx->lane + " was force-deleted with " + std::to_string(ahead) + " commit(s) not on main (tip " + *tip +
                    "). A forced lane_close needs the owner's confirmation before a worker executes it; the tip stays reachable by sha until git gc.\n"
                : "lane " + ctx->lane + " closed: its tip " + tip->substr(0, 12) + " has landed on main (" + ctx->primary_head.substr(0, 12) + ")\n";
            return finish_lane(std::move(text),
                nlohmann::json{{"status", "deleted"}, {"tip", *tip}, {"landed", *landed}, {"forced", forced}, {"destructive", destructive},
                    {"commitsDropped", ahead}, {"ledger", ledger ? lane_ledger_json(*ledger) : nlohmann::json::array()}},
                *ctx);
        }

        // ------------------------------------------------------------------
        // Worktree lifecycle
        // ------------------------------------------------------------------

        std::expected<nlohmann::json, Error> handle_git_worktree_create_action(
            ToolDeps& deps, const nlohmann::json& arguments, const CallContext&)
        {
            auto repo_root = require_repo_root(arguments, "worktree_create");
            if (!repo_root)
            {
                return std::unexpected(std::move(repo_root).error());
            }

            const Orchestrator::WorktreeRequest request{
                .repo_root = *repo_root,
                .explicit_name = optional_field<std::string>(arguments, "name", std::string{}).value_or(std::string{}),
                .work_item_slug = optional_field<std::string>(arguments, "workItemSlug", std::string{}).value_or(std::string{}),
                .ref = optional_field<std::string>(arguments, "ref", std::string{}).value_or(std::string{}),
            };

            // dispatch_mutex narrowing: same
            // reasoning as ApiRoutes.cpp/ToolsOrchestrator.cpp's own
            // worktree-creation call sites — create_worktree/
            // provision_worktree/remove_worktree run `git` subprocesses
            // against a not-yet-shared path, touching no db_/Server
            // state.
            UnlockForSlowIo unlocked(deps.dispatch_mutex_held_by_caller, deps.note_dispatch_unlocked_ms);
            auto created = Orchestrator::create_worktree(request);
            if (!created)
            {
                return std::unexpected(make_internal_error("git worktree_create: " + created.error().message));
            }

            // Same rollback-on-provisioning-failure sequence as
            // ApiRoutes.cpp's launch route ("no second
            // implementation") — a worktree missing its untracked
            // criticals (.mcp.json and friends) is a half-usable result,
            // not a success.
            if (auto provisioned = Orchestrator::provision_worktree(*repo_root, created->path); !provisioned)
            {
                (void)Orchestrator::remove_worktree(*repo_root, created->path);
                return std::unexpected(make_internal_error("git worktree_create: provisioning failed: " + provisioned.error().message));
            }

            return tool_result(
                "worktree created: " + kaarne::utf8_string(created->path) + " (branch " + created->branch + ")", worktree_info_json(*created));
        }

        std::expected<nlohmann::json, Error> handle_git_worktree_list_action(
            ToolDeps& deps, const nlohmann::json& arguments, const CallContext&)
        {
            // `repoRoot` is optional for a session
            // caller — any checkout of a repo lists all of its worktrees,
            // so the caller's own working_dir is the natural default.
            std::filesystem::path repo_root;
            if (arguments.is_object() && arguments.contains("repoRoot"))
            {
                auto explicit_root = require_repo_root(arguments, "worktree_list");
                if (!explicit_root)
                {
                    return std::unexpected(std::move(explicit_root).error());
                }
                repo_root = *explicit_root;
            }
            else
            {
                auto caller = resolve_git_caller(deps, "worktree_list");
                if (!caller)
                {
                    return std::unexpected(std::move(caller).error());
                }
                if (caller->is_operator || caller->working_dir.empty())
                {
                    return std::unexpected(Error{
                        .code = ErrorCode::InvalidParams,
                        .message = "git action=\"worktree_list\" requires a string `repoRoot` (the main checkout's path)",
                    });
                }
                repo_root = kaarne::path_from_utf8(caller->working_dir);
            }
            auto budget = resolve_result_byte_budget(arguments);
            if (!budget)
            {
                return std::unexpected(std::move(budget).error());
            }

            std::expected<std::vector<Orchestrator::WorktreeListEntry>, Error> entries = std::vector<Orchestrator::WorktreeListEntry>{};
            {
                UnlockForSlowIo unlocked(deps.dispatch_mutex_held_by_caller, deps.note_dispatch_unlocked_ms, deps.dispatch_holder_for_caller);
                entries = Orchestrator::list_worktrees(repo_root);
            }
            if (!entries)
            {
                return std::unexpected(make_internal_error("git worktree_list: " + entries.error().message));
            }

            nlohmann::json worktrees_json = nlohmann::json::array();
            for (const auto& entry : *entries)
            {
                worktrees_json.push_back(nlohmann::json{
                    {"path", kaarne::utf8_string(entry.path)},
                    {"branch", entry.branch},
                    {"headCommit", entry.head_commit},
                });
            }
            auto envelope = tool_result(
                std::to_string(entries->size()) + " worktree(s)", nlohmann::json{{"worktrees", worktrees_json}, {"total", entries->size()}});
            enforce_result_byte_budget(envelope, *budget, "raise `maxChars` (up to 96 KB) to see more worktrees");
            return envelope;
        }

        std::expected<nlohmann::json, Error> handle_git_worktree_remove_action(
            ToolDeps&, const nlohmann::json& arguments, const CallContext&)
        {
            auto repo_root = require_repo_root(arguments, "worktree_remove");
            if (!repo_root)
            {
                return std::unexpected(std::move(repo_root).error());
            }
            auto worktree_path_arg = require_field<std::string>(arguments, "worktreePath");
            if (!worktree_path_arg)
            {
                return std::unexpected(Error{
                    .code = ErrorCode::InvalidParams,
                    .message = "git action=\"worktree_remove\" requires a string `worktreePath`",
                });
            }
            const std::filesystem::path worktree_path = kaarne::path_from_utf8(*worktree_path_arg);
            const bool force = optional_field<bool>(arguments, "force", false).value_or(false);

            if (!force)
            {
                // Honor the same unchanged-worktree auto-clean
                // rule as the lifecycle task, refusing on real
                // uncommitted/unmerged work unless explicitly forced.
                // Unlike Server's own tracked worktrees (ApiRoutes.cpp),
                // this tool has no recorded creation commit for a
                // `worktreePath` it didn't necessarily create itself in
                // THIS call — `ref` (default HEAD) is the honest
                // stand-in for "the ref it was created from," resolved
                // fresh against `repoRoot`.
                const std::string ref = optional_field<std::string>(arguments, "ref", std::string{}).value_or(std::string{});
                auto base_commit = Orchestrator::resolve_commit(*repo_root, ref);
                if (!base_commit)
                {
                    return std::unexpected(make_internal_error(
                        "git worktree_remove: could not resolve the comparison ref: " + base_commit.error().message));
                }
                auto clean = Orchestrator::is_worktree_clean(worktree_path, *base_commit);
                if (!clean)
                {
                    return std::unexpected(make_internal_error("git worktree_remove: " + clean.error().message));
                }
                if (!*clean)
                {
                    return std::unexpected(Error{
                        .code = ErrorCode::InvalidParams,
                        .message = "git worktree_remove: \"" + kaarne::utf8_string(worktree_path) +
                                   "\" has uncommitted changes or commits not reachable from `ref` — pass `force: true` to remove it anyway",
                    });
                }
            }

            auto removed = Orchestrator::remove_worktree(*repo_root, worktree_path);
            if (!removed)
            {
                return std::unexpected(make_internal_error("git worktree_remove: " + removed.error().message));
            }
            return tool_result("worktree removed: " + kaarne::utf8_string(worktree_path), nlohmann::json{{"removed", true}});
        }
    } // namespace

    GitPrimaryCheckout resolve_git_primary_checkout(ToolDeps& deps, const std::string& caller_working_dir)
    {
        const PrimaryRootLookup lookup = primary_checkout_root(deps, caller_working_dir);
        GitPrimaryCheckout out;
        out.description = describe_primary_root(lookup);
        if (lookup.resolved)
        {
            out.path = lookup.resolved->path;
            out.source = std::string(lookup.resolved->env_var);
            out.linked_worktree = lookup.resolved->linked_worktree;
        }
        return out;
    }

    void register_git_tools(std::vector<Server::Tool>& tools)
    {
        // Role tiers mirror the `index` tool's own since both
        // mutate real state on this machine's disk outside any one
        // workspace's scope — worktree_list is a read (Viewer, the tool's
        // own floor), create is a routine write (Contributor, matching
        // index(action="file"/"directory")), remove is DESTRUCTIVE
        // (Maintainer, matching index(action="forget")) even with the
        // clean-check guard above, since `force` can bypass it.
        // The read verbs are Viewer; the
        // write verbs (add/commit/rebase/cherry_pick/merge) are
        // Contributor at the principal tier AND gated per agent role by
        // RoleCapabilities.hpp inside each handler (read_refusal/
        // write_refusal/handle_git_merge_action above).
        std::vector<Server::ToolAction> git_actions{
            Server::ToolAction{.name = "worktree_create", .min_role = Storage::Role::Contributor, .handler = handle_git_worktree_create_action},
            Server::ToolAction{.name = "worktree_list", .handler = handle_git_worktree_list_action},
            Server::ToolAction{.name = "worktree_remove", .min_role = Storage::Role::Maintainer, .handler = handle_git_worktree_remove_action},
            Server::ToolAction{.name = "log", .handler = handle_git_log_action},
            Server::ToolAction{.name = "status", .handler = handle_git_status_action},
            Server::ToolAction{.name = "diff", .handler = handle_git_diff_action},
            Server::ToolAction{.name = "show", .handler = handle_git_show_action},
            Server::ToolAction{.name = "rev_parse", .handler = handle_git_rev_parse_action},
            Server::ToolAction{.name = "branch_contains", .handler = handle_git_branch_contains_action},
            Server::ToolAction{.name = "rev_list_count", .handler = handle_git_rev_list_count_action},
            Server::ToolAction{.name = "add", .min_role = Storage::Role::Contributor, .handler = handle_git_add_action},
            Server::ToolAction{.name = "commit", .min_role = Storage::Role::Contributor, .handler = handle_git_commit_action},
            Server::ToolAction{.name = "rebase", .min_role = Storage::Role::Contributor, .handler = handle_git_rebase_action},
            Server::ToolAction{.name = "cherry_pick", .min_role = Storage::Role::Contributor, .handler = handle_git_cherry_pick_action},
            Server::ToolAction{.name = "merge", .min_role = Storage::Role::Contributor, .handler = handle_git_merge_action},
            // lane_status is a read (Viewer); the
            // four writes are Contributor at the principal tier AND gated per
            // role inside each handler (kRoleCapLaneOwner / kRoleCapPrimaryMergeFfGated).
            Server::ToolAction{.name = "lane_create", .min_role = Storage::Role::Contributor, .handler = handle_git_lane_create_action},
            Server::ToolAction{.name = "lane_merge", .min_role = Storage::Role::Contributor, .handler = handle_git_lane_merge_action},
            Server::ToolAction{.name = "lane_rebase", .min_role = Storage::Role::Contributor, .handler = handle_git_lane_rebase_action},
            Server::ToolAction{.name = "lane_status", .handler = handle_git_lane_status_action},
            Server::ToolAction{.name = "lane_close", .min_role = Storage::Role::Contributor, .handler = handle_git_lane_close_action},
        };

        const auto string_schema = nlohmann::json{{"type", "string"}};
        const auto bool_schema = nlohmann::json{{"type", "boolean"}};
        const auto int_schema = nlohmann::json{{"type", "integer"}};
        const auto string_list_schema = nlohmann::json{{"type", nlohmann::json::array({"array", "string"})}, {"items", string_schema}};

        tools.push_back(Server::Tool{
            .name = "git",
            .description =
                "Kaarne's `git` tool — use it INSTEAD of raw `git` in Bash (raw git only for what this cannot do, and never for a write). "
                "Runs in the calling session's OWN worktree by default; `path` (any directory in a checkout) picks another. Your role and "
                "own worktree come from your session, never from arguments. Output is bounded (`maxChars`, default 24 KB, max 96 KB; "
                "a `truncated` marker says what was cut). "
                "READS (any role; own worktree or the primary checkout only): "
                "log (`ref` rev or range a..b, default HEAD; `limit` 20 (max 200), `offset`, `paths`) — one line per commit; "
                "status (branch, ahead/behind, porcelain entries, `limit` 200); "
                "diff (`base`, `head` (base..head, or base...head with `mergeBase`), `staged`, `paths`; `mode` stat (default, per-file "
                "+/-) | name-status | patch (opt-in, clamped)); "
                "show (`ref` default HEAD; header + `mode` stat (default) | name-status | patch); "
                "rev_parse (`ref`/`refs` -> full sha; `abbrevRef` -> branch name); "
                "branch_contains (`commit`; `all` includes remotes; `limit` 50); "
                "rev_list_count (`base`, `head` default HEAD -> ahead/behind and whether base is an ancestor). "
                "WRITES (your own worktree only — the primary checkout is refused unless your role holds primary write authority): "
                "add (`paths`: explicit files only — -A/--all/./globs/directories/pathspec magic are refused); "
                "commit (`message`; refuses when nothing is staged; hooks always run, no amend); "
                "rebase (`onto` a tip, or abort/continue/skip); cherry_pick (`commits`[], `recordOrigin`, or abort/continue/skip) — a "
                "conflict returns isError with the conflicted files and the next call to make. "
                "merge: `git merge --ff-only` of exactly one `ref` into the PRIMARY checkout — only for a role holding "
                "kRoleCapPrimaryMergeFfGated (Verifier) with a green gate attestation taken by THIS session for the exact sha `ref` "
                "resolves to (the same REPORT-GATE-4 check the kaarne-guard-git hook makes), or a role with primary write authority "
                "(Chief); refused for every other role and every other target. WEB LANE: for a change entirely under "
                "web/, the Verifier's OWN scope=\"web\" attestation (a green `build action=webtest` on exactly that sha) also "
                "admits the merge, but only while the merge onto the primary's HEAD (KAARNE_PROJECT_ROOT) is still web-only -- "
                "re-checked at merge time; a path outside web/, a tip the sha does not descend from, a git error or timeout refuses "
                "and names why. The result carries `scope` (\"full\" | \"web\") and `changeId` (the session's change row flipped to landed; null when it has none). "
                "LANES (a lane is the bare ref refs/heads/kaarne/lane-<name>, never checked out, moved "
                "only by these verbs as a compare-and-swap `git update-ref` run from YOUR OWN worktree (never the primary checkout, which they "
                "only read); its reflog is the lane ledger; every `lane`/`name` must match ^kaarne/lane-[a-z0-9][a-z0-9-]{0,40}$ and every "
                "refusal carries one reason sentence): lane_create (`name`, `base`? = main's tip only; Overseer/Chief: kRoleCapLaneOwner) -- "
                "the lane at main's tip; lane_merge (`lane`, `ref`; Verifier: kRoleCapPrimaryMergeFfGated) -- fast-forwards the lane to the "
                "exact sha `ref` resolves to, admitted by THIS session's scope=\"lane\" attestation on that sha whose base is the current lane tip "
                "(or its own scope=\"full\" row, or its own scope=\"web\" row on that sha when lane-tip..sha is web-only -- classify_web_only "
                "against the LANE tip, re-checked at merge time; a mixed change is refused naming the first non-web path), refused when not "
                "a fast-forward, while the lane's own full test/all or webtest sweep RUNS on the lane tip (not queued, not scope=quick/touched; "
                "a job of the lane owner's subtree or an origin-matched Verifier: \"lane frozen during sweep\"), or when the lane moved; "
                "reply {before, head, attestationId, scope, webBaseSha}; lane_rebase (`lane`, `onto`? default "
                "main's tip, or a tip descending from it; Verifier) -- your worktree HEAD must be the lane tip; runs `git rebase` there (a "
                "conflict returns isError with the files and leaves the lane ref untouched -- abort with action=\"rebase\" abort=true) then moves "
                "the lane to your new HEAD; lane_rebase (`lane`, `to`; Verifier) -- adopts a resolved rebase that descends from main's tip "
                "and carries the lane's commit count; lane_status (`lane`? -- every lane when omitted; any role, read-only) -- tip, merge-base, "
                "ahead/behind main, commits with their lane and web attestations (each row has `scope`), the parsed ledger, full attestations on the tip, a running sweep job, "
                "due {tasks>=5, age>=24h}; lane_close (`lane`; Overseer/Chief) -- deletes a lane whose tip has landed on main; `force` "
                "(primary write authority only) deletes an unlanded lane and is DESTRUCTIVE -- it needs the owner's confirmation first. "
                "WORKTREES: worktree_create (`repoRoot`, `name`/`workItemSlug`, `ref`) — a fresh `kaarne/<name>` branch under Kaarne's "
                "central worktrees directory, fully provisioned; worktree_list (`repoRoot` optional for a session: defaults to your own "
                "checkout) — main checkout first; worktree_remove (`repoRoot`, `worktreePath`) — refuses uncommitted/unmerged work "
                "unless `force: true`. Roles: reads + worktree_list need Viewer, add/commit/rebase/cherry_pick/merge/worktree_create "
                "need Contributor, worktree_remove needs Maintainer.",
            .input_schema = nlohmann::json{
                {"type", "object"},
                {"properties", nlohmann::json{
                    {"action", nlohmann::json{{"type", "string"}, {"enum", nlohmann::json::array({"worktree_create", "worktree_list", "worktree_remove",
                        "log", "status", "diff", "show", "rev_parse", "branch_contains", "rev_list_count", "add", "commit", "rebase", "cherry_pick", "merge",
                        "lane_create", "lane_merge", "lane_rebase", "lane_status", "lane_close"})}}},
                    {"repoRoot", string_schema},
                    {"path", string_schema},
                    {"name", string_schema},
                    {"workItemSlug", string_schema},
                    {"ref", string_schema},
                    {"refs", string_list_schema},
                    {"worktreePath", string_schema},
                    {"force", bool_schema},
                    {"base", string_schema},
                    {"head", string_schema},
                    {"mergeBase", bool_schema},
                    {"staged", bool_schema},
                    {"mode", nlohmann::json{{"type", "string"}, {"enum", nlohmann::json::array({"stat", "name-status", "patch"})}}},
                    {"paths", string_list_schema},
                    {"limit", int_schema},
                    {"offset", int_schema},
                    {"commit", string_schema},
                    {"all", bool_schema},
                    {"abbrevRef", bool_schema},
                    {"message", string_schema},
                    {"onto", string_schema},
                    {"lane", string_schema},
                    {"to", string_schema},
                    {"commits", string_list_schema},
                    {"recordOrigin", bool_schema},
                    {"abort", bool_schema},
                    {"continue", bool_schema},
                    {"skip", bool_schema},
                    {"maxChars", int_schema},
                }},
                {"required", nlohmann::json::array({"action"})},
            },
            .handler = Server::make_action_dispatcher("git", git_actions),
            .min_role = Storage::Role::Viewer,
            .actions = std::move(git_actions),
        });
    }
} // namespace kaarne::Mcp::Tools
