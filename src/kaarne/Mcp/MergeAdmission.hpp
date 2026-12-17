// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// The
// "web-only" classifier, the one rule that decides whether a
// change may ride on a web attestation instead of a full gate. Written here
// for the attestation side (a green `build action=webtest` job records a
// scope="web" gate_attestation only when this says web-only, ToolsBuild.cpp)
// and reused unchanged by the merge side (check_merge_admission).
//
// THIS IS A SECURITY BOUNDARY: a wrong "web-only" lands ungated C++ on the
// primary. Every doubt is "not web-only" -- a git error, a git timeout, an
// unreadable or malformed profile block, a diff record that does not parse,
// a path that looks odd. "Not web-only" is never an error to the caller: it
// is today's path (a full gate on the exact sha).
//
// Given the primary checkout's HEAD `tip` and the commit `sha`:
//   1. `tip` is a STRICT ancestor of `sha` (`git merge-base --is-ancestor`,
//      exit 0, and tip != sha). Exit 1 = not an ancestor; anything else
//      (an unknown object, ...) = a git failure.
//   2. The `webTest` block is read from the TIP's own tree (`git cat-file
//      blob <tip>:.kaarne/build.json`), never from `sha` -- a commit that
//      widens `paths` edits .kaarne/build.json, which is outside web/, so it
//      needs the full gate itself. Parsed STRICTLY (parse_web_only_rules).
//   3. The tree change `tip -> sha` (`git diff-tree -r -z --no-renames`,
//      plumbing: no color / external-diff / rename / ignoreSubmodules config
//      can leak in; NUL-delimited raw records, so no path quoting) is
//      non-empty, every changed path is under a `paths` entry and under no
//      `exclude` entry (path_is_web), and no changed entry is a symlink or a
//      gitlink (mode 120000 / 160000 on EITHER side of the record). With
//      --no-renames both sides of a rename are listed, so moving a file out
//      of web/ is not web-only.
// Every git call goes through Orchestrator::run_git_bounded under ONE overall
// deadline (ClassifyWebOnlyOptions::total_timeout_ms) -- the merge hook that
// calls it has a 10 s curl budget.
//
// Runs git and nothing else: no DB, no dispatch_mutex_, no registry. A caller
// holding dispatch_mutex_ must release it (UnlockForSlowIo) around the call.

#include "kaarne/Error.hpp"
#include "kaarne/Storage/Database.hpp"
#include "kaarne/Storage/GateAttestationStore.hpp"

#include <cstddef>
#include <expected>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace kaarne::Mcp
{
    // The `webTest.paths` / `webTest.exclude` pair, validated and normalized
    // (one trailing '/' stripped; `dir_only` remembers it was there).
    struct WebOnlyRuleEntry
    {
        std::string path;      // e.g. "web" -- no trailing '/', never empty
        bool dir_only = false; // written as "web/": matches only paths BELOW it, never the entry itself
    };

    struct WebOnlyRules
    {
        std::vector<WebOnlyRuleEntry> paths;   // never empty after a successful parse
        std::vector<WebOnlyRuleEntry> exclude; // may be empty
    };

    // Strict parse of a whole `.kaarne/build.json` text's `webTest` block:
    // the text must be a JSON object with a `webTest` object whose `paths` is
    // a NON-EMPTY array of strings and whose `exclude` is absent or an array
    // of strings. Every entry must be a plain repo-relative path: non-empty,
    // no leading '/', no '\\', no NUL, no empty / "." / ".." segment, no
    // glob character (* ? [ ]) -- none of those has a defined meaning here,
    // and silently dropping a bad `exclude` entry (as the tolerant profile
    // loader does) would WIDEN web-only. Any violation is an error string.
    [[nodiscard]] std::expected<WebOnlyRules, std::string> parse_web_only_rules(std::string_view build_json_text);

    // Segment-prefix, case-sensitive match of one git path against one
    // entry: entry "web" (or "web/") matches "web/x" and "web/a/b", never
    // "web-other/x", "Web/x" or "webx". An entry written WITHOUT a trailing
    // '/' also matches the path itself (a file entry, e.g. an exclude of
    // "web/server.config.js").
    [[nodiscard]] bool path_matches_rule(std::string_view path, const WebOnlyRuleEntry& entry);

    // True when `path` is a well-formed git path (non-empty, no leading or
    // trailing '/', no '\\', no empty / "." / ".." segment) that matches a
    // `paths` entry and no `exclude` entry.
    [[nodiscard]] bool path_is_web(std::string_view path, const WebOnlyRules& rules);

    // One `git diff-tree -r -z --no-renames` raw record.
    struct RawDiffEntry
    {
        std::string old_mode; // 6 octal digits, "000000" for an added path
        std::string new_mode; // 6 octal digits, "000000" for a deleted path
        char status = '?';    // A D M T (U X tolerated); C/R never (--no-renames) -- a parse error
        std::string path;     // raw bytes, exactly as git stored them
    };

    // Parses the WHOLE output strictly: a sequence of
    // ":<old mode> <new mode> <old sha> <new sha> <status>\0<path>\0" records
    // and nothing else. Any other byte (a stderr warning -- run_git_bounded
    // captures stdout and stderr together --, a truncated record, a
    // rename/copy record with two paths) is an error string.
    [[nodiscard]] std::expected<std::vector<RawDiffEntry>, std::string> parse_raw_diff_z(std::string_view output);

    struct WebOnlyClassification
    {
        bool web_only = false;
        // "" when web_only; otherwise one sentence, e.g. "not web-only
        // (src/kaarne/X.cpp and 3 more) -- a full gate is required".
        std::string reason;
        // The first offending changed paths (at most max_offending_paths),
        // each with a parenthesised note for a symlink/gitlink, and how many
        // offended in total. Empty for a non-path reason (git failure, not an
        // ancestor, empty diff, bad profile).
        std::vector<std::string> offending_paths;
        std::size_t offending_count = 0;
        std::size_t changed_count = 0; // records in the diff (when it was read)
        std::string tip_sha;           // lowercased inputs, as classified
        std::string sha;
    };

    struct ClassifyWebOnlyOptions
    {
        int total_timeout_ms = 8000; // every git call shares this one budget
        std::size_t max_offending_paths = 3;
    };

    // `repo_dir` is any directory of the repository whose object store holds
    // both commits (the primary checkout). `tip_sha` and `sha` must be full
    // 40-hex shas (either case); anything else is not web-only.
    [[nodiscard]] WebOnlyClassification classify_web_only(const std::filesystem::path& repo_dir, std::string_view tip_sha,
        std::string_view sha, const ClassifyWebOnlyOptions& options = {});

    // The primary checkout a web attestation and a web merge admission
    // classify against: KAARNE_PROJECT_ROOT, the same resolution
    // REPORT-GATE uses (ReportGate.cpp). Unset or empty is an error string --
    // the caller then records no web attestation / admits no web merge.
    // A KAARNE_PROJECT_ROOT naming a LINKED worktree (a Codex child's env) maps
    // to that worktree's main checkout; a `.git` file that does not map
    // is an error, never the worktree.
    [[nodiscard]] std::expected<std::filesystem::path, std::string> merge_admission_primary_checkout();

    // ------------------------------------------------------------------
    // Merge admission.
    // The ONE verdict the merge hook route (GET
    // /internal/gate-attestations, asked by kaarne-guard-git.sh/.ps1) and
    // `git action=merge` share. RELAXES the merge guard, so it fails closed
    // at every step:
    //   1. a scope="full" row for EXACTLY (sha, session) -> allowed, scope
    //      "full"; no git call at all (Storage::check_gate_attestation,
    //      byte for byte today's behaviour).
    //   2. else a scope="web" row for EXACTLY (sha, session) -> the primary
    //      checkout's HEAD is read NOW and classify_web_only(HEAD, sha)
    //      decides: web-only -> allowed, scope "web"; anything else (a path
    //      outside web/, not a descendant of the tip, a git error, the
    //      budget spent, no primary checkout) -> refused, naming why.
    //   3. else refused with today's reason plus one sentence on the web
    //      lane -- except when
    //      the only rows for (sha, session) are scope="lane" rows: then the
    //      reason is "scope=lane attestation <id> admits a merge into lane
    //      <name>, not into main -- the lane lands by a full sweep of its
    //      rebased tip." The verdict itself is unchanged (refused). <name>
    //      is resolved read-only in the primary checkout (`git for-each-ref
    //      refs/heads/kaarne/lane-*`: the lane holding the sha, else the lane
    //      whose tip is the row's base_sha) inside `run_slow_io`, under the
    //      same budget; any failure keeps the refusal and words it without a
    //      name ("a <active prefix>lane-* branch (lane tip <base>)").
    // Every DB read runs on the caller's own thread (the caller holds
    // dispatch_mutex_); the web path's git calls -- and nothing else -- run
    // inside `run_slow_io`, which a caller holding dispatch_mutex_ wires to
    // UnlockForSlowIo. All of them share ONE deadline (total_timeout_ms),
    // below the hook's 10 s curl budget.
    struct MergeAdmissionOptions
    {
        int total_timeout_ms = 7000;
        // Runs `work` (the web path's git calls) with the caller's
        // dispatch_mutex_ released. Empty = run it directly (a caller that
        // holds no mutex). Must run `work` exactly once.
        std::function<void(const std::function<void()>& work)> run_slow_io;
    };

    struct MergeAdmission
    {
        bool allowed = false;
        std::string scope;  // "full" | "web" when allowed; "" when refused
        std::string reason; // "" when allowed
        // The attestation the verdict stood on (allowed), or the web row
        // that was considered and refused.
        std::optional<Storage::GateAttestationRow> matching;
        bool web_path_ran = false;    // a web row existed and git was consulted
        std::string primary_tip;      // the HEAD classified against ("" when not read)
        WebOnlyClassification classification; // meaningful only when web_path_ran
    };

    // `primary_root`: merge_admission_primary_checkout()'s answer (an error
    // there refuses the web path, naming it). Only a Storage error is an
    // Error; every policy "no" is allowed=false with a reason.
    [[nodiscard]] std::expected<MergeAdmission, Error> check_merge_admission(Storage::Database& db,
        const std::expected<std::filesystem::path, std::string>& primary_root, std::string_view sha, std::string_view session_id,
        const MergeAdmissionOptions& options = {});

    // REPORT-GATE's lookup: a "full" row OR a "web" row for
    // EXACTLY (sha, session) backs a Verifier's done report; `matching` is
    // that row (its log becomes the report's gate_log). No git for those
    // two: at report time the merge already happened and the pre-merge tip
    // is gone, so web-only-ness is not recomputed -- the merge itself (hook
    // / git tool, check_merge_admission) is the enforcement point. Refused
    // -> the full check's reason.
    //
    // v109 (design §3): a third
    // shape -- a "lane" row for EXACTLY (sha, session) backs the report when
    // `sha` is a lane tip: equal to or an ancestor of some
    // lane tip (either prefix) in the primary checkout, and NOT the
    // primary checkout's own HEAD (a task landed in a lane is done; a lane
    // row never stands for main). Only then is git run (rev-parse HEAD,
    // for-each-ref, merge-base --is-ancestor per lane), read-only, under
    // ONE budget (`total_timeout_ms`), inside `run_slow_io` when given; any
    // git failure, no primary, a spent budget -> not backed (fail closed).
    struct ReportGateAttestationOptions
    {
        // nullopt = merge_admission_primary_checkout() (KAARNE_PROJECT_ROOT).
        std::optional<std::expected<std::filesystem::path, std::string>> primary_root;
        int total_timeout_ms = 3000;
        // Same contract as MergeAdmissionOptions::run_slow_io.
        std::function<void(const std::function<void()>& work)> run_slow_io;
    };
    [[nodiscard]] std::expected<Storage::GateAttestationVerdict, Error> check_report_gate_attestation(
        Storage::Database& db, std::string_view sha, std::string_view session_id, const ReportGateAttestationOptions& options = {});

    // TEST-ONLY seam (process-global; a test sets it for its own scope and
    // clears it). `total_timeout_ms` overrides every check_merge_admission
    // budget; `before_web_git` runs inside run_slow_io right before the web
    // path's first git call (a test proves dispatch_mutex_ is free there).
    struct MergeAdmissionTestHooks
    {
        std::optional<int> total_timeout_ms;
        std::function<void()> before_web_git;
    };
    void set_merge_admission_test_hooks_for_test(std::optional<MergeAdmissionTestHooks> hooks);
} // namespace kaarne::Mcp
