// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include "kaarne/Error.hpp"
#include "kaarne/Storage/Database.hpp"

#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>

namespace kaarne::Storage
{
    // The three-tier Role ladder — a small, fixed, ORDERED set, not a
    // per-tool ACL matrix. Declaration order is the ordering: comparing
    // Role values with </<=/>/>= compares the underlying enum-class
    // integers directly (Viewer=0 < Contributor=1 < Maintainer=2), which is
    // exactly "does this principal's role meet this tool's minimum."
    // Deliberately distinct from `principal.is_admin`: admin administers the server itself
    // (mint/revoke principals, create workspaces/memberships) and gets no
    // implicit data access; an admin who wants into a workspace runs
    // `--set-member` on themself like anyone else.
    enum class Role
    {
        Viewer,
        Contributor,
        Maintainer,
    };

    [[nodiscard]] std::optional<Role> role_from_string(std::string_view text);
    [[nodiscard]] std::string_view role_to_string(Role role);

    // Creates a workspace. `slug` is validated against
    // `^[a-z0-9][a-z0-9-]*$` (lowercase alphanumeric, `-` allowed except
    // leading) before it ever reaches SQL — the same rule the eventual
    // dashboard API was designed to enforce, kept here so the CLI and any
    // future `/api/workspaces` route agree on what a valid slug is instead
    // of each inventing its own. Fails loudly (UNIQUE constraint) on a
    // duplicate slug rather than silently returning the existing row — same
    // "rare, deliberate, human-triggered action" reasoning as
    // create_principal, not the find-or-create idempotency index_file's
    // repo lookup uses for a different reason.
    [[nodiscard]] std::expected<std::int64_t, Error> create_workspace(
        Database& db, std::string_view slug, std::string_view label);

    // nullopt means no workspace has this slug — the "absence is a normal
    // answer" convention the rest of Kaarne's Storage:: layer already uses
    // (find_repo_id, authenticate_token). Mandatory
    // workspace/repo naming needs a plain lookup by slug in more than one
    // caller now, so this is public rather than staying the private helper
    // every other function in this file already had.
    // A slug that is not live is read through
    // rename_map (resolve_workspace_slug) -- a workspace renamed by the
    // rename_workspace job still answers to its old slug here. A live slug
    // always wins. delete_workspace and create_repo read the live slug only.
    [[nodiscard]] std::expected<std::optional<std::int64_t>, Error> find_workspace_id(Database& db, std::string_view slug);

    // Idempotent, unlike create_workspace above: returns the existing
    // workspace_id if `slug` already exists, creates it (same slug
    // validation) otherwise. stdio/operator calls to `index`/
    // `index_directory` may auto-create BOTH the named workspace and repo
    // if they don't exist yet (the local-on-PC version) — unlike HTTP, which
    // still requires both to already exist (`authorize_repo_target`,
    // unchanged). This is the workspace half of
    // that; the repo half reuses index_file's own existing find-or-create
    // plus assign_repo, no new repo-side primitive needed.
    [[nodiscard]] std::expected<std::int64_t, Error> find_or_create_workspace(Database& db, std::string_view slug);

    // Splits a canonical `"workspace_slug/repo_key"` string
    // into its two halves, validating each against the same
    // slug grammar create_workspace enforces. nullopt for anything that
    // isn't exactly one `/` separating two valid slugs — a caller-facing
    // InvalidParams condition for whoever calls this, not a Storage-layer
    // Error, since it never touches the database.
    [[nodiscard]] std::optional<std::pair<std::string, std::string>> parse_canonical_repo(std::string_view repo_arg);

    // ---- Repo names ----
    // repo.root_path is the frozen seed of every symbol id and entity id and is never rewritten; the name
    // a repo is shown and accepted under is read live: workspace.slug + "/" + repo.repo_key (v140). A repo
    // with no workspace has nothing to compose with and is named by its root_path.

    // The repo_key a root_path implies: the second half of a canonical "ws/key" root_path, else the
    // root_path itself (a legacy absolute path or a bare name). What the v140 backfill writes, and what a
    // row whose repo_key is still NULL (index_file created it lazily) reads as.
    [[nodiscard]] std::string derived_repo_key(std::string_view root_path);

    // How resolve_repo_name found the repo.
    enum class RepoNameMatch
    {
        Live,      // the input is the repo's live name (slug + "/" + key)
        RenameMap, // a rename_map row (kind repo_name, or kind workspace_slug for the slug half) led to it
        Legacy,    // the input is the repo's root_path (the old name string, frozen as its id seed)
    };

    struct ResolvedRepoName
    {
        std::int64_t repo_id{};
        std::optional<std::int64_t> workspace_id;
        std::string root_path; // the id seed: what index_file must be given for this repo
        std::string repo_key;  // repo.repo_key, or derived_repo_key(root_path) while it is NULL
        std::string live_name; // slug + "/" + repo_key; root_path when the repo has no workspace
        RepoNameMatch matched_by{};
        // One line when the input is not the live name: "\"<input>\" is now called \"<live_name>\"".
        // Empty when the input is the live name.
        std::string note;
    };

    // The ONE name resolver: (1) the live name -- the input split at its FIRST '/' into a slug, matched
    // against workspace.slug live, and a key matched against repo.repo_key; (2) rename_map -- a kind
    // repo_name row whose old_value is the input (its repo_id, or else its new_value resolved live), or a
    // kind workspace_slug row whose old_value is the input's slug half (its workspace_id, or else its
    // new_value's workspace) with the key half looked up live there; the newest matching row wins;
    // (3) the legacy raw string -- repo.root_path = input. nullopt (not an error) when none matches.
    // Read-only: never creates, moves or re-keys anything.
    [[nodiscard]] std::expected<std::optional<ResolvedRepoName>, Error> resolve_repo_name(Database& db, std::string_view name);

    // The live name of one repo (see ResolvedRepoName::live_name). nullopt for an unknown repo_id.
    [[nodiscard]] std::expected<std::optional<std::string>, Error> live_repo_name(Database& db, std::int64_t repo_id);

    // For a caller whose argument is normally a repo's id SEED
    // (repo.root_path -- what index_file, the directory job and set_auto_repair are handed) but may be a name:
    // the repo whose root_path is exactly `text` first (a seed always means its own repo, even when another
    // repo now lives under that name), then resolve_repo_name. matched_by is Legacy for a seed that is not the
    // live name (with the note), Live when it is. nullopt when nothing answers. Read-only.
    [[nodiscard]] std::expected<std::optional<ResolvedRepoName>, Error> find_repo_by_seed_or_name(Database& db, std::string_view text);

    // A workspace slug read live, then through rename_map (kind workspace_slug, newest row first; its
    // workspace_id, or else its new_value read live). `renamed` and `note` ("\"<old>\" is now called
    // \"<slug>\"") are set when the map led to it. nullopt when neither knows the slug. Read-only: never creates.
    struct ResolvedWorkspaceSlug
    {
        std::int64_t workspace_id{};
        std::string slug; // the live slug
        bool renamed = false;
        std::string note;
    };
    [[nodiscard]] std::expected<std::optional<ResolvedWorkspaceSlug>, Error> resolve_workspace_slug(Database& db, std::string_view slug);

    // One rename_map row. `kind` is one of workspace_slug, repo_name, local_root_prefix, repo_path_prefix,
    // symbol_id (the table's CHECK refuses anything else). For workspace_slug old/new are bare slugs and
    // workspace_id is the workspace; for repo_name old/new are full "ws/key" names and repo_id is the repo.
    // `created_at` is the caller's UTC stamp ("YYYY-MM-DD HH:MM:SS"). Appends; nothing is ever rewritten.
    struct RenameMapEntry
    {
        std::string kind;
        std::string old_value;
        std::string new_value;
        std::optional<std::int64_t> workspace_id;
        std::optional<std::int64_t> repo_id;
        std::optional<std::string> job_id;
        std::string created_at;
    };
    [[nodiscard]] std::expected<std::int64_t, Error> add_rename(Database& db, const RenameMapEntry& entry);

    // Upserts `principal_slug`'s role in `workspace_slug` — mirrors
    // `PUT /api/workspaces/{ws}/members/{slug}` semantics deliberately,
    // so the dashboard API can sit 1:1 on this same
    // function later. Idempotent by (workspace_id, principal_id): calling
    // it again with a different role changes the role in place, it does not
    // create a second membership row. Both `workspace_slug` and
    // `principal_slug` must already exist — this never creates either one
    // (create_workspace/create_principal do that), so an unknown slug on
    // either side is a real error, not a silent no-op.
    [[nodiscard]] std::expected<void, Error> upsert_member(
        Database& db, std::string_view workspace_slug, std::string_view principal_slug, Role role);

    // The DELETE half of the membership
    // routes. Removes `principal_slug`'s membership in `workspace_slug`;
    // every refusal is a named outcome, not an error, so the route can answer
    // each with its own status and reason. LastMembership: the principal
    // holds no other workspace, so the row stays (the delete is guarded in
    // one statement, no count-then-delete window). Writes nothing on any
    // outcome but Removed.
    enum class RemoveMemberOutcome
    {
        Removed,
        NoWorkspace,
        NoPrincipal,
        NotMember,
        LastMembership,
    };
    [[nodiscard]] std::expected<RemoveMemberOutcome, Error> remove_member(
        Database& db, std::string_view workspace_slug, std::string_view principal_slug);

    // nullopt means "this principal has no membership row in this
    // workspace at all" — not the same as Role::Viewer, which is a real,
    // granted role. A caller enforcing a minimum role must treat nullopt as
    // "insufficient," the same as it would treat too-low a granted role.
    [[nodiscard]] std::expected<std::optional<Role>, Error> membership_role(
        Database& db, std::int64_t workspace_id, std::int64_t principal_id);

    // The highest role this principal holds across EVERY workspace they
    // belong to, or nullopt if they belong to none. This is the coarse,
    // workspace-agnostic gate role enforcement uses:
    // "can this principal reach contributor-tier tools at all," not "in
    // which specific workspace" — that distinction is the job of
    // workspace-scoped repo resolution, which hasn't landed yet and has
    // nothing to resolve a call's target workspace from today. Once it
    // lands, tools that resolve a specific target workspace should prefer
    // membership_role against that workspace_id instead; this function
    // stays useful for tools with no single target (e.g. `ping` needs
    // none, but a hypothetical workspace-less contributor check would use
    // this).
    [[nodiscard]] std::expected<std::optional<Role>, Error> highest_role(Database& db, std::int64_t principal_id);

    // Every workspace this principal belongs to, with
    // the granted role — /api/me's `workspaces` array (canWrite is derived
    // at the API layer as role >= Contributor, not stored here: Storage
    // reports the fact, the API applies the presentation rule).
    // Ordered by slug for a stable wire shape. Empty vector (not an error)
    // for a principal with no memberships at all.
    struct PrincipalWorkspace
    {
        std::string slug;
        std::string label; // empty when the workspace has none
        Role role{};
    };
    [[nodiscard]] std::expected<std::vector<PrincipalWorkspace>, Error> workspaces_for_principal(
        Database& db, std::int64_t principal_id);

    // The ^[a-z0-9][a-z0-9-]*$ slug grammar — the ONE definition
    // (create_workspace/create_repo already validate through it; the
    // /api mutation routes do too). Public so a route can answer 400
    // bad_slug BEFORE attempting an insert, rather than mapping a
    // constraint failure back apart.
    [[nodiscard]] bool is_valid_slug(std::string_view slug);

    // GET /api/workspaces' row — the mock's
    // {slug, label, projectCount, memberCount}, counted live. Ordered by
    // slug for a stable wire shape.
    struct WorkspaceSummary
    {
        std::int64_t workspace_id{};
        std::string slug;
        std::string label; // empty when the workspace has none
        std::int64_t project_count{};
        std::int64_t member_count{};
    };
    [[nodiscard]] std::expected<std::vector<WorkspaceSummary>, Error> list_workspaces(Database& db);

    // The id-keyed counterpart to find_workspace_id (slug-keyed) —
    // list_workspaces alone can't answer "what workspace is THIS id"
    // without a linear scan. The need:
    // agent_session_row_json resolving a session row's workspace_id back
    // to a slug, per-row, the exact same pattern it already uses for
    // repo_id via RepoStore::find_repo_summary. nullopt = no such
    // workspace_id.
    [[nodiscard]] std::expected<std::optional<WorkspaceSummary>, Error> find_workspace_summary(
        Database& db, std::int64_t workspace_id);

    // PATCH /api/workspaces/:slug's one mutable field. false (not an
    // error) for an unknown slug — the route decides what status that is.
    [[nodiscard]] std::expected<bool, Error> update_workspace_label(Database& db, std::string_view slug, std::string_view label);

    // The workspace
    // Setting "refuse self-close of tasks" (v78's refuse_self_close_tasks
    // column). Off (false) for an unknown workspace_id too, same "absent
    // reads as the default" convention Staleness.hpp's auto_repair_enabled
    // already uses for repo.auto_repair — a caller checking this before
    // refusing a close should never treat "workspace not found" as a
    // reason to error out of a task-close path that got this far because
    // the task itself already resolved.
    [[nodiscard]] std::expected<bool, Error> refuse_self_close_tasks_enabled(Database& db, std::int64_t workspace_id);

    // Mirrors Staleness.hpp's set_auto_repair exactly: false (not an
    // error) for an unknown workspace_id — existence is checked before the
    // UPDATE so "workspace unknown" reads as false rather than a silently
    // ineffective write.
    [[nodiscard]] std::expected<bool, Error> set_refuse_self_close_tasks(Database& db, std::int64_t workspace_id, bool enabled);

    // The delete
    // cascade the original Screen 1 button refused to guess at, now
    // designed deliberately. Deleting a workspace DESTROYS NO INDEXED
    // CONTENT and NO MEMORIES — it severs bindings, one transaction:
    //   - its repos are detached to Unassigned (workspace_id = NULL, the
    //     exact same operation Screen 3's Detach button already performs
    //     per repo — re-adopt later via assign_repo),
    //   - its membership rows are deleted (pure join rows; the principals
    //     themselves are untouched),
    //   - memories bound to it become global (workspace_id = NULL — the
    //     same "not about one particular workspace" state a memory can be
    //     born with; their visibility/author/repo bindings are untouched),
    //   - then the workspace row itself is deleted.
    // All four steps or none (Transaction) — the FK constraints on
    // repo/workspace_member/memory make a partial cascade impossible to
    // leave behind anyway, but a crash mid-cascade shouldn't leave a
    // half-severed workspace either. Returns the cascade counts so the
    // dashboard can report exactly what happened; nullopt (not an error)
    // for an unknown slug.
    struct WorkspaceDeleteSummary
    {
        std::int64_t detached_repos{};
        std::int64_t removed_members{};
        std::int64_t unbound_memories{};
    };
    [[nodiscard]] std::expected<std::optional<WorkspaceDeleteSummary>, Error> delete_workspace(Database& db, std::string_view slug);

    // Assigns an ALREADY-INDEXED repo (identified by the same `root_path`
    // `index`/`index_directory` wrote to `repo.root_path`) into a
    // workspace. Deliberately does not create the repo row — a workspace
    // assignment for a repo nothing has indexed yet has nothing to name;
    // index the repo first, then assign it. Returns an Error if no repo
    // exists at `root_path` yet, rather than silently doing nothing.
    // A repo_key still NULL is filled with
    // derived_repo_key(root_path) (a set key is kept), and the target
    // workspace already holding that key is refused by the UNIQUE index.
    // root_path itself is never rewritten.
    [[nodiscard]] std::expected<void, Error> assign_repo(
        Database& db, std::string_view workspace_slug, std::string_view root_path);

    // Registers an empty repo row (no symbols yet) at the canonical
    // `"workspace_slug/repo_key"` root_path, with `workspace_id` already
    // set — idempotent: a repeat call with the same pair is a no-op
    // returning the existing repo_id, not a duplicate-row error (unlike
    // create_workspace's deliberately-loud duplicate handling above; a
    // repo registration racing itself, e.g. two `index_directory` calls
    // for the same never-before-seen repo, should not be a caller
    // mistake). `workspace_slug` must already exist — this never creates
    // it (find_or_create_workspace does that, a separate, deliberate
    // step). It is the `--add-repo`/negotiate
    // primitive, and `index_directory`'s
    // stdio auto-create needs it earlier — its repo row is normally created lazily, deep
    // inside a background job's first `index_file` call, too late to
    // bind a workspace to before that job is even queued.
    // Writes repo_key = `repo_key` on insert, and on
    // the root_path conflict fills a NULL repo_key only (a set key is kept).
    [[nodiscard]] std::expected<std::int64_t, Error> create_repo(
        Database& db, std::string_view workspace_slug, std::string_view repo_key);

    // nullopt if `repo_id` has never been `assign_repo`'d into any
    // workspace (a real, common state — e.g. every repo indexed before
    // this feature existed, or one that simply hasn't been assigned yet).
    // Used to resolve `remember`'s optional
    // `repo` argument down to the `workspace_id` a memory's row should
    // carry.
    [[nodiscard]] std::expected<std::optional<std::int64_t>, Error> repo_workspace_id(Database& db, std::int64_t repo_id);

    // Every `repo_id` a default (no explicit `repo` argument) search/read
    // by this principal should see: repos with no workspace of their own
    // (`repo.workspace_id IS NULL` — visible to everyone, same
    // NULL-workspace-semantics precedent as the v3 migration's non-strict
    // scoping) UNION every repo assigned to a workspace this principal
    // holds ANY membership row in (role doesn't matter for read
    // visibility, only for write-role gating — `enforce_role`/
    // `authorize_repo_target` already cover that separately). Unscoped
    // search would mean "every repo in the
    // database," which leaks every other workspace's public content to
    // any authenticated principal — this is the query-level fix, used
    // wherever `search()`/`walk_graph()` would otherwise apply no repo
    // filter at all.
    //
    // UNION a third branch —
    // every repo belonging to a workspace that ANY workspace this
    // principal is a member of links OUT to via `workspace_link`. One hop
    // only (workspace_link's own "never transitive" shape does the work
    // here; nothing computes a closure). This is the visibility/access
    // half only — read-only, exactly as much reach as
    // `visible_repo_ids` already grants an owned repo. The ranking half
    // ("own-workspace hits ranked above linked-workspace hits") and the
    // per-query opt-out are a presentation-layer concern layered on top at
    // the call site, not this query-layer choke point, and remain a
    // follow-up (this function does not distinguish which branch a given
    // repo_id came from — callers get one flat set, same as before).
    [[nodiscard]] std::expected<std::unordered_set<std::int64_t>, Error> visible_repo_ids(Database& db, std::int64_t principal_id);

    // Every /api/* read route is scoped by
    // principal.principal_id's visible_repo_ids, matching /api/search's
    // existing pattern; this answers "is this WHOLE workspace in scope for
    // this principal" — own membership row, or link-reachable from one of
    // the principal's own workspaces (workspace_link, one hop, same
    // convention as visible_repo_ids' own third UNION branch). The right
    // question for a route that lists everything inside one NAMED
    // workspace (e.g. GET /api/workspaces/:slug/repos): every repo in
    // that workspace shares this one yes/no answer, so checking
    // membership on the WORKSPACE itself is both simpler and correct even
    // when the workspace currently has zero repos (visible_repo_ids alone
    // can't answer that case — an empty repo list is indistinguishable
    // from "no access" there). Deliberately does NOT special-case
    // `is_admin` — same as visible_repo_ids/Storage::search: admin (server administration) and workspace membership
    // (data access) are orthogonal axes.
    [[nodiscard]] std::expected<bool, Error> workspace_visible_to(Database& db, std::int64_t workspace_id, std::int64_t principal_id);

    // The ranking half: the STRICT SUBSET of visible_repo_ids'
    // own result that this principal can only reach via the workspace_link
    // expansion — never through their own workspace membership, and never
    // an unassigned (NULL-workspace) repo. A repo reachable BOTH ways (the
    // principal is also a direct member of the linked-to workspace) is
    // excluded here — they already have first-class access to it, so it
    // reads as "own," not "linked," for ranking purposes. search()'s
    // scoring passes use this to apply the discount ("own-workspace
    // hits ranked above linked-workspace hits, a rank nudge not a
    // filter") to exactly the hits that came from the expansion.
    [[nodiscard]] std::expected<std::unordered_set<std::int64_t>, Error> linked_repo_ids(Database& db, std::int64_t principal_id);

    // One-directional,
    // non-transitive workspace-to-workspace links, admin-only to create/
    // remove (enforced by the caller — the API route's require_admin check
    // — not here, same division of labor upsert_member already uses). A
    // link lets `from_workspace_slug` "see into" `to_workspace_slug`'s
    // repos read-only; it does NOT
    // imply the reverse and a chain never implies a shortcut.
    struct WorkspaceLinkRow
    {
        std::string to_slug;
        std::string to_label; // empty when the target workspace has none
        std::string created_by; // principal slug; empty if unset (created_by IS NULL)
        std::string created_at;
    };

    // Both slugs must already exist and must differ — same
    // "never creates either side" discipline as upsert_member, plus the
    // schema's own CHECK(from_workspace_id != to_workspace_id) as the
    // second line of defense. Idempotent on the (from, to) pair: relinking
    // an already-linked pair updates created_by/created_at rather than
    // erroring (INSERT ... ON CONFLICT, same shape as upsert_member) —
    // there is no second field on this row worth preserving across a
    // re-link the way workspace_member's role is.
    [[nodiscard]] std::expected<void, Error> create_workspace_link(
        Database& db, std::string_view from_slug, std::string_view to_slug, std::string_view created_by_slug);

    // false (not an error) if the pair wasn't linked to begin with — the
    // route decides what status that is, same convention as
    // update_workspace_label's bool return.
    [[nodiscard]] std::expected<bool, Error> remove_workspace_link(Database& db, std::string_view from_slug, std::string_view to_slug);

    // Every workspace `from_slug` links OUT to (not the reverse direction),
    // ordered by to_slug for a stable wire shape. Empty vector (not an
    // error) for a workspace with no outgoing links, or an unknown
    // from_slug — callers that need to distinguish "no links" from
    // "unknown workspace" should find_workspace_id first, same pattern the
    // existing /api/workspaces/:slug/repos route already uses.
    [[nodiscard]] std::expected<std::vector<WorkspaceLinkRow>, Error> list_workspace_links(Database& db, std::string_view from_slug);

    // A link from a
    // workspace to ONE repo of another workspace, files only -- table repo_link (Schema.cpp kRepoLinkStep). Same
    // rules as workspace_link: admin only (the API route checks), one direction, one hop, read only. It adds that
    // one repo to the FILE and SYMBOL read paths only -- file_visible_repo_ids / repo_link_repo_ids /
    // repo_link_targets below (the search scope's file and symbol arms, the graph, the attachment scope). It is NOT
    // read by visible_repo_ids or linked_repo_ids, never adds the repo's workspace to any allowed-workspace set and
    // never touches workspace_visible_to, so the other workspace's memories, work rows, journals, settings and
    // sibling repos stay out of reach.
    struct RepoLinkRow
    {
        std::int64_t repo_id{};
        std::string repo_name;      // the live name ("ws/key"; root_path for a repo of no workspace)
        std::string workspace_slug; // the repo's own workspace; empty when it has none any more
        std::string label;          // repo.label; empty when unset
        std::string created_by;     // principal slug; empty when unset
        std::string created_at;
    };

    // The workspace and the repo must exist. Refused: a repo of `from_slug` itself (its own repo needs no link)
    // and a repo of no workspace (every workspace sees it already). Idempotent on (from, repo): a re-link updates
    // created_by / created_at, the create_workspace_link shape.
    [[nodiscard]] std::expected<void, Error> create_repo_link(
        Database& db, std::string_view from_slug, std::int64_t repo_id, std::string_view created_by_slug);
    // false (not an error) when the pair was not linked, or either side is unknown.
    [[nodiscard]] std::expected<bool, Error> remove_repo_link(Database& db, std::string_view from_slug, std::int64_t repo_id);
    // Every repo `from_slug` links to, ordered by live name. Empty for none or an unknown slug.
    [[nodiscard]] std::expected<std::vector<RepoLinkRow>, Error> list_repo_links(Database& db, std::string_view from_slug);

    // The FILE and SYMBOL read paths only (the rule "a memory of X, also
    // one bound to X/a, is not reachable" outranks feeding visible_repo_ids). visible_repo_ids and linked_repo_ids do
    // NOT see repo_link: every reader of those two (memory recall, the memory arm, the workspace-gated routes) stays
    // exactly as it was. These three are read by Search's symbol and file-line arms, the graph and the question
    // attachment scope -- nothing that serves a memory, a work row, a journal or a settings page.
    //
    // repo_link_repo_ids: the repos a principal reaches ONLY through a repo_link of one of its workspaces (a repo it
    // already sees through visible_repo_ids is left out, so the set is exactly what the links add). One hop: the
    // linked repo's own workspace and that workspace's links are never read.
    [[nodiscard]] std::expected<std::unordered_set<std::int64_t>, Error> repo_link_repo_ids(Database& db, std::int64_t principal_id);
    // visible_repo_ids plus repo_link_repo_ids: the repos whose files and symbols the principal may read.
    [[nodiscard]] std::expected<std::unordered_set<std::int64_t>, Error> file_visible_repo_ids(Database& db, std::int64_t principal_id);
    // The repos ONE workspace links to (repo_link, from_workspace_id = workspace_id), in id order: the search scope's
    // and the attachment scope's file-only addition for that workspace.
    [[nodiscard]] std::expected<std::vector<std::int64_t>, Error> repo_link_targets(Database& db, std::int64_t workspace_id);
    // GET /api/workspaces/:slug/summary's counts,
    // read-only and bounded: one statement of scalar COUNT subqueries (no row
    // materialisation) plus the ids of the workspace's RUNNING non-quick
    // sessions (a handful, never the history). No new table / column.
    //   repos_local   = repo.local_root set (a checkout on this machine);
    //   repos_vault   = the rest (ingested without a local checkout).
    //   tasks_open    = pending + in_progress; tasks_blocked = blocked.
    //   memories      = non-superseded memories visible to `principal_id`
    //                   (workspace-visible, or private and authored by them).
    //   sessions_running counts quick-chat-excluded sessions, the same default
    //   the board applies; the caller derives needs-input from the live
    //   registry using running_session_ids.
    struct WorkspaceOverviewCounts
    {
        std::int64_t repos_total{};
        std::int64_t repos_local{};
        std::int64_t repos_vault{};
        std::int64_t files{};
        std::int64_t symbols{};
        std::int64_t plans_active{};
        std::int64_t plans_draft{};
        std::int64_t plans_done{};
        std::int64_t tasks_open{};
        std::int64_t tasks_blocked{};
        std::int64_t memories{};
        std::vector<std::string> running_session_ids;
    };
    [[nodiscard]] std::expected<WorkspaceOverviewCounts, Error> workspace_overview_counts(
        Database& db, std::int64_t workspace_id, std::int64_t principal_id);
} // namespace kaarne::Storage
