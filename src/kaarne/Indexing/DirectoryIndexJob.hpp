// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include "kaarne/Embedding/Provider.hpp"
#include "kaarne/Error.hpp"
#include "kaarne/Indexing/IndexConfig.hpp"
#include "kaarne/Storage/Database.hpp"
#include "kaarne/Storage/RenamePath.hpp"
#include "kaarne/Storage/RenameSymbols.hpp" // RenameSymbolsForecaster
#include "kaarne/Storage/SymbolStore.hpp"
#include "kaarne/Tasks/TaskRegistry.hpp"

#include <cstddef>
#include <expected>
#include <filesystem>
#include <functional>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

// Forward-declared, not included — same reasoning as Storage/Embeddings.hpp:
// Threadix::Threadpool is only ever used here as a pointer that gets handed
// straight to Storage::embed_symbols, never dereferenced by this module
// itself, so an incomplete type behind a pointer is enough. Keeps this
// header (and DirectoryIndexJob.cpp) buildable without the real Threadix
// header even though Mcp/Server.cpp, the caller, includes it unconditionally
// for its own reasons.
namespace Threadix
{
    class Threadpool;
} // namespace Threadix

// Forward-declared only, same reasoning as Threadix::Threadpool above —
// DirectoryIndexJob::write_queue is
// only ever a pointer here, dereferenced in DirectoryIndexJob.cpp, which
// includes the real header.
namespace kaarne::Storage
{
    class WriteQueue;
} // namespace kaarne::Storage

namespace kaarne::Indexing
{
    // A structured reason index_directory couldn't do exactly what was
    // asked, or did something slightly different than the caller might
    // expect — e.g. `code = "no_git_root"`. Deliberately not pre-rendered
    // English: Mcp/Server.cpp renders these into the response's warning
    // strings today, but a future consumer (a dashboard,
    // for instance) can render the same structured fact differently instead
    // of parsing English back apart.
    //
    // Codes currently produced by plan_directory_index, `path` in each case:
    //   "no_git_root"                 — the walked root (no git found at all)
    //   "git_unavailable"              — the walked root (git found, but unusable)
    //   "broken_git_boundary"          — the failed submodule/nested-worktree path
    //   "skipped_worktree"             — a nested git boundary left out of the
    //                                    index: a linked worktree of the same
    //                                    repo, or one under a dot-prefixed dir
    //   "include_not_regular_file"     — the offending `include` entry
    //   "include_extension_mismatch"   — the offending `include` entry
    //   "depth_capped"                 — the walked root; `count` = directories
    //                                    the `max_depth` cap stopped at
    //   "walk_incomplete"              — the walked root (find_matching_files
    //                                    didn't finish cleanly — see its own
    //                                    `walk_complete` out-param comment;
    //                                    deletion detection is skipped
    //                                    entirely for this plan rather than
    //                                    trusting an unconfirmed empty/short
    //                                    result)
    //   "walk_budget_exceeded"         — the walked root; `count` = directory
    //                                    entries visited when the
    //                                    index_walk_budget_entries budget
    //                                    stopped the walk. Also sets the
    //                                    walk_incomplete behaviour: deletion
    //                                    detection is skipped.
    //   "include_refused_dotfile"      — an `include` entry (or an
    //                                    index.json `nested` key) with a
    //                                    dot-prefixed component: the HARD
    //                                    dotfile rule beats every include
    //   "include_refused_secret"       — an `include` entry the secrets
    //                                    denylist refused (also listed in
    //                                    denied_secrets)
    //   "index_config_invalid"         — `<root>/.kaarne/index.json` (path);
    //                                    `detail` = the parse/validation error
    //   "nested_argument_invalid"      — the `nested` tool argument; `detail`
    //                                    = what was ignored
    //   (`partial` is built -- no warning; the boundary's code files are
    //    indexed declarations-only, see DirectoryIndexPlan::declarations_prefixes)
    //   "nested_link_target_unknown"   — a `link` boundary whose repo row does
    //                                    not exist (or names none / itself);
    //                                    `detail` = the named repo. Its files
    //                                    stay excluded.
    //   "nested_entry_unmatched"       — a `nested` key (argument or
    //                                    index.json) under the walk root that
    //                                    names no top-level nested boundary;
    //                                    `detail` = its source
    struct Warning
    {
        std::string code;
        std::string path;
        // Only meaningful for codes that carry a number ("depth_capped":
        // how many directories were not walked). 0 otherwise.
        std::size_t count = 0;
        // Free text for codes that carry one ("index_config_invalid": the
        // parse error). Empty otherwise.
        std::string detail;
    };

    // Onboarding guard: a directory index holding more
    // files than this is refused unless the caller confirms with
    // `confirmLarge=true`, and a dry run reports the count with a warning.
    inline constexpr std::size_t kLargeDirectoryFileCap = 20000;
    // Default walk depth below the walked root for a repo that has no
    // recorded local_root yet (first onboarding) WHEN git did not answer
    // (the heuristic walk). When git answered authoritatively the first
    // onboarding is unbounded. The
    // ceiling for an explicit `maxDepth` is the index_max_depth admin
    // setting (Orchestrator::resolve_index_max_depth), not a constant.
    inline constexpr int kHeuristicOnboardingMaxDepth = 5;

    struct ExtensionCount
    {
        std::string extension; // ".cpp"; "(none)" for files with no extension
        std::size_t count = 0;
    };

    // The `limit` most common file extensions among `files` (count desc,
    // then extension asc), for the dry-run preview.
    [[nodiscard]] std::vector<ExtensionCount> top_extensions(const std::vector<std::filesystem::path>& files, std::size_t limit);

    // The effective file cap: kLargeDirectoryFileCap unless a test lowered
    // it (so a fixture does not need 20 001 files).
    [[nodiscard]] std::size_t large_directory_file_cap();
    void set_large_directory_file_cap_for_test(std::optional<std::size_t> cap);

    // The effective walk budget (directory entries one walk may visit):
    // `configured` (the index_walk_budget_entries setting, resolved by the
    // caller -- this library does not link the Orchestrator) unless a test
    // lowered it (so a fixture does not need 1 000 entries). 0 = unbudgeted.
    [[nodiscard]] std::size_t effective_walk_budget(std::size_t configured);
    void set_walk_budget_for_test(std::optional<std::size_t> budget);

    struct WalkBudgetReport
    {
        std::size_t limit = 0; // 0 = no budget applied
        std::size_t visited = 0;
        bool exceeded = false;
    };

    // What a directory index call would do, computed synchronously and
    // without side effects beyond the one read query (list_indexed_paths)
    // needed to detect deletions — everything a caller needs to decide
    // whether to actually start the background job, and everything the
    // background job itself needs to run. Splitting "decide what to do"
    // from "do it" this way is what makes plan_directory_index testable on
    // its own, without a Server, a background thread, or task-progress
    // polling (this was previously the only part of
    // Kaarne's domain logic that couldn't be tested without constructing a
    // Server).
    struct DirectoryIndexPlan
    {
        std::vector<std::filesystem::path> files;
        std::vector<Storage::TrackedFile> deletions;
        std::vector<Warning> warnings;

        // The depth cap the walk actually used: the caller's explicit one,
        // or the first-onboarding default (nullopt = unbounded).
        std::optional<int> effective_max_depth;
        WalkBudgetReport walk_budget;

        // The resolved index.json/argument/preset config
        // the plan applied, and what each filter removed. `denied_secrets`
        // holds every path (relative to the config root) the secrets
        // denylist refused — never read into a blob. `dot_rule_excluded`:
        // git-listed files the hard dotfile rule dropped (matching the
        // extension filter) when git answered, else the walk's skipped
        // dot-prefixed entries (a pruned directory counts once).
        EffectiveIndexConfig config;
        std::vector<std::string> denied_secrets;
        std::size_t dot_rule_excluded = 0;
        std::size_t excluded_by_extension = 0;
        std::size_t excluded_by_glob = 0;

        // Every top-level nested git boundary under the
        // walk root and the mode it got. `excluded_by_nested` = the git file
        // count of every boundary whose files were left out (exclude,
        // partial, link) — before the extension/glob/denylist filters, so
        // it is the raw number `full` would have offered the walk.
        struct NestedRepo
        {
            std::string path; // relative to the repo root (local_root), '/' separators
            std::string kind; // submodule | nested_repo | worktree
            std::size_t file_count = 0;
            std::optional<std::string> url;
            std::string mode;        // exclude | partial | full | link
            std::string mode_source; // argument | index.json | default
            std::string link_repo;   // link: the named repo ("" when none)
            bool link_resolved = false;
            bool files_included = false;
            bool broken = false;
            // `partial` boundaries only: files of the plan that will be
            // indexed declarations-only, and files of the boundary the plan
            // dropped because they have no declarations (text, markdown,
            // images, fonts: no code grammar, or a grammar that indexes
            // bodies). Dropped files that a previous full run stored are
            // removed by the ordinary deletion pass.
            std::size_t files_declarations = 0;
            std::size_t files_skipped_non_code = 0;
        };
        std::vector<NestedRepo> nested_repos;
        std::size_t excluded_by_nested = 0;

        // The stored-spelling path prefixes (trailing
        // '/'; repo-relative when a local_root was given, else absolute
        // normalized like the stored paths) of the boundaries whose resolved
        // mode is `partial` / explicitly `full`. DirectoryIndexJob carries
        // them: a file under a `declarations_prefixes` entry is indexed with
        // IndexDepth::Declarations (longest prefix wins), one under a
        // `full_prefixes` entry is upgraded to full if it was stored as
        // declarations. Computed by Indexing::resolve_depth_prefixes.
        std::vector<std::string> declarations_prefixes;
        std::vector<std::string> full_prefixes;

        // Top-level `depth` "declarations" puts the empty
        // (repo-relative) / root-absolute prefix into declarations_prefixes,
        // so the WHOLE walked root is declarations-only. These count the walked
        // files that root-wide prefix kept (indexed declarations-only) and
        // dropped (no declarations: text, markdown, ...), outside any nested
        // partial boundary (those count on their own NestedRepo row).
        std::size_t root_files_declarations = 0;
        std::size_t root_files_skipped_non_code = 0;

        // Every OTHER registered repo whose
        // local_root lies strictly under the walk root. Such a folder is
        // indexed (or can be) as its own repo, so by default the walk leaves
        // it out -- otherwise its files would be stored twice, once per repo.
        // These are not git boundaries, so the nested-repo rule never sees
        // them. `path`: the folder relative to the repo root (local_root),
        // '/' separators; `repo`: its canonical "workspace/repo_key"; `mode`:
        // "exclude" (default) or "full" (index.json `nested` set the path to
        // "full" on purpose -- its files then stay in this repo too);
        // `files`: walked files under it (left out when excluded);
        // `rows_to_remove`: this repo's already-stored rows under it that the
        // plan will remove (deletion detection) -- the duplicates an earlier
        // overlapping run left behind.
        struct RegisteredChildRoot
        {
            std::string path;
            std::string repo;
            std::string mode = "exclude";
            std::string mode_source = "default"; // default | argument | index.json
            std::size_t files = 0;
            std::size_t rows_to_remove = 0;
        };
        std::vector<RegisteredChildRoot> registered_child_roots;
        std::size_t excluded_by_child_root = 0;   // walked files left out by the rule
        std::size_t deletions_in_child_roots = 0; // of `deletions`: rows under an excluded child root
    };

    // Combines: consulting git for the authoritative tracked-file list (or
    // falling back to a built-in exclusion heuristic, with a Warning
    // explaining why), walking `root` for files matching `extension`,
    // applying `explicit_includes` as a widening override, and diffing
    // against `Storage::list_indexed_paths(db, repo_root)` to find files
    // this repo previously indexed under `root`+`extension` that no longer
    // exist on disk. Fails only if the one database read fails; every other
    // condition (no git, unreadable include entry, ...) is a Warning, not
    // an error, since the caller almost always still wants the rest of the
    // plan to proceed.
    // `max_depth`: see find_matching_files -- a cap on how
    // many directory levels below `root` are walked. When it truncates the
    // walk a "depth_capped" Warning (count = directories not walked) is
    // added, and previously-indexed rows deeper than the cap are NOT
    // reported as deletions (the walk never looked there). nullopt = no cap.
    // `first_onboarding`: the repo has no recorded local_root yet. With
    // no explicit `max_depth` it picks the default: unbounded when git
    // answered authoritatively, kHeuristicOnboardingMaxDepth when the
    // heuristic walk is in use; the choice is reported in
    // DirectoryIndexPlan::effective_max_depth.
    // `walk_budget_entries`: see find_matching_files' `entry_budget`;
    // 0 = unbudgeted. On exhaustion a "walk_budget_exceeded" Warning is
    // added and deletion detection is skipped (the walk_incomplete guard).
    // `local_root` is the repo's recorded disk root — stored
    // paths are RELATIVE to it, and `root` (the walk target) must be it
    // or a directory under it (the caller enforces that policy; this
    // function just relativizes consistently). Empty `local_root` keeps
    // the pre-v20 absolute behavior for direct-call tests.
    //
    // `extension` is optional — a value narrows the walk to
    // exactly that extension, unchanged from this function's original
    // behavior in every respect (same find_matching_files filter, same
    // single-group deletion scope). nullopt walks every file instead
    // (find_matching_files with no filter; each file's language inferred
    // individually downstream, in run_directory_index). Deletion detection
    // stays scoped PER EXTENSION either way — see this function's own
    // "found_by_extension"/"groups" logic in the .cpp: an omitted
    // `extension` never collapses into one flat "everything not seen this
    // walk is deleted" pass, which is exactly the shape of a
    // mass-deletion failure (see DirectoryWalk.hpp's own comment and
    // tests/directory_index_test.cpp): a bug in, or a partial result for,
    // one extension's comparison must never touch another extension's
    // previously-indexed rows.
    //
    // Reads
    // `<local_root or root>/.kaarne/index.json` (load_index_config) and
    // resolves it against `config_args` (explicit tool arguments win) and
    // the Godot preset. index.json's maxDepth applies when `max_depth` is
    // nullopt (and replaces the first-onboarding default). Walked files are
    // then filtered by excludeExtensions/exclude; an explicit `include`
    // beats those, but never the hard dotfile rule (include_refused_dotfile)
    // nor the secrets denylist, which runs at the single choke point after
    // includes are merged — everything it refuses lands in denied_secrets.
    // A previously-indexed path any of these filters now drops falls out
    // through deletion detection like any other path the walk did not find.
    //
    // Nested git boundaries get a mode from
    // `config_args.nested_*` > index.json `nested`/`nestedDefault` > the
    // built-in default (`exclude` when `first_onboarding`, else `full`).
    // `full` and `partial` let a boundary's files into the walk -- and they
    // still pass every filter above. `partial` additionally records
    // the boundary in declarations_prefixes and drops its files that have no
    // declarations (no code grammar, or a grammar that indexes bodies: text,
    // markdown, images, fonts) from plan.files, so the deletion pass removes
    // rows a previous full run stored for them. `link` excludes and must name
    // an existing repo row (nested_link_target_unknown otherwise). Files of a
    // boundary that was `full`/`partial` before and is not now fall out
    // through deletion detection on the next real run.
    [[nodiscard]] std::expected<DirectoryIndexPlan, Error> plan_directory_index(
        Storage::Database& db,
        const std::filesystem::path& root,
        std::optional<std::string> extension,
        std::string_view repo_root,
        const std::vector<std::string>& explicit_includes,
        const std::filesystem::path& local_root = {},
        std::optional<int> max_depth = std::nullopt,
        bool first_onboarding = false,
        std::size_t walk_budget_entries = 0,
        const IndexConfigArgs& config_args = {});

    // ---- RECONCILE: a move candidate defers a forget ----------------
    //
    // A tracked row whose file is Gone may be a file the user MOVED (git mv, an IDE, a file manager). Forgetting it
    // retires its file_id and its version trail (Storage::forget_deleted_file). A candidate destination only DEFERS
    // that forget -- the row stays, missing, and is named -- it never moves anything: the explicit rename_path job
    // does that. Nothing is stored; every caller decides again from the index and the disk.
    //
    // A row whose file is Gone has a candidate new place when
    //   (A) an UNTRACKED regular file under the repo's search root that the index rules admit (the heuristic walk's dot
    //       and noise rules, the secrets denylist, the real location inside the root, index.json's exclude /
    //       excludeExtensions, not inside another registered repo's root) has
    //         - the same content as the row's indexed blob (sha256; only files whose size equals a missing row's
    //           indexed byte length are read, any extension), or
    //         - the same file name, ASCII case-insensitive: an edited move; or
    //   (B) a TRACKED row of the same repo whose file is not Gone has the row's indexed content (its current blob) or
    //       its file name, and is provably not older than the missing row's last sighting by the index: its row was
    //       created later (a larger file_id) AND it was first indexed at or after the missing row was last indexed
    //       (Storage::MoveEvidenceRow first_seen >= last_seen; a tie in the second counts; a stamp the index never
    //       wrote cannot disprove, so the file_id order alone decides). This is what keeps a row whose new place
    //       already got its own row (an explicit run, index action=file): without it the next run forgot it.
    // "Last indexed" is a lower bound of when the file was last there (an unchanged file is not re-read), so (B)
    // over-keeps -- a deleted README.md is kept while a README.md added to the index after its last index exists --
    // and never under-keeps. NOT detected: a move that changes the name AND the content (Git evidence is to plug
    // in behind the same MoveCandidateSource), and a move onto an older tracked file; such a row is forgotten as before.
    // A scan that cannot finish -- its entry budget or its byte budget is spent, the walk fails, a file cannot be
    // read, there is no folder to search -- answers complete = false. The candidates it found before it stopped are
    // still in `candidates` (such a row looks moved and is kept); every OTHER row it was asked about is undecided, and
    // what happens to it is decided by the unfinished-search switch below.
    //
    // ---- THE UNFINISHED-SEARCH SWITCH (keeping the row is the safer choice for now) -- a missing row whose
    // search for a moved copy could not finish:
    //   Keep   (DEFAULT, as written): kept and recorded (file_kept), its warning names the reason and the
    //          forget call; the sweep keeps it and hands it to its job to record.
    //   Remove (as the tool behaved before move candidates existed): forgotten with its history, and the job's warning says why; the sweep queues
    //          it for forgetting like any deletion. It STAYS in the code as the tested other value ("for now": it may
    //          be revisited); nothing but a test sets it.
    // The choice is this ONE line; each value has its own cases (R3K E4 DEFAULT* / R3K E4 KEEP* / R3 DEFER E4 KEEP* and
    // R3K E4 REMOVE* in rename_path_test.cpp, which set the rule through set_unfinished_search_rule_for_test).
    enum class UnfinishedSearchRule
    {
        Remove,
        Keep,
    };
    inline constexpr UnfinishedSearchRule kUnfinishedSearchRule = UnfinishedSearchRule::Keep;
    // The rule in force: kUnfinishedSearchRule unless a test set another (every caller -- the job and the sweep -- asks
    // this, never the constant).
    [[nodiscard]] UnfinishedSearchRule unfinished_search_rule();
    void set_unfinished_search_rule_for_test(std::optional<UnfinishedSearchRule> rule);

    inline constexpr std::size_t kMoveCandidateHashByteBudget = 64ULL * 1024 * 1024; // content bytes read per scan
    // The extra walk of a DirectoryIndexJob's default source (= the index_walk_budget_entries default; that setting
    // is read by auto-repair, whose source ToolsMemory builds; set_walk_budget_for_test overrides both).
    inline constexpr std::size_t kMoveCandidateWalkBudgetEntries = 200000;

    struct MoveCandidate
    {
        std::int64_t file_id = 0;
        std::string missing_path; // stored spelling
        std::string destination;  // stored spelling of the new place
        bool same_content = false; // false = same file name, other content (an edited move)
        bool destination_tracked = false; // the new place has its own row (rule B)
        std::size_t more = 0;      // further candidates for the same row (one is named)
    };

    // What a source is asked: the rows that read Gone, and the repo as the index sees it.
    struct MoveCandidateQuery
    {
        std::filesystem::path local_root; // the stored spelling's root; empty = absolute stored paths (kaarne-index CLI)
        // The folder an extra walk searches: local_root, or without one the deepest folder that holds every tracked
        // row of the repo; empty = no such folder (a walk then answers incomplete).
        std::filesystem::path search_root;
        std::vector<Storage::TrackedFile> gone;
        std::unordered_set<std::string> tracked_paths;                // Storage::normalize_path of every tracked row
        std::unordered_map<std::string, std::string> indexed_blobs;   // stored path -> current blob id (sha256)
        std::vector<Storage::MoveEvidenceRow> tracked;                // every tracked row, for rule (B) and byte lengths
        std::vector<std::string> child_root_prefixes;                 // other registered roots under search_root, normalized + '/'
        // The files the asking run walked itself (DirectoryIndexJob::files), already through the index rules.
        // Empty for auto-repair (its files are tracked ones only).
        std::vector<std::filesystem::path> walked;
        // The rows the asking run itself created (Storage::normalize_path of the stored path), since
        // it now asks AFTER its file loop. Rule (B) treats such a place as one without a row of its own -- named before
        // an older tracked place, and destination_tracked false -- exactly as when the question came before the loop.
        // Empty for auto-repair (it creates no rows).
        std::unordered_set<std::string> created_by_run;
    };

    struct MoveCandidateScan
    {
        std::vector<MoveCandidate> candidates; // at most one per row of `gone`
        bool complete = true;                  // false: every row of `gone` WITHOUT a candidate is undecided
        std::string incomplete_reason;
        std::size_t entries_visited = 0;

        [[nodiscard]] const MoveCandidate* for_file(std::int64_t file_id) const;
    };

    using MoveCandidateSource = std::function<MoveCandidateScan(const MoveCandidateQuery&)>;

    // The query for `gone` rows of `repo_root` (its id seed), read from `db`: the tracked rows with their stamps
    // (Storage::list_move_evidence), the search root and the registered roots of other repos inside it. Read-only.
    [[nodiscard]] std::expected<MoveCandidateQuery, Error> move_candidate_query(Storage::Database& db, std::string_view repo_root,
                                                                                const std::filesystem::path& local_root,
                                                                                std::vector<Storage::TrackedFile> gone);

    // Auto-repair's source: rule (B), then a walk of the search root for (A). `entry_budget` bounds the walk (0 = none;
    // set_walk_budget_for_test overrides it), the byte budget the content read for the same-content comparison.
    [[nodiscard]] MoveCandidateSource disk_move_candidate_source(std::size_t entry_budget,
                                                                 std::size_t hash_byte_budget = kMoveCandidateHashByteBudget);

    // Every DirectoryIndexJob's default (the explicit directory index with or without
    // a subfolder, maxDepth or extension, and the kaarne-index CLI): rule (B), then (A) over the files the run walked
    // itself (MoveCandidateQuery::walked), then -- only for rows still without a candidate -- one walk of the search
    // root, as the disk source: a run that walked less than the whole repo still sees a file moved out of its scope.
    // A new path the run indexes is still a candidate: the kept row and the new row then stand side by side. The kept
    // row's warning names only the forget of that kept row; moving its history onto the occupied path
    // gets its own surface.
    [[nodiscard]] MoveCandidateSource run_move_candidate_source(std::size_t entry_budget = kMoveCandidateWalkBudgetEntries,
                                                                std::size_t hash_byte_budget = kMoveCandidateHashByteBudget);

    // "looks moved to sub/x.gd (same content)" / "(same file name, edited)", ", which has its own row" for (B), plus
    // " and N more".
    [[nodiscard]] std::string move_candidate_text(const MoveCandidate& candidate);

    // Everything the background job needs, and nothing it doesn't own or
    // isn't safe to reference for its whole lifetime. `db`/`provider`/
    // `pool`/`registry` are raw, non-owning pointers — safe ONLY because of
    // an invariant that lives in Mcp/Server.hpp, not here: Server's
    // background_threads_ is declared after db_/embedding_provider_/
    // embedding_pool_/task_registry_, and members are destroyed in REVERSE
    // declaration order, so every jthread running run_directory_index is
    // joined before any of what it points to is torn down. Moving this
    // struct out of Server.cpp does not change that invariant, but it does
    // mean the invariant is no longer visible from the code that depends on
    // it — read Server.hpp's background_threads_ comment before changing
    // either file's member order.
    struct DirectoryIndexJob
    {
        Storage::Database* db{};

        // The process's
        // ONE shared Storage::WriteQueue (Server::write_queue()), wrapping
        // this same `db`. nullptr for callers with no such shared instance
        // to hand in (kaarne-index's own standalone CLI job, KaarneIndex.cpp
        // — a single-shot, single-threaded process with nothing else ever
        // contending over `db`, same reasoning as db_mutex staying nullptr
        // there today) — run_directory_index falls back to a locally-scoped
        // WriteQueue over `db` for the duration of each call in that case,
        // never a second LONG-LIVED queue instance.
        Storage::WriteQueue* write_queue{};
        const Embedding::Provider* provider{}; // nullable — no provider configured means no embedding, not an error
        Threadix::Threadpool* pool{};           // nullable — meaningful only under KAARNE_ENABLE_THREADING
        Tasks::TaskRegistry* registry{};
        std::string task_id;
        std::stop_token cancel_token;
        std::vector<std::filesystem::path> files;
        std::vector<Storage::TrackedFile> deletions;
        std::string language;   // explicit language, or empty to infer per file (Indexing::infer_language)
        std::string repo_label; // repo_root_path passed to Storage::index_file/resolve_entity_ids

        // The repo's recorded disk root — every stored path is
        // the walked file relativized against THIS (not the walk target,
        // which may be a subdirectory). Empty = store paths as walked
        // (pre-v20 behavior, kept for direct-call tests).
        std::filesystem::path local_root;

        // stored-spelling path prefixes (trailing '/')
        // of the nested boundaries indexed declarations-only (`partial`)
        // and of those the caller EXPLICITLY asked to be full (see
        // DirectoryIndexPlan / Indexing::DepthPrefixes). Longest prefix wins:
        // a file under a declarations prefix is indexed with
        // Storage::IndexDepth::Declarations, under a full prefix with Full.
        // A file under neither keeps the depth it was stored with (defence
        // in depth: auto-repair must never re-read an edited partial header
        // as Full): analysis_mode 'declarations' stays Declarations, anything
        // else is Full. Empty = everything Full.
        // Filled by every constructor of this struct from
        // Indexing::resolve_depth_prefixes -- plan_directory_index for the
        // directory tool and the CLI, resolve_depth_prefixes_for_repo for
        // auto-repair.
        std::vector<std::string> declarations_prefixes;
        std::vector<std::string> full_prefixes;

        // Empty (every ordinary full directory index) means
        // completion clears the repo's ENTIRE dirty set — a complete pass
        // settled everything. Non-empty (an auto-repair job scoped to
        // specific paths) clears exactly these rows instead, so marks that
        // arrived while the job ran survive it. Cleared on COMPLETION only,
        // never on spawn — a killed server mid-job must leave the marks.
        std::vector<std::string> scoped_dirty_paths;

        // Auto-repair: a repair job is handed the
        // tracked paths whose stat changed. One the dot rule or the secrets
        // denylist refuses stays tracked forever (the rule says it is never
        // indexed, so nothing ever records a fresh stat) and the heartbeat
        // would queue a new repair on every prompt. With this set, such a
        // refusal also removes the path's index row, and the job says so
        // once in its summary. False (every ordinary job) = a refusal only
        // skips the file; a real-location-outside-the-root refusal never
        // removes anything either way.
        bool forget_refused_tracked = false;

        // Every row of `deletions` read MISSING from disk when the
        // job was built (auto-repair). Each row is re-statted right before it is
        // forgotten and kept unless the disk says it is gone. False (a plan's
        // deletions): those also hold files that ARE on disk and that a filter
        // now drops (exclude, the dot rule, a partial boundary) -- a row whose
        // file is there when the job starts is forgotten as planned, every other
        // one is re-statted the same way.
        bool deletions_read_missing = false;
        // Rows the auto-repair sweep KEPT as missing (it did not queue them for forgetting).
        // The job writes each one's file_kept record after its deletion loop, through the same matched write as its own
        // keeps: the disk read Gone and the row still (file_id, path, TrackedFile::blob_id) in that write job. The
        // sweep itself writes nothing. Not written for a cancelled job.
        std::vector<Storage::TrackedFile> record_if_gone;

        // A deletion whose file is Gone is
        // first offered to this source; a row it names a candidate destination for -- or, under the unfinished-search switch's Keep,
        // every undecided row when it cannot answer completely -- is NOT forgotten: the row stays (missing), its dirty
        // mark stays, the job says why in one warning per row, and the row is recorded. Asked once, AFTER the file loop and right before the first forget
        // (asked before the loop, a destination that appeared while the loop ran was never seen; a new
        // file the loop indexed counts as a newer tracked row), after the recognised moves. The DEFAULT (run_move_candidate_source: the index's
        // tracked rows, the run's own walk, then the repo's search root) needs no constructor to opt in -- the
        // explicit directory index, the kaarne-index CLI; auto-repair (whose `files` are tracked files only) sets the
        // disk source. Destroying such a row is the explicit
        // index(action="forget") of its exact path (Maintainer), unchanged. There is no opt-out flag;
        // an empty function would forget as before and no production caller sets one.
        MoveCandidateSource move_candidates = run_move_candidate_source();

        // The db serialization lock (Server::dispatch_mutex_ — see its
        // comment): the runner takes it around
        // each file's db work and each whole-repo pass, so a bulk index
        // interleaves with tool calls/routes at file granularity and
        // transactions on the shared connection can never nest. nullptr
        // (direct-call tests, single-threaded) means no locking.
        std::mutex* db_mutex{};

        // Test-only hook: if set, called synchronously
        // on run_directory_index's OWN thread right after each
        // resolve-phase chunk (one per-file resolve_call_edges_for_file/
        // _inherits_/_imports_ call, inside DirectoryIndexJob.cpp's
        // resolve_edges_chunked) finishes, with the 1-based count of
        // chunks this resolve_edges_chunked call has processed so far.
        // Lets a test request cancellation deterministically right after a
        // specific chunk (e.g. calling registry->request_cancel(task_id)
        // from inside the callback) instead of racing a background thread
        // against wall-clock timing to catch the resolve phase mid-flight.
        // Left empty (the default, checked before every call) by every
        // production caller.
        std::function<void(std::size_t chunks_processed)> test_after_resolve_chunk;

        // Test-only hook, the
        // file-loop mirror of test_after_resolve_chunk: if set, called
        // synchronously on run_directory_index's OWN thread right after
        // each file's index_file write job has returned (submit(...).get(),
        // whatever its result), with the 1-based count of files whose job
        // has run so far. The writer is idle at that point and nothing else
        // of this job is queued, so a test can probe the SQLite write lock
        // between two file jobs deterministically (see call_resolve_chunking_
        // test.cpp) instead of racing a polling thread
        // against wall-clock timing. Left empty by every production caller.
        std::function<void(std::size_t files_processed)> test_after_index_file;

        // Test seam only: called once, right after the move-candidate question was
        // answered (after the file loop) and before the first deletion is forgotten -- the one window run_directory_index
        // leaves open (a destination that appears here is not seen). Left empty by every production caller.
        std::function<void()> test_after_move_scan;

        // Test seams only, left empty by every production caller:
        // - called right before the write job of a give-way move onto a kept row's path `to` (its re-check runs in
        //   that job: a test changes the file here to force the deferral);
        std::function<void(const std::string& to)> test_before_give_way;
        // - called once, before the one retry's wait, when the run has a recorded path to retry.
        std::function<void()> test_before_retry;
    };

    // The background job itself: indexes `job.files` (embedding each if
    // `job.provider` is set), removes `job.deletions`' current symbols,
    // then resolves declaration/definition entity pairs and call/inherits/
    // import edges for the whole repo — all reporting progress through
    // `job.registry`. Checked for cancellation once per file/deletion/
    // resolve-chunk, never mid-file or mid-chunk, so a cancelled run always
    // leaves a consistent prefix of the full one (this
    // covers the resolve phase's own per-file edge-kind chunks too, not
    // just the file-index/deletion loops before it). Takes `job` by value
    // specifically so a caller can hand it straight to a std::jthread's
    // constructor (`std::jthread(run_directory_index, std::move(job))`)
    // without a wrapping lambda.
    void run_directory_index(DirectoryIndexJob job);

    // ---- the forced re-index entry -----------------------
    //
    // A file row whose path the rename_path job rewrote (Storage/RenamePath.hpp)
    // keeps its file_id, so its stored blob equals the content on disk and
    // index_file would take its unchanged-content cache short-cut -- keeping the
    // symbol ids, which hash the OLD path. force_reindex_files sets that cache
    // aside for exactly the content it is about to index (the blob's extraction
    // rows, a pure cache index_file writes back) and re-indexes each file from
    // disk on `db`, the same per-file rules as run_directory_index: the dot rule,
    // the secrets denylist (name and content), the real-location check, the
    // depth of a declarations boundary (index.json, else the stored mode), the
    // stat before the read. A refused or unreadable file is skipped with a
    // warning and never removed (the job that calls this deletes nothing).
    // Each index_file is its own transaction: call it OUTSIDE one (a JobPhase
    // with own_transactions). Safe to repeat. No embedding here: the symbols it
    // writes wait for the embedding backfill (index action="embed").
    struct ForcedReindex
    {
        std::string repo_label;               // repo.root_path ("workspace/repo")
        std::filesystem::path local_root;     // the repo's recorded disk root
        std::vector<std::string> stored_paths; // repo-relative, as file.path stores them
    };

    struct ForcedReindexResult
    {
        std::size_t indexed = 0;
        std::size_t skipped = 0;
        std::vector<std::string> warnings;
    };

    [[nodiscard]] std::expected<ForcedReindexResult, Error> force_reindex_files(Storage::Database& db, const ForcedReindex& request);

    // One chunk of run_directory_index's whole-repo resolve pass, on `db`
    // outside a transaction: cursor "" = resolve_entity_ids; then
    // "calls:<i>", "inherits:<i>", "imports:<i>" = the per-file edge passes
    // over list_symbol_file_ids, `max_files` files a chunk. Returns the next
    // cursor, nullopt when the pass is complete. Safe to repeat.
    [[nodiscard]] std::expected<std::optional<std::string>, Error> resolve_repo_chunk(
        Storage::Database& db, std::string_view repo_label, const std::string& cursor, std::size_t max_files);

    // The two above, shaped for Storage::rename_path_job_kind (the CLI and the tests register it with this).
    [[nodiscard]] Storage::RenamePathIndexer rename_path_indexer();

    // rename_symbols --measure's view of force_reindex_files -- the SAME per-file rules (index rules,
    // secrets denylist, read, language, the depth of a declarations boundary) give, for one stored path, either the
    // skip warning or the language, depth and content index_file would be given. Reads only (the stored mode).
    [[nodiscard]] Storage::RenameSymbolsForecaster rename_symbols_forecaster();
} // namespace kaarne::Indexing
