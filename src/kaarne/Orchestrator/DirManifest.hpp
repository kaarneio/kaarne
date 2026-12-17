// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// Every folder the daemon creates under the build root records, AT CREATION,
// who it is for: a small `.kaarne-dir.json` at the folder's root.
//
//   {"schema":1, "kind":"session-build", "ownerSessionId":null,
//    "ownerWorkingDir":"C:/Projects/worktrees/Kaarne/session-0123456789ab",
//    "workspace":null, "repo":"Kaarne", "taskId":null,
//    "createdAt":"2026-11-16T09:40:00Z", "keepUntil":null,
//    "label":"session-0123456789ab", "madeBy":"daemon"}
//
// The three halves and their rules:
//
// * KIND / MADE-BY: closed enums with a string round-trip. An unknown string
//   is not a kind; a manifest carrying one reads as unmanifested.
//
// * READER: parse_dir_manifest() is a pure function over the text;
//   read_dir_manifest() only adds the file read. Neither ever throws or
//   returns an error: a missing, unreadable, corrupt, wrong-schema or
//   invalid manifest reads as `unmanifested`, with the reason. What a
//   reaper does with an unmanifested folder is its own decision; this
//   module only answers "what does the folder say about itself".
//
// * WRITER: write_dir_manifest_if_absent() takes a DirManifestSpec, which
//   carries NO time fields: createdAt (and keepUntil, as now + keep_for) come
//   from the daemon clock passed in (system_clock::now() in production). It
//   is idempotent: an existing valid manifest -- or one written by a newer
//   schema -- is never clobbered (a resume, a second ensure_worktree_build_
//   link, a heal); a corrupt or older-shape one is replaced. The file lands
//   through a temp file and a no-replace rename, so a reader never sees half
//   a manifest and two racing writers never overwrite each other's valid
//   file. A failure is returned, never thrown; record_dir_manifest() is the
//   creation sites' one-line wrapper that logs a failure and carries on --
//   a manifest must never fail a launch or a build job.
//
// This module deletes nothing.

#include <chrono>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace kaarne::Orchestrator
{
    // The file name, at the folder's root.
    inline constexpr std::string_view kDirManifestFileName = ".kaarne-dir.json";

    // The schema this binary writes and the only one it reads as manifested.
    inline constexpr int kDirManifestSchema = 1;

    enum class DirKind
    {
        SessionBuild, // "session-build": a worktree's (or the primary checkout's) central build dir
        ExtraBuild,   // "extra-build": a sibling configuration dir (-release, -zi, -release-package, build.json config names)
        TestScratch,  // "test-scratch": an agent's test scratch root
        JobLogs,      // "job-logs": build_root()/jobs/<repo>/<worktree leaf>
        JobTemp,      // "job-temp": build_root()/tmp/bj_<8 hex>, one build job's scratch tree
        Scratch,      // "scratch": an installer/ladder scratch install
        Evidence,     // "evidence": never reaped
        Legacy,       // "legacy": a folder adopted from before manifests existed
    };

    enum class DirMadeBy
    {
        Daemon,       // "daemon": a daemon creation site
        AgentReserve, // "agent-reserve": a folder an agent asked the daemon for
        Adopted,      // "adopted": written after the fact by the backlog migration
    };

    [[nodiscard]] std::string_view dir_kind_name(DirKind kind) noexcept;
    [[nodiscard]] std::optional<DirKind> parse_dir_kind(std::string_view name) noexcept;
    // Every kind, in declaration order (the closed set).
    [[nodiscard]] std::span<const DirKind> all_dir_kinds() noexcept;

    [[nodiscard]] std::string_view dir_made_by_name(DirMadeBy made_by) noexcept;
    [[nodiscard]] std::optional<DirMadeBy> parse_dir_made_by(std::string_view name) noexcept;
    [[nodiscard]] std::span<const DirMadeBy> all_dir_made_by() noexcept;

    // A manifest as it is on disk. Empty strings are written (and read back)
    // as JSON null. created_at / keep_until are UTC "YYYY-MM-DDTHH:MM:SSZ".
    struct DirManifest
    {
        int schema = kDirManifestSchema;
        DirKind kind = DirKind::Legacy;
        std::string owner_session_id;
        std::string owner_working_dir; // UTF-8 path, the join key to a session
        std::string workspace;
        std::string repo;
        std::string task_id;
        std::string created_at;
        std::string keep_until; // empty = no keep-until recorded
        std::string label;
        DirMadeBy made_by = DirMadeBy::Daemon;

        friend bool operator==(const DirManifest&, const DirManifest&) = default;
    };

    // What a creation site knows. No time fields: the writer stamps them.
    struct DirManifestSpec
    {
        DirKind kind = DirKind::Legacy;
        DirMadeBy made_by = DirMadeBy::Daemon;
        std::string owner_session_id;
        std::filesystem::path owner_working_dir;
        std::string workspace;
        std::string repo;
        std::string task_id;
        std::string label;
        // keepUntil = the clock's now + keep_for; nullopt = no keepUntil.
        std::optional<std::chrono::seconds> keep_for;
    };

    // "YYYY-MM-DDTHH:MM:SSZ" (UTC, whole seconds) for `time`.
    [[nodiscard]] std::string format_dir_manifest_time(std::chrono::system_clock::time_point time);

    // Pure: the manifest `spec` describes, stamped with `now`.
    [[nodiscard]] DirManifest make_dir_manifest(const DirManifestSpec& spec, std::chrono::system_clock::time_point now);

    // Pure: the file text (one JSON object, every key present, then "\n").
    [[nodiscard]] std::string serialize_dir_manifest(const DirManifest& manifest);

    // The reader's answer, a first-class value later tasks (census, owner
    // script, reaper) print and sort on: never null, never an error.
    enum class DirManifestStatus
    {
        Manifested,   // "manifested"
        Unmanifested, // "unmanifested"
    };

    [[nodiscard]] std::string_view dir_manifest_status_name(DirManifestStatus status) noexcept;

    enum class UnmanifestedReason
    {
        None,        // manifested
        Missing,     // no manifest file
        Unreadable,  // the file exists but could not be read (or is not a regular file / too large)
        Corrupt,     // not a JSON object
        WrongSchema, // "schema" missing, not an integer, or not kDirManifestSchema
        Invalid,     // schema 1, but a field is missing, of the wrong type or not a known value
    };

    [[nodiscard]] std::string_view unmanifested_reason_name(UnmanifestedReason reason) noexcept;

    struct DirManifestRead
    {
        DirManifestStatus status = DirManifestStatus::Unmanifested;
        UnmanifestedReason reason = UnmanifestedReason::Missing;
        std::string detail;                   // one human sentence on why, empty when manifested
        std::optional<DirManifest> manifest;  // set exactly when status == Manifested
        std::optional<int> schema_seen;       // the integer "schema" the text carried, if any

        [[nodiscard]] bool manifested() const noexcept { return status == DirManifestStatus::Manifested; }
    };

    // Pure, total: never throws, never an error -- see the header comment.
    [[nodiscard]] DirManifestRead parse_dir_manifest(std::string_view text) noexcept;

    // `<dir>/.kaarne-dir.json`, read and parsed. Missing or unreadable ->
    // unmanifested (Missing / Unreadable). Never throws.
    [[nodiscard]] DirManifestRead read_dir_manifest(const std::filesystem::path& dir) noexcept;

    enum class DirManifestWriteOutcome
    {
        Written,        // there was no manifest; one was written
        Replaced,       // there was an unreadable/corrupt/older one; it was replaced
        AlreadyPresent, // a valid (or newer-schema) manifest was there; left untouched
        Failed,         // nothing written; `error` says why
    };

    [[nodiscard]] std::string_view dir_manifest_write_outcome_name(DirManifestWriteOutcome outcome) noexcept;

    struct DirManifestWrite
    {
        DirManifestWriteOutcome outcome = DirManifestWriteOutcome::Failed;
        std::string error;
        std::filesystem::path path; // <dir>/.kaarne-dir.json
    };

    // Writes `<dir>/.kaarne-dir.json` unless a valid one is there. `dir` must
    // already exist (this never creates it). Never throws.
    [[nodiscard]] DirManifestWrite write_dir_manifest_if_absent(const std::filesystem::path& dir, const DirManifestSpec& spec,
        std::chrono::system_clock::time_point now = std::chrono::system_clock::now()) noexcept;

    // Extend a manifest's keepUntil in place (a reserve renewal).
    //
    // Only a Manifested folder whose ownerSessionId is exactly `owner_session_id`
    // (non-empty) is touched; anything else is refused with `error` and nothing
    // is written. The candidate is `now + keep_for` on the daemon clock; it only
    // ever LATER-s the stored keepUntil (a candidate not after the stored value
    // leaves the file byte-identical: outcome NotExtended). Every other field is
    // kept as read. The file is replaced through a temp file and rename, so a
    // reader never sees half a manifest. Two racing renews each write a valid
    // manifest; the later rename wins, which can only be the later of two
    // extensions' own results, never an invalid file. Never throws.
    enum class DirManifestRenewOutcome
    {
        Extended,    // keepUntil moved later (or was empty and is now set)
        NotExtended, // the stored keepUntil is already at or after the candidate
        NotOwner,    // manifested, but ownerSessionId is not the caller
        Unmanifested,// no valid manifest in the folder
        Failed,      // the file could not be written; `error` says why
    };

    [[nodiscard]] std::string_view dir_manifest_renew_outcome_name(DirManifestRenewOutcome outcome) noexcept;

    struct DirManifestRenew
    {
        DirManifestRenewOutcome outcome = DirManifestRenewOutcome::Failed;
        std::string error;
        std::string previous_keep_until; // empty = none was recorded
        std::string keep_until;          // the value on disk after the call (empty when unmanifested)
        std::optional<DirManifest> manifest; // the manifest on disk after the call, when manifested
    };

    [[nodiscard]] DirManifestRenew extend_dir_manifest_keep_until(const std::filesystem::path& dir, std::string_view owner_session_id,
        std::chrono::seconds keep_for, std::chrono::system_clock::time_point now = std::chrono::system_clock::now()) noexcept;

    // The creation sites' call: write_dir_manifest_if_absent with the daemon
    // clock; a Failed outcome is logged to stderr ("[kaarne] dir-manifest:
    // <site>: ...") and otherwise ignored. Never throws.
    DirManifestWriteOutcome record_dir_manifest(const std::filesystem::path& dir, const DirManifestSpec& spec, std::string_view site) noexcept;
} // namespace kaarne::Orchestrator
