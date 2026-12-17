// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// Merging two workspaces keeps both sides' rows, and the job status itself
// gives an honest result (what went wrong, which targets were found, what clean-up
// is needed). One job kind on the
// JobRunner (Storage/JobStore.hpp), the NameOps shape: the dry run, the
// confirm with the expected count, the verified database copy before the first
// writing phase and resume after a restart are JobRunner's.
//
// merge_workspace -- every row of workspace A (`from`) goes to workspace B
// (`to`); then the A row is removed and a rename_map row (kind workspace_slug)
// sends A's slug to B, so "a" and every "a/<key>" keep answering.
//
// THE RULE PER TABLE (merge_workspace_rules below; every column that holds a
// workspace id has exactly one rule, and a test fails for one that has none):
//   content   memory, plan, task, question, question_proposal, goal, journal,
//             agent_session, agent_notification, message_thread, agent_watch,
//             memory_tombstone, role_policy_proposal: workspace_id A -> B,
//             a batch at a time; memories, plans, tasks and questions get the
//             moved mark (Storage/NameOps.hpp, "moved from a to b").
//   members   workspace_member: united; a principal in both keeps the HIGHER
//             role (viewer < contributor < maintainer).
//   links     workspace_link: united (A->X becomes B->X, X->A becomes X->B);
//             a link between A and B would become a self-link and is dropped,
//             a link B already has is dropped as a duplicate.
//             repo_link: A's links move to B; a (B, repo) pair B
//             already has is dropped as a duplicate, and a link to a repo of A
//             or B (B's own once the repos phase has run) is dropped as
//             pointless -- B's own such links too. Same phase, same transaction.
//   keep both role_default, agent_profile, channel, brief, org_chart,
//             role_policy, execution_variant (live label), legacy_role_alias:
//             A row of A whose name B already holds is RENAMED
//             "<name>-from-<a>" ("-2", "-3" ... when that is taken too), then
//             moved; nothing is deleted. When both workspaces have a default
//             org chart, A's chart loses the default flag. Each rename is one
//             line of cleanupNeeded: nothing uses the renamed row by its old
//             name any more (B's row answers to it), so it can be tidied up.
//   repos     repo: moved; a key B already has gets "<key>-from-<a>". One
//             rename_map row (kind repo_name, the repo's id) per repo and per
//             old slug of A, so every old name leads to ITS repo, not to B's.
//   map       rename_map: A's rows are re-pointed to B (the one UPDATE of this
//             append-only table: a row naming a removed workspace would lead
//             nowhere).
// Phases (one table group per transaction):
//   check -> content -> members -> links -> settings -> repos ->
//   remove_workspace (A owns 0 rows, counted in the same transaction; the A
//   row deleted; the slug row written) -> verify (A's id nowhere, "a" resolves
//   to B, every old repo name to its repo; report.result written).
//
// The dry run writes nothing. Its report lists, per table, the rows that move;
// every collision with BOTH rows shown (incoming / existing) and what happens to
// it; repo key collisions; sameNames (journals and goals of the same title: not
// a key, both kept); cleanupNeeded; notReady (a session of A still running).
// The job's report gains `result` at the end: what was renamed, raised,
// dropped, the row counts per table before and after, and the cleanup left.
//
// POINT OF NO RETURN = apply. After it the rows of A and B cannot be told apart;
// the only undo is restoring the database copy the job took (backup_path),
// which loses everything written since. On the live instance it needs
// explicit confirmation. WorkspaceStore::delete_workspace is not
// used: it would set repos and memories to no workspace.
//
// EXTENSION POINT: a table that carries a workspace id gets one MergeTableRule
// in merge_workspace_rules() and, when it is keyed by that id, a branch in the
// phase its rule names (links is the model for a link table; repo_link
// is the one-sided case).

#include "kaarne/Error.hpp"
#include "kaarne/Storage/Database.hpp"
#include "kaarne/Storage/JobStore.hpp"

#include <expected>
#include <span>
#include <string>
#include <string_view>

namespace kaarne::Storage
{
    inline constexpr std::string_view kMergeWorkspaceKind = "merge_workspace";
    // Rows read and moved per batch of the content phase.
    inline constexpr int kMergeBatchRows = 200;

    // params_json: {"from": "<slug of A, merged away>", "to": "<slug of B, kept>"}
    struct MergeWorkspaceParams
    {
        std::string from;
        std::string to;
    };

    [[nodiscard]] std::string merge_workspace_params_json(const MergeWorkspaceParams& params);
    // Refuses: unparsable JSON, a from/to that is not a valid slug, from == to.
    [[nodiscard]] std::expected<MergeWorkspaceParams, Error> parse_merge_workspace_params(std::string_view params_json);

    // The dry run alone, read-only. An unknown slug (either side) is an Error.
    [[nodiscard]] std::expected<JobDryRun, Error> merge_workspace_dry_run(Database& db, const MergeWorkspaceParams& params);

    // The job kind to register on a JobRunner. The dry run a confirm runs again refuses (the row stays at
    // awaiting_confirmation) while the report says notReady.
    [[nodiscard]] JobKind merge_workspace_job_kind();

    // How one column that holds a workspace id is merged.
    enum class MergeRule
    {
        Self,     // workspace.workspace_id: the A row is removed at the end
        Content,  // moved as it is
        Members,  // united, the higher role wins
        Links,    // united, self-links and duplicates dropped
        KeepBoth, // A colliding name is renamed "<name>-from-<a>", then moved
        Repo,     // moved; a colliding key is renamed "<key>-from-<a>"; rename_map rows per old name
        Map,      // rename_map: re-pointed to B
    };

    struct MergeTableRule
    {
        std::string_view table;
        std::string_view column; // the column holding the workspace id
        MergeRule rule;
    };

    // Every (table, column) that holds a workspace id, with its rule -- the list the job counts and the guard
    // test compares with the schema.
    [[nodiscard]] std::span<const MergeTableRule> merge_workspace_rules();
    [[nodiscard]] std::string_view merge_rule_name(MergeRule rule);
} // namespace kaarne::Storage
