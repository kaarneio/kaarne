// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// A small, READ-ONLY Git rename-evidence adapter.
//
// It is not a matcher: Git proposes pairs, this file only feeds Git a
// well-defined comparison, parses its NUL-delimited answer and labels what
// came back. Every pair is evidence that needs confirmation;
// nothing here writes Storage or the user's Git data.
//
// Comparison basis (the one thing that must not drift): the caller's INDEXED
// before-content of each source (the bytes the index stored, verified against
// the index's own sha256) against the CURRENT on-disk content of every new
// path of the checkout (tracked, staged or untracked -- so a committed, a
// staged and an ordinary unstaged folder move are the same comparison). Both
// sides are copied into a private scratch directory OUTSIDE the checkout and
// compared there with `git diff --no-index`: no index, ref, object or config
// of the user's repository is read for the comparison or written at all.
// Git touches the checkout only for two read-only questions, each run with
// --no-optional-locks: `rev-parse` (root identity) and `ls-files` (which
// paths exist now).
//
// No repository at all reaches the comparison: a scratch
// directory that lies inside ANY repository -- another checkout, the main
// repository or `.git/worktrees/<n>` of a linked worktree, a bare repository,
// any directory holding a `.git` entry -- is refused (scratch_unusable) before
// anything is written, and every scratch-side git call carries an explicit
// `--git-dir=<scratch>/no-repository` (an empty directory, so git runs as
// "outside any repository" and discovers none). Without both, Git found the
// surrounding repository and applied its config, in-tree attributes and
// filters (git-lfs wrote config, hooks and objects into it and changed the
// similarity). Not neutralised (no env parameter on the runner): inherited
// system/global config and the system attributes file
// ($(prefix)/etc/gitattributes; Git for Windows ships only diff=astextplain
// lines there, which --no-textconv disables).
//
// Output bound (NOT fixed here): max_git_output_bytes is checked
// AFTER the runner returns. The runner (Orchestrator::run_git_bounded_with_input
// -> ProcessSupervisor) appends the child's whole stdout/stderr to memory
// without a cap, so what bounds memory today is only the time bound: each call
// is killed at min(call_timeout_ms, the remaining overall deadline), i.e. memory
// is bounded by what git can write in that time. A capped reader belongs to the
// runner, which is outside this file.
//
// The git runner is injected: Discovery does not
// include Orchestrator, and the adapter survives a move of the git
// seam. Callers pass Orchestrator::run_git_bounded_with_input (stdout and
// stderr apart). The sha256 is injected for the same reason: kaarne::sha256_hex
// lives in kaarne_storage, which already links kaarne_discovery.
//
// Stage 2 adds: a reversed second comparison (merges), copy/split/merge/
// low-similarity/binary classes, exact-case and link safety for every path,
// a re-hash of every paired destination after Git answered, a refusal while a
// repository-selecting GIT_* variable is set (the injected runner inherits the
// process environment and cannot clear it), and revalidate_rename_manifest().

#include "kaarne/Error.hpp"

#include <cstddef>
#include <expected>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace kaarne::Discovery
{
    struct GitRunOutput
    {
        int exit_code = 0;
        std::string output;       // stdout only (NUL-delimited answers are parsed from it)
        std::string error_output; // stderr (the rename-limit warning is read from it)
    };

    // `git <args>` in `cwd`, bounded by `timeout_ms`, argv (never a shell).
    // An Error = git could not be run or did not finish inside the bound.
    using GitRenameRunner =
        std::function<std::expected<GitRunOutput, Error>(const std::filesystem::path& cwd, const std::vector<std::string>& args, int timeout_ms)>;

    // sha256 hex of the bytes, the SAME digest the index stores (kaarne::sha256_hex).
    using ContentHasher = std::function<std::string(std::string_view)>;

    // One indexed row the caller wants explained. `path` is repo-relative with
    // '/' separators, exactly as the index stores it; `content` is the indexed
    // before-content and must hash to `indexed_hash`.
    struct RenameSourceInput
    {
        std::string path;
        std::string file_id;
        std::string indexed_hash;
        std::string content;
    };

    struct RenameEvidenceLimits
    {
        std::size_t max_sources = 2000;
        std::size_t max_destinations = 2000;
        std::size_t max_file_bytes = std::size_t{8} * 1024 * 1024;
        std::size_t max_total_bytes = std::size_t{128} * 1024 * 1024;
        std::size_t max_git_output_bytes = std::size_t{32} * 1024 * 1024; // per git call, stdout + stderr
        int rename_limit = 1000; // diff.renameLimit; sources x destinations above its square is refused
        int min_score = 30;      // the -M / -C floor handed to Git
        int propose_score = 50;  // Git's own default; a lower score is reported, never proposed
        int call_timeout_ms = 20000;
        int overall_timeout_ms = 60000;
    };

    // Reads one environment variable of the process the runner's git inherits;
    // nullopt = unset. Empty = the real process environment (kaarne::getenv_string).
    using EnvironmentProbe = std::function<std::optional<std::string>(const char* name)>;

    // Variables that select another repository, work tree, index or object
    // store than the checkout's own; any of them set -> refused (git_environment).
    inline constexpr const char* kGitRepositorySelectingVariables[] = {"GIT_DIR", "GIT_WORK_TREE", "GIT_INDEX_FILE", "GIT_COMMON_DIR",
        "GIT_OBJECT_DIRECTORY", "GIT_ALTERNATE_OBJECT_DIRECTORIES"};

    struct RenameEvidenceRequest
    {
        std::filesystem::path checkout;    // the worktree root the index rows belong to
        std::filesystem::path scratch_dir; // private, absent or empty, outside the checkout AND outside any repository; removed again
        // Indexed rows to explain. A row whose path is gone is a rename candidate; a row whose
        // file is still there takes part as a possible COPY source (never a rename).
        std::vector<RenameSourceInput> sources;
        std::vector<std::string> indexed_paths; // every path the index holds for this root (not new)
        RenameEvidenceLimits limits;
        EnvironmentProbe environment; // tests only; empty = the process environment
    };

    enum class RenameEvidenceStatus
    {
        complete,
        refused, // nothing in `pairs` may be applied; every source stays pending
    };

    enum class RenameRefusal
    {
        none,
        invalid_request,
        git_unavailable,
        git_failed,
        timeout,
        not_a_worktree,
        root_mismatch,
        too_many_sources,
        too_many_destinations,
        size_bound,
        output_bound,
        rename_limit,
        scratch_unusable, // not absolute, not empty, inside the checkout or inside ANY repository
        parse_error,
        git_environment, // a repository-selecting GIT_* variable is set
        inputs_changed,  // a compared file changed on disk while Git ran
        io_error,        // a compared path could not be re-checked after Git ran (permission/I/O)
    };

    // Only `exact` and `edited` are ever proposed; every other class is evidence
    // that the move is NOT a plain one-to-one rename and stays pending.
    enum class RenamePairClass
    {
        exact,          // destination bytes == indexed bytes (sha256 and Git agree)
        edited,         // one-to-one, text, Git similarity >= propose_score
        low_similarity, // one-to-one, min_score <= similarity < propose_score
        binary_edited,  // one-to-one, either side binary (NUL in the first 8000 bytes), bytes differ
        copy,           // the source file is still on disk: a copy, not a move
        one_to_many,    // one source matched several destinations (a split, or duplicate destination content)
        many_to_one,    // one destination matched several sources (a merge), or another indexed row has the
                        // same baseline bytes (an ambiguous baseline: Git's pick among them is arbitrary)
        conflicting,    // the forward and the reversed comparison (or sha256 and Git) disagree
    };

    struct RenamePair
    {
        std::string from;
        std::string to;
        std::string file_id;
        std::string indexed_hash;
        std::string destination_hash;
        // Evidence.
        RenamePairClass kind = RenamePairClass::edited;
        int score = 0;           // Git's similarity, 0-100
        std::string git_status;  // e.g. "R087"
        std::string before_blob; // Git's blob id of the indexed bytes
        std::string after_blob;  // Git's blob id of the current bytes
        std::string destination_origin; // "tracked" | "untracked"
        bool binary = false;
        bool proposed = false;          // a candidate for the RQ1 confirm step
        bool needs_confirmation = true; // always: Git's choice is not an identity
    };

    enum class RenameSourceOutcome
    {
        paired,               // exactly one proposed pair (still needs confirmation)
        unproven,             // only non-proposed evidence (the detail names the classes)
        no_candidate,         // Git found no destination: missing evidence, never a delete permission
        before_hash_mismatch, // the indexed content given does not hash to indexed_hash (stale before)
        before_too_large,
        source_present,       // the source path still exists on disk (exact case): not moved
        case_variant_on_disk, // only a differently-cased name exists (a case-only rename): refused
        link_in_path,         // a symlink, junction or non-directory sits in the path
        unreadable,           // the disk could not be read at this path (permission/I/O): pending, never "moved"
    };

    // A new path that was NOT compared, and why.
    struct RenameDestinationIssue
    {
        std::string path;
        // "link" (symlink, junction, special file) | "link_in_path" | "case_differs" | "too_large" |
        // "unreadable" | "directory" (a gitlink, or a directory where Git lists a path) |
        // "nested_repository" (`ls-files --others` printed "dir/") | "unsafe_path" (not a safe
        // repo-relative path) | "git_warning" (`path` holds the first line of an ls-files warning:
        // the listing may be incomplete)
        std::string reason;
    };

    struct RenameSourceEvidence
    {
        std::string path;
        std::string file_id;
        RenameSourceOutcome outcome = RenameSourceOutcome::no_candidate;
        std::string detail;
    };

    struct RenameEvidenceManifest
    {
        RenameEvidenceStatus status = RenameEvidenceStatus::refused;
        RenameRefusal refusal = RenameRefusal::none;
        std::string message;

        std::string basis = "indexed-before vs worktree-after, git diff --no-index in a private scratch copy";
        std::string git_version;
        std::string checkout;  // utf8, generic separators
        std::string top_level; // git rev-parse --show-toplevel
        std::string head;      // evidence only (empty in a repo with no commit); never the comparison basis
        std::vector<std::string> diff_args;         // the comparison argv, scratch dir shown as "<scratch>"
        std::vector<std::string> reverse_diff_args; // the reversed comparison (merges)
        RenameEvidenceLimits limits;

        std::vector<RenamePair> pairs;
        std::vector<RenameSourceEvidence> sources;
        std::vector<RenameDestinationIssue> destination_issues;
        std::size_t destinations_considered = 0;

        // Measured (not part of the fingerprint).
        std::size_t git_output_bytes = 0;
        long long elapsed_ms = 0;

        std::string fingerprint; // sha256 of render_rename_manifest(): same inputs -> same value
    };

    [[nodiscard]] RenameEvidenceManifest collect_git_rename_evidence(
        const RenameEvidenceRequest& request, const GitRenameRunner& run_git, const ContentHasher& sha256);

    // Canonical text of everything a confirmation binds to (no timing, sorted),
    // one record per line, fields tab-separated; the fingerprint hashes it.
    [[nodiscard]] std::string render_rename_manifest(const RenameEvidenceManifest& manifest);

    // Re-checks a manifest's PROPOSED pairs against the disk (and, when given, the
    // index) right before they are used: the checkout must be the manifest's, each
    // source still gone (exact case), each destination present with the recorded
    // sha256, and each index row unchanged. Empty = still valid. A refused manifest
    // yields one entry ("manifest_refused").
    struct RenameIndexRow
    {
        std::string path;
        std::string file_id;
        std::string indexed_hash;
    };
    struct RenameStaleInput
    {
        std::string from;
        std::string to;
        std::string reason; // manifest_refused | checkout_changed | source_reappeared | destination_missing |
                            // destination_changed | index_changed | unverifiable (the disk could not be read)
    };
    [[nodiscard]] std::vector<RenameStaleInput> revalidate_rename_manifest(const RenameEvidenceManifest& manifest,
        const std::filesystem::path& checkout, const ContentHasher& sha256, const std::vector<RenameIndexRow>* current_index = nullptr);

    [[nodiscard]] std::string_view to_string(RenameRefusal refusal);
    [[nodiscard]] std::string_view to_string(RenamePairClass kind);
    [[nodiscard]] std::string_view to_string(RenameSourceOutcome outcome);
} // namespace kaarne::Discovery
