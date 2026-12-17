// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// Pulls work-item
// references out of a commit message. PURE: no database, no git; the caller
// resolves each token (plan ordinals through Storage::resolve_plan_ref -- the
// same path the `work` tool takes for plan="44" -- and task/question hex
// through resolve_work_id / resolve_work_id_prefix).
//
// Forms recognised:
//   trailers (authoritative):  `Kaarne-Task: <hex>`  `Kaarne-Plan: <hex|NN>`
//   subject:  `task <8..32 hex>`  `plan <NN>`  `plan <8..32 hex>`  `Doc <NN>`
// A subject like `orchestrator: launch (plan 60 task <8-hex id>, Slice 2)`
// yields both a plan and a task ref.

#include "kaarne/Error.hpp"

#include <cstdint>
#include <deque>
#include <expected>
#include <filesystem>
#include <functional>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <unordered_map>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace kaarne::Storage
{
    enum class CommitRefKind
    {
        Task,
        Plan,
        Question, // reserved: no trailer or subject form produces one yet
    };

    enum class CommitRefSource
    {
        Trailer,
        Subject,
    };

    struct CommitRef
    {
        CommitRefKind kind = CommitRefKind::Task;
        // Lower-cased. A task/question token is 8..32 hex. A plan token is either
        // a plan ordinal (1..4 decimal digits, e.g. "75" -- from `plan 75` or
        // `Doc 75`) or 8..32 hex of a plan id.
        std::string token;
        CommitRefSource source = CommitRefSource::Subject;
    };

    // Trailer refs come first, in body order, then subject refs in subject
    // order; duplicates (same kind + token + source) are dropped. A trailer is
    // authoritative for its kind: when the body carries any `Kaarne-Task:`
    // trailer the subject's `task ...` refs are ignored (likewise plan).
    [[nodiscard]] std::vector<CommitRef> parse_commit_refs(std::string_view subject, std::string_view body);

    [[nodiscard]] std::string_view to_string(CommitRefKind kind) noexcept;
    [[nodiscard]] std::string_view to_string(CommitRefSource source) noexcept;

    class Database;

    // ======================================================================
    // The "why does this code exist" trail.
    // JSON-free (Storage stays JSON-free); the Mcp layer serializes it to this
    // contract:
    //   {root:{kind,id}, direction, nodes:[{id,kind,title,subtitle,status,href,
    //    stale}], edges:[{src,dst,kind,basis,source}], truncated:{kind:n},
    //    warnings:[...]}
    // Node ids are "<kind>:<id>" -- a commit's id is its 8-hex abbreviation,
    // a ruling is "memory:<memory_id>" with kind "ruling", everything else the
    // full row id. Edge basis: "stored" (a row says so), "derived" (computed
    // from git or from ids in commit text), "heuristic" (a guess: worked_in).
    // ======================================================================

    struct TrailNode
    {
        std::string id;
        std::string kind;
        std::string title;
        std::string subtitle;
        std::optional<std::string> status;
        std::optional<std::string> href;
        bool stale = false;
    };

    struct TrailEdge
    {
        std::string src;
        std::string dst;
        std::string kind;
        std::string basis; // stored | derived | heuristic
        std::string source;
    };

    struct ProvenanceTrail
    {
        std::string root_kind = "symbol";
        std::string root_id;
        std::string direction = "why";
        std::vector<TrailNode> nodes;
        std::vector<TrailEdge> edges;
        // Per node kind: how many were left out by a cap (0 = none). Keys are
        // node kinds so a client can put "+N more" in that kind's column.
        std::map<std::string, std::int64_t> truncated;
        std::vector<std::string> warnings;
    };

    // Either `symbol_id`, or `path` + `line` (the tightest symbol containing
    // that line -- walk_graph's rule), optionally narrowed to `repo_id`.
    struct TrailQuery
    {
        std::optional<std::string> symbol_id;
        std::optional<std::string> path;
        std::optional<std::uint32_t> line;
        std::optional<std::int64_t> repo_id;
    };

    struct TrailCaps
    {
        int commits = 20;           // shown; the newest, plus always the oldest (the commit that wrote it)
        int commit_scan = 200;      // git log -n; reaching it adds a warning
        int questions_per_plan = 3; // ranked: mentions the symbol/file, answered, ordinal
        int rulings_per_question = 2;
        int sessions_per_task = 5;
        int results_per_commit = 3; // gate attestations, and separately build jobs
        int callers = 8;
        int git_timeout_ms = 10000;
        // caused_trail only. `commits` above is its total cap too.
        int tasks = 12;            // ranked: stored link, mentions the id, same plan
        int commits_per_task = 5;  // the newest, plus always the oldest
        int commits_per_plan = 8;  // commits citing the anchor plan itself
        int files_per_commit = 6;
        int files = 24;
        int symbols_per_file = 3;
        int symbols = 24;
        int repos = 4;             // checkouts scanned
        int history_scan = 5000;   // git log -n per repo; reaching it adds a warning
    };

    // `git <args>` in `cwd`: {exit code, combined output}, or an Error when git
    // could not run at all / timed out. The CALLER supplies it (Storage never
    // spawns): the Mcp layer passes Orchestrator::run_git_bounded wrapped in an
    // unlock of the dispatch mutex, so git never runs under the DB lock.
    // why_trail calls it at most once, with no statement open.
    using TrailGitRunner = std::function<std::expected<std::pair<int, std::string>, Error>(
        const std::filesystem::path& cwd, const std::vector<std::string>& args, int timeout_ms)>;

    // One record of `git log --format=<kTrailGitFormat>` output.
    struct TrailCommit
    {
        std::string sha; // full, lower-case
        std::string date; // YYYY-MM-DD
        std::string subject;
        std::string body;
    };
    // The --format string why_trail passes; records are -led, fields -ended.
    inline constexpr std::string_view kTrailGitFormat = "%x1e%H%x1f%ad%x1f%s%x1f%b%x1f";
    [[nodiscard]] std::vector<TrailCommit> parse_trail_git_log(std::string_view output);

    // nullopt = no such symbol, or one the viewer cannot see (the two read
    // identically -- a route answers 404). `viewer_principal_id` nullopt = the
    // operator/stdio, unscoped (walk_graph's convention); otherwise the
    // symbol's repo must be in visible_repo_ids and every work row, memory,
    // session, gate and build in the trail is filtered by the same viewer.
    // No local checkout, git missing, or git failing -> the stored part of
    // the trail plus a warning, never an error.
    [[nodiscard]] std::expected<std::optional<ProvenanceTrail>, Error> why_trail(Database& db, const TrailQuery& query,
        std::optional<std::int64_t> viewer_principal_id, const TrailCaps& caps, const TrailGitRunner& run_git);

    // ======================================================================
    // The forward trail "what did this decision
    // cause": question/ruling -> plan -> tasks -> sessions -> commits citing
    // them -> files touched -> symbols the hunks overlap -> gate/build
    // results, task close state, the plan's "Plan shipped" decision. Same
    // ProvenanceTrail contract as why_trail, direction "caused".
    // ======================================================================

    // One commit of a repo's whole history, as the forward trail needs it:
    // `git log --name-status` read once per (checkout, HEAD sha).
    struct HistoryCommit
    {
        std::string sha; // full, lower-case
        std::string date; // YYYY-MM-DD
        std::string subject;
        std::vector<CommitRef> refs; // parse_commit_refs(subject, body); the body itself is not kept
        std::vector<std::pair<char, std::string>> files; // name-status letter, repo-relative path
    };

    struct CommitHistory
    {
        std::vector<HistoryCommit> commits; // newest first
        // ref token -> indices into `commits` (each index once per token).
        std::unordered_map<std::string, std::vector<std::size_t>> by_token;
        // repo-relative path -> index of the newest commit that touched it.
        std::unordered_map<std::string, std::size_t> newest_touch;
        bool scan_capped = false; // the -n cap was reached
    };

    // `git log --no-renames --name-status --format=<kTrailGitFormat>` output ->
    // a CommitHistory (indices built). Records without a 40-hex sha are skipped.
    [[nodiscard]] CommitHistory parse_history_git_log(std::string_view output);

    // One file of one commit's -U0 diff: the new-side line ranges [first,
    // last], and the added lines themselves (trimmed; only lines of >= 12
    // chars, at most kMaxAddedLinesPerFile) -- what lets an OLDER commit's
    // change be found in today's file once later commits moved its lines.
    inline constexpr std::size_t kMaxAddedLinesPerFile = 400;
    struct FileHunks
    {
        std::vector<std::pair<std::int64_t, std::int64_t>> ranges;
        std::vector<std::string> added;
    };
    using CommitHunks = std::unordered_map<std::string, FileHunks>;
    // `git show -U0 --format=%x1e%H <sha>...` output -> sha -> hunks.
    [[nodiscard]] std::unordered_map<std::string, CommitHunks> parse_show_hunks(std::string_view output);

    // The in-memory commit cache (no table, no migration). Its own mutex,
    // held only for a lookup or an insert -- never while git or the DB runs,
    // and nothing else is locked under it (a leaf lock).
    // EVICTION: one history per checkout key -- an entry whose HEAD differs
    // from the one asked for is a miss, and the rebuilt history REPLACES it
    // (a moved HEAD never keeps two). At most `max_repos` checkouts; beyond
    // that the least recently used is evicted. Hunks are immutable per
    // (checkout, sha) and kept in a separate FIFO of at most `max_hunk_commits`.
    class CommitHistoryCache
    {
    public:
        explicit CommitHistoryCache(std::size_t max_repos = 8, std::size_t max_hunk_commits = 256);

        [[nodiscard]] std::shared_ptr<const CommitHistory> find(const std::string& checkout, const std::string& head_sha);
        void put(const std::string& checkout, const std::string& head_sha, std::shared_ptr<const CommitHistory> history);
        [[nodiscard]] std::optional<CommitHunks> find_hunks(const std::string& checkout, const std::string& sha);
        void put_hunks(const std::string& checkout, const std::string& sha, CommitHunks hunks);

        [[nodiscard]] std::size_t size() const;
        [[nodiscard]] std::uint64_t builds() const; // put() calls: one per history parsed
        [[nodiscard]] std::uint64_t hits() const;   // find() calls answered from the cache

    private:
        struct Entry
        {
            std::string checkout;
            std::string head_sha;
            std::shared_ptr<const CommitHistory> history;
        };
        mutable std::mutex mutex_;
        std::size_t max_repos_;
        std::size_t max_hunk_commits_;
        std::list<Entry> entries_; // most recently used first
        std::unordered_map<std::string, CommitHunks> hunks_; // key: checkout + '\n' + sha
        std::deque<std::string> hunk_order_;
        std::uint64_t builds_ = 0;
        std::uint64_t hits_ = 0;
    };

    // The process-wide cache the route and the graph tool share.
    [[nodiscard]] CommitHistoryCache& default_commit_history_cache();

    struct CausedQuery
    {
        std::string kind; // "question" | "memory" | "task" | "plan"
        std::string id;   // the full id, or a prefix of >= 8 hex matching exactly one row of that kind
    };

    // nullopt = no such row, an ambiguous prefix, or a row the viewer cannot
    // see (all read identically -- a route answers 404). Scoping as
    // why_trail. Git calls: per scanned checkout one `rev-parse HEAD`, plus
    // `log` on a cache miss, plus one `show -U0` for hunks not cached yet --
    // each with no statement open. No checkout or no git -> the stored part
    // of the trail plus a warning, never an error. `cache` nullptr = the
    // process-wide default_commit_history_cache().
    [[nodiscard]] std::expected<std::optional<ProvenanceTrail>, Error> caused_trail(Database& db, const CausedQuery& query,
        std::optional<std::int64_t> viewer_principal_id, const TrailCaps& caps, const TrailGitRunner& run_git,
        CommitHistoryCache* cache = nullptr);

    // ======================================================================
    // The code-tree work overlay. For one repo:
    // per file path the commits (citing a task or plan) that touched it, the
    // distinct tasks/plans/rulings behind them, the newest such reference and
    // whether the indexed copy is stale; the same numbers rolled up per
    // directory. Derived on demand from the commit cache (the repo's
    // `git log --name-status`, one read per HEAD) and the work tables; no
    // table. JSON-free like the trails -- the route serializes it.
    //
    // Counting rules (the contract the route documents):
    //  - a commit counts for a file when its message cites (trailer or subject)
    //    a task or plan the viewer can see; a file's `commits` is the number of
    //    such commits that touched it, a directory's the number of DISTINCT
    //    such commits touching any file under it.
    //  - `tasks`: distinct cited tasks. `plans`: distinct plans, cited directly
    //    or the plan a cited task belongs to. `rulings`: distinct ruling
    //    memories (a `produced` link from a question of one of those plans).
    //  - `last_ref`: the newest counted commit; its task if it cites one, else
    //    its plan.
    //  - a path whose newest touch is a deletion is not listed.
    // ======================================================================

    struct OverlayRef
    {
        std::string kind; // "task" | "plan"
        std::string id;
        std::string title;
        std::string sha;  // full
        std::string date; // YYYY-MM-DD
    };

    struct OverlayCounts
    {
        std::int64_t commits = 0;
        std::int64_t tasks = 0;
        std::int64_t plans = 0;
        std::int64_t rulings = 0;
        std::optional<OverlayRef> last_ref;
    };

    struct OverlayFile
    {
        std::string path; // repo-relative, forward slashes
        OverlayCounts counts;
        std::int64_t links = 0; // work_link rows targeting this file (backlink_counts)
        bool stale = false;     // the indexed copy no longer matches the disk
    };

    struct OverlayDirectory
    {
        std::string path; // "" is the repo root
        OverlayCounts counts;
        std::int64_t files = 0;       // listed files under it
        std::int64_t stale_files = 0; // of those, stale
    };

    struct ProvenanceOverlay
    {
        std::int64_t repo_id = 0;
        std::string head_sha;  // "" when no history could be read
        std::string prefix;    // normalized: no leading/trailing slash
        std::vector<OverlayFile> files;       // by path
        std::vector<OverlayDirectory> directories; // by path; the prefix itself and everything below
        std::vector<std::string> warnings;
        double computed_ms = 0; // wall clock of the whole call
        bool history_cached = false; // the commit history came from the cache (warm)
        std::size_t history_commits = 0;
        bool scan_capped = false;
    };

    struct OverlayCaps
    {
        int git_timeout_ms = 10000;
        int history_scan = 5000; // git log -n; reaching it adds a warning
    };

    // nullopt = no such repo, or one the viewer cannot see (read identically --
    // a route answers 404). `viewer_principal_id` nullopt = operator/stdio,
    // unscoped. `prefix` limits files and directories to that directory. No
    // checkout / no git -> an empty overlay plus a warning, never an error.
    // Git calls (no statement open): `rev-parse HEAD`, plus `log` on a cache
    // miss. `cache` nullptr = default_commit_history_cache().
    [[nodiscard]] std::expected<std::optional<ProvenanceOverlay>, Error> provenance_overlay(Database& db, std::int64_t repo_id,
        std::string_view prefix, std::optional<std::int64_t> viewer_principal_id, const OverlayCaps& caps, const TrailGitRunner& run_git,
        CommitHistoryCache* cache = nullptr);

    // ======================================================================
    // Changed and impacted symbols since a ref
    // (the data behind the change-review overlay). For one repo and
    // base..head (head nullopt = the checkout's working tree):
    //  - files: `git diff --no-renames --name-status`, status added |
    //    modified | removed.
    //  - symbols per file: BOTH sides are parsed (tree-sitter, the indexer's
    //    own real-symbol rule) from ONE full-context `git diff` of the file,
    //    because symbol_current holds a single tree -- the indexed checkout --
    //    and so can give neither the base side (removed symbols) nor the head
    //    side when head is a ref. Base and head symbols pair by (kind,
    //    qualified name, header line) and then by (kind, qualified name) in
    //    order; unpaired = removed / added; paired and touched by a changed
    //    line on either side = modified. A modified container holding another
    //    changed symbol is dropped (innermost wins).
    //  - the index is used for identity and callers only: a changed symbol's
    //    symbol_current row (same path, qualified name and kind), and
    //    `impacted` = the callers one `calls` hop upstream (edge_current, the
    //    row or its entity twin), deduplicated, changed symbols excluded,
    //    capped, `test` when the caller's path looks like a test.
    //  - refs per file: tasks/plans cited by the commits of base..head (head
    //    = HEAD for the working tree) that touched it (resolved with
    //    visibility checks); a commit token that resolves to nothing visible is
    //    still listed by token (commit text is readable by anyone who can
    //    read the repo), with an empty id.
    // Every limit is a warning. No diff text is returned. JSON-free.
    // ======================================================================

    struct ChangedSymbol
    {
        std::string name;
        std::string qualified_name;
        std::string kind;
        std::string status; // added | modified | removed
        // Head-side lines for added/modified, base-side for removed.
        std::int64_t start_line = 0;
        std::int64_t end_line = 0;
        // modified only: the base-side lines.
        std::optional<std::pair<std::int64_t, std::int64_t>> base_lines;
        std::int64_t lines_added = 0;   // '+' lines inside the head range
        std::int64_t lines_removed = 0; // '-' lines inside the base range
        std::optional<std::string> symbol_id; // the index's row, when it holds one
    };

    struct ChangeRef
    {
        std::string kind;  // "task" | "plan"
        std::string id;    // "" = the commit's token resolved to nothing the viewer can see
        std::string token; // as written in the commit message
        std::string title;
        std::string sha;   // the newest commit in range citing it (full)
        std::string date;  // YYYY-MM-DD
    };

    struct ChangedFile
    {
        std::string path;   // repo-relative, forward slashes
        std::string status; // added | modified | removed
        // Both sides were parsed; false = listed without symbols (see
        // `symbols_note` and the warnings).
        bool symbols_known = false;
        std::string symbols_note; // "" | unsupported language | binary | over the parse cap | too large | diff unreadable
        bool parse_error = false; // tree-sitter recovered from a syntax error on either side
        bool indexed = false;     // the index holds this path
        bool stale = false;       // ...and its copy no longer matches the disk (path_is_stale)
        std::vector<ChangedSymbol> symbols;
        std::vector<ChangeRef> refs;
        std::int64_t commits = 0; // commits in range that touched the file
    };

    struct ImpactedSymbol
    {
        std::string symbol_id;
        std::string name;
        std::string qualified_name;
        std::string kind;
        std::string path; // repo-relative when under the repo, else as indexed
        std::int64_t start_line = 0;
        std::int64_t end_line = 0;
        bool test = false;
        bool stale = false;
        // "path::qualified_name" of each changed symbol it calls.
        std::vector<std::string> calls;
    };

    struct ProvenanceChanges
    {
        std::int64_t repo_id = 0;
        std::string base_ref;
        std::string base_sha;
        std::string head_ref;  // "" = the working tree
        std::string head_sha;  // the head commit; for the working tree, HEAD
        bool working_tree = false;
        std::int64_t added = 0;
        std::int64_t modified = 0;
        std::int64_t removed = 0;
        std::int64_t files_total = 0; // changed files, including any over the cap
        std::vector<ChangedFile> files;
        std::vector<ImpactedSymbol> impacted;
        std::map<std::string, std::int64_t> truncated; // files, symbols, impacted, refs
        std::vector<std::string> warnings;
        double computed_ms = 0;
    };

    struct ChangesCaps
    {
        int files = 300;           // listed
        int parsed_files = 60;     // of those, parsed for symbols
        int symbols = 1000;        // listed in total
        int impacted = 100;        // distinct callers listed
        int refs_per_file = 6;
        int log_scan = 2000;       // git log -n over base..head; reaching it adds a warning
        std::size_t max_parse_bytes = 4u * 1024u * 1024u; // per side
        int git_timeout_ms = 15000;
    };

    // Runs `work` with the caller's slow-IO lock released (the route and the
    // graph tool pass an UnlockForSlowIo wrapper). provenance_changes calls
    // it once, for the parse phase only: no DB access and no git inside, so
    // it never nests with the git runner's own unlock. Empty = run inline.
    using SlowPhaseRunner = std::function<void(const std::function<void()>& work)>;

    // Error::code of a caller mistake (an unsafe or unknown ref): a route
    // answers 400, the graph tool InvalidParams. Storage has no shared code
    // for this, so it is named here.
    inline constexpr int kProvenanceBadRequest = 400;

    // A ref accepted for `base`/`head`: 1..200 chars of [A-Za-z0-9._/~^@{}-],
    // not starting with '-' (never an option), no "..".
    [[nodiscard]] bool is_safe_git_ref(std::string_view ref) noexcept;

    // nullopt = no such repo, or one the viewer cannot see (a route answers
    // 404). An unsafe or unknown ref is an Error with code
    // kProvenanceBadRequest (a route answers 400). No checkout / no git -> an empty result plus a
    // warning, never an error. Git calls (no statement open, each through
    // `run_git`): rev-parse of base (and head), merge-base --is-ancestor,
    // diff --name-status, one full-context diff of the parsed files, log of
    // the range.
    [[nodiscard]] std::expected<std::optional<ProvenanceChanges>, Error> provenance_changes(Database& db, std::int64_t repo_id,
        std::string_view base, std::optional<std::string_view> head, std::optional<std::int64_t> viewer_principal_id, const ChangesCaps& caps,
        const TrailGitRunner& run_git, const SlowPhaseRunner& slow_phase = {});

    // --- pieces, exposed for unit tests ---------------------------------

    // One file of a full-context `git diff`: each side's text rebuilt line by
    // line, and the changed line numbers per side. `complete` = every hunk's
    // line counts matched its @@ header and the hunks were contiguous from
    // line 1 (anything else -- stderr interleaved, a cut diff -- and the
    // texts are not trusted).
    struct FileDiffSides
    {
        std::string old_path; // "" for an added file
        std::string new_path; // "" for a removed file
        bool binary = false;
        bool complete = true;
        std::string old_text;
        std::string new_text;
        std::vector<std::int64_t> old_changed; // ascending
        std::vector<std::int64_t> new_changed; // ascending
    };
    // Keyed by the new path, or the old path for a removed file.
    [[nodiscard]] std::map<std::string, FileDiffSides> parse_full_diff(std::string_view output);

    // Repo-relative path looks like a test: a `test`/`tests`/`__tests__`/
    // `spec` directory, or a file stem ending `_test`/`_tests`/`.test`/
    // `_spec`/`.spec`/`Test`/`Tests`, or starting `test_`.
    [[nodiscard]] bool is_test_path(std::string_view path) noexcept;
} // namespace kaarne::Storage
