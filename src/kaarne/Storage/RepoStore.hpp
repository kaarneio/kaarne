// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// The dashboard's per-repo queries — list-with-stats,
// the paginated flat file list, relabel, and detach. Split into its own
// file rather than grown onto WorkspaceStore (which owns
// workspace/membership state; a repo's stat columns are a different
// concern that pulls in file/symbol/embedding tables WorkspaceStore never
// touches). Storage stays JSON-free; ApiRoutes.cpp shapes the wire.

#include "kaarne/Discovery/GitDiscovery.hpp"
#include "kaarne/Error.hpp"
#include "kaarne/Storage/Database.hpp"
#include "kaarne/Storage/Statement.hpp"

#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace kaarne::Storage
{
    // One row of GET /api/workspaces/:slug/repos (web/mock/repos__*.json's
    // stat columns, counted live). `embedded_symbol_count` counts DISTINCT
    // symbols with at least one embedding row — a symbol embedded under
    // two models is still one covered symbol. `last_indexed_at` is the
    // newest file_state.indexed_at across the repo's files ("" = nothing
    // indexed yet); the mock's lastIngest.by (who did it) has no storage
    // anywhere — Kaarne has never recorded indexing authorship — so the API
    // layer reports that field null rather than inventing it.
    struct RepoSummary
    {
        std::int64_t repo_id{};
        std::string root_path;
        std::string label; // empty when the repo has none
        std::int64_t file_count{};
        std::int64_t symbol_count{};
        std::int64_t distinct_blob_count{};
        std::int64_t embedded_symbol_count{};
        std::string last_indexed_at;
        // SUM(file_state.line_count) over the
        // repo's files; nullopt while NO file has a count (every row NULL --
        // nothing indexed since v99, or only binary files): "unknown", never 0.
        std::optional<std::int64_t> lines;
        // The content-profile columns (schema v146), verbatim -- the detector's cached
        // guess (JSON text, Build::ContentProfile) and the profile a Maintainer set by hand ("code" | "documents"). Empty =
        // NULL: never guessed / not set. Storage never parses the JSON.
        std::string content_profile_json;
        std::string content_profile_override;
    };

    // `workspace_id` given: that workspace's repos. nullopt: the
    // UNASSIGNED list (workspace_id IS NULL) — Screen 3's detach target
    // (GET /api/repos?workspace=none). Ordered by root_path.
    [[nodiscard]] std::expected<std::vector<RepoSummary>, Error> list_repos(
        Database& db, std::optional<std::int64_t> workspace_id);

    // One repo by id, regardless of workspace — PATCH /api/repos/:id's
    // read-back. nullopt = no such repo.
    [[nodiscard]] std::expected<std::optional<RepoSummary>, Error> find_repo_summary(Database& db, std::int64_t repo_id);

    // The two PATCH mutations. Each returns false (not an error) for an
    // unknown repo_id. Detach sets workspace_id = NULL — the repo and its
    // indexed content survive, it just stops belonging to a workspace
    // (re-adopt later via assign_repo).
    [[nodiscard]] std::expected<bool, Error> set_repo_label(Database& db, std::int64_t repo_id, std::string_view label);
    [[nodiscard]] std::expected<bool, Error> detach_repo(Database& db, std::int64_t repo_id);

    // GET /api/repos/:id/files — the flat, paginated path list (the honest
    // substitute for a file tree, per the mock's own comment). `filter`,
    // when non-empty, is a case-insensitive substring match on the path
    // (LIKE-escaped — a literal % or _ in the filter matches itself).
    // `total` counts the FILTERED set, matching web/api.js's mock
    // behavior. Pages are 1-based; an out-of-range page just returns an
    // empty `paths`, not an error.
    struct RepoFilePage
    {
        std::int64_t total{};
        std::vector<std::string> paths;
    };
    [[nodiscard]] std::expected<RepoFilePage, Error> list_repo_files(
        Database& db, std::int64_t repo_id, std::string_view filter, int page, int page_size);

    // Where this repo lives on THIS machine — nullopt for a repo
    // never locally directory-indexed (e.g. one a teammate ingested).
    // The set-on-first / must-match-after policy is the index tool's
    // (the storage layer just reads and writes the column); paths in
    // file/symbol tables are relative to this root from v20 on.
    [[nodiscard]] std::expected<std::optional<std::string>, Error> repo_local_root(Database& db, std::int64_t repo_id);
    [[nodiscard]] std::expected<void, Error> set_repo_local_root(Database& db, std::int64_t repo_id, std::string_view local_root);

    // The prefix update.
    //
    // rebase_path_prefix: `path` with its leading `old_prefix` replaced by
    // `new_prefix`, or nullopt when `path` is not `old_prefix` itself or a
    // path under it. '\\' and '/' are the same separator; a trailing one on
    // either prefix is ignored; the match is component-wise ("D:/a" is not a
    // prefix of "D:/ab") and, on Windows, ASCII case-insensitive (NTFS). Only
    // the prefix text changes: the rest of `path` is kept byte for byte, and
    // the new prefix is written with the separator `path` itself uses (a
    // stored "D:\\x\\y" stays backslashed).
    [[nodiscard]] std::optional<std::string> rebase_path_prefix(std::string_view path, std::string_view old_prefix, std::string_view new_prefix);

    // Every repo whose local_root is `old_prefix` or lies under it, with the
    // local_root it reads once the prefix is replaced, in repo_id order.
    struct LocalRootRebase
    {
        std::int64_t repo_id{};
        std::string root_path;
        std::string old_local_root;
        std::string new_local_root;
    };
    [[nodiscard]] std::expected<std::vector<LocalRootRebase>, Error> list_local_root_rebases(
        Database& db, std::string_view old_prefix, std::string_view new_prefix);
    // Compare-and-set: local_root = `new_local_root` only while it still reads
    // `old_local_root`. false = the row moved on (or is gone); nothing written.
    [[nodiscard]] std::expected<bool, Error> rebase_repo_local_root(
        Database& db, std::int64_t repo_id, std::string_view old_local_root, std::string_view new_local_root);

    // The repo row caches the resolved profile. `kaarne::Build::BuildProfileDetector.cpp`'s own
    // resolve_and_cache_build_profile is the only real writer, and the
    // only real reader on a cache hit — these two are plain get/set on
    // the nullable `repo.build_profile_json` TEXT column (schema v60),
    // same JSON-free discipline as everything else in this file: the raw
    // text passes through verbatim, never parsed here. nullopt = no
    // profile resolved/cached for this repo yet (a repo that was never
    // locally provisioned, or predates this migration).
    [[nodiscard]] std::expected<std::optional<std::string>, Error> repo_build_profile_json(Database& db, std::int64_t repo_id);
    [[nodiscard]] std::expected<void, Error> set_repo_build_profile_json(Database& db, std::int64_t repo_id, std::string_view json_text);

    // The guess is written by
    // Build::refresh_content_profile when an index run ends (RepoStore keeps the JSON text verbatim). The override is
    // "code" | "documents" or nullopt (back to the guess); any other text is an InvalidParams-style error and writes
    // nothing. false = no such repo. Launch, worktree, gate, merge and index never read either column.
    [[nodiscard]] std::expected<void, Error> set_repo_content_profile_json(Database& db, std::int64_t repo_id, std::string_view json_text);
    [[nodiscard]] std::expected<bool, Error> set_repo_content_profile_override(
        Database& db, std::int64_t repo_id, std::optional<std::string_view> profile);

    // The repos whose content-profile guess was never written (NULL), with their local_root ("" = none on this machine),
    // in repo_id order -- what the daemon's background fill walks.
    struct RepoWithoutContentProfile
    {
        std::int64_t repo_id{};
        std::string local_root;
    };
    [[nodiscard]] std::expected<std::vector<RepoWithoutContentProfile>, Error> list_repos_without_content_profile(Database& db);

    // The launch route's own no-repo-given fallback (a session spawned into the OS home directory has no
    // project context — a workspace that HAS locally-present repos should
    // default into one of them, not into C:\Users\<name>). Lowest repo_id
    // with a non-empty local_root in this workspace; nullopt when none
    // qualifies (then, and only then, the home-dir fallback is honest).
    struct RepoIdAndRoot
    {
        std::int64_t repo_id{};
        std::string local_root;
    };
    [[nodiscard]] std::expected<std::optional<RepoIdAndRoot>, Error> first_repo_with_local_root(
        Database& db, std::int64_t workspace_id);

    // Repo identity: resolves an arbitrary
    // filesystem `path` (a repo's own local_root, or ANY OTHER checkout
    // of it — a `git worktree`-linked one included) back to the repo_id
    // it belongs to, without ever registering a new repo row. Two tiers,
    // cheapest first:
    //   1. Exact match or containment against a repo's recorded
    //      local_root (`path == local_root` or `repo_relative_path`
    //      resolves) — no git call, covers the overwhelming common case
    //      (the main checkout, or any path already understood to be
    //      "under" it). With nested roots (a library registered inside a
    //      parent repo's tree) the LONGEST containing local_root wins, so
    //      the child is never shadowed by an earlier-registered parent.
    //   2. The same place in another checkout of the same repository (a
    //      `git worktree`-linked one included).
    //      T_p = git top level of `path`, T_c = git top
    //      level of a candidate's local_root, R = local_root relative to
    //      T_c. `path` belongs to the candidate only when both share one
    //      git common dir AND `path` lies at or under T_p/R; the LONGEST
    //      R wins. Sharing a repository alone is not enough: a repo
    //      registered at a subfolder (C:/Projects/Vault/<folder>) does not own
    //      the checkout's top level or its sibling folders, and a
    //      worktree's root belongs to the repo registered at the main
    //      checkout's root, not to the lowest-id per-folder repo. Same
    //      "root == git top level" rule as Worktree.cpp's reaper.
    // nullopt when neither tier matches any repo with a recorded
    // local_root — an honest "not found," never a reason to create one;
    // this function only ever reads.
    [[nodiscard]] std::expected<std::optional<std::int64_t>, Error> find_repo_id_for_path(Database& db, std::string_view path);

    // The two primitives tier 2 above (and the index tool's
    // walk check) share. checkout_position_remainder: `position` relative
    // to `root_position`, both checkout-relative ("" = the top level,
    // forward slashes) -- "" when equal, the rest when strictly under,
    // nullopt otherwise (a sibling prefix such as "web2" vs "web" is not
    // under; case-sensitive, like tier 1). checkout_position_of_path:
    // Discovery::git_checkout_position of `path`'s nearest existing
    // directory, its prefix extended by the remaining (file or not yet
    // existing) components; nullopt outside a git working tree.
    [[nodiscard]] std::optional<std::string> checkout_position_remainder(std::string_view position, std::string_view root_position);
    [[nodiscard]] std::optional<Discovery::CheckoutPosition> checkout_position_of_path(std::string_view path);

    // GET /api/graph's level=symbol drill-in
    // takes a bare `file` id and needs the OWNING repo to check it against
    // the calling principal's visible_repo_ids before honoring the
    // request — a file always belongs to exactly one repo (file.repo_id
    // NOT NULL), so this is a plain lookup, never ambiguous the way a
    // path-based resolution can be. nullopt for an unknown file_id — an
    // honest "not found," not an error.
    [[nodiscard]] std::expected<std::optional<std::int64_t>, Error> find_repo_id_for_file_id(Database& db, std::int64_t file_id);

    // A [kaarne:file/...] mention token's own
    // disambiguation need: root_path is repo's own UNIQUE canonical
    // "workspace_slug/repo_key" string or a raw legacy
    // path, never ambiguous the way a bare repo KEY with the workspace
    // prefix stripped (GET /api/search's own display convention) would
    // be. An exact match, same query shape EntityResolve.cpp's own
    // resolve_entity_ids already uses inline — exported here so a second
    // caller (the mention-expansion route) doesn't need its own copy.
    // nullopt for no match — an honest "not found," not an error; the
    // caller still owns checking the result against visible_repo_ids
    // before trusting it (this function does no visibility scoping of
    // its own, same division of labor as find_repo_id_for_file_id).
    [[nodiscard]] std::expected<std::optional<std::int64_t>, Error> find_repo_id_by_root_path(Database& db, std::string_view root_path);

    // The Code group overview's stat tiles, real instead of the earlier
    // "mock — no backing feature yet" rows. v1 scope, stated plainly: language breakdown and
    // parse-health are cheap (both already-stored columns, one grouped
    // query) and shipped here; LOC is deliberately NOT — no line-count
    // column exists anywhere (file_state stores byte `size`, not lines),
    // so an honest LOC needs either a schema addition (capturing it at
    // index time, where IndexFile.cpp already holds the content) or an
    // on-demand full-content read per file. Both are real decisions with
    // real cost, not a one-line addition to this query — estimating LOC
    // from byte size would be exactly the kind of fabricated-not-honest
    // number the codebase's own "no invented data" rule exists to forbid.
    struct LanguageCount
    {
        std::string language; // "" = unclassified/unknown
        std::int64_t files{};
    };
    struct CodeStats
    {
        std::int64_t total_files{};
        std::int64_t healthy_files{}; // parse_had_error = 0 OR NULL (never analyzed isn't "unhealthy")
        std::vector<LanguageCount> by_language; // files DESC
    };
    [[nodiscard]] std::expected<CodeStats, Error> code_stats(Database& db, std::int64_t workspace_id);

    // The file tree: every tracked path in one answer, sorted —
    // paths only, no content, one query. The tree view can't build itself
    // from 50-row fragments; a paths-only complete list is bytes-cheap
    // even for large repos (it's the same data `git ls-files` prints).
    [[nodiscard]] std::expected<std::vector<std::string>, Error> list_repo_file_paths(Database& db, std::int64_t repo_id);

    // path -> file_state.line_count for every
    // file of the repo that HAS a count, ordered by path. A file with a NULL
    // count (binary, or not re-indexed since v99) is absent, never 0 -- the
    // map is sparse like backlink_counts.
    [[nodiscard]] std::expected<std::vector<std::pair<std::string, std::int64_t>>, Error> repo_file_line_counts(
        Database& db, std::int64_t repo_id);

    // Reads moved from
    // Mcp/Tools/ToolsMemory.cpp.
    //
    // "SELECT root_path FROM repo WHERE repo_id = ?" prepared and bound; the
    // caller steps it and holds it (its read cursor) exactly as long as it
    // would hold an inline statement.
    [[nodiscard]] std::expected<Statement, Error> prepare_repo_root_path_query(Database& db, std::int64_t repo_id);

    // The cwd-scope memo's fingerprint of every repo registration:
    // "<count>#<repo_id:root_path:workspace_id:local_root:repo_key:slug|...>"
    // in repo_id order; "" when the aggregate returns no row.
    // repo_key and the workspace's live slug are
    // part of it, so a rename_workspace job or a re-key ends a memoized
    // scope at once instead of serving the old name for up to its 60 s TTL.
    [[nodiscard]] std::expected<std::string, Error> repo_registration_fingerprint(Database& db);

    // The plan-document file row
    // lookups (the path as written, or with the vault folder's prefix
    // stripped -- the caller strips), first match. nullopt on ANY failure or
    // no row, as both callers treated it.
    //
    // Mcp/DeviceRoutes.cpp's resolve_plan_doc_file: (repo_id, path).
    struct FileRepoPath
    {
        std::int64_t file_id = 0; // filled only by find_file_by_either_path
        std::int64_t repo_id = 0;
        std::string path;
    };
    [[nodiscard]] std::optional<FileRepoPath> find_file_repo_path_by_either_path(Database& db, std::string_view path, std::string_view alternate);
    // Mcp/ApiRoutes.cpp's plan_doc_json: (file_id, repo_id, path).
    [[nodiscard]] std::optional<FileRepoPath> find_file_by_either_path(Database& db, std::string_view path, std::string_view alternate);
} // namespace kaarne::Storage
