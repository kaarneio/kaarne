// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// The content profile of a repo: "code" or "documents". A DETECTOR beside the build-profile one, with the same posture:
// a guess with reasons, cached on the repo row (repo.content_profile_json), refreshed when an index run ends. The guess
// weighs, in order:
//   * an `.obsidian` directory at the root -> documents (an Obsidian vault);
//   * a detected build system (BuildProfileDetector's detect_build_profile) -> code;
//   * both -> the stronger one, by the share of indexed files (documents vs code files by extension); a tie or nothing
//     indexed stands on the build system (code). Both reasons are kept;
//   * neither -> the share of indexed files by extension: documents when they are at least 60 % of the indexed files, else
//     code (nothing indexed reads as code, which is what every repo was before this existed).
// Each reason is one plain sentence; "It is not its own git repository." is one exactly when a checkout is on this machine
// and has no `.git` at its root.
//
// A Maintainer can set the profile by hand (repo.content_profile_override, PATCH /api/repos/:id): the repo JSON then
// carries the override as `profile` with setByHand=true, and the guess with its reasons stays beside it.
//
// The profile is a LABEL for the interface (which page a repo card leads to first). Launch, worktree, gate, merge and
// index never read it.

#include "kaarne/Error.hpp"

#include <cstdint>
#include <expected>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

namespace kaarne::Storage
{
    class Database;
} // namespace kaarne::Storage

namespace kaarne::Build
{
    struct ContentProfile
    {
        std::string profile; // "code" | "documents"
        std::vector<std::string> reasons; // one plain sentence each

        [[nodiscard]] nlohmann::json to_json() const;
        // nullopt for text that is not a profile object ("code"/"documents" + a reasons array of strings).
        [[nodiscard]] static std::optional<ContentProfile> from_json(const nlohmann::json& j);
    };

    // What the classifier reads: the filesystem facts of the root and the share of indexed files. A plain struct so the
    // rules are testable without a folder.
    struct ContentProfileEvidence
    {
        bool checkout_present = false; // a local_root that is a directory on this machine
        bool obsidian = false; // `.obsidian` at the root
        std::string build_system; // "" = none detected, else BuildProfile's own spelling ("cmake", "cargo", ...)
        bool own_git_repository = false; // `.git` (directory or file) at the root
        std::int64_t documents_files = 0; // indexed files with a document extension
        std::int64_t code_files = 0; // indexed files with a code extension
        std::int64_t other_files = 0; // every other indexed file
    };

    [[nodiscard]] ContentProfile classify_content_profile(const ContentProfileEvidence& evidence);

    // The extension lists the share counts by (lower case, no dot). Exposed for the test and the doc.
    [[nodiscard]] bool is_document_extension(std::string_view extension);
    [[nodiscard]] bool is_code_extension(std::string_view extension);

    // Reads the repo's local_root (root-level stats only, no walk) and its indexed paths.
    [[nodiscard]] std::expected<ContentProfileEvidence, kaarne::Error> gather_content_profile_evidence(
        kaarne::Storage::Database& db, std::int64_t repo_id);

    [[nodiscard]] std::expected<ContentProfile, kaarne::Error> detect_content_profile(kaarne::Storage::Database& db, std::int64_t repo_id);

    // detect_content_profile, then writes the guess onto the row (never touches the override).
    [[nodiscard]] std::expected<ContentProfile, kaarne::Error> refresh_content_profile(kaarne::Storage::Database& db, std::int64_t repo_id);

    // refresh_content_profile for every repo with no guess yet; returns how many it filled. One repo failing stops nothing:
    // the first error is returned after the rest ran.
    [[nodiscard]] std::expected<std::size_t, kaarne::Error> backfill_content_profiles(kaarne::Storage::Database& db);

    // The repo JSON's `contentProfile` from the two row columns: null when there is neither a guess nor an override; else
    // {profile, reasons, setByHand, guessedProfile} -- profile is the override when one is set; reasons are the guess's;
    // guessedProfile is the guess's profile (null when never guessed).
    [[nodiscard]] nlohmann::json content_profile_wire(const std::string& guess_json, const std::string& override_profile);
} // namespace kaarne::Build
