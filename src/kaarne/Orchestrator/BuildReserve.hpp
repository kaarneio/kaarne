// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// An agent no longer invents a scratch or extra-build folder under the build
// root: it asks the daemon, which NAMES the folder, creates it and writes its
// `.kaarne-dir.json` (DirManifest.hpp, madeBy agent-reserve) at once.
//
//   <build root>/<kind>/<owner slug>-<label>      kind = scratch | extra-build
//
// * OWNER SLUG: the owning session's id (never the name of a worktree folder),
//   lower-cased and reduced to [a-z0-9-], at most 16
//   characters. A session with no worktree is an owner like any other.
// * LABEL: untrusted agent text. sanitise_reserve_label() maps it to
//   [a-z0-9._-], collapses runs, trims, caps it at 40 characters, and refuses
//   what is left empty. No separator, no "..", no leading dot survives.
// * IDEMPOTENT: the same session + kind + label always names the same folder;
//   a second call returns it unchanged (created=false, keepUntil untouched).
//   Different sessions get different slugs, so they never collide. A folder
//   that already carries a valid manifest naming ANOTHER owner is refused.
// * keepUntil (daemon clock) is a floor the reaper honours on top of its
//   own "owner session terminal + N" rule: ttlHours default 24 (extra-build) /
//   168 (scratch), a request above kMaxReserveTtlHours is clamped to it.
//   renew only ever moves it later, and only for the manifest's own owner.
// * ENV: session_reserve_env() reserves one folder of each kind for a
//   session (label "default") and returns KAARNE_SCRATCH_ROOT and
//   KAARNE_EXTRA_BUILD_ROOT for the spawn environment.
//
// This module deletes nothing and changes no remover.

#include "kaarne/Orchestrator/DirManifest.hpp"

#include <chrono>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace kaarne::Storage
{
    class Database;
}

namespace kaarne::Orchestrator
{
    enum class ReserveKind
    {
        Scratch,    // "scratch": a folder for test scratch roots / installs; DirKind::Scratch
        ExtraBuild, // "extra-build": a sibling build configuration dir; DirKind::ExtraBuild
    };

    [[nodiscard]] std::string_view reserve_kind_name(ReserveKind kind) noexcept;
    [[nodiscard]] std::optional<ReserveKind> parse_reserve_kind(std::string_view name) noexcept;
    [[nodiscard]] DirKind reserve_dir_kind(ReserveKind kind) noexcept;

    inline constexpr std::int64_t kDefaultScratchTtlHours = 168;
    inline constexpr std::int64_t kDefaultExtraBuildTtlHours = 24;
    inline constexpr std::int64_t kMaxReserveTtlHours = 720;
    inline constexpr std::size_t kMaxReserveLabelChars = 40;
    inline constexpr std::size_t kMaxOwnerSlugChars = 16;
    inline constexpr std::string_view kDefaultReserveLabel = "default";

    [[nodiscard]] std::int64_t default_reserve_ttl_hours(ReserveKind kind) noexcept;

    // Pure. The label as it is used in the folder name, or the reason it is refused.
    [[nodiscard]] std::expected<std::string, std::string> sanitise_reserve_label(std::string_view label);

    // Pure. The folder-name prefix for a session id; empty when nothing usable is left.
    [[nodiscard]] std::string reserve_owner_slug(std::string_view session_id);

    struct ReserveRequest
    {
        ReserveKind kind = ReserveKind::Scratch;
        std::string session_id;                  // required
        std::filesystem::path session_working_dir; // the session's recorded working dir; may be empty (no worktree)
        std::string task_id;                     // the session's origin task, when known
        std::string workspace;                   // the session row's workspace slug, "" = not known
        std::string repo;                        // the session row's repo name (no workspace prefix), "" = not known
        std::string label;                       // untrusted
        std::optional<std::int64_t> ttl_hours;   // nullopt = the kind's default
        DirMadeBy made_by = DirMadeBy::AgentReserve;
    };

    struct ReservedFolder
    {
        std::filesystem::path path;
        ReserveKind kind = ReserveKind::Scratch;
        std::string label;           // sanitised
        std::string owner_session_id;
        bool created = false;        // this call created the folder
        std::string keep_until;      // the manifest's keepUntil after the call
        std::int64_t ttl_hours = 0;  // the ttl this call used (the effective one, after the clamp)
        bool ttl_clamped = false;
        std::string made_by;
        std::string manifest_outcome; // dir_manifest_write_outcome_name
    };

    // Creates (or finds) the folder under `root` and makes sure it carries a manifest naming the
    // session. The error is one human sentence, already safe to hand to the agent.
    [[nodiscard]] std::expected<ReservedFolder, std::string> reserve_folder(
        const std::filesystem::path& root, const ReserveRequest& request, std::chrono::system_clock::time_point now = std::chrono::system_clock::now());

    struct RenewRequest
    {
        std::string session_id;                // required: the caller
        std::optional<ReserveKind> kind;       // with `label`, names the caller's own folder
        std::string label;
        std::filesystem::path path;            // or the folder's path as reserve returned it
        std::optional<std::int64_t> ttl_hours; // nullopt = the folder's kind default
    };

    struct RenewedFolder
    {
        std::filesystem::path path;
        ReserveKind kind = ReserveKind::Scratch;
        std::string label;
        std::string previous_keep_until;
        std::string keep_until;
        bool extended = false;
        std::int64_t ttl_hours = 0;
        bool ttl_clamped = false;
    };

    // Extends keepUntil of a reserved folder whose manifest names the caller. Never shortens, never
    // touches a folder outside <root>/<scratch|extra-build>/, never one another session owns.
    [[nodiscard]] std::expected<RenewedFolder, std::string> renew_folder(
        const std::filesystem::path& root, const RenewRequest& request, std::chrono::system_clock::time_point now = std::chrono::system_clock::now());

    // The manifest's `workspace` / `repo` for a session, from its agent_session row: the workspace
    // SLUG and the repo's name without the "<slug>/" prefix (job-logs manifests carry the repo
    // folder name the same way). "" for each one that is not known (no row, no repo, an unknown id,
    // a storage error) -- never an error, a reserve is never refused for it.
    struct ReserveOwnerNames
    {
        std::string workspace;
        std::string repo;
    };

    [[nodiscard]] ReserveOwnerNames reserve_owner_names(
        Storage::Database& db, std::int64_t workspace_id, const std::optional<std::int64_t>& repo_id);

    // `reserve_owner_names` of the session's row; empty names when the row does not exist (yet).
    [[nodiscard]] ReserveOwnerNames reserve_owner_names_for_session(Storage::Database& db, std::string_view session_id);

    // The spawn environment for a session: one default folder of each kind, reserved for it
    // (label "default", made by the daemon). Best effort: a failure drops that variable (logged),
    // never the launch. Empty when the build root is unset.
    [[nodiscard]] std::vector<std::pair<std::string, std::string>> session_reserve_env(
        const std::filesystem::path& root, std::string_view session_id, const std::filesystem::path& working_dir,
        const ReserveOwnerNames& names = {}, std::chrono::system_clock::time_point now = std::chrono::system_clock::now());
} // namespace kaarne::Orchestrator
