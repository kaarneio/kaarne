// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// Launch briefs by reference.
//
// A "brief" is a committed text file, `<primary root>/.kaarne/briefs/
// <name>@v<N>.md` (the only directory read; e.g.
// worker-rules@v4.md, verifier-rules@v1.md), holding
// the rules block a lead used to re-type into every launch prompt.
// orchestrator launch / fanout / handoff accept `briefRef="<name>@v<N>"`; the
// daemon-side launch handler expands it into the child's prompt AFTER the
// per-launch delta text (prompt + "\n\n" + expanded text). The launcher's own
// context only ever sees the ref and the expanded byte count.
//
// Three rules keep this safe, all enforced here (pure, filesystem-only, no
// Storage/Mcp dependency so the unit tests need no server):
//   1. SHAPE -- a ref is `<name>@v<N>`, name = [A-Za-z0-9][A-Za-z0-9_-]*,
//      N = a positive integer without a leading zero. No dot, slash,
//      backslash, colon, whitespace or control character can occur, so a
//      ref can never spell a path.
//   2. EXACT LOOKUP -- a ref is never turned into a path and opened. The
//      briefs directory is listed and the entry whose filename equals
//      `<ref>.md` byte-for-byte (case-sensitive, even on a case-insensitive
//      filesystem) is the brief. Anything else is "unknown".
//   3. REFUSAL CARRIES THE LIST -- a malformed or unknown ref is refused
//      with the sorted list of refs the briefs directory does hold.
//
// LOOKUP ROOT (resolve_brief_lookup_root): the PRIMARY checkout, so a brief
// merged into the primary tree is live at the next launch without a
// redeploy. In order: (1) this process's own repo root from the
// KAARNE_REPO_ROOT > KAARNE_PROJECT_ROOT > CLAUDE_PROJECT_DIR chain
// (kaarne::own_repo_root_env -- the daemon's own anchor, and the anchor every
// nested worktree process is handed), when that directory exists; (2) the
// primary root resolved from the caller's working directory (correct from
// inside a linked worktree: Orchestrator::resolve_canonical_repo_root); (3)
// the caller's working directory itself -- only when neither primary is
// available (no env anchor and not inside any git tree). A session's own
// worktree is therefore NEVER preferred over an available primary.

#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace kaarne::Storage
{
    class Database;
}

namespace kaarne::Mcp::Tools
{
    // A brief larger than this is refused (a rules block is a few KB; this
    // only guards against pointing a ref at something that is not one).
    inline constexpr std::size_t kMaxBriefBytes = 64 * 1024;

    // True when `ref` is exactly `<name>@v<N>` (rule 1 above).
    [[nodiscard]] bool is_well_formed_brief_ref(std::string_view ref);

    // `own_repo_root` is kaarne::own_repo_root_env's answer for THIS process
    // (nullopt when none of the three variables is set); `caller_working_dir`
    // may be empty. Returns an empty path when nothing is resolvable.
    [[nodiscard]] std::filesystem::path resolve_brief_lookup_root(
        const std::optional<std::string>& own_repo_root, const std::filesystem::path& caller_working_dir);

    // `<root>/.kaarne/briefs`.
    [[nodiscard]] std::filesystem::path briefs_directory(const std::filesystem::path& root);

    // Every directory a brief is looked up in: <root>/.kaarne/briefs, the only one. briefs_directory above
    // is the first of these that exists, or the first one when none does: the one to name to a person or
    // to write into.
    [[nodiscard]] std::vector<std::filesystem::path> brief_directories(const std::filesystem::path& root);

    // Every well-formed brief ref the briefs directory holds (`<name>@v<N>`,
    // the `.md` stripped), sorted; empty when the directory is missing.
    [[nodiscard]] std::vector<std::string> list_known_briefs(const std::filesystem::path& root);

    struct ExpandedBrief
    {
        std::string ref;
        std::string text; // the brief's bytes, verbatim (the file's, or the DB revision's)
        // Where the bytes came from, which
        // revision and the sha256 (lowercase hex) of exactly `text` -- set by
        // BOTH expand_brief_ref overloads ("file" for the 2-argument one).
        std::string source = "file"; // "file" | "db"
        std::int64_t revision = 0;   // the N of `<name>@v<N>`
        std::string sha256;
        // Launch warnings (never a refusal): a DB revision whose same-ref
        // file under .kaarne/briefs holds different bytes names both hashes.
        std::vector<std::string> warnings;
    };

    // Validates `ref`, finds its file by exact directory-entry match under
    // `<root>/.kaarne/briefs`, and reads it. The error string is the complete
    // refusal message (it names the problem and lists the known refs).
    [[nodiscard]] std::expected<ExpandedBrief, std::string> expand_brief_ref(
        const std::filesystem::path& root, std::string_view ref);

    // ---- Brief revisions -- the DB-first lookup, as an INJECTED step
    // so the file functions above stay pure and this header needs no
    // Storage type. A BriefDbLookup answers for ONE workspace (the caller's).
    struct DbBriefRevision
    {
        std::string text;   // the revision's raw bytes
        std::string sha256; // as stored (sha256 of `text`)
    };
    struct BriefDbLookup
    {
        // (name, N) -> the revision, nullopt when the DB has no such
        // revision, or an error message (a lookup failure refuses the
        // launch -- never a silent fall-back to a possibly different file).
        std::function<std::expected<std::optional<DbBriefRevision>, std::string>(std::string_view name, std::int64_t revision)> find;
        // Every `<name>@v<N>` the DB holds for the workspace (any order).
        std::function<std::expected<std::vector<std::string>, std::string>()> list_refs;
    };

    // Lookup order for `ref`: (1) the DB revision (name, N) -- when it exists
    // its bytes are the brief, and a same-ref file under `<root>/.kaarne/
    // briefs` with a different sha256 adds a warning naming both hashes (the
    // DB wins); (2) else the file, exactly as the 2-argument overload. The
    // shape rule and the exact-match rule are unchanged; a malformed or
    // unknown ref is refused with the DB and file refs merged, de-duplicated
    // and sorted. An empty `db.find` behaves as "no DB revision".
    [[nodiscard]] std::expected<ExpandedBrief, std::string> expand_brief_ref(
        const std::filesystem::path& root, std::string_view ref, const BriefDbLookup& db);

    // The file refs and the DB refs, merged, de-duplicated, sorted.
    [[nodiscard]] std::vector<std::string> list_known_briefs(const std::filesystem::path& root, const BriefDbLookup& db);

    // The production BriefDbLookup over Storage/BriefStore for `workspace_id`
    // (the caller's workspace). `db` must outlive the returned lookup.
    [[nodiscard]] BriefDbLookup make_store_brief_lookup(Storage::Database& db, std::int64_t workspace_id);

    // The work_link target a launch records BESIDE the existing
    // `session --brief_ref--> brief:<ref>` link (task (e): the link gains the
    // revision and the sha): target_kind "brief_revision", relation
    // "brief_revision", target_id `<ref>#<source>:<sha256>` -- e.g.
    // "worker-rules@v5#db:3f2a...". work_link has no free columns (its PK is
    // the whole row), so the revision + sha ride in a second link row.
    inline constexpr std::string_view kBriefRevisionLinkKind = "brief_revision";
    [[nodiscard]] std::string brief_revision_link_target(const ExpandedBrief& brief);

    // The prompt a child receives: the per-launch delta, a blank line, then
    // the brief.
    [[nodiscard]] std::string compose_prompt_with_brief(std::string_view delta_prompt, const ExpandedBrief& brief);
} // namespace kaarne::Mcp::Tools
