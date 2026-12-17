// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// Name operations: a rename in place, with a trail row and a "moved" mark.
// Two job kinds on the JobRunner
// (Storage/JobStore.hpp), the move_root / rename_path shape: the dry run, the
// confirm with the expected count, the database copy before the first writing
// phase and resume after a restart are JobRunner's.
//
// move_repo -- one repo goes to another workspace (params below). Everything
// bound to the repo by its NUMBER follows it: its memories
// (memory.repo_id, through rescope_memories and its trail), the plans bound to
// it WITH all their tasks, questions and proposals, its loose tasks and loose
// questions, and the sessions scoped to it (agent_session.scope_repo_id).
// Unbound rows of the old workspace stay; the dry run lists the plans and
// memories whose text names the repo as `optional`, and the ones the user
// ticks (`take`) go too. Apply: repo.workspace_id (+ repo_key) and one
// rename_map row (kind repo_name). A key the target already holds is a
// collision: the confirm is refused. Phases:
//   check -> move_repo_row -> remove_links -> move_memories -> move_work ->
//   move_sessions -> verify.
//
// rename_workspace -- one workspace gets a new slug in place: one
// row, the same workspace_id, its repos read <new slug>/<key>; nothing is
// copied and no row gets a new id. One rename_map row (kind workspace_slug):
// the old slug and the old repo names keep resolving (resolve_workspace_slug,
// resolve_repo_name, find_workspace_id) and answer "now called <new>". Every
// memory, plan, task and question of the workspace gets the trail row and the
// moved mark. With `folders` the job also runs the move_root phases
// on them: Kaarne's own folders are renamed, the user's are walked through
// (the confirm waits until they are renamed), the repos re-rooted and verified
// 0 missing; it needs every session of the workspace stopped. Phases:
//   check -> rename_slug -> remove_links -> mark_memories -> mark_plans ->
//   mark_tasks -> mark_questions -> [move_root phases] -> verify.
//
// Both: every workspace_link of a workspace whose content changes is REMOVED
// (listed in the dry run as linksRemoved; the user links again afterwards).
// The stored text of a memory or work row is never changed.
//
// THE TRAIL AND THE MOVED MARK (no schema step): a memory's is a
// memory_link row (target_kind 'moved', relation 'moved', target_id
// "<when>|<old>-><new>|job <job id>"); a plan / task / question's is a
// work_edit_history row (field_name 'moved', old_value <old>, reason
// "<old>-><new>|job <job id>", edited_at <when>). moved_mark_line renders the
// newest one: "moved from <old> to <new> on <date>; the text may still say
// <old>".
//
// The inverse is the same job with from and to swapped (reversed_*_params).
// The links it removed are not restored by it: the report lists them.
// Apply changes the scope and visibility of rows: on the live instance it
// needs the user's confirmation.

#include "kaarne/Error.hpp"
#include "kaarne/Storage/Database.hpp"
#include "kaarne/Storage/JobStore.hpp"
#include "kaarne/Storage/MoveRoot.hpp"

#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace kaarne::Storage
{
    inline constexpr std::string_view kMoveRepoKind = "move_repo";
    inline constexpr std::string_view kRenameWorkspaceKind = "rename_workspace";
    // Rows read and changed per batch of a moving or marking phase.
    inline constexpr int kNameOpsBatchRows = 200;
    // At most this many rows are listed per report table (the counts stay whole).
    inline constexpr std::size_t kNameOpsListed = 500;

    // params_json: {"repo": "<a name the repo answers to>", "from": "<its workspace slug>", "to": "<target slug>",
    //               "key": "<new repo key, empty = keep>", "take": ["<plan or memory id>", ...]}
    struct MoveRepoParams
    {
        std::string repo;
        std::string from;
        std::string to;
        std::string key;
        std::vector<std::string> take;
    };

    [[nodiscard]] std::string move_repo_params_json(const MoveRepoParams& params);
    // Refuses: unparsable JSON, an empty repo, from/to not a valid slug, from == to, a key that is not a valid slug.
    [[nodiscard]] std::expected<MoveRepoParams, Error> parse_move_repo_params(std::string_view params_json);
    // The inverse job: the repo under its new name, from/to swapped, the key back to `old_key`, the same ticked rows.
    [[nodiscard]] MoveRepoParams reversed_move_repo_params(const MoveRepoParams& params, std::string_view old_key);

    // params_json: {"from": "<old slug>", "to": "<new slug>", "label": "<new label, empty = keep>",
    //               "folders": <move_root params, optional>}
    struct RenameWorkspaceParams
    {
        std::string from;
        std::string to;
        std::string label;
        std::optional<MoveRootParams> folders;
    };

    [[nodiscard]] std::string rename_workspace_params_json(const RenameWorkspaceParams& params);
    // Refuses: unparsable JSON, a from/to that is not a valid slug, from == to, unparsable folders.
    [[nodiscard]] std::expected<RenameWorkspaceParams, Error> parse_rename_workspace_params(std::string_view params_json);
    // The inverse job: from/to swapped, the folders reversed (reversed_move_root_params).
    [[nodiscard]] RenameWorkspaceParams reversed_rename_workspace_params(const RenameWorkspaceParams& params);

    // The dry runs alone, read-only. `report_json` is the report the job stores: kept / moved / collisions /
    // summary / pointOfNoReturn (the Jobs page's tables), the counts, linksRemoved, readyToConfirm / notReady,
    // the reverse, expectedCount.
    [[nodiscard]] std::expected<JobDryRun, Error> move_repo_dry_run(Database& db, const MoveRepoParams& params);
    [[nodiscard]] std::expected<JobDryRun, Error> rename_workspace_dry_run(Database& db, const RenameWorkspaceParams& params);

    // The job kinds to register on a JobRunner. The dry run a confirm runs again refuses (the row stays at
    // awaiting_confirmation) while the report says notReady: a key collision, a slug already taken, an owner
    // folder not renamed yet, a session of the workspace still running.
    [[nodiscard]] JobKind move_repo_job_kind();
    [[nodiscard]] JobKind rename_workspace_job_kind();

    // ---- the moved mark --------------------------------------------------------------------------------------

    struct MovedMark
    {
        std::string from;
        std::string to;
        std::string at; // "YYYY-MM-DD HH:MM:SS" UTC
        std::string job_id;
    };

    // The newest moved mark of one row. `entity_kind` is memory | plan | task | question; nullopt = never moved.
    [[nodiscard]] std::expected<std::optional<MovedMark>, Error> latest_moved_mark(Database& db, std::string_view entity_kind,
                                                                                   std::string_view entity_id);
    // "moved from <from> to <to> on <date>; the text may still say <from>"
    [[nodiscard]] std::string moved_mark_line(const MovedMark& mark);
    // Writes the moved mark of one row for one job (the trail row above), once: a second call with the same job id
    // writes nothing and returns false. `entity_kind` is memory | plan | task | question (anything else is an
    // Error). merge_workspace (Storage/MergeWorkspace.hpp) marks the rows it moves with it.
    [[nodiscard]] std::expected<bool, Error> write_moved_mark(Database& db, std::string_view entity_kind, const std::string& entity_id,
                                                              const std::string& from, const std::string& to, const std::string& job_id);
    // latest_moved_mark rendered; "" when the row was never moved.
    [[nodiscard]] std::expected<std::string, Error> moved_line_for(Database& db, std::string_view entity_kind, std::string_view entity_id);

    // ---- old names -------------------------------------------------------------------------------------------

    // Every (old, new) pair of rename_map kinds workspace_slug and repo_name, oldest first.
    [[nodiscard]] std::expected<std::vector<std::pair<std::string, std::string>>, Error> renamed_name_pairs(Database& db);

    // The query texts that ALSO match a row whose text still says an old name: `normalized_query` (words joined
    // by one space, lower case) with a renamed name's words replaced by its old name's words, followed through
    // chains (a -> b -> c), at most `cap` texts, never the query itself. Empty when no renamed name is in it.
    [[nodiscard]] std::vector<std::string> old_name_queries(const std::vector<std::pair<std::string, std::string>>& pairs,
                                                            std::string_view normalized_query, std::size_t cap = 4);
    // The same for one word (recall's word rung): the old words a renamed single-word name replaced.
    [[nodiscard]] std::vector<std::string> old_name_words(const std::vector<std::pair<std::string, std::string>>& pairs,
                                                          std::string_view word, std::size_t cap = 4);
} // namespace kaarne::Storage
