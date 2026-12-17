// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Brand.hpp"
#include "kaarne/Mcp/Tools/ToolsIndex.hpp"

#include "kaarne/Discovery/GitDiscovery.hpp"
#include "kaarne/Indexing/DirectoryIndexJob.hpp"
#include "kaarne/Indexing/DirectoryWalk.hpp"
#include "kaarne/Indexing/EmbedBackfillJob.hpp"
#include "kaarne/Indexing/IndexConfig.hpp"
#include "kaarne/Json.hpp"
#include "kaarne/Mcp/BuildInfo.hpp"
#include "kaarne/Mcp/ToolDeps.hpp"
#include "kaarne/Mcp/Tools/RepoTarget.hpp"
#include "kaarne/Mcp/Tools/ToolHelpers.hpp"
#include "kaarne/Orchestrator/BuildJobRegistry.hpp"
#include "kaarne/Orchestrator/RootsConfig.hpp"
#include "kaarne/Parsing/Languages.hpp"
#include "kaarne/Platform/Time.hpp"
#include "kaarne/Storage/BlobStore.hpp"
#include "kaarne/Storage/Embeddings.hpp"
#include "kaarne/Storage/JobStore.hpp" // find_job_holding_repo
#include "kaarne/Storage/PathNormalize.hpp"
#include "kaarne/Storage/RepoStore.hpp"
#include "kaarne/Storage/Staleness.hpp"
#include "kaarne/Storage/SymbolStore.hpp"
#include "kaarne/Storage/WorkspaceStore.hpp"
#include "kaarne/Tasks/TaskRegistry.hpp"
#include "kaarne/Utf8Path.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <filesystem>
#include <iostream>
#include <map>
#include <optional>
#include <stop_token>
#include <vector>

namespace kaarne::Mcp::Tools
{
    namespace
    {
        // v1 simplification, not a locked design — task_status's wire-format status string. A free
        // function rather than a nested ternary chain now that there are
        // six states — the mapping itself is the whole point, not an
        // expression to be clever about.
        [[nodiscard]] const char* task_status_to_string(Tasks::TaskStatus status)
        {
            switch (status)
            {
            case Tasks::TaskStatus::Working:
                return "working";
            case Tasks::TaskStatus::Completed:
                return "completed";
            case Tasks::TaskStatus::CompletedWithWarnings:
                return "completed_with_warnings";
            case Tasks::TaskStatus::CompletedWithErrors:
                return "completed_with_errors";
            case Tasks::TaskStatus::Failed:
                return "failed";
            case Tasks::TaskStatus::Cancelled:
                return "cancelled";
            }
            return "failed"; // unreachable — every enumerator handled above
        }

        // Renders one Indexing::Warning back into the exact English text
        // index_directory has always returned — the structured
        // {code, path} shape exists so a future,
        // non-English-parsing consumer (a dashboard, for
        // one) has something better to render than this function's output,
        // not because today's response shape needed to change. `extension`
        // is only needed for the one message that mentions it.
        [[nodiscard]] std::string render_index_directory_warning(const Indexing::Warning& warning, std::string_view extension)
        {
            if (warning.code == "no_git_root")
            {
                return "no .git found under or above \"" + warning.path + "\" — Kaarne cannot consult this repository's real .gitignore "
                       "rules and falls back to a built-in exclusion list (dotfiles/dotfolders, build/_deps/node_modules/cmake-build-*). "
                       "If secrets live outside that list, they may be indexed.";
            }
            if (warning.code == "git_unavailable")
            {
                return "found .git under or above \"" + warning.path + "\" but could not run git (not installed, or `git ls-files` "
                       "failed) — falling back to a built-in exclusion list (dotfiles/dotfolders, build/_deps/node_modules/"
                       "cmake-build-*). If secrets live outside that list, they may be indexed.";
            }
            if (warning.code == "walk_incomplete")
            {
                return "the filesystem walk of \"" + warning.path + "\" did not finish cleanly (it may have become briefly unreadable — "
                       "antivirus, cloud sync, a permission blip, or it was removed mid-walk) — indexed whatever files were found before "
                       "that happened, but deletion detection was skipped entirely this run so an incomplete walk can never be mistaken for "
                       "\"everything else was deleted\"; re-run index(action=\"directory\") once the directory is stable to catch up on "
                       "deletions.";
            }
            if (warning.code == "depth_capped")
            {
                return std::to_string(warning.count) + " director" + (warning.count == 1 ? "y" : "ies") + " under \"" + warning.path +
                       "\" lie deeper than the walk depth cap and were not walked — files below them are not in this index. "
                       "Pass a larger `maxDepth` (up to the index_max_depth setting) to walk deeper.";
            }
            if (warning.code == "walk_budget_exceeded")
            {
                return "the filesystem walk of \"" + warning.path + "\" stopped after visiting " + std::to_string(warning.count) +
                       " directory entries — the index_walk_budget_entries budget. Files found so far are listed, but the walk is NOT "
                       "exhaustive, so deletion detection was skipped. Narrow `path`, or raise the index_walk_budget_entries setting "
                       "(`" + Brand::brand_command("--set-index-walk-budget N` or the Settings page) and repeat.");
            }
            if (warning.code == "broken_git_boundary")
            {
                return "nested git boundary \"" + warning.path + "\" (a submodule or nested worktree) could not be queried — likely "
                       "uninitialized or broken. Its files are not included in this index at all (not even via the fallback heuristic); "
                       "run `git submodule update --init` (or equivalent) and re-index if they should be.";
            }
            if (warning.code == "skipped_worktree")
            {
                return "nested git boundary \"" + warning.path + "\" is a linked worktree of this same repository, or sits under a "
                       "dot-prefixed directory — skipped, its files are not in this index.";
            }
            if (warning.code == "include_not_regular_file")
            {
                return "`include` entry \"" + warning.path + "\" is not a regular file — skipped";
            }
            if (warning.code == "include_extension_mismatch")
            {
                return "`include` entry \"" + warning.path + "\" does not match extension \"" + std::string(extension) + "\" — skipped";
            }
            if (warning.code == "include_refused_dotfile")
            {
                return "include_refused_dotfile: \"" + warning.path +
                       "\" has a dot-prefixed path component (in its own spelling, or in its real location once junctions/symlinks "
                       "are resolved) — dot-prefixed (hidden) paths are never indexed, whatever an `include` or index.json entry says "
                       "(the hard dotfile rule) — skipped";
            }
            if (warning.code == "include_refused_outside_root" || warning.code == "path_refused_outside_root")
            {
                return warning.code + ": \"" + warning.path +
                       "\" really lives outside the repo root (an absolute path elsewhere, or a junction/symlink pointing out of the "
                       "repo; resolved location checked) — never indexed — skipped";
            }
            if (warning.code == "include_refused_secret")
            {
                return "include_refused_secret: \"" + warning.path +
                       "\" matches the secrets denylist (keys, credentials, .env, token-bearing config) — never indexed, an `include` "
                       "cannot override it — skipped";
            }
            if (warning.code == "index_config_invalid")
            {
                return "index_config_invalid: \"" + warning.path + "\": " + warning.detail +
                       " — the invalid part is ignored and this run uses the arguments/built-in defaults instead";
            }
            if (warning.code == "nested_argument_invalid")
            {
                return "nested_argument_invalid: " + warning.detail + " — that part of `nested` is ignored; index.json/the built-in default applies";
            }
            if (warning.code == "nested_link_target_unknown")
            {
                return "nested_link_target_unknown: \"" + warning.path + "\" is a `link`, but " + warning.detail +
                       " — its files are left out of this repo; index the library as its own repo first (or name the right one)";
            }
            if (warning.code == "nested_entry_unmatched")
            {
                return "nested_entry_unmatched: `nested` entry \"" + warning.path + "\" (" + warning.detail +
                       ") names no top-level nested git repository under this path — ignored (see nestedRepos for the real paths)";
            }
            return warning.code + ": " + warning.path; // defensive fallback — unreachable given the fixed code set above
        }

        // The 8-action consolidation (the
        // designed-but-unbuilt `reextract` joins when it
        // exists; registering an action that can only error would be a
        // lie in the vocabulary). One registered `index` tool; these
        // handlers are its per-action legs, dispatched by
        // Server::make_action_dispatcher. The retired names —
        // index_directory, forget_file, task_status — died subtractively
        // (no alias period; every caller
        // retargeted in the same change).
        std::expected<nlohmann::json, Error> handle_index_file_action(ToolDeps& deps, const nlohmann::json& arguments, const CallContext& context)
        {
            auto path = invalid_params(require_field<std::string>(arguments, "path"), "index action=\"file\" requires a string `path` argument");
            if (!path)
            {
                return std::unexpected(std::move(path).error());
            }

            auto content =
                invalid_params(require_field<std::string>(arguments, "content"), "index action=\"file\" requires a string `content` argument");
            if (!content)
            {
                return std::unexpected(std::move(content).error());
            }

            auto language = optional_field<std::string>(arguments, "language", std::string{});
            if (!language)
            {
                return std::unexpected(std::move(language).error());
            }
            if (language->empty())
            {
                *language = Indexing::infer_language(*path);
            }

            auto repo = optional_field<std::string>(arguments, "repo", std::string{});
            if (!repo)
            {
                return std::unexpected(std::move(repo).error());
            }

            // The hard
            // dotfile rule and the secrets denylist apply to this entry point
            // too — refused BEFORE anything is written (no workspace, no
            // blob). An absolute `path` under the repo's recorded local_root
            // is judged relative to it (so a checkout that itself lives under
            // a dot directory still works); any other path is judged whole.
            {
                std::string rules_path = Storage::normalize_path(*path);
                if (kaarne::path_from_utf8(*path).is_absolute())
                {
                    if (auto repo_id = Storage::find_repo_id(deps.db, *repo); repo_id && *repo_id)
                    {
                        if (auto local_root = Storage::repo_local_root(deps.db, **repo_id); local_root && *local_root)
                        {
                            if (auto relative = Storage::repo_relative_path(**local_root, rules_path))
                            {
                                rules_path = *relative;
                            }
                        }
                    }
                }
                const auto refusal = Indexing::classify_content_for_index(rules_path, *content);
                if (refusal == Indexing::IndexRefusal::Dotfile)
                {
                    return std::unexpected(Error{
                        .code = ErrorCode::InvalidParams,
                        .message = "index action=\"file\": include_refused_dotfile — \"" + *path +
                                   "\" has a dot-prefixed path component; dot-prefixed (hidden) paths are never indexed (the hard dotfile rule)",
                    });
                }
                if (refusal == Indexing::IndexRefusal::Secret)
                {
                    return std::unexpected(Error{
                        .code = ErrorCode::InvalidParams,
                        .message = "index action=\"file\": denied_secret — \"" + *path +
                                   "\" matches the secrets denylist (keys, credentials, .env, token-bearing config); it is never indexed",
                    });
                }
            }

            // `repo` is mandatory on both transports
            // now — no more stdio cwd-default. resolve_repo_argument
            // auto-creates the named workspace for stdio (never the repo
            // row itself, that's index_file below); HTTP still requires
            // both to already exist via authorize_repo_target, unchanged.
            // Threads this handler's own ToolDeps unlock fields into the
            // shared helper (resolve_repo_argument's own header comment,
            // RepoTarget.hpp) so its internal find_or_create_workspace
            // wait releases dispatch_mutex_ too, same as every other real
            // .get() in this file.
            auto resolved_repo = resolve_repo_argument(
                deps.db, deps.write_queue, *repo, context, Storage::Role::Contributor, "index", deps.dispatch_mutex_held_by_caller,
                deps.note_dispatch_unlocked_ms);
            if (!resolved_repo)
            {
                return std::unexpected(std::move(resolved_repo).error());
            }
            // The repo's own id seed, never the argument -- an old or a new
            // name of a moved/renamed repo indexes into that one row with its frozen symbol ids.
            const std::string& repo_root = resolved_repo->root_path;
            // A repo a phased job holds is not indexed until the job ends -- the
            // same refusal as action="directory": one index_file here would clear a held file's old symbol ids before a
            // rename job pairs them.
            if (auto holder = Storage::find_job_holding_repo(deps.db, repo_root); holder && *holder)
            {
                return std::unexpected(Error{.code = ErrorCode::InvalidParams, .message = "job " + **holder + " in progress: repo " + repo_root + " is held until it ends"});
            }

            // index_file is an RW-hybrid -- runs whole,
            // inside one submit() job, under whatever lock this handler's
            // caller already holds (real dispatch: dispatch_mutex_ for the
            // handler's whole duration).
            //
            // result needed (fileId/symbolCount/... feed the response
            // below) — release dispatch_mutex_ around JUST the wait, same
            // safe-minimum fix as every other real .get() wait.
            std::expected<Storage::IndexResult, Error> result;
            {
                UnlockForSlowIo unlocked(deps.dispatch_mutex_held_by_caller, deps.note_dispatch_unlocked_ms);
                result = deps.write_queue
                             .submit([&](Storage::Database& db) { return Storage::index_file(db, repo_root, repo_root, *path, *language, *content); })
                             .get();
            }
            if (!result)
            {
                return std::unexpected(make_internal_error(result.error().message));
            }

            // Stdio only: binds the repo row index_file just created to the
            // named workspace. Only for a NEW repo
            // (or a legacy row never bound) -- resolve_repo_argument leaves
            // bind_workspace unset for a repo that already answers to the
            // name, so a stale name never moves a repo back. HTTP never binds
            // (authorize_repo_target above already required the binding).
            if (context.transport != CallContext::Transport::Http && resolved_repo->bind_workspace)
            {
                const std::string& bind_slug = *resolved_repo->bind_workspace;
                {
                    // assign_repo
                    // is an RW-hybrid — wrap the one call in a
                    // single submit() job.
                    //
                    // result needed (a failed bind fails this
                    // index call) — release dispatch_mutex_ around JUST
                    // the wait.
                    std::expected<void, Error> bound;
                    {
                        UnlockForSlowIo unlocked(deps.dispatch_mutex_held_by_caller, deps.note_dispatch_unlocked_ms);
                        bound = deps.write_queue.submit([&](Storage::Database& db) { return Storage::assign_repo(db, bind_slug, repo_root); })
                                    .get();
                    }
                    if (!bound)
                    {
                        return std::unexpected(make_internal_error(bound.error().message));
                    }
                }
            }

            // Scoped to just this file's symbols (not a whole-repo catch-up
            // scan) — see embed_symbols' file_id parameter. A provider
            // failure here doesn't fail the index call itself: the symbols
            // are already durably indexed, and losing this file's
            // embeddings for now is recoverable (a later index call, or a
            // direct embed_symbols call, will pick them up), whereas
            // failing an otherwise-successful index over an embedding
            // hiccup would not be.
            if (deps.provider != nullptr)
            {
                // High priority: an interactive single-file call must not
                // wait behind a background index_directory job's queued
                // batches on the shared pool (see Storage::embed_symbols).
                if (auto embedded = Storage::embed_symbols(
                        deps.db, *deps.provider, "code", 32, result->file_id, deps.pool, /*high_priority=*/true,
                        /*unlock_during_network_io=*/nullptr, /*note_unlocked_ms=*/{}, &deps.write_queue);
                    !embedded)
                {
                    std::cerr << "Kaarne: embedding " << *path << " failed (" << embedded.error().message << "); symbols are indexed but not embedded"
                               << std::endl;
                }
            }

            nlohmann::json structured{
                {"fileId", result->file_id},
                {"blobId", result->blob_id},
                {"language", result->language},
                {"analysisMode", result->analysis_mode},
                {"classificationWhy", result->classification_why},
                {"hasError", result->parse_had_error},
                {"symbolCount", result->symbol_count},
                {"wasCached", result->was_cached},
            };
            std::string text = "indexed " + *path + ": " + std::to_string(result->symbol_count) + " symbol(s), analysisMode=" + result->analysis_mode;
            if (!resolved_repo->note.empty())
            {
                // The name the repo answers to now, and the one line saying so.
                structured["repo"] = resolved_repo->live_name;
                structured["repoNote"] = resolved_repo->note;
                text += "\n" + resolved_repo->note;
            }
            if (!result->gave_way.empty())
            {
                // Give way: a row kept as missing at this path was forgotten with its
                // history, because this call indexed other content there -- said in the reply, never silently.
                structured["gaveWay"] = result->gave_way;
                text += "\n" + result->gave_way;
            }
            return tool_result(std::move(text), std::move(structured));
        }

        std::expected<nlohmann::json, Error> handle_index_forget_action(ToolDeps& deps, const nlohmann::json& arguments, const CallContext& context)
        {
            auto path = invalid_params(require_field<std::string>(arguments, "path"), "index action=\"forget\" requires a string `path` argument");
            if (!path)
            {
                return std::unexpected(std::move(path).error());
            }

            auto repo = optional_field<std::string>(arguments, "repo", std::string{});
            if (!repo)
            {
                return std::unexpected(std::move(repo).error());
            }
            // `repo` is mandatory on both transports
            // now — same resolve_repo_argument as action="file". A
            // never-before-seen workspace/repo just means "nothing to
            // forget" below, same as today's idempotent behavior for a
            // path that isn't indexed.
            // Threads this handler's own ToolDeps unlock fields into the
            // shared helper — see the action="file" call site's own
            // comment just above in this file.
            auto resolved_repo = resolve_repo_argument(
                deps.db, deps.write_queue, *repo, context, Storage::Role::Maintainer, "index", deps.dispatch_mutex_held_by_caller,
                deps.note_dispatch_unlocked_ms);
            if (!resolved_repo)
            {
                return std::unexpected(std::move(resolved_repo).error());
            }
            const std::string& repo_root = resolved_repo->root_path; // The repo's own seed

            auto tracked = Storage::list_indexed_paths(deps.db, repo_root);
            if (!tracked)
            {
                return std::unexpected(make_internal_error(tracked.error().message));
            }

            // Exact string match against the same `path` column index/
            // index_directory wrote — no normalization here would just be
            // a second, subtly different opinion about what "the same
            // path" means.
            auto match = std::find_if(tracked->begin(), tracked->end(), [&](const Storage::TrackedFile& file) { return file.path == *path; });
            if (match == tracked->end())
            {
                return tool_result(
                    "\"" + *path + "\" is not currently indexed under repo \"" + repo_root + "\" — nothing to forget",
                    nlohmann::json{{"removed", false}});
            }

            const std::int64_t file_id = match->file_id;
            // result needed for the response — release dispatch_mutex_
            // around JUST the wait.
            std::expected<void, Error> forgotten;
            {
                UnlockForSlowIo unlocked(deps.dispatch_mutex_held_by_caller, deps.note_dispatch_unlocked_ms);
                forgotten = deps.write_queue.submit([&](Storage::Database& db) { return Storage::forget_deleted_file(db, file_id); }).get();
            }
            if (!forgotten)
            {
                return std::unexpected(make_internal_error(forgotten.error().message));
            }

            return tool_result(
                "forgot \"" + *path + "\": current symbols removed (history retained)", nlohmann::json{{"removed", true}, {"fileId", file_id}});
        }

        // The local_root policy for a repo that already has one: the
        // walk must be that root, below it, or another git worktree of the
        // same repo. Returns the root the run relativizes against. Shared
        // by the real call and dryRun so the preview refuses exactly what
        // the real call would.
        [[nodiscard]] std::expected<std::string, Error> resolve_walk_against_recorded_root(
            const std::filesystem::path& absolute_root, const std::string& normalized_walk, const std::string& recorded_root,
            const std::string& repo_root)
        {
            const bool inside = recorded_root == normalized_walk || Storage::repo_relative_path(recorded_root, normalized_walk).has_value();
            if (inside)
            {
                return recorded_root;
            }
            // Before refusing
            // outright, check whether `path` is the same place in a
            // DIFFERENT checkout of the SAME repository -- a `git
            // worktree`-linked one, most commonly. The DB's recorded
            // local_root is deliberately NEVER rewritten here -- it stays
            // whatever checkout first set it -- so one repo_id, one
            // file/symbol table, is fed from however many checkouts touch
            // it, never a phantom second repo.
            //
            // The same repository alone is not enough (a walk of
            // C:/Projects/Vault with a repo recorded at a subfolder of
            // C:/Projects/Vault would be accepted and would remove the rows
            // outside that subfolder). T_p = the walk's git
            // top level, R = the recorded root relative to ITS git top
            // level: the walk must lie at or under T_p/R, and the run
            // relativizes against T_p/R -- never the walk itself, which for
            // a subtree walk inside a worktree would give stored paths a
            // second, shorter convention. T_p/R is spelled from the walk
            // (its trailing components below R stripped), so the job's own
            // containment check sees the walk's spelling on both sides.
            auto walk_position = Storage::checkout_position_of_path(kaarne::utf8_string(absolute_root));
            auto recorded_position = Discovery::git_checkout_position(kaarne::path_from_utf8(recorded_root));
            std::optional<std::string> below_root;
            if (walk_position && recorded_position && walk_position->common_dir == recorded_position->common_dir)
            {
                below_root = Storage::checkout_position_remainder(walk_position->prefix, recorded_position->prefix);
            }
            if (!below_root)
            {
                // A recorded root that is gone from disk is most likely a moved
                // folder -- say which job re-roots it instead of leaving a re-index (a second repo) as the answer.
                std::error_code recorded_ec;
                const bool recorded_gone = !std::filesystem::exists(kaarne::path_from_utf8(recorded_root), recorded_ec) && !recorded_ec;
                return std::unexpected(Error{
                    .code = ErrorCode::InvalidParams,
                    .message = "index: repo \"" + repo_root + "\" is rooted at \"" + recorded_root +
                               "\" on this machine — `path` must be that root, a directory under it, or the same folder "
                               "(or one under it) in another git worktree of the same repo (got \"" + normalized_walk + "\")" +
                               (recorded_gone ? std::string(". The recorded root no longer exists: if the folder moved, run the move_root job "
                                                            "(`kaarne move-root <old folder> <new folder>`, a dry run first) -- it re-roots "
                                                            "every repo under the old folder and keeps every indexed file")
                                              : std::string{}),
                });
            }
            std::filesystem::path relativize_root = kaarne::path_from_utf8(normalized_walk);
            if (!relativize_root.has_filename() && relativize_root.has_relative_path())
            {
                relativize_root = relativize_root.parent_path(); // a trailing separator is not a component
            }
            for (std::size_t start = 0; !below_root->empty() && start != std::string::npos;)
            {
                relativize_root = relativize_root.parent_path();
                const std::size_t slash = below_root->find('/', start);
                start = slash == std::string::npos ? std::string::npos : slash + 1;
            }
            return Storage::normalize_path(kaarne::utf8_string(relativize_root));
        }

        [[nodiscard]] std::string large_directory_refusal(const std::string& path, std::size_t files_found)
        {
            return "index: \"" + path + "\" holds " + std::to_string(files_found) + " files, above the " +
                   std::to_string(Indexing::large_directory_file_cap()) +
                   "-file confirmation threshold — nothing was queued. Confirm with the user that indexing this many files is intended, "
                   "then repeat the call with confirmLarge=true (or narrow it: a smaller `path`, an `extension`, a lower `maxDepth`). "
                   "Use dryRun=true to preview the count and extension mix without queuing anything.";
        }

        // What a directory index of `path` would do, computed read-only.
        struct DirectoryPreview
        {
            std::pair<std::string, std::string> parsed_repo; // workspace slug, repo key (the live ones for a repo that exists)
            std::string seed;                                // The repo's id seed (the argument for a new repo)
            std::string note;                                // "... is now called ..." or empty
            bool workspace_exists = false;
            bool repo_exists = false;
            std::optional<int> max_depth;
            std::filesystem::path absolute_root;
            std::filesystem::path local_root; // the root index.json lives under
            bool first_onboarding = false;    // no recorded local_root yet
            Indexing::DirectoryIndexPlan plan;
        };

        // `exclude`/`excludeExtensions` — the explicit-argument tier of
        // the index.json precedence. nullopt = not carried by the call.
        [[nodiscard]] std::expected<Indexing::IndexConfigArgs, Error> parse_index_config_args(const nlohmann::json& arguments)
        {
            Indexing::IndexConfigArgs args;
            const auto read_list = [&](const char* key, bool extensions) -> std::expected<std::optional<std::vector<std::string>>, Error> {
                if (!arguments.contains(key) || arguments.at(key).is_null())
                {
                    return std::optional<std::vector<std::string>>{};
                }
                const auto& raw = arguments.at(key);
                std::vector<std::string> values;
                if (raw.is_array())
                {
                    for (const auto& item : raw)
                    {
                        if (!item.is_string() || item.get<std::string>().empty() || (extensions && !item.get<std::string>().starts_with('.')))
                        {
                            values.clear();
                            return std::unexpected(Error{
                                .code = ErrorCode::InvalidParams,
                                .message = std::string("index action=\"directory\": `") + key + "` must be an array of " +
                                           (extensions ? "dot-prefixed extensions (e.g. [\".uid\", \".import\"])" : "non-empty glob strings"),
                            });
                        }
                        values.push_back(item.get<std::string>());
                    }
                    return std::optional<std::vector<std::string>>(std::move(values));
                }
                return std::unexpected(Error{
                    .code = ErrorCode::InvalidParams,
                    .message = std::string("index action=\"directory\": `") + key + "` must be an array of strings",
                });
            };
            auto exclude = read_list("exclude", false);
            if (!exclude)
            {
                return std::unexpected(std::move(exclude).error());
            }
            auto exclude_extensions = read_list("excludeExtensions", true);
            if (!exclude_extensions)
            {
                return std::unexpected(std::move(exclude_extensions).error());
            }
            args.exclude = std::move(*exclude);
            args.exclude_extensions = std::move(*exclude_extensions);
            // `nested` — a string (one mode for every nested boundary) or
            // an object {"<path>": "<mode>" | {"mode":"link","repo":"ws/key"}}.
            // Anything malformed is a planner warning, never a refused call.
            if (arguments.contains("nested") && !arguments.at("nested").is_null())
            {
                const auto& nested = arguments.at("nested");
                if (nested.is_string())
                {
                    args.nested_mode = nested.get<std::string>();
                }
                else
                {
                    args.nested_json = nested.dump();
                }
            }
            // `depth` -- the index depth of the whole walked
            // root. An invalid value is REFUSED (unlike `nested`): silently
            // falling back to full would store the bodies the caller meant to
            // leave out.
            if (arguments.contains("depth") && !arguments.at("depth").is_null())
            {
                const auto& depth = arguments.at("depth");
                if (!depth.is_string() || !Indexing::is_valid_index_depth(depth.get<std::string>()))
                {
                    return std::unexpected(Error{
                        .code = ErrorCode::InvalidParams,
                        .message = "index action=\"directory\": `depth` must be \"full\" (default) or \"declarations\" (the whole root indexed "
                                   "declarations-only: signatures and locations, no bodies/content), got " + depth.dump(),
                    });
                }
                args.depth = depth.get<std::string>();
            }
            return args;
        }

        // The dry-run/real-call `config` object — which file applied,
        // the preset, and every value with its source.
        [[nodiscard]] nlohmann::json render_index_config_json(const Indexing::EffectiveIndexConfig& config, bool would_write)
        {
            nlohmann::json nested = nlohmann::json::parse(config.file.nested_json, nullptr, false);
            if (nested.is_discarded())
            {
                nested = nlohmann::json::object();
            }
            return nlohmann::json{
                {"file", Storage::normalize_path(kaarne::utf8_string(config.file.path))},
                {"fileStatus", config.file.status},
                {"fileError", config.file.error.empty() ? nlohmann::json(nullptr) : nlohmann::json(config.file.error)},
                {"preset", config.preset ? nlohmann::json(*config.preset) : nlohmann::json(nullptr)},
                {"exclude", nlohmann::json{{"value", config.exclude}, {"source", config.exclude_source}}},
                {"excludeExtensions", nlohmann::json{{"value", config.exclude_extensions}, {"source", config.exclude_extensions_source}}},
                {"maxDepth",
                 nlohmann::json{
                     {"value", config.max_depth ? nlohmann::json(*config.max_depth) : nlohmann::json(nullptr)},
                     {"source", config.max_depth_source}}},
                {"depth", nlohmann::json{{"value", config.depth}, {"source", config.depth_source}}},
                {"nested", nested},
                {"nestedDefault", config.file.nested_default ? nlohmann::json(*config.file.nested_default) : nlohmann::json(nullptr)},
                {"wouldWriteIndexJson", would_write},
            };
        }

        // Denied secrets — count + up to 10 relative paths.
        [[nodiscard]] nlohmann::json render_denied_secrets_json(const std::vector<std::string>& denied)
        {
            nlohmann::json sample = nlohmann::json::array();
            for (std::size_t i = 0; i < denied.size() && i < 10; ++i)
            {
                sample.push_back(denied[i]);
            }
            return nlohmann::json{{"count", denied.size()}, {"paths", sample}};
        }

        // One plain sentence per nested mode — the onboarding agent reads
        // these to the user before asking which mode each nested repository
        // should get.
        [[nodiscard]] nlohmann::json nested_mode_help_json()
        {
            return nlohmann::json{
                {"exclude", "Left out of this index entirely; register it as its own repo if you need it."},
                {"partial", "Names and signatures only, no bodies or file text: for vendor code it saves most of the space, and your own "
                            "code can still find and call into it."},
                {"full", "Every file is indexed, like your own code."},
                {"link", "Already indexed once as <workspace>/<key>; nothing is stored twice (its files stay out of this repo's index)."},
            };
        }

        // What the user can leave out and where the choice is written —
        // read to the user next to modeHelp before the first real call.
        [[nodiscard]] nlohmann::json exclude_help_json(const Indexing::EffectiveIndexConfig& config)
        {
            const std::string file = Storage::normalize_path(kaarne::utf8_string(config.file.path));
            return nlohmann::json{
                {"options",
                 nlohmann::json::array({
                     "exclude: path globs to leave out of the walk, e.g. [\"assets/**\", \"*.bak\"]",
                     "excludeExtensions: file extensions to skip, e.g. [\".uid\", \".import\"]",
                     "nested: the per-nested-repository modes above (a single mode for all, or one mode per path)",
                     "depth: \"full\" (default) or \"declarations\" -- index the WHOLE root declarations-only (signatures and locations, no bodies, "
                     "no text/markdown), for a shared library you only link against",
                 })},
                {"godotPreset", "When a project.godot is found the Godot preset skips .uid and .import files unless you pass excludeExtensions yourself."},
                {"dotfiles", "Dot-prefixed (hidden) paths are never indexed, whatever you pass."},
                {"preset", config.preset ? nlohmann::json(*config.preset) : nlohmann::json(nullptr)},
                {"writtenTo", file},
                {"note", "The first real index call writes your choices (nested, exclude, excludeExtensions, depth) to " + file +
                         " when it does not exist yet; later calls read it back."},
            };
        }

        // Honest about what switching an indexed boundary to `partial` does.
        inline constexpr const char* kPartialReclaimNote =
            "switching an already full-indexed boundary to partial rewrites symbols but does not shrink the database; blob content is "
            "reclaimed only by the explicit reclaim step (index(action=\"reclaim\", repo), a dry run unless confirmed), never automatically";

        // The top-level depth and, for declarations, what it keeps.
        [[nodiscard]] nlohmann::json render_depth_json(const Indexing::DirectoryIndexPlan& plan)
        {
            nlohmann::json out{{"value", plan.config.depth}, {"source", plan.config.depth_source}};
            if (plan.config.depth == "declarations")
            {
                out["filesDeclarations"] = plan.root_files_declarations;
                out["filesSkippedNonCode"] = plan.root_files_skipped_non_code;
                out["note"] = kPartialReclaimNote;
            }
            return out;
        }

        [[nodiscard]] std::string render_depth_text(const Indexing::DirectoryIndexPlan& plan)
        {
            if (plan.config.depth != "declarations")
            {
                return {};
            }
            return "\ndepth declarations [" + plan.config.depth_source + "]: the WHOLE root is indexed declarations-only — " +
                std::to_string(plan.root_files_declarations) + " code file(s) keep signatures and locations (no bodies/calls/content), " +
                std::to_string(plan.root_files_skipped_non_code) + " non-code file(s) (text, markdown, ...) skipped; " + kPartialReclaimNote;
        }

        [[nodiscard]] nlohmann::json render_nested_repos_json(const Indexing::DirectoryIndexPlan& plan)
        {
            nlohmann::json rows = nlohmann::json::array();
            for (const auto& row : plan.nested_repos)
            {
                nlohmann::json item{
                    {"path", row.path},
                    {"kind", row.kind},
                    {"fileCount", row.file_count},
                    {"url", row.url ? nlohmann::json(*row.url) : nlohmann::json(nullptr)},
                    {"mode", row.mode},
                    {"modeSource", row.mode_source},
                    {"filesIncluded", row.files_included},
                };
                if (row.mode == "link")
                {
                    item["linkRepo"] = row.link_repo.empty() ? nlohmann::json(nullptr) : nlohmann::json(row.link_repo);
                    item["linkResolved"] = row.link_resolved;
                }
                if (row.mode == "partial")
                {
                    item["filesDeclarations"] = row.files_declarations;
                    item["filesSkippedNonCode"] = row.files_skipped_non_code;
                    item["note"] = kPartialReclaimNote;
                }
                if (row.broken)
                {
                    item["broken"] = true;
                }
                rows.push_back(std::move(item));
            }
            return rows;
        }

        // One summary_text line per top-level nested boundary.
        [[nodiscard]] std::string render_nested_repos_text(const Indexing::DirectoryIndexPlan& plan)
        {
            std::string text;
            for (const auto& row : plan.nested_repos)
            {
                std::string outcome;
                if (row.mode == "full")
                {
                    outcome = "full — its files are indexed as part of this repo";
                }
                else if (row.mode == "exclude")
                {
                    outcome = "exclude — left out";
                }
                else if (row.mode == "partial")
                {
                    outcome = "partial — " + std::to_string(row.files_declarations) +
                        " code file(s) indexed declarations-only (signatures and locations, no bodies/calls/content), " +
                        std::to_string(row.files_skipped_non_code) + " non-code file(s) skipped; " + kPartialReclaimNote;
                }
                else if (row.link_resolved)
                {
                    outcome = "link — indexed once as " + row.link_repo;
                }
                else
                {
                    outcome = "link to " + (row.link_repo.empty() ? std::string("(no repo named)") : row.link_repo) +
                        " — NOT an indexed repo here, left out";
                }
                text += "\nnested " + row.path + " (" + row.kind + ", " + std::to_string(row.file_count) + " file(s)" +
                    (row.url ? ", " + *row.url : std::string{}) + (row.broken ? ", BROKEN" : "") + "): " + outcome + " [" + row.mode_source + "]";
            }
            return text;
        }

        // The other registered repos whose root lies under the walk
        // root. `excluded` rows' files are left out of this repo (they belong to
        // that repo); `rowsToRemove` is what this repo already stores of them.
        [[nodiscard]] nlohmann::json render_registered_child_roots_json(const Indexing::DirectoryIndexPlan& plan)
        {
            nlohmann::json rows = nlohmann::json::array();
            for (const auto& row : plan.registered_child_roots)
            {
                rows.push_back(nlohmann::json{
                    {"path", row.path},
                    {"repo", row.repo},
                    {"files", row.files},
                    {"mode", row.mode},
                    {"modeSource", row.mode_source},
                    {"rowsToRemove", row.rows_to_remove},
                });
            }
            return rows;
        }

        [[nodiscard]] std::string render_registered_child_roots_text(const Indexing::DirectoryIndexPlan& plan)
        {
            std::string text;
            for (const auto& row : plan.registered_child_roots)
            {
                text += "\nregistered child root " + row.path + " (" + row.repo + ", " + std::to_string(row.files) + " file(s)): ";
                if (row.mode == "full")
                {
                    text += "full — its files are ALSO indexed in this repo [" + row.mode_source + "]";
                }
                else
                {
                    text += "left out — it is its own repo, " + row.repo + " (set {\"nested\":{\"" + row.path +
                        "\":\"full\"}} in .kaarne/index.json to index it here too)";
                    if (row.rows_to_remove > 0)
                    {
                        text += "; " + std::to_string(row.rows_to_remove) + " duplicate row(s) already stored here would be removed";
                    }
                }
            }
            return text;
        }

        // A nested boundary left at the built-in default
        // `full` (not named by an argument or index.json) that the DB already
        // holds as declarations-only (previously `partial`) would, on the next
        // real run, newly index its text files and bodies. The dry run says so.
        //
        // READ-ONLY and BOUNDED: at most kMaxDefaultFullBoundariesChecked
        // boundaries are examined, each with ONE statement that range-scans
        // the UNIQUE(repo_id, path) index on [prefix, prefix-with-'0') and
        // stops after kDefaultFullCountCap matching rows (shown as "N+" when it
        // hits the cap). Nothing is written; no rows -> no warning (a repo that
        // is not registered/indexed has none).
        inline constexpr std::size_t kMaxDefaultFullBoundariesChecked = 20;
        inline constexpr std::int64_t kDefaultFullCountCap = 10000;

        struct DefaultFullWasPartial
        {
            std::string path;
            std::int64_t files = 0;
            bool capped = false;
        };

        [[nodiscard]] std::expected<std::vector<DefaultFullWasPartial>, Error> find_default_full_was_partial(
            Storage::Database& db, const std::string& repo, const Indexing::DirectoryIndexPlan& plan)
        {
            std::vector<DefaultFullWasPartial> found;
            // A root-wide declarations depth swallows the boundary too: nothing is newly indexed.
            if (plan.config.depth == "declarations")
            {
                return found;
            }
            auto repo_id = Storage::find_repo_id(db, repo);
            if (!repo_id)
            {
                return std::unexpected(make_internal_error(repo_id.error().message));
            }
            if (!*repo_id)
            {
                return found;
            }
            std::size_t checked = 0;
            for (const auto& row : plan.nested_repos)
            {
                if (row.mode != "full" || row.mode_source != "default" || !row.files_included)
                {
                    continue;
                }
                if (++checked > kMaxDefaultFullBoundariesChecked)
                {
                    break;
                }
                std::string lower = row.path;
                if (lower.empty() || lower.back() != '/')
                {
                    lower += '/';
                }
                std::string upper = lower;
                upper.back() = '0'; // '/' + 1: the end of the prefix range
                // The capped COUNT moved
                // into Storage (Staleness); every failure is wrapped as before.
                auto counted = Storage::count_declarations_only_files_in_range(db, **repo_id, lower, upper, kDefaultFullCountCap);
                if (!counted)
                {
                    return std::unexpected(make_internal_error(counted.error().message));
                }
                const std::int64_t count = *counted;
                if (count > 0)
                {
                    found.push_back(DefaultFullWasPartial{.path = row.path, .files = count, .capped = count >= kDefaultFullCountCap});
                }
            }
            return found;
        }

        [[nodiscard]] std::string render_default_full_was_partial(const DefaultFullWasPartial& item)
        {
            return "nested_default_full_was_partial: nested boundary \"" + item.path + "\" is at the built-in default `full` (not named in `nested` or "
                   ".kaarne/index.json), but " + std::to_string(item.files) + (item.capped ? "+" : "") +
                   " of its file(s) are stored declarations-only (previously partial) — the next real run would newly index that boundary's text "
                   "files and file bodies (more database space). If that is not intended, pass nested={\"" + item.path +
                   "\":\"partial\"} or set it in .kaarne/index.json.";
        }

        // The read-only half shared by dryRun and the real call:
        // validates `repo`, looks up (never creates) the
        // workspace/repo and its recorded local_root, applies the local_root
        // policy, picks the effective depth cap and builds the plan. It
        // writes nothing -- no task, no job, no workspace or repo row, no
        // local_root -- which is why it parses the `repo` argument itself
        // instead of calling resolve_repo_argument (that creates the
        // workspace on stdio). The real call runs it BEFORE any write so a
        // refusal (large directory) leaves the repo exactly as it was: still
        // "first onboarding" for the retry, no rows created.
        std::expected<DirectoryPreview, Error> preview_directory_index(
            ToolDeps& deps, const std::string& path, const std::filesystem::path& root, const std::optional<std::string>& extension_filter,
            const std::string& repo, const std::vector<std::string>& explicit_includes, std::optional<int> requested_max_depth,
            Indexing::IndexConfigArgs config_args)
        {
            if (repo.empty())
            {
                return std::unexpected(Error{
                    .code = ErrorCode::InvalidParams,
                    .message = "index: `repo` is required — pass the canonical \"workspace_slug/repo_key\" this repo belongs to",
                });
            }
            auto parsed = Storage::parse_canonical_repo(repo);
            if (!parsed)
            {
                return std::unexpected(Error{
                    .code = ErrorCode::InvalidParams,
                    .message = "index: `repo` must be \"workspace_slug/repo_key\" (e.g. \"main/my-repo\"), got \"" + repo + "\"",
                });
            }

            // The name through the repo-name resolver, read-only. A repo that answers to it
            // is planned under its own seed (deletions, nested state and the recorded local_root are all keyed
            // by it); a new repo whose slug half was renamed is refused here already, so a dry run never
            // promises to register a workspace the real call would refuse.
            auto resolved = Storage::resolve_repo_name(deps.db, repo);
            if (!resolved)
            {
                return std::unexpected(make_internal_error(resolved.error().message));
            }
            std::string seed = repo;
            std::string note;
            std::optional<std::int64_t> workspace_id;
            std::optional<std::int64_t> repo_id;
            std::pair<std::string, std::string> shown = *parsed;
            const bool unassigned_legacy = *resolved && !(*resolved)->workspace_id && (*resolved)->matched_by == Storage::RepoNameMatch::Legacy;
            if (*resolved)
            {
                seed = (*resolved)->root_path;
                note = (*resolved)->note;
                repo_id = (*resolved)->repo_id;
                workspace_id = (*resolved)->workspace_id;
                if (auto live = Storage::parse_canonical_repo((*resolved)->live_name); live && (*resolved)->workspace_id)
                {
                    shown = *live;
                }
            }
            if (!*resolved || unassigned_legacy)
            {
                auto slug = Storage::resolve_workspace_slug(deps.db, parsed->first);
                if (!slug)
                {
                    return std::unexpected(make_internal_error(slug.error().message));
                }
                if (*slug && (*slug)->renamed)
                {
                    return std::unexpected(Error{
                        .code = ErrorCode::InvalidParams,
                        .message = "index: workspace " + (*slug)->note + " — pass \"" + (*slug)->slug + "/" + parsed->second + "\"; nothing was created",
                    });
                }
                workspace_id = *slug ? std::optional<std::int64_t>((*slug)->workspace_id) : std::nullopt;
            }

            std::error_code absolute_ec;
            const std::filesystem::path absolute_root = std::filesystem::absolute(root, absolute_ec);
            if (absolute_ec)
            {
                return std::unexpected(Error{.code = ErrorCode::InvalidParams, .message = "index: could not resolve `path` to an absolute directory: " + path});
            }
            const std::string normalized_walk = Storage::normalize_path(kaarne::utf8_string(absolute_root));

            std::optional<std::string> recorded_root;
            if (repo_id)
            {
                auto recorded = Storage::repo_local_root(deps.db, *repo_id);
                if (!recorded)
                {
                    return std::unexpected(make_internal_error(recorded.error().message));
                }
                recorded_root = *recorded;
            }
            std::string local_root_str = normalized_walk;
            if (recorded_root.has_value())
            {
                auto walk_root = resolve_walk_against_recorded_root(absolute_root, normalized_walk, *recorded_root, seed);
                if (!walk_root)
                {
                    return std::unexpected(std::move(walk_root).error());
                }
                local_root_str = std::move(*walk_root);
            }

            // First onboarding with no explicit cap: plan_directory_index picks
            // the default once it knows whether git answered (unbounded) or
            // the heuristic walk is in use (shallow default).
            const auto walk_budget = Orchestrator::resolve_index_walk_budget_entries();
            config_args.max_depth_ceiling = static_cast<int>(Orchestrator::resolve_index_max_depth().value);
            auto plan = Indexing::plan_directory_index(
                deps.db, absolute_root, extension_filter, seed, explicit_includes, kaarne::path_from_utf8(local_root_str),
                requested_max_depth, !recorded_root.has_value(), static_cast<std::size_t>(walk_budget.value), config_args);
            if (!plan)
            {
                return std::unexpected(make_internal_error(plan.error().message));
            }

            return DirectoryPreview{
                .parsed_repo = shown,
                .seed = seed,
                .note = note,
                .workspace_exists = workspace_id.has_value(),
                .repo_exists = repo_id.has_value(),
                .max_depth = plan->effective_max_depth,
                .absolute_root = absolute_root,
                .local_root = kaarne::path_from_utf8(local_root_str),
                .first_onboarding = !recorded_root.has_value(),
                .plan = std::move(*plan),
            };
        }

        // action="directory" with dryRun=true: the preview,
        // reported instead of queued.
        std::expected<nlohmann::json, Error> run_directory_dry_run(
            ToolDeps& deps, const std::string& path, const std::filesystem::path& root, const std::optional<std::string>& extension_filter,
            const std::string& repo, const std::vector<std::string>& explicit_includes, std::optional<int> requested_max_depth,
            const Indexing::IndexConfigArgs& config_args)
        {
            auto preview = preview_directory_index(deps, path, root, extension_filter, repo, explicit_includes, requested_max_depth, config_args);
            if (!preview)
            {
                return std::unexpected(std::move(preview).error());
            }
            const auto& plan = preview->plan;
            const auto& max_depth = preview->max_depth;

            const std::size_t files_found = plan.files.size();
            const std::size_t files_to_remove = plan.deletions.size();
            const bool confirm_large_required = files_found > Indexing::large_directory_file_cap();

            nlohmann::json warnings_json = nlohmann::json::array();
            std::string warning_text;
            for (const auto& warning : plan.warnings)
            {
                const std::string rendered = render_index_directory_warning(warning, extension_filter.value_or(std::string{}));
                warning_text += "\nWARNING: " + rendered;
                warnings_json.push_back(rendered);
            }
            if (confirm_large_required)
            {
                const std::string rendered = "large_directory: " + std::to_string(files_found) + " files is above the " +
                    std::to_string(Indexing::large_directory_file_cap()) +
                    "-file threshold — a real call is refused unless it passes confirmLarge=true; ask the user first.";
                warning_text += "\nWARNING: " + rendered;
                warnings_json.push_back(rendered);
            }
            auto default_full_was_partial = find_default_full_was_partial(deps.db, preview->seed, plan);
            if (!default_full_was_partial)
            {
                return std::unexpected(std::move(default_full_was_partial).error());
            }
            nlohmann::json default_full_json = nlohmann::json::array();
            for (const auto& item : *default_full_was_partial)
            {
                const std::string rendered = render_default_full_was_partial(item);
                warning_text += "\nWARNING: " + rendered;
                warnings_json.push_back(rendered);
                default_full_json.push_back(nlohmann::json{{"path", item.path}, {"files", item.files}, {"capped", item.capped}});
            }

            // Depth profile of what the walk found: level 0 = files directly
            // under `path`. deepestLevel is null when nothing was found.
            std::map<std::size_t, std::size_t> level_counts;
            const std::filesystem::path normalized_root = preview->absolute_root.lexically_normal();
            for (const auto& file : plan.files)
            {
                const auto relative = file.lexically_normal().lexically_relative(normalized_root);
                if (relative.empty() || relative.begin()->native() == std::filesystem::path("..").native())
                {
                    continue; // an `include` entry outside `path`
                }
                std::size_t components = 0;
                for (const auto& part : relative)
                {
                    (void)part;
                    ++components;
                }
                ++level_counts[components - 1]; // components minus the file name
            }
            nlohmann::json histogram_json = nlohmann::json::array();
            for (const auto& [level, count] : level_counts)
            {
                histogram_json.push_back(nlohmann::json{{"level", level}, {"count", count}});
            }

            nlohmann::json extensions_json = nlohmann::json::array();
            std::string extension_text;
            for (const auto& entry : Indexing::top_extensions(plan.files, 10))
            {
                extensions_json.push_back(nlohmann::json{{"extension", entry.extension}, {"count", entry.count}});
                extension_text += (extension_text.empty() ? "" : ", ") + entry.extension + " x" + std::to_string(entry.count);
            }

            // A real call would write index.json only on the first
            // onboarding and only when the file is absent — never a dry run.
            const bool would_write_config = preview->first_onboarding && plan.config.file.status == "missing";
            const std::string config_text = "; config " + Storage::normalize_path(kaarne::utf8_string(plan.config.file.path)) + " (" + plan.config.file.status + ")" +
                (plan.config.preset ? ", preset " + *plan.config.preset : std::string{}) + "; excluded: " +
                std::to_string(plan.dot_rule_excluded) + " dot-prefixed, " + std::to_string(plan.excluded_by_extension) + " by extension, " +
                std::to_string(plan.excluded_by_glob) + " by glob, " + std::to_string(plan.excluded_by_nested) + " in left-out nested repos; " +
                std::to_string(plan.denied_secrets.size()) + " denied secret(s)";
            const std::string depth_text = render_depth_text(plan);
            const std::string nested_text = plan.nested_repos.empty()
                ? std::string{}
                : "\nnested repositories (default " + plan.config.nested.default_mode + " [" + plan.config.nested.default_source + "]):" +
                    render_nested_repos_text(plan);
            const std::string child_roots_text = plan.registered_child_roots.empty()
                ? std::string{}
                : "\nregistered child roots (other repos' folders under this walk; " + std::to_string(plan.excluded_by_child_root) +
                    " file(s) left out, " + std::to_string(plan.deletions_in_child_roots) + " of the removals are their duplicates):" +
                    render_registered_child_roots_text(plan);
            const std::string summary_text = "dry run: " + std::to_string(files_found) + " file(s) (" + std::to_string(files_to_remove) +
                " to remove) under " + path + (extension_text.empty() ? std::string{} : " [" + extension_text + "]") +
                "; would register " + preview->parsed_repo.first + "/" + preview->parsed_repo.second + " — nothing was queued or created" +
                (preview->note.empty() ? std::string{} : " (" + preview->note + ")") + config_text + depth_text + nested_text + child_roots_text +
                warning_text;

            return tool_result(
                summary_text, nlohmann::json{
                    {"dryRun", true},
                    {"filesFound", files_found},
                    {"filesToRemove", files_to_remove},
                    {"filesToRemoveRegisteredChildRoot", plan.deletions_in_child_roots},
                    {"registeredChildRoots", render_registered_child_roots_json(plan)},
                    {"topExtensions", extensions_json},
                    {"warnings", warnings_json},
                    {"maxDepth", max_depth.has_value() ? nlohmann::json(*max_depth) : nlohmann::json(nullptr)},
                    {"deepestLevel", level_counts.empty() ? nlohmann::json(nullptr) : nlohmann::json(level_counts.rbegin()->first)},
                    {"depthHistogram", histogram_json},
                    {"walkBudget",
                     nlohmann::json{
                         {"limit", plan.walk_budget.limit},
                         {"visited", plan.walk_budget.visited},
                         {"exceeded", plan.walk_budget.exceeded},
                     }},
                    {"confirmLargeRequired", confirm_large_required},
                    {"config", render_index_config_json(plan.config, would_write_config)},
                    {"deniedSecrets", render_denied_secrets_json(plan.denied_secrets)},
                    {"excluded",
                     nlohmann::json{
                         {"dotfiles", plan.dot_rule_excluded},
                         {"byExtension", plan.excluded_by_extension},
                         {"byGlob", plan.excluded_by_glob},
                         {"nested", plan.excluded_by_nested},
                         {"registeredChildRoots", plan.excluded_by_child_root},
                     }},
                    {"depth", render_depth_json(plan)},
                    {"nestedRepos", render_nested_repos_json(plan)},
                    {"nestedDefault", plan.config.nested.default_mode},
                    {"nestedDefaultSource", plan.config.nested.default_source},
                    {"nestedDefaultFullWasPartial", default_full_json},
                    {"modeHelp", nested_mode_help_json()},
                    {"excludeHelp", exclude_help_json(plan.config)},
                    {"wouldRegister",
                     nlohmann::json{
                         {"workspace", preview->parsed_repo.first},
                         {"repoKey", preview->parsed_repo.second},
                         {"workspaceExists", preview->workspace_exists},
                         {"repoExists", preview->repo_exists},
                         {"note", preview->note.empty() ? nlohmann::json(nullptr) : nlohmann::json(preview->note)},
                     }},
                });
        }

        std::expected<nlohmann::json, Error> handle_index_directory_action(ToolDeps& deps, const nlohmann::json& arguments, const CallContext& context)
        {
            // The HTTP refusal (the server does not walk its
            // own filesystem on a network caller's behalf) is data now —
            // this action registers stdio_only with a kaarne-index hint,
            // and the generic dispatcher produces the honest error before
            // this handler ever runs.

            auto path = invalid_params(require_field<std::string>(arguments, "path"), "index action=\"directory\" requires a string `path` argument");
            if (!path)
            {
                return std::unexpected(std::move(path).error());
            }

            // `extension` is optional now — the redundant-
            // information problem is real (Indexing::
            // infer_language(path) already derives a language from a
            // file's OWN extension via Languages::find_by_extension, the
            // same mapping index_file's own `language` inference uses),
            // and omitting it is exactly what removes the class of bug the
            // "md" vs ".md" typo below belongs to: there's
            // nothing left to typo when the field isn't supplied at all.
            // Omitted (or explicitly "") means "walk every file, infer
            // each one's language on its own" — the directory-walk
            // counterpart to action="file"'s own default `language`
            // inference. A caller who DOES supply one still gets the
            // exact narrower, single-extension walk this action has
            // always done, dot-prefix validation included.
            auto extension = optional_field<std::string>(arguments, "extension", std::string{});
            if (!extension)
            {
                return std::unexpected(std::move(extension).error());
            }
            // A second pitfall (besides the walk-completeness
            // one above): std::filesystem::path::extension() always returns
            // a leading-dot string ("" for none), so a caller-supplied
            // extension missing its dot (e.g. "md" instead of ".md") never
            // matches anything in find_matching_files's filter — the walk
            // still completes cleanly (no `walk_incomplete` warning, that
            // fix doesn't cover this) and git discovery still succeeds (no
            // `no_git_root`/`git_unavailable` warning either), so the
            // result is an entirely warning-free `filesFound: 0` — silently
            // indistinguishable from "this directory genuinely has zero
            // matching files." Example: in a repo with 124
            // git-tracked files, 61 of them .md: extension="md" -> 0 found,
            // extension=".md" -> 61 found, same directory, same call.
            // Rejecting the malformed form loudly here, before it ever
            // reaches the walk, is cheaper and more honest than trying to
            // silently auto-correct it. Only applies when `extension` was
            // actually supplied — an omitted one has nothing to validate.
            if (!extension->empty() && !extension->starts_with('.'))
            {
                return std::unexpected(Error{
                    .code = ErrorCode::InvalidParams,
                    .message = "index action=\"directory\": `extension` must start with a dot (e.g. \".gd\", not \"gd\") — "
                               "got \"" + *extension + "\", which would silently match zero files rather than erroring",
                });
            }
            const std::optional<std::string> extension_filter = extension->empty() ? std::nullopt : std::optional<std::string>(*extension);

            auto language = optional_field<std::string>(arguments, "language", std::string{});
            if (!language)
            {
                return std::unexpected(std::move(language).error());
            }
            // A forced `language` only makes sense alongside an explicit,
            // single-extension `extension` — an omitted `extension` walks
            // deliberately mixed-language files and infers each one's
            // language individually (Indexing::infer_language, same as
            // action="file"'s own default); forcing one `language` across
            // all of them would mislabel every file whose real language
            // differs.
            if (!extension_filter.has_value() && !language->empty())
            {
                return std::unexpected(Error{
                    .code = ErrorCode::InvalidParams,
                    .message = "index action=\"directory\": `language` requires an explicit `extension` — an omitted `extension` "
                               "walks mixed-language files and infers each file's language individually",
                });
            }

            auto repo = optional_field<std::string>(arguments, "repo", std::string{});
            if (!repo)
            {
                return std::unexpected(std::move(repo).error());
            }

            // Explicit, named-path override for the exclusion logic below —
            // never a pattern, never a blanket "disable exclusions" flag
            // (the risk is a BLANKET bypass
            // becoming the actual mechanism for opting back into something
            // security-relevant, not a caller naming one specific file it
            // already knows about and wants indexed anyway).
            std::vector<std::string> explicit_includes;
            if (arguments.contains("include") && arguments.at("include").is_array())
            {
                for (const auto& item : arguments.at("include"))
                {
                    if (!item.is_string())
                    {
                        return std::unexpected(
                            Error{.code = ErrorCode::InvalidParams, .message = "index: `include` entries must be strings (file paths)"});
                    }
                    explicit_includes.push_back(item.get<std::string>());
                }
            }

            auto config_args = parse_index_config_args(arguments);
            if (!config_args)
            {
                return std::unexpected(std::move(config_args).error());
            }

            const std::filesystem::path root{*path};
            std::error_code exists_ec;
            if (!std::filesystem::is_directory(root, exists_ec) || exists_ec)
            {
                return std::unexpected(Error{.code = ErrorCode::InvalidParams, .message = "index: `path` is not a directory: " + *path});
            }

            // Onboarding guards: dryRun previews without
            // side effects, maxDepth caps the walk, confirmLarge lifts the
            // large-directory refusal.
            auto dry_run = optional_field<bool>(arguments, "dryRun", false);
            if (!dry_run)
            {
                return std::unexpected(std::move(dry_run).error());
            }
            auto confirm_large = optional_field<bool>(arguments, "confirmLarge", false);
            if (!confirm_large)
            {
                return std::unexpected(std::move(confirm_large).error());
            }
            std::optional<int> requested_max_depth;
            if (arguments.contains("maxDepth") && !arguments.at("maxDepth").is_null())
            {
                const auto& raw_depth = arguments.at("maxDepth");
                const auto depth_ceiling = Orchestrator::resolve_index_max_depth();
                if (!raw_depth.is_number_integer() || raw_depth.get<std::int64_t>() < 0 ||
                    raw_depth.get<std::int64_t>() > depth_ceiling.value)
                {
                    return std::unexpected(Error{
                        .code = ErrorCode::InvalidParams,
                        .message = "index action=\"directory\": `maxDepth` must be an integer from 0 to the index_max_depth setting (" +
                                   std::to_string(depth_ceiling.value) +
                                   ") — directory levels below `path`; raise it with `" + Brand::brand_command("--set-index-max-depth N` or the Settings page"),
                    });
                }
                requested_max_depth = static_cast<int>(raw_depth.get<std::int64_t>());
            }
            if (*dry_run)
            {
                return run_directory_dry_run(deps, *path, root, extension_filter, *repo, explicit_includes, requested_max_depth, *config_args);
            }

            // Plan first, write later: the large-directory
            // refusal must leave the repo untouched -- no workspace/repo row
            // and no recorded local_root -- so the confirmLarge retry is
            // still the FIRST onboarding and gets the same default depth cap.
            auto preview =
                preview_directory_index(deps, *path, root, extension_filter, *repo, explicit_includes, requested_max_depth, *config_args);
            if (!preview)
            {
                return std::unexpected(std::move(preview).error());
            }
            if (preview->plan.files.size() > Indexing::large_directory_file_cap() && !*confirm_large)
            {
                return std::unexpected(Error{.code = ErrorCode::InvalidParams, .message = large_directory_refusal(*path, preview->plan.files.size())});
            }

            // `repo` is mandatory on both transports
            // now — the old default of `path` itself (caller-supplied, at
            // least unambiguous, unlike `index`/`forget_file`'s dead cwd
            // default) is gone too, since it was never a canonical
            // workspace/repo_key identity either.
            // Threads this handler's own ToolDeps unlock fields into the
            // shared helper (resolve_repo_argument's own header comment,
            // RepoTarget.hpp) so its internal find_or_create_workspace
            // wait releases dispatch_mutex_ too, same as every other real
            // .get() in this file.
            auto resolved_repo = resolve_repo_argument(
                deps.db, deps.write_queue, *repo, context, Storage::Role::Contributor, "index", deps.dispatch_mutex_held_by_caller,
                deps.note_dispatch_unlocked_ms);
            if (!resolved_repo)
            {
                return std::unexpected(std::move(resolved_repo).error());
            }
            // The repo's own id seed (the preview above built its plan from the same one).
            const std::string& repo_root = resolved_repo->root_path;
            // A repo a phased job holds is not indexed until the job ends.
            if (auto holder = Storage::find_job_holding_repo(deps.db, repo_root); holder && *holder)
            {
                return std::unexpected(Error{.code = ErrorCode::InvalidParams, .message = "job " + **holder + " in progress: repo " + repo_root + " is held until it ends"});
            }

            // Stdio only, and unlike `index`: this repo's row is normally
            // created lazily, deep inside the background job's first
            // `index_file` call — too late to bind a workspace to before
            // that job is even queued. create_repo (idempotent) does it
            // synchronously here instead, so `run_directory_index`'s own
            // index_file calls below just find the row already correctly
            // assigned (its own find_or_create sees ON CONFLICT DO
            // NOTHING). Only for a NEW repo (or a
            // legacy row never bound) -- create_repo's conflict branch flips
            // workspace_id, so calling it for a repo that already answers to
            // the name moved a moved repo back, and its new name inserted a
            // second row.
            if (context.transport != CallContext::Transport::Http && resolved_repo->bind_workspace)
            {
                auto parsed = Storage::parse_canonical_repo(repo_root);
                if (parsed) // always true here — a new repo's seed is the validated argument itself
                {
                    // create_repo
                    // is an RW-hybrid — wrap the one call in a
                    // single submit() job.
                    //
                    // result needed (a failed create fails this
                    // index_directory call) — release dispatch_mutex_
                    // around JUST the wait.
                    std::expected<std::int64_t, Error> created;
                    {
                        UnlockForSlowIo unlocked(deps.dispatch_mutex_held_by_caller, deps.note_dispatch_unlocked_ms);
                        created = deps.write_queue
                                      .submit([&](Storage::Database& db) { return Storage::create_repo(db, parsed->first, parsed->second); })
                                      .get();
                    }
                    if (!created)
                    {
                        return std::unexpected(make_internal_error(created.error().message));
                    }
                }
            }

            // The local_root policy: the FIRST directory index of
            // a repo records where it lives on this machine (absolute,
            // normalized); every later walk must target that root or a
            // directory under it, and stored paths are always relative to
            // the ROOT (not the walk target). A walk somewhere else is
            // refused with the recorded root — silently re-rooting a repo
            // would relativize new rows against a different base than the
            // old ones, which is exactly the two-convention split this
            // doc exists to end.
            std::error_code absolute_ec;
            const std::filesystem::path absolute_root = std::filesystem::absolute(root, absolute_ec);
            if (absolute_ec)
            {
                return std::unexpected(Error{.code = ErrorCode::InvalidParams, .message = "index: could not resolve `path` to an absolute directory: " + *path});
            }
            const std::string normalized_walk = Storage::normalize_path(kaarne::utf8_string(absolute_root));

            auto repo_id = Storage::find_repo_id(deps.db, repo_root);
            if (!repo_id)
            {
                return std::unexpected(make_internal_error(repo_id.error().message));
            }
            if (!*repo_id)
            {
                return std::unexpected(make_internal_error("index: repo row missing after create_repo — should be unreachable"));
            }
            auto recorded_root = Storage::repo_local_root(deps.db, **repo_id);
            if (!recorded_root)
            {
                return std::unexpected(make_internal_error(recorded_root.error().message));
            }
            std::string local_root_str;
            if (!recorded_root->has_value())
            {
                // set_repo_local_root
                // is a plain W site: it goes through the queue, never
                // deps.db directly.
                //
                // result needed (a failed write fails this
                // index_directory call) — release dispatch_mutex_ around
                // JUST the wait.
                std::expected<void, Error> set;
                {
                    UnlockForSlowIo unlocked(deps.dispatch_mutex_held_by_caller, deps.note_dispatch_unlocked_ms);
                    set = deps.write_queue.submit([&](Storage::Database& db) { return Storage::set_repo_local_root(db, **repo_id, normalized_walk); }).get();
                }
                if (!set)
                {
                    return std::unexpected(make_internal_error(set.error().message));
                }
                local_root_str = normalized_walk;
            }
            else
            {
                auto resolved = resolve_walk_against_recorded_root(absolute_root, normalized_walk, **recorded_root, repo_root);
                if (!resolved)
                {
                    return std::unexpected(std::move(resolved).error());
                }
                local_root_str = std::move(*resolved);
            }
            const std::filesystem::path local_root = kaarne::path_from_utf8(local_root_str);

            // The FIRST real index of a repo (no recorded
            // local_root before this call) writes `<local_root>/.kaarne/
            // index.json` from the arguments this call carried — the user's
            // choices, explained by the onboarding agent — unless the file
            // already exists (the user's file is never overwritten). A
            // failed write is a warning, never a failed index.
            nlohmann::json index_config_json =
                nlohmann::json{{"path", Storage::normalize_path(kaarne::utf8_string(Indexing::index_config_path(local_root)))}, {"written", false}};
            std::string index_config_warning;
            if (!recorded_root->has_value())
            {
                const std::string body = Indexing::render_index_config(
                    preview->plan.config, requested_max_depth, std::string(kaarne::Brand::kProductName) + " " + std::string(kaarne::build_info().version), Platform::utc_iso8601_now());
                auto written = Indexing::write_index_config_if_absent(local_root, body);
                if (written)
                {
                    index_config_json["written"] = *written;
                }
                else
                {
                    index_config_warning = "index_config_write_failed: " + written.error() + " — the index runs anyway with this call's settings";
                }
            }

            // The plan (git discovery/warnings, the walk, the `include`
            // override, deletion detection -- Indexing::plan_directory_index)
            // was built read-only above; this handler's job
            // from here is to register the repo and build the background job
            // from it.
            auto plan = std::optional<Indexing::DirectoryIndexPlan>(std::move(preview->plan));
            const std::size_t files_found = plan->files.size();
            const std::size_t files_to_remove = plan->deletions.size();

            const std::string extension_label = extension_filter.value_or(std::string("all files, per-file language inference"));
            const std::string task_id = deps.tasks.create_task(
                "index_directory " + *path + " (" + extension_label + ")",
                files_found + files_to_remove,
                context.principal ? std::optional<std::int64_t>(context.principal->principal_id) : std::nullopt,
                /*kind=*/"index", repo_root);
            const std::stop_token cancel_token = deps.tasks.stop_token_for(task_id);

            Indexing::DirectoryIndexJob job;
            job.db = &deps.db;
            job.write_queue = &deps.write_queue;
            job.provider = deps.provider;
            job.pool = deps.pool;
            job.registry = &deps.tasks;
            job.task_id = task_id;
            job.cancel_token = cancel_token;
            job.files = std::move(plan->files);
            job.deletions = std::move(plan->deletions);
            job.language = *language;
            job.repo_label = repo_root;
            job.local_root = local_root; // stored paths relativize against this
            // `partial` boundaries are indexed declarations-only; an
            // explicit `full` upgrades files stored as declarations.
            job.declarations_prefixes = std::move(plan->declarations_prefixes);
            job.full_prefixes = std::move(plan->full_prefixes);
            job.db_mutex = deps.db_mutex;
            // The same
            // WriteQueue every other call site goes
            // through, wrapping the exact same `deps.db` connection job.db
            // already points at above.
            job.write_queue = &deps.write_queue;

            // Server owns the FIFO directory worker (one job at a time) —
            // this hook hands the
            // fully-built job off without this handler ever knowing the
            // queue exists. See ToolDeps.hpp's own comment.
            deps.spawn_background_job(std::move(job));

            std::string summary_text = "started background index of " + std::to_string(files_found) + " file(s) (" +
                std::to_string(files_to_remove) + " to remove) under " + *path + "; taskId=" + task_id + render_depth_text(*plan) + render_nested_repos_text(*plan) +
                (plan->registered_child_roots.empty() ? std::string{} : "\nregistered child roots:" + render_registered_child_roots_text(*plan));
            nlohmann::json warnings_json = nlohmann::json::array();
            for (const auto& warning : plan->warnings)
            {
                const std::string rendered = render_index_directory_warning(warning, extension_filter.value_or(std::string{}));
                summary_text += "\nWARNING: " + rendered;
                warnings_json.push_back(rendered);
            }
            if (!index_config_warning.empty())
            {
                summary_text += "\nWARNING: " + index_config_warning;
                warnings_json.push_back(index_config_warning);
            }
            if (index_config_json.value("written", false))
            {
                summary_text += "\nwrote " + index_config_json.at("path").get<std::string>() +
                    " with this call's index settings (first index of this repo) — edit it to change them";
            }

            return tool_result(
                summary_text, nlohmann::json{
                    {"taskId", task_id},
                    {"filesFound", files_found},
                    {"filesToRemove", files_to_remove},
                    {"warnings", warnings_json},
                    {"indexConfig", index_config_json},
                    {"config", render_index_config_json(plan->config, false)},
                    {"deniedSecrets", render_denied_secrets_json(plan->denied_secrets)},
                    {"excluded",
                     nlohmann::json{
                         {"dotfiles", plan->dot_rule_excluded},
                         {"byExtension", plan->excluded_by_extension},
                         {"byGlob", plan->excluded_by_glob},
                         {"nested", plan->excluded_by_nested},
                         {"registeredChildRoots", plan->excluded_by_child_root},
                     }},
                    {"depth", render_depth_json(*plan)},
                    {"nestedRepos", render_nested_repos_json(*plan)},
                    {"registeredChildRoots", render_registered_child_roots_json(*plan)},
                    {"nestedDefault", plan->config.nested.default_mode},
                    {"nestedDefaultSource", plan->config.nested.default_source},
                });
        }

        // Shared serialization for action="status"/"cancel" — one wire
        // shape for a background job's progress, whoever asked.
        [[nodiscard]] nlohmann::json render_task_progress(const Tasks::TaskProgress& progress_value);

        // An embed backfill task's per-kind progress and
        // other-model report, attached to its status/cancel answer.
        void attach_embed_backfill(nlohmann::json& result, const std::string& task_id, const Tasks::TaskProgress& progress);

        std::expected<nlohmann::json, Error> handle_index_status_action(ToolDeps& deps, const nlohmann::json& arguments, const CallContext& /*context*/)
        {
            auto task_id =
                invalid_params(require_field<std::string>(arguments, "taskId"), "index action=\"status\" requires a string `taskId` argument");
            if (!task_id)
            {
                return std::unexpected(std::move(task_id).error());
            }
            auto progress = deps.tasks.get(*task_id);
            if (!progress)
            {
                return std::unexpected(Error{.code = ErrorCode::InvalidParams, .message = "index: unknown taskId " + *task_id});
            }
            auto rendered = render_task_progress(*progress);
            attach_embed_backfill(rendered, *task_id, *progress);
            return rendered;
        }

        std::expected<nlohmann::json, Error> handle_index_cancel_action(ToolDeps& deps, const nlohmann::json& arguments, const CallContext& context)
        {
            auto task_id =
                invalid_params(require_field<std::string>(arguments, "taskId"), "index action=\"cancel\" requires a string `taskId` argument");
            if (!task_id)
            {
                return std::unexpected(std::move(task_id).error());
            }
            auto progress = deps.tasks.get(*task_id);
            if (!progress)
            {
                return std::unexpected(Error{.code = ErrorCode::InvalidParams, .message = "index: unknown taskId " + *task_id});
            }

            // Polling stays open to any authenticated
            // principal (a taskId leaks nothing status alone doesn't
            // already), but cancellation is creator-or-operator only — an
            // operator (nullopt principal, stdio/CLI) may cancel
            // anything; a real principal may only cancel a task it
            // created. Identity-based, not role-based, so it stays here
            // in the handler rather than pretending to be a ToolAction
            // min_role.
            const bool is_operator = !context.principal.has_value();
            const bool is_creator = context.principal && progress->creator_principal_id == context.principal->principal_id;
            if (!is_operator && !is_creator)
            {
                return std::unexpected(make_forbidden("index: only the task's creator or the operator may cancel it"));
            }
            deps.tasks.request_cancel(*task_id);
            progress = deps.tasks.get(*task_id);
            if (!progress)
            {
                return std::unexpected(Error{.code = ErrorCode::InvalidParams, .message = "index: unknown taskId " + *task_id});
            }
            auto rendered = render_task_progress(*progress);
            attach_embed_backfill(rendered, *task_id, *progress);
            return rendered;
        }

        nlohmann::json render_task_progress(const Tasks::TaskProgress& progress_value)
        {
            const auto* progress = &progress_value;
            const char* status_str = task_status_to_string(progress->status);

            nlohmann::json warnings_json = nlohmann::json::array();
            for (const auto& warning_message : progress->warnings)
            {
                warnings_json.push_back(warning_message);
            }
            nlohmann::json errors_json = nlohmann::json::array();
            for (const auto& error_message : progress->errors)
            {
                errors_json.push_back(error_message);
            }

            const std::string summary = std::to_string(progress->files_processed) + "/" + std::to_string(progress->files_total) +
                " files processed (" + std::to_string(progress->files_warned) + " warnings, " + std::to_string(progress->files_errored) +
                " errors), status=" + status_str;

            return tool_result(
                summary, nlohmann::json{
                    {"status", status_str},
                    {"description", progress->description},
                    {"filesTotal", progress->files_total},
                    {"filesProcessed", progress->files_processed},
                    {"filesSkipped", progress->files_skipped},
                    {"filesWarned", progress->files_warned},
                    {"filesErrored", progress->files_errored},
                    {"currentFile", progress->current_file},
                    {"warnings", warnings_json},
                    {"errors", errors_json},
                    {"startedAt", progress->started_at},
                    {"finishedAt", progress->finished_at},
                });
        }

        // The post-edit hook's
        // write — one cheap idempotent row saying "this path changed on
        // disk; someone should re-index it." The hook can't know which
        // repo an edited file belongs to (its input is static JSON), so
        // `repo` is optional and the server infers it from the tracked
        // path. A path no repo tracks marks nothing — honestly reported,
        // never an error (the hook fires for every edit, including files
        // Kaarne has never indexed; a brand-new file is picked up by the
        // next full directory index instead).
        std::expected<nlohmann::json, Error> handle_index_dirty_action(ToolDeps& deps, const nlohmann::json& arguments, const CallContext& /*context*/)
        {
            auto path = invalid_params(require_field<std::string>(arguments, "path"), "index action=\"dirty\" requires a string `path` argument");
            if (!path)
            {
                return std::unexpected(std::move(path).error());
            }
            // An unsubstituted hook template (NotebookEdit's input has no
            // file_path field, so `${tool_input.file_path}` arrives
            // literal) degrades to an honest no-op — same posture as
            // recall's ${prompt} guard, never a failed hook in the log.
            if (path->rfind("${", 0) == 0)
            {
                return tool_result("no file path in this hook payload — nothing marked", nlohmann::json{{"marked", false}});
            }
            // Hooks template `${tool_input.file_path}` with OS-native
            // separators; the index stores generic (forward-slash) form —
            // normalize the same way index_file does so the mark actually
            // lands on the tracked row.
            std::string normalized = *path;
            std::replace(normalized.begin(), normalized.end(), '\\', '/');

            auto repo = Storage::find_repo_for_tracked_path(deps.db, normalized);
            if (!repo)
            {
                return std::unexpected(make_internal_error(repo.error().message));
            }
            if (!*repo)
            {
                return tool_result(
                    "\"" + normalized + "\" is not tracked by any indexed repo — nothing marked", nlohmann::json{{"marked", false}});
            }
            // mark with the STORED spelling (repo-relative from
            // v20 on) — find_repo_for_tracked_path resolved the hook's
            // absolute path to it; marking the absolute spelling would
            // leave a row no drain ever matches.
            // mark_dirty_path is
            // a plain W site — wrap the one call in a single submit() job.
            //
            // result needed for the response — release dispatch_mutex_
            // around JUST the wait. This is the PostToolUse hook's own
            // write (fires on every Edit/Write), a real hot path worth
            // not holding the lock through.
            std::expected<void, Error> marked;
            {
                UnlockForSlowIo unlocked(deps.dispatch_mutex_held_by_caller, deps.note_dispatch_unlocked_ms);
                marked = deps.write_queue
                             .submit([&](Storage::Database& db) { return Storage::mark_dirty_path(db, (*repo)->repo_id, (*repo)->tracked_path); })
                             .get();
            }
            if (!marked)
            {
                return std::unexpected(make_internal_error(marked.error().message));
            }
            return tool_result(
                "marked \"" + (*repo)->tracked_path + "\" dirty under repo \"" + (*repo)->root_path + "\"",
                nlohmann::json{{"marked", true}, {"repo", (*repo)->root_path}});
        }

        // The agent-callable freshness primitive: the same
        // Storage::stale_paths check digest's line and the per-prompt
        // notice consume, on demand — "check freshness before treating an
        // answer as a current source fact."
        std::expected<nlohmann::json, Error> handle_index_stale_action(ToolDeps& deps, const nlohmann::json& arguments, const CallContext& /*context*/)
        {
            auto repo = optional_field<std::string>(arguments, "repo", std::string{});
            if (!repo)
            {
                return std::unexpected(std::move(repo).error());
            }
            auto workspace = optional_field<std::string>(arguments, "workspace", std::string{});
            if (!workspace)
            {
                return std::unexpected(std::move(workspace).error());
            }
            if (!repo->empty() && !workspace->empty())
            {
                return std::unexpected(Error{
                    .code = ErrorCode::InvalidParams,
                    .message = "index: `repo` already implies a workspace — pass one or the other, not both",
                });
            }

            // `repo` is a repo's id seed OR a name of it (live, or an
            // old one through rename_map) -- the same resolution set_auto_repair uses. stale_paths
            // matches the seed only, so a name that was not resolved here answered `repos: []`. A
            // name nothing answers to is an error naming it, never an empty list.
            std::string repo_seed;
            std::string name_note;
            if (!repo->empty())
            {
                auto resolved = Storage::find_repo_by_seed_or_name(deps.db, *repo);
                if (!resolved)
                {
                    return std::unexpected(make_internal_error(resolved.error().message));
                }
                if (!*resolved)
                {
                    return std::unexpected(Error{
                        .code = ErrorCode::InvalidParams,
                        .message = "index: no repo named \"" + *repo + "\" — pass a repo's \"workspace_slug/repo_key\" (see whereami)",
                    });
                }
                repo_seed = (*resolved)->root_path;
                name_note = (*resolved)->note;
            }

            // stale_paths matches the LIVE slug as text, so a slug that
            // rename_workspace renamed answered `repos: []`. Read it live, then through rename_map -- the
            // resolution digest/recall use. The one `[NAME] workspace ...` line is added by the server
            // for every call that names a renamed slug (note_renamed_workspace_argument); nothing here.
            // A slug nothing answers to keeps the empty answer.
            std::string workspace_slug = *workspace;
            if (repo_seed.empty() && !workspace_slug.empty())
            {
                auto resolved_slug = Storage::resolve_workspace_slug(deps.db, workspace_slug);
                if (!resolved_slug)
                {
                    return std::unexpected(make_internal_error(resolved_slug.error().message));
                }
                if (*resolved_slug)
                {
                    workspace_slug = (*resolved_slug)->slug;
                }
            }

            auto reports = Storage::stale_paths(deps.db, repo_seed, workspace_slug);
            if (!reports)
            {
                return std::unexpected(make_internal_error(reports.error().message));
            }

            constexpr std::size_t kMaxListedPaths = 20;
            nlohmann::json repos_json = nlohmann::json::array();
            std::size_t total_changed = 0;
            std::size_t total_missing = 0;
            std::string summary;
            for (const auto& report : *reports)
            {
                total_changed += report.changed.size();
                total_missing += report.missing.size();
                nlohmann::json changed_json = nlohmann::json::array();
                for (std::size_t i = 0; i < report.changed.size() && i < kMaxListedPaths; ++i)
                {
                    changed_json.push_back(report.changed[i]);
                }
                nlohmann::json missing_json = nlohmann::json::array();
                for (std::size_t i = 0; i < report.missing.size() && i < kMaxListedPaths; ++i)
                {
                    missing_json.push_back(report.missing[i]);
                }
                repos_json.push_back(nlohmann::json{
                    {"repo", report.live_name},
                    {"tracked", report.tracked},
                    {"changed", changed_json},
                    {"changedCount", report.changed.size()},
                    {"missing", missing_json},
                    {"missingCount", report.missing.size()},
                    // Paths deliberately capped at 20 per list —
                    // `changedCount`/`missingCount` carry the real totals,
                    // no silent truncation.
                    {"unknownCount", report.unknown},
                });
                if (!report.changed.empty() || !report.missing.empty() || report.unknown > 0)
                {
                    summary += "  " + report.live_name + ": " + std::to_string(report.changed.size()) + " changed, " +
                        std::to_string(report.missing.size()) + " missing, " + std::to_string(report.unknown) +
                        " unverifiable of " + std::to_string(report.tracked) + " tracked\n";
                }
            }
            if (summary.empty())
            {
                summary = "index is fresh — no tracked file differs from its indexed stat\n";
            }
            else
            {
                summary = "stale check:\n" + summary + "repair: index(action=\"directory\") per affected repo\n";
            }
            auto result = tool_result(
                summary, nlohmann::json{{"repos", repos_json}, {"changedCount", total_changed}, {"missingCount", total_missing}});
            if (!name_note.empty())
            {
                // The same one-line shape note_renamed_workspace_argument gives a renamed slug.
                const std::string line = "repo " + name_note;
                result["content"].push_back(nlohmann::json{{"type", "text"}, {"text", "[NAME] " + line}});
                result["structuredContent"]["nameNote"] = line;
            }
            return result;
        }
        // ------------------------------------------------------------------
        // The embed
        // backfill's tool legs. The job itself is Indexing/EmbedBackfillJob;
        // the JSON lives in the public *_json functions below this
        // namespace (ToolsIndex.hpp), shared with the ApiRoutes region.
        // ------------------------------------------------------------------
        [[nodiscard]] nlohmann::json pending_counts_json(const Storage::PendingEmbeddingCounts& pending)
        {
            return nlohmann::json{{"symbol", pending.symbol}, {"memory", pending.memory}, {"work", pending.work}, {"total", pending.total()}};
        }

        [[nodiscard]] std::int64_t model_rows_total(const std::vector<Storage::EmbeddingModelRows>& rows)
        {
            std::int64_t total = 0;
            for (const auto& row : rows)
            {
                total += row.count;
            }
            return total;
        }

        [[nodiscard]] nlohmann::json model_rows_json(const std::vector<Storage::EmbeddingModelRows>& rows)
        {
            nlohmann::json out = nlohmann::json::array();
            for (const auto& row : rows)
            {
                out.push_back(nlohmann::json{
                    {"model", row.model}, {"representation", row.representation}, {"ownerKind", row.owner_kind}, {"count", row.count}});
            }
            return out;
        }

        [[nodiscard]] nlohmann::json kind_progress_json(const Indexing::EmbedBackfillKindProgress& progress)
        {
            return nlohmann::json{{"pendingAtStart", progress.pending_at_start}, {"embedded", progress.embedded}};
        }

        // One wire shape for a backfill job, whoever asked (start, status,
        // embed_status, the ApiRoutes region).
        [[nodiscard]] nlohmann::json backfill_snapshot_json(const Indexing::EmbedBackfillSnapshot& snapshot, const Tasks::TaskRegistry& tasks)
        {
            const auto progress = tasks.get(snapshot.task_id);
            return nlohmann::json{
                {"taskId", snapshot.task_id},
                {"state", snapshot.state},
                {"taskStatus", progress ? nlohmann::json(task_status_to_string(progress->status)) : nlohmann::json(nullptr)},
                {"model", snapshot.model},
                {"representation", snapshot.representation},
                {"batchSize", snapshot.batch_size},
                {"currentKind", snapshot.current_kind.empty() ? nlohmann::json(nullptr) : nlohmann::json(snapshot.current_kind)},
                {"kinds",
                 nlohmann::json{
                     {"symbol", kind_progress_json(snapshot.symbol)},
                     {"memory", kind_progress_json(snapshot.memory)},
                     {"work", kind_progress_json(snapshot.work)}}},
                {"chunksCommitted", snapshot.chunks_committed},
                {"error", snapshot.error.empty() ? nlohmann::json(nullptr) : nlohmann::json(snapshot.error)},
                {"otherModels", model_rows_json(snapshot.other_model_rows)},
                {"otherModelRowCount", model_rows_total(snapshot.other_model_rows)},
                {"pendingAtEnd", snapshot.pending_at_end ? pending_counts_json(*snapshot.pending_at_end) : nlohmann::json(nullptr)},
                {"startedAt", progress ? nlohmann::json(progress->started_at) : nlohmann::json(nullptr)},
                {"finishedAt", progress && !progress->finished_at.empty() ? nlohmann::json(progress->finished_at) : nlohmann::json(nullptr)},
            };
        }

        void attach_embed_backfill(nlohmann::json& result, const std::string& task_id, const Tasks::TaskProgress& progress)
        {
            if (progress.kind != "embed" || !result.contains("structuredContent"))
            {
                return;
            }
            if (auto snapshot = Indexing::EmbedBackfillTracker::instance().get(task_id))
            {
                auto block = nlohmann::json{
                    {"state", snapshot->state},
                    {"model", snapshot->model},
                    {"currentKind", snapshot->current_kind.empty() ? nlohmann::json(nullptr) : nlohmann::json(snapshot->current_kind)},
                    {"kinds",
                     nlohmann::json{
                         {"symbol", kind_progress_json(snapshot->symbol)},
                         {"memory", kind_progress_json(snapshot->memory)},
                         {"work", kind_progress_json(snapshot->work)}}},
                    {"chunksCommitted", snapshot->chunks_committed},
                    {"error", snapshot->error.empty() ? nlohmann::json(nullptr) : nlohmann::json(snapshot->error)},
                    {"otherModels", model_rows_json(snapshot->other_model_rows)},
                    {"otherModelRowCount", model_rows_total(snapshot->other_model_rows)},
                    {"pendingAtEnd", snapshot->pending_at_end ? pending_counts_json(*snapshot->pending_at_end) : nlohmann::json(nullptr)},
                };
                result["structuredContent"]["embedBackfill"] = std::move(block);
            }
        }

        [[nodiscard]] Error embed_error(const Error& error)
        {
            return error.code == Indexing::kEmbedBackfillRefused ? make_invalid_params(error.message) : make_internal_error(error.message);
        }

        // The provider snapshot the job keeps for its whole run: the
        // keep-alive Server::tool_deps() took. A ToolDeps built by hand (a
        // direct-handler test) that points `provider` at a provider it owns
        // has no keep-alive — a non-owning alias, valid because such a test
        // owns its provider for longer than the job it joins.
        [[nodiscard]] std::shared_ptr<const Embedding::Provider> provider_snapshot(const ToolDeps& deps)
        {
            if (deps.provider_keepalive)
            {
                return deps.provider_keepalive;
            }
            if (deps.provider != nullptr)
            {
                return std::shared_ptr<const Embedding::Provider>(std::shared_ptr<const Embedding::Provider>{}, deps.provider);
            }
            return nullptr;
        }

        std::expected<nlohmann::json, Error> handle_index_embed_action(ToolDeps& deps, const nlohmann::json& arguments, const CallContext& context)
        {
            auto batch_size = optional_field<int>(arguments, "batchSize", 32);
            if (!batch_size)
            {
                return std::unexpected(make_invalid_params("index action=\"embed\": `batchSize` must be an integer"));
            }
            auto started = start_embed_backfill_json(
                deps, *batch_size, context.principal ? std::optional<std::int64_t>(context.principal->principal_id) : std::nullopt);
            if (!started)
            {
                return std::unexpected(std::move(started).error());
            }
            const auto& job = started->at("job");
            const auto& kinds = job.at("kinds");
            std::string summary = std::string(started->value("alreadyRunning", false) ? "embed backfill already running" : "embed backfill started") +
                ": taskId=" + started->value("taskId", std::string{}) + ", model=" + job.value("model", std::string{}) + ", pending " +
                std::to_string(kinds.at("symbol").value("pendingAtStart", std::int64_t{0})) + " symbol / " +
                std::to_string(kinds.at("memory").value("pendingAtStart", std::int64_t{0})) + " memory / " +
                std::to_string(kinds.at("work").value("pendingAtStart", std::int64_t{0})) + " work";
            const auto other_rows = job.value("otherModelRowCount", std::int64_t{0});
            if (other_rows > 0)
            {
                summary += "\nrows exist for another model: " + std::to_string(other_rows) +
                    " (kept; once this backfill completes, index(action=\"embed_purge\") previews them and, with confirm=true, deletes them)";
            }
            summary += "\npoll with index(action=\"status\", taskId); stop with index(action=\"cancel\", taskId); starting again resumes";
            return tool_result(summary, std::move(*started));
        }

        std::expected<nlohmann::json, Error> handle_index_embed_status_action(ToolDeps& deps, const nlohmann::json& /*arguments*/, const CallContext& /*context*/)
        {
            auto status = embed_backfill_status_json(deps);
            if (!status)
            {
                return std::unexpected(std::move(status).error());
            }
            std::string summary;
            if (!status->value("providerConfigured", false))
            {
                summary = "no embedding provider configured";
            }
            else
            {
                const auto& pending = status->at("pending");
                summary = "model " + status->value("model", std::string{}) + ": pending " + std::to_string(pending.value("symbol", std::int64_t{0})) +
                    " symbol / " + std::to_string(pending.value("memory", std::int64_t{0})) + " memory / " +
                    std::to_string(pending.value("work", std::int64_t{0})) + " work";
            }
            const auto other_rows = status->value("otherModelRowCount", std::int64_t{0});
            if (other_rows > 0)
            {
                summary += "; rows exist for another model: " + std::to_string(other_rows);
            }
            if (status->value("running", false))
            {
                summary += "; a backfill is running";
            }
            return tool_result(summary, std::move(*status));
        }

        std::expected<nlohmann::json, Error> handle_index_embed_purge_action(ToolDeps& deps, const nlohmann::json& arguments, const CallContext& /*context*/)
        {
            Indexing::EmbedPurgeRequest request;
            auto confirm = optional_field<bool>(arguments, "confirm", false);
            if (!confirm)
            {
                return std::unexpected(make_invalid_params("index action=\"embed_purge\": `confirm` must be a boolean"));
            }
            request.confirm = *confirm;
            auto models = optional_field<std::vector<std::string>>(arguments, "models", {});
            if (!models)
            {
                return std::unexpected(make_invalid_params("index action=\"embed_purge\": `models` must be an array of model names"));
            }
            request.models = std::move(*models);
            if (arguments.contains("expectedCount"))
            {
                if (!arguments.at("expectedCount").is_number_integer())
                {
                    return std::unexpected(make_invalid_params("index action=\"embed_purge\": `expectedCount` must be an integer"));
                }
                request.expected_count = arguments.at("expectedCount").get<std::int64_t>();
            }
            auto purged = embed_purge_json(deps, request);
            if (!purged)
            {
                return std::unexpected(std::move(purged).error());
            }
            const std::string models_text = purged->at("models").dump();
            const std::string count_text = std::to_string(purged->value("count", std::int64_t{0}));
            std::string summary;
            if (purged->value("deleted", false))
            {
                summary = "purged " + count_text + " embedding row(s) of " + models_text + "; kept model " + purged->value("keepModel", std::string{});
            }
            else
            {
                summary = "dry run, nothing deleted: " + count_text + " row(s) of other model(s) " + models_text + " (current model " +
                    purged->value("keepModel", std::string{}) + " is kept; backfill " +
                    (purged->value("backfillComplete", false) ? std::string("complete") : std::string("NOT complete, so a confirmed purge is refused until it is")) +
                    "). To delete them: index(action=\"embed_purge\", confirm=true, models=" + models_text + ", expectedCount=" + count_text + ")";
            }
            return tool_result(summary, std::move(*purged));
        }

        // The EXPLICIT
        // blob reclaim step for partial (declarations-only) files. Never
        // called by index_file, a directory job or auto-repair. A dry run
        // unless confirm=true with expectedCount equal to the current
        // candidate count; a confirmed run reclaims in bounded batches, each
        // one WriteQueue job = one find + one reclaim_blob_content
        // transaction (whose NOT EXISTS guard stays the safety net), and
        // never reclaims more than the confirmed count.
        inline constexpr std::int64_t kReclaimDefaultBatch = 256;
        inline constexpr std::int64_t kReclaimMaxBatch = 1000;

        std::expected<nlohmann::json, Error> handle_index_reclaim_action(ToolDeps& deps, const nlohmann::json& arguments, const CallContext& context)
        {
            auto repo = invalid_params(require_field<std::string>(arguments, "repo"), "index action=\"reclaim\" requires a string `repo` argument");
            if (!repo)
            {
                return std::unexpected(std::move(repo).error());
            }
            if (!Storage::parse_canonical_repo(*repo))
            {
                return std::unexpected(make_invalid_params(
                    "index action=\"reclaim\": `repo` must be the canonical \"workspace_slug/repo_key\" (got \"" + *repo + "\")"));
            }
            auto confirm = optional_field<bool>(arguments, "confirm", false);
            if (!confirm)
            {
                return std::unexpected(make_invalid_params("index action=\"reclaim\": `confirm` must be a boolean"));
            }
            std::optional<std::int64_t> expected_count;
            if (arguments.contains("expectedCount"))
            {
                if (!arguments.at("expectedCount").is_number_integer())
                {
                    return std::unexpected(make_invalid_params("index action=\"reclaim\": `expectedCount` must be an integer"));
                }
                expected_count = arguments.at("expectedCount").get<std::int64_t>();
            }
            std::int64_t batch_size = kReclaimDefaultBatch;
            if (arguments.contains("batchSize"))
            {
                const auto& raw = arguments.at("batchSize");
                if (!raw.is_number_integer() || raw.get<std::int64_t>() < 1 || raw.get<std::int64_t>() > kReclaimMaxBatch)
                {
                    return std::unexpected(make_invalid_params(
                        "index action=\"reclaim\": `batchSize` must be an integer from 1 to " + std::to_string(kReclaimMaxBatch)));
                }
                batch_size = raw.get<std::int64_t>();
            }

            // Maintainer in the repo's own workspace over HTTP (a no-op on
            // stdio); deliberately NOT resolve_repo_argument -- a reclaim
            // never creates a workspace as a side effect.
            if (auto authorized = authorize_repo_target(deps.db, *repo, context, Storage::Role::Maintainer); !authorized)
            {
                return std::unexpected(std::move(authorized).error());
            }
            auto repo_id = Storage::find_repo_id(deps.db, *repo);
            if (!repo_id)
            {
                return std::unexpected(make_internal_error(repo_id.error().message));
            }
            if (!*repo_id)
            {
                return tool_result(
                    "repo \"" + *repo + "\" is not indexed -- nothing to reclaim",
                    nlohmann::json{{"repo", *repo}, {"dryRun", !*confirm}, {"count", 0}, {"bytes", 0}, {"reclaimed", 0}, {"reclaimedBytes", 0}});
            }

            // A directory index / auto-repair / ingest job of this repo that
            // is queued or running: its counts are in flux, so a confirmed
            // reclaim waits for it (the guard would still keep it safe).
            std::string running_task;
            for (const auto& active : deps.tasks.list_active())
            {
                if ((active.progress.kind == "index" || active.progress.kind == "ingest") && active.progress.repo == *repo)
                {
                    running_task = active.id;
                    break;
                }
            }

            auto summary = Storage::summarize_reclaimable_blobs(deps.db, **repo_id);
            if (!summary)
            {
                return std::unexpected(make_internal_error(summary.error().message));
            }
            const std::string count_text = std::to_string(summary->count);
            const std::string confirm_call =
                "index(action=\"reclaim\", repo=\"" + *repo + "\", confirm=true, expectedCount=" + count_text + ")";

            if (!*confirm)
            {
                nlohmann::json payload{
                    {"repo", *repo},
                    {"dryRun", true},
                    {"count", summary->count},
                    {"bytes", summary->bytes},
                    {"indexJobRunning", running_task.empty() ? nlohmann::json(nullptr) : nlohmann::json(running_task)},
                };
                std::string text = "dry run, nothing changed: " + count_text + " blob(s), " + std::to_string(summary->bytes) +
                    " byte(s) of stored content that only declarations-only (partial) files of " + *repo + " reference";
                if (summary->count > 0)
                {
                    text += ". To reclaim them: " + confirm_call + " (SQLite returns the pages to the OS only on VACUUM)";
                }
                if (!running_task.empty())
                {
                    text += "\nNOTE: index job " + running_task + " is running for this repo; a confirmed reclaim is refused until it finishes";
                }
                return tool_result(text, std::move(payload));
            }

            if (!running_task.empty())
            {
                return std::unexpected(make_invalid_params(
                    "index action=\"reclaim\": index job " + running_task + " is running for repo \"" + *repo +
                    "\" -- wait for it (index(action=\"status\", taskId=\"" + running_task + "\")), then dry-run again"));
            }
            if (!expected_count)
            {
                return std::unexpected(make_invalid_params(
                    "index action=\"reclaim\": confirm=true also needs `expectedCount` (the dry run's count, now " + count_text + "): " +
                    confirm_call));
            }
            if (*expected_count != summary->count)
            {
                return std::unexpected(make_invalid_params(
                    "index action=\"reclaim\": expectedCount " + std::to_string(*expected_count) + " does not match the current " + count_text +
                    " reclaimable blob(s) -- nothing changed; dry-run again, then " + confirm_call));
            }

            struct BatchResult
            {
                std::int64_t count = 0;
                std::int64_t bytes = 0;
            };
            std::int64_t reclaimed = 0;
            std::int64_t reclaimed_bytes = 0;
            std::int64_t batches = 0;
            const std::int64_t target_repo_id = **repo_id;
            while (reclaimed < *expected_count)
            {
                const std::int64_t limit = std::min(batch_size, *expected_count - reclaimed);
                std::expected<BatchResult, Error> batch;
                {
                    // The dispatch_mutex_ is released around
                    // JUST the wait on the WriteQueue job.
                    UnlockForSlowIo unlocked(deps.dispatch_mutex_held_by_caller, deps.note_dispatch_unlocked_ms, deps.dispatch_holder_for_caller);
                    batch = deps.write_queue
                                .submit([target_repo_id, limit](Storage::Database& write_db) -> std::expected<BatchResult, Error> {
                                    auto found = Storage::find_reclaimable_blobs(write_db, target_repo_id, limit);
                                    if (!found)
                                    {
                                        return std::unexpected(found.error());
                                    }
                                    std::vector<std::string> ids;
                                    ids.reserve(found->size());
                                    for (const auto& blob : *found)
                                    {
                                        ids.push_back(blob.blob_id);
                                    }
                                    std::vector<std::string> cleared;
                                    auto count = Storage::reclaim_blob_content(write_db, ids, &cleared);
                                    if (!count)
                                    {
                                        return std::unexpected(count.error());
                                    }
                                    BatchResult result;
                                    result.count = static_cast<std::int64_t>(*count);
                                    for (const auto& blob : *found)
                                    {
                                        if (std::find(cleared.begin(), cleared.end(), blob.blob_id) != cleared.end())
                                        {
                                            result.bytes += blob.byte_len;
                                        }
                                    }
                                    return result;
                                })
                                .get();
                }
                if (!batch)
                {
                    return std::unexpected(make_internal_error(
                        "index action=\"reclaim\": batch " + std::to_string(batches + 1) + " failed after " + std::to_string(reclaimed) +
                        " blob(s) were reclaimed (each batch is one transaction; dry-run to see what is left): " + batch.error().message));
                }
                ++batches;
                reclaimed += batch->count;
                reclaimed_bytes += batch->bytes;
                if (batch->count == 0)
                {
                    break; // nothing left that the guard accepts
                }
            }

            return tool_result(
                "reclaimed " + std::to_string(reclaimed) + " blob(s), " + std::to_string(reclaimed_bytes) + " byte(s) of content in " +
                    std::to_string(batches) + " batch(es) for " + *repo +
                    " (blob rows and byte_len stay; SQLite returns the pages to the OS only on VACUUM)",
                nlohmann::json{
                    {"repo", *repo},
                    {"dryRun", false},
                    {"count", summary->count},
                    {"bytes", summary->bytes},
                    {"reclaimed", reclaimed},
                    {"reclaimedBytes", reclaimed_bytes},
                    {"batches", batches},
                });
        }
    } // namespace

    std::expected<nlohmann::json, Error> start_embed_backfill_json(ToolDeps& deps, int batch_size, std::optional<std::int64_t> creator_principal_id)
    {
        Indexing::EmbedBackfillStartRequest request;
        request.db = &deps.db;
        request.write_queue = &deps.write_queue;
        // The JOB thread's read lock (Server::dispatch_mutex_). The starting
        // counts below run on the dispatching thread, which already holds it.
        request.db_mutex = deps.db_mutex;
        request.provider = provider_snapshot(deps);
        request.registry = &deps.tasks;
        request.creator_principal_id = creator_principal_id;
        request.batch_size = batch_size;
        // Joined by Server::~Server() after task_registry_->request_cancel_all()
        // (the job's cancel token) and BEFORE write_queue_->stop_and_drain(),
        // so the job thread never outlives the WriteQueue/db it points at —
        // the same hand-off build jobs use (BuildJobRegistry.hpp).
        request.track_thread = [](std::jthread thread) { Orchestrator::BuildJobRegistry::instance().track_thread(std::move(thread)); };

        auto started = Indexing::start_embed_backfill(std::move(request));
        if (!started)
        {
            return std::unexpected(embed_error(started.error()));
        }
        return nlohmann::json{
            {"taskId", started->task_id},
            {"alreadyRunning", started->already_running},
            {"job", backfill_snapshot_json(started->snapshot, deps.tasks)},
        };
    }

    std::expected<nlohmann::json, Error> embed_backfill_status_json(ToolDeps& deps)
    {
        auto status = Indexing::read_embed_backfill_status(deps.db, deps.provider, deps.tasks);
        if (!status)
        {
            return std::unexpected(embed_error(status.error()));
        }
        return nlohmann::json{
            {"providerConfigured", status->provider_configured},
            {"model", status->provider_configured ? nlohmann::json(status->model) : nlohmann::json(nullptr)},
            {"representation", status->representation},
            {"pending", status->provider_configured ? pending_counts_json(status->pending) : nlohmann::json(nullptr)},
            {"otherModels", model_rows_json(status->other_model_rows)},
            {"otherModelRowCount", model_rows_total(status->other_model_rows)},
            {"running", status->running},
            {"latest", status->latest ? backfill_snapshot_json(*status->latest, deps.tasks) : nlohmann::json(nullptr)},
        };
    }

    std::expected<nlohmann::json, Error> embed_purge_json(ToolDeps& deps, const Indexing::EmbedPurgeRequest& request)
    {
        // The deletion is a WriteQueue job whose result this call needs:
        // dispatch_mutex_ is released around JUST the wait (the
        // discipline every other .get() in this file follows).
        const Indexing::EmbedPurgeWrite run_write = [&deps](const std::vector<std::string>& models, std::string_view keep_model,
                                                            std::int64_t expected_count) -> std::expected<std::int64_t, Error> {
            const std::string keep(keep_model);
            std::expected<std::int64_t, Error> deleted;
            {
                UnlockForSlowIo unlocked(deps.dispatch_mutex_held_by_caller, deps.note_dispatch_unlocked_ms, deps.dispatch_holder_for_caller);
                deleted = deps.write_queue
                              .submit([&models, &keep, expected_count](Storage::Database& write_db) {
                                  return Storage::purge_embeddings_for_models(write_db, models, keep, expected_count);
                              })
                              .get();
            }
            return deleted;
        };
        auto plan = Indexing::plan_or_run_embed_purge(deps.db, deps.provider, deps.tasks, request, run_write);
        if (!plan)
        {
            return std::unexpected(embed_error(plan.error()));
        }
        return nlohmann::json{
            {"deleted", plan->deleted},
            {"dryRun", !request.confirm},
            {"keepModel", plan->keep_model},
            {"models", plan->models},
            {"count", plan->count},
            {"backfillComplete", plan->backfill_complete},
            {"pending", pending_counts_json(plan->pending)},
        };
    }

    void register_index_tools(std::vector<Server::Tool>& tools)
    {
        static const nlohmann::json language = [] {
            nlohmann::json names = nlohmann::json::array();
            for (const auto& spec : Parsing::Languages::all())
            {
                names.push_back(std::string(spec.name));
            }
            return nlohmann::json{{"type", "string"}, {"enum", names}};
        }();

        // ONE `index` tool for
        // everything that mutates or inspects the index — 4 former tools
        // (index, index_directory, forget_file, task_status) + the two
        // new freshness actions, one description block, one tool-listing
        // token cost. Floor Viewer (status/cancel/stale are reads); the
        // writes carry their own ToolAction floors below.
        // `parse` stays a separate,
        // stateless debug tool — folding it in would blur "this tool
        // mutates the index." The action order here is the vocabulary
        // order every dispatcher error message lists.
        std::vector<Server::ToolAction> index_actions{
            Server::ToolAction{.name = "file", .min_role = Storage::Role::Contributor, .handler = handle_index_file_action},
            Server::ToolAction{
                .name = "directory",
                .min_role = Storage::Role::Contributor,
                // The refusal, as data: the server does not walk its own
                // filesystem on a network caller's behalf.
                .stdio_only = true,
                .stdio_only_hint = "use kaarne-index to upload this directory instead",
                .handler = handle_index_directory_action},
            Server::ToolAction{.name = "status", .handler = handle_index_status_action},
            Server::ToolAction{.name = "cancel", .handler = handle_index_cancel_action},
            Server::ToolAction{.name = "forget", .min_role = Storage::Role::Maintainer, .handler = handle_index_forget_action},
            Server::ToolAction{.name = "dirty", .min_role = Storage::Role::Contributor, .handler = handle_index_dirty_action},
            Server::ToolAction{.name = "stale", .handler = handle_index_stale_action},
            // whole-index embed backfill (start), its status
            // read, and the purge of other-model rows (a deletion:
            // Maintainer, and a dry run unless confirm=true with the exact
            // models and count).
            Server::ToolAction{.name = "embed", .min_role = Storage::Role::Contributor, .handler = handle_index_embed_action},
            Server::ToolAction{.name = "embed_status", .handler = handle_index_embed_status_action},
            Server::ToolAction{.name = "embed_purge", .min_role = Storage::Role::Maintainer, .handler = handle_index_embed_purge_action},
            // The explicit blob reclaim for
            // partial files -- a deletion of stored bytes, so Maintainer, and
            // a dry run unless confirm=true with the exact expectedCount.
            Server::ToolAction{.name = "reclaim", .min_role = Storage::Role::Maintainer, .handler = handle_index_reclaim_action},
        };

        tools.push_back(Server::Tool{
            .name = "index",
            .description = "Kaarne's index tool — every way the stored index is written, repaired, or checked, dispatched by `action`. action=\"file\": parses `content` and persists one file (blob, symbols, containment edges); unsupported types are stored as plain text rather than rejected; requires `path`, `content`, `repo`. action=\"directory\": walks `path` recursively in the background and indexes files — git-aware ignore rules (real .gitignore semantics when available, built-in exclusion fallback flagged in `warnings`), `include` for exact-path overrides (never a pattern), deletion detection for previously-indexed files gone from disk; `extension` narrows the walk to exactly one extension (e.g. \".gd\", must start with a dot) and requires a matching `language` if given; omit `extension` to walk every file instead, inferring each file's own language individually (unsupported types stored as plain text, like action=\"file\") — deletion detection stays scoped per detected extension either way, never one flat \"everything not seen this walk is deleted\" pass; returns a `taskId` immediately; requires `path`, `repo`; stdio-only (over HTTP use kaarne-index to upload instead). Onboarding guards: `dryRun=true` previews instead of indexing — returns {filesFound, filesToRemove, topExtensions[{extension,count}], warnings, wouldRegister{workspace,repoKey,workspaceExists,repoExists}, maxDepth, deepestLevel, depthHistogram, walkBudget, confirmLargeRequired} and queues NO job and creates NO workspace/repo row (use it before registering an unfamiliar directory, and show the user the count); `maxDepth` (integer 0 up to the index_max_depth setting, default 32) caps how many directory levels below `path` are walked (0 = only files directly in `path`) — a repo not yet indexed is unbounded when git answered and defaults to 5 for the heuristic (no-git) walk, an already-indexed repo to unlimited, and a truncated walk adds a `depth_capped` warning (files deeper than the cap are never treated as deleted); one walk visits at most index_walk_budget_entries (default 200000) directory entries, then stops with a `walk_budget_exceeded` warning and no deletion detection; a dry run also reports `deepestLevel`, `depthHistogram[{level,count}]` and `walkBudget{limit,visited,exceeded}`; above 20 000 files the real call is REFUSED with nothing queued — ask the user, then repeat with `confirmLarge=true`. Index config (S2): `exclude` (globs: `*`, `**`, `?` on '/' repo-relative paths; no '/' = file name anywhere) and `excludeExtensions` ([\".uid\",\".import\"]) filter the walk (an `include` still wins); precedence arguments > `<repo>/.kaarne/index.json` > defaults (Godot preset: .uid/.import when a project.godot is under the root); the FIRST real index of a repo writes that index.json from this call's arguments unless it exists (never a dry run); the dry run reports `config` (file, preset, each value + source), `excluded{dotfiles,byExtension,byGlob,nested}` and `deniedSecrets{count,paths}`. Nested git repositories (S1: submodules, nested clones, worktrees of other repos under `path`): `nested` = one mode for every one (\"exclude\"|\"partial\"|\"full\") or an object {\"<repo-relative path>\": \"<mode>\" | {\"mode\":\"link\",\"repo\":\"ws/key\"}}; exclude = leave its files out, full = index them as part of this repo, link = leave them out because the named, already-indexed repo holds them (nested_link_target_unknown if that repo does not exist), partial = declarations-only: the boundary's code files are indexed inside this repo (no new repo row) keeping symbols (signature + location), containment, base-class (inherits) edges and include links, but NO file content, lines, embeddings, call edges or imports edges, and its non-code files (text, markdown, images, fonts) are skipped — your own code still gets resolved call edges INTO the vendor symbols, search/graph hits mark them [PARTIAL], a stale check still works, and switching to full later (an explicit nested=full) restores everything; switching a full-indexed boundary to partial rewrites symbols but does NOT shrink the database (blob content is reclaimed only by the explicit action=\"reclaim\" below, never automatically); the dry run reports filesDeclarations/filesSkippedNonCode for each partial boundary; precedence argument > index.json `nested`/`nestedDefault` > default (exclude for a repo not yet indexed, full for an indexed one); the dry run lists `nestedRepos[{path,kind,fileCount,url,mode,modeSource,filesIncluded,linkRepo?,linkResolved?}]`, `nestedDefault`, `nestedDefaultSource` and `modeHelp` (one sentence per mode, to read to the owner before choosing); only top-level boundaries are listed (one nested inside another follows it); Registered child roots: the folder of every OTHER registered repo under `path` is left out by default (it is its own repo; indexing it here too would store its files twice) -- the dry run lists `registeredChildRoots[{path,repo,files,mode,modeSource,rowsToRemove}]`, `filesToRemoveRegisteredChildRoot` and `excluded.registeredChildRoots`; rows this repo already stores under such a folder are removed on the next real run (deletion detection); set {\"<path>\":\"full\"} in .kaarne/index.json `nested` to index one here on purpose; files of a boundary that stops being `full`/`partial` are removed on the next real run (a `partial` boundary keeps its code files and drops the rest). A nested boundary left at the built-in default `full` that the database already holds as declarations-only (previously partial) gets a dry-run `nested_default_full_was_partial` warning (also in `nestedDefaultFullWasPartial[{path,files,capped}]`): the next real run would newly index its text files and bodies — pass nested={\"<path>\":\"partial\"} or set it in .kaarne/index.json if that is not intended. Top-level `depth` (\"full\" default | \"declarations\", S8 follow-up): \"declarations\" indexes the WHOLE walked root declarations-only, exactly like a partial boundary (code files keep symbols/signatures/locations, containment, inherits edges and include links; NO content, lines, embeddings, call or imports edges; text, markdown and other non-code files are skipped) — meant for a standalone shared-library repo (e.g. godot-cpp) indexed once and linked from projects; precedence argument > .kaarne/index.json `depth` > default full (the first real index writes the choice to index.json like the other settings); an explicit nested `full` boundary inside is still indexed in full; an unchanged file is a cache hit, switching back to `full` restores content, auto-repair never re-reads an edited declarations file in full; any other value is refused; the dry run reports `depth{value,source,filesDeclarations,filesSkippedNonCode}` and `config.depth`; the CLI is `kaarne-index --depth declarations`. Never indexed by any action, whatever `include`, index.json or git say: a path with a dot-prefixed component (include_refused_dotfile) and the secrets denylist (.env*, keys/certs, id_rsa*, credentials*, secrets.*, *.token, daemon.json, token-bearing config.json/settings.json/*.local.json). action=\"status\": polls a background job by `taskId` (status working/completed/completed_with_warnings/completed_with_errors/failed/cancelled, per-file progress, bounded warning/error samples). action=\"cancel\": requests cooperative, file-granular cancellation of a job by `taskId` — the worker finishes its current file then stops, so the partial index stays consistent; restricted to the job's creator or the operator. action=\"forget\": un-indexes one exact `path` under `repo` (current symbols removed, history kept; idempotent — an un-indexed path reports removed=false). action=\"dirty\": records `path` in the dirty set — a cheap post-edit mark meaning \"changed on disk, re-index me later\"; the owning repo is inferred from the tracked path (`repo` not needed); an untracked path marks nothing (marked=false); drained by any full directory index of that repo, or by auto-repair when enabled. action=\"stale\": the freshness check — compares every tracked file's on-disk stat against the index for an optional `repo` (canonical \"workspace_slug/repo_key\") or `workspace` scope (both omitted = everything), reporting changed/missing/unverifiable per repo; repair is action=\"directory\". action=\"embed\": starts ONE background job that embeds every symbol, memory and plan/task row that has no vector for the CURRENT embedding model (needs a configured provider), in batches of `batchSize` (default 32, max 256); each batch is one provider call and one transaction, so a failure never leaves part of a batch; returns a `taskId` (an already-running backfill returns its own id); progress per owner kind via action=\"status\", stop via action=\"cancel\" (on a batch boundary); starting again resumes and never duplicates. action=\"embed_status\": the current model, rows still pending for it per owner kind, rows that exist for OTHER models (`otherModels`, e.g. after a model change) and the latest backfill. action=\"embed_purge\": deletes other-model rows only on explicit confirmation: without confirm=true it is a dry run listing the models and row count; with confirm=true it also needs `models` (those model names) and `expectedCount` (their current row count), and it refuses while a backfill runs or anything is still pending for the current model; the current model's rows are never deleted. action=\"reclaim\" (S8): gives back the stored bytes of blobs that only declarations-only (partial) files of `repo` reference (current blob or version trail) and that no other-mode file anywhere still needs; without confirm=true it is a dry run returning `count` and `bytes`; with confirm=true it also needs `expectedCount` (the current count) and reclaims in batches of `batchSize` (default 256, max 1000), one transaction each, returning `reclaimed`/`reclaimedBytes`; refused while an index job of that repo runs (names its taskId); idempotent; blob rows stay, SQLite returns pages only on VACUUM. `repo` is required for file/directory/forget/reclaim: the canonical \"workspace_slug/repo_key\" (e.g. \"main/my-repo\") — over stdio the named workspace (and for directory, the repo row) is created automatically; over HTTP both must already exist (see `--add-workspace`/`--assign-repo`). Roles: file/directory/dirty/embed need Contributor, forget/embed_purge/reclaim need Maintainer, status/cancel/stale/embed_status need Viewer (cancel additionally creator-or-operator).",
            .input_schema = nlohmann::json{
                {"type", "object"},
                {"properties", nlohmann::json{
                    {"action", nlohmann::json{{"type", "string"}, {"enum", nlohmann::json::array({"file", "directory", "status", "cancel", "forget", "dirty", "stale", "embed", "embed_status", "embed_purge", "reclaim"})}}},
                    {"path", nlohmann::json{{"type", "string"}}},
                    {"content", nlohmann::json{{"type", "string"}}},
                    {"extension", nlohmann::json{{"type", "string"}}},
                    {"language", language},
                    {"repo", nlohmann::json{{"type", "string"}}},
                    {"workspace", nlohmann::json{{"type", "string"}}},
                    {"include", nlohmann::json{{"type", "array"}, {"items", nlohmann::json{{"type", "string"}}}}},
                    {"exclude", nlohmann::json{{"type", "array"}, {"items", nlohmann::json{{"type", "string"}}}}},
                    {"excludeExtensions", nlohmann::json{{"type", "array"}, {"items", nlohmann::json{{"type", "string"}}}}},
                    {"nested", nlohmann::json{{"type", nlohmann::json::array({"string", "object"})}}},
                    {"depth", nlohmann::json{{"type", "string"}, {"enum", nlohmann::json::array({"full", "declarations"})}}},
                    {"taskId", nlohmann::json{{"type", "string"}}},
                    {"dryRun", nlohmann::json{{"type", "boolean"}}},
                    {"maxDepth", nlohmann::json{{"type", "integer"}, {"minimum", 0}}},
                    {"confirmLarge", nlohmann::json{{"type", "boolean"}}},
                    {"batchSize", nlohmann::json{{"type", "integer"}}},
                    {"confirm", nlohmann::json{{"type", "boolean"}}},
                    {"models", nlohmann::json{{"type", "array"}, {"items", nlohmann::json{{"type", "string"}}}}},
                    {"expectedCount", nlohmann::json{{"type", "integer"}}},
                }},
                {"required", nlohmann::json::array({"action"})},
            },
            .handler = Server::make_action_dispatcher("index", index_actions),
            .min_role = Storage::Role::Viewer,
            .actions = std::move(index_actions),
        });
    }
} // namespace kaarne::Mcp::Tools
