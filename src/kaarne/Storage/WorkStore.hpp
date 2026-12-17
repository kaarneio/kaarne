// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include "kaarne/Error.hpp"
#include "kaarne/Storage/ChangeStore.hpp"
#include "kaarne/Storage/Database.hpp"
#include "kaarne/Storage/GoalGateStore.hpp"
#include "kaarne/Storage/QuestionAttachmentStore.hpp"
#include "kaarne/Storage/ReviewStore.hpp"
#include "kaarne/Storage/Statement.hpp"

#include <array>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace kaarne::Storage
{
    // Work tracking's storage layer. Two entities (plan =
    // container, task = atom), one link table, one FTS corpus. Every rule
    // the schema can't express as a CHECK is enforced HERE rather than in
    // the `work` tool, so the dashboard routes and any future caller get
    // it for free: blocked-requires-an-edge-or-note, superseded-requires-
    // a-successor, ordinal assignment, closed_at bookkeeping.

    // Same shape as MemoryLink — a work item can outlive the symbol it
    // was written about, so target_kind/target_id are free-form strings,
    // not foreign keys. target_kind today: "file" (path glob,
    // memory_link's existing convention) | "symbol" | "memory" |
    // "session" | "commit" (bare sha — commits aren't indexed) | "task" |
    // "plan" | "question" | "journal_entry" (a plan/task/question
    // can point AT a journal entry it's
    // tracking friction against — an opaque target_id reference only,
    // exactly like "commit"'s bare sha; resolving it back to entry
    // content still only ever runs through JournalStore's read_journal,
    // never through this link row, so it doesn't touch the
    // digest/recall/search exclusion JournalStore.hpp's own header
    // describes). Relations that carry semantics for the store itself:
    // "blocks" (task→task dependency — what update_task's blocked rule
    // looks for) and "shared_gap" (task→plan — the punch-list dedup).
    // "waits_on" is stored on the WAITING task (the
    // owner), target_kind task | question | memory | change; the write is
    // refused unless the target exists and is visible to the writer, the
    // blocked rule accepts it, and a READ of the link fills target_resolved
    // (task done|cancelled, question answered|withdrawn, change landed; a
    // memory ruling never resolves -- it holds until the link is removed).
    // A task's waits_on link is the ONE
    // link that can be removed again (TaskUpdate::unlinks / remove_task_link
    // below); every other relation, and every other owner kind, stays
    // append-only.
    struct WorkLink
    {
        std::string target_kind;
        std::string target_id;
        std::string relation = "relates_to";
        // Filled by the store on read for a waits_on link only; nullopt
        // for every other relation and on write.
        std::optional<bool> target_resolved;
    };

    // Authorship/scoping for every write. workspace_id is REQUIRED (an
    // int64, not optional) unlike MemoryProvenance's — plan.workspace_id
    // and task.workspace_id are both NOT NULL: work items are team
    // objects by construction, there is no "global" plan.
    // author_id keeps memory's rule: it comes from CallContext::principal,
    // never a tool argument; nullopt = the operator.
    struct WorkProvenance
    {
        std::int64_t workspace_id = 0;
        std::optional<std::int64_t> author_id;
        std::optional<std::int64_t> repo_id;
    };

    // A task as handed to create_plan/add_tasks — no id, no ordinal
    // (assigned by the store: creation order within the batch, appended
    // after the plan's existing maximum), no status (born 'pending';
    // there is no honest reason a task would be created already blocked
    // or done, and allowing it would let a plan be born looking finished).
    struct TaskDraft
    {
        std::string title;
        std::string body;      // empty = stored NULL (a title is often enough)
        int priority = 1;      // 0=low 1=normal 2=high 3=critical, memory.importance's enum verbatim
        std::vector<WorkLink> links;
        // Born already overriding the plan's
        // default goal — empty = inherits the plan's goal_id live, same
        // as leaving it unset via update. Validated to name a real goal
        // when non-empty, same as plan.goal_id.
        std::string goal_id;
        // The same creation-time support extended to stages
        // (mirrors goal_id's own treatment verbatim): empty = inherits
        // the owning plan's stage_id live; non-empty = born already
        // overriding it, validated to name a real stage belonging to
        // this task's OWN resolved goal (draft.goal_id if set, else the
        // plan's — a task can't be staged into a goal it doesn't touch).
        std::string stage_id;
    };

    // A question as handed to create_questions / plan
    // creation. options_json is opaque TEXT at this layer (Storage stays
    // JSON-free — the tool validates shape and chosen-option bounds);
    // anchor is a doc-20 section qualified name for inline placement.
    struct QuestionDraft
    {
        std::string title;
        std::string body;         // empty = NULL
        std::string options_json; // empty = NULL
        std::string anchor;       // empty = NULL
        int priority = 1;
        std::vector<WorkLink> links;
        // The tier the question is born with (1..3), who set
        // it, and the chart node that rules it ("" = the user). The tool computes
        // all three (the asker's proposal, the daemon rule, the chart); storage
        // only checks the range.
        int tier = 2;
        std::string tier_source = "asker"; // asker | rule | human
        std::string ruled_by_node;         // "" = the user
        // The images asked with the question
        // (decoded bytes), stored in its 'question' slot inside the transaction
        // that inserts the question -- by create_questions and by create_plan.
        std::vector<ChannelAttachmentInput> attachments;
    };

    // Plan/task/question editability: one generic row per
    // FIELD-level edit, not a whole-row snapshot — mirrors
    // file_blob_history's "which versions has this had" shape
    // but keyed on (entity_kind, entity_id, field_name) since a
    // work field is a short mutable string, not a blob worth
    // deduplicating by content hash. `old_value` is what the field held
    // immediately before THIS edit — empty string is stored/read as
    // "was empty/unset," the same convention as every other work column.
    struct EditHistoryEntry
    {
        std::string entity_kind; // "plan" | "task" | "question"
        std::string entity_id;
        std::string field_name; // "title" | "summary" | "doc_path" | "body" | "goal_id" | "plan_id" | "status" | "note"
        std::string old_value;
        std::optional<std::int64_t> edited_by;
        std::string edited_at;
        // A general column, not a
        // special case for any one field — nullopt when the caller gave
        // none (every field this table already tracked
        // still does today; nothing requires a reason retroactively).
        std::optional<std::string> reason;
        // A note row's kind and the
        // headline its author wrote. nullopt = the note carries none (every
        // note before v135, and every non-note row).
        std::optional<std::string> note_kind;
        std::optional<std::string> note_title;
        // The row's insertion sequence ({SEQ}: rowid
        // on SQLite, seq on Postgres) -- the tie-break of rows that share one
        // stored second. Set ONLY by list_edit_history_field; every other
        // reader leaves it 0.
        std::int64_t seq = 0;
    };

    // The kinds a note may carry, and
    // the longest headline (UTF-8 code points, one line).
    inline constexpr std::array<std::string_view, 5> kNoteKinds{"landing", "ruling", "blocked", "handoff", "status"};
    inline constexpr std::size_t kNoteTitleMaxChars = 120;
    // Validates an optional note kind / title pair on its own (whether a note
    // rides with them is the update's check). The refusal names the reason: an
    // unknown kind lists kNoteKinds; a title that is empty, longer than
    // kNoteTitleMaxChars characters, or spans lines is refused.
    [[nodiscard]] std::expected<void, Error> validate_note_type(
        const std::optional<std::string>& note_kind, const std::optional<std::string>& note_title);

    // The work_edit_history
    // field_name tool-generated task notes (the build tool's "[build bj_..]"
    // finish line) are recorded under — text in `reason`, see
    // TaskUpdate::note_is_attestation.
    inline constexpr std::string_view kAttestationField = "attestation";

    // The notes log. Every person/agent note
    // on a task OR a plan is one append-only work_edit_history row under
    // this field_name (text in `reason`, old_value empty). A task's
    // close_note column stays as the mirror of its newest note for the
    // REST/dashboard/search readers; the log is what `work get` pages.
    inline constexpr std::string_view kNoteField = "note";

    // How many characters of a note a task's edit-history
    // note row carries (list_tasks / get_task clip the row's `reason` to
    // this many characters plus an ellipsis).
    inline constexpr std::size_t kNotePreviewChars = 80;

    // The NEWEST attestation row of an oldest-first edit trail, or nullptr.
    [[nodiscard]] inline const EditHistoryEntry* last_attestation(const std::vector<EditHistoryEntry>& history)
    {
        for (auto it = history.rbegin(); it != history.rend(); ++it)
        {
            if (it->field_name == kAttestationField && it->reason)
            {
                return &*it;
            }
        }
        return nullptr;
    }

    // Oldest first — list_proposals' own ordering convention (a real
    // history reads chronologically; reversing for a "most recent first"
    // UI is the caller's call). Populated everywhere `links`/`proposals`
    // already are (list_plans/list_tasks/list_questions AND
    // get_plan/get_task/get_question alike — the standing
    // N+1-is-fine-at-dogfood-scale convention this codebase already
    // follows for both of those). Exception (DISPATCH-MUTEX-7S):
    // list_plans/list_tasks read links and edit trails for the
    // whole result in batches -- at ~2000 tasks the per-row reads cost
    // seconds on every board request.
    [[nodiscard]] std::expected<std::vector<EditHistoryEntry>, Error> list_edit_history(
        Database& db, std::string_view entity_kind, std::string_view entity_id);
    // Same, minus every row whose field_name is `exclude_field` (an empty
    // view excludes nothing).
    [[nodiscard]] std::expected<std::vector<EditHistoryEntry>, Error> list_edit_history(
        Database& db, std::string_view entity_kind, std::string_view entity_id, std::string_view exclude_field);

    // One field's stream (the notes log, the
    // attestation stream) NEWEST first — at most `limit` rows (<= 0 reads
    // none, only the count), optionally only rows edited strictly after
    // `since` (any form SQLite's datetime() parses, e.g. ISO-8601 with
    // `T`/`Z`). `total` counts every row of that field, `since` ignored.
    struct EditHistoryFieldPage
    {
        std::vector<EditHistoryEntry> entries;
        std::int64_t total = 0;
    };
    // `before`: only rows edited strictly before that
    // ISO-8601 instant (to the second; the stored form is second-resolution
    // text, compared as text) -- the notes route's page cursor. `total`
    // still counts every row of the field.
    // `after`: a keyset position in the stream's own
    // order (edited_at DESC, {SEQ} DESC) -- only rows that come strictly
    // AFTER that row, i.e. older ones and, within its stored second, the
    // ones inserted before it. It is the edited_at (verbatim, the stored
    // text) and seq of the last entry of the previous page, so a walk loses
    // and repeats nothing however many rows share one second. A row whose
    // edited_at is NULL is past both `before` and `after` (never served by
    // either).
    struct EditHistoryPosition
    {
        std::string edited_at;
        std::int64_t seq = 0;
    };
    [[nodiscard]] std::expected<EditHistoryFieldPage, Error> list_edit_history_field(
        Database& db, std::string_view entity_kind, std::string_view entity_id, std::string_view field_name, std::int64_t limit,
        std::optional<std::string_view> since = std::nullopt, std::optional<std::string_view> before = std::nullopt,
        const std::optional<EditHistoryPosition>& after = std::nullopt);

    // What a `session` work link's target is, by session
    // id. `agent`: an agent_session row answers to the id (its session_id or
    // external_session_id). `named`: the session's record (memory kind
    // 'session') carries a title that is neither the default
    // "Claude Code session <id>" form (MemoryStore's session upsert) nor the
    // bare id. An id with NO entry here is one the store can no longer tell
    // (a deleted agent session leaves no row): callers treat it as agent,
    // not named -- hide rather than show a wrong chip.
    struct SessionLinkFlags
    {
        bool agent = false;
        bool named = false;
    };
    [[nodiscard]] std::expected<std::unordered_map<std::string, SessionLinkFlags>, Error> list_session_link_flags(Database& db);

    struct CreatePlanResult
    {
        std::string plan_id;
        std::vector<std::string> task_ids;     // in TaskDraft order, ordinals 0..n-1
        std::vector<std::string> question_ids; // in QuestionDraft order — a plan born with its open questions
    };

    // Creates a plan WITH its task batch in one transaction — the anti-0/0
    // invariant (ContextStream plans are born as prose
    // blobs with "0/0 tasks" progress theater) lives at this signature:
    // decomposing a plan is one call with an array, not N follow-ups. An
    // empty batch is still legal — "not yet decomposed" is a true state
    // the UI renders honestly — but a caller who HAS the steps can't be
    // forced to trickle them. `status` must be 'draft' or 'active': a
    // plan cannot be born done, superseded, or abandoned. `doc_path` is a
    // plain vault-relative path string, deliberately not validated
    // against any filesystem (a reference, not a live
    // vault dependency).
    // Trailing v21 additions are defaulted so every pre-batch caller
    // stands unchanged: `questions` (a plan born with its open questions,
    // the tasks-batch principle applied to rulings), `goal_id` (born into
    // a goal; empty = none, validated to exist), `importance` (the
    // 4-point within-tier weight). `stage_id` (also defaulted):
    // this plan's own default stage, born already set — empty = none,
    // validated to name a real stage belonging to THIS `goal_id` (a plan
    // can't be born staged into a goal it isn't a member of).
    [[nodiscard]] std::expected<CreatePlanResult, Error> create_plan(
        Database& db,
        std::string_view title,
        std::string_view summary, // empty = stored NULL
        std::string_view doc_path, // empty = stored NULL
        std::string_view status,  // "draft" | "active"
        const std::vector<TaskDraft>& tasks,
        const std::vector<WorkLink>& links,
        const WorkProvenance& provenance,
        const std::vector<QuestionDraft>& questions = {},
        std::string_view goal_id = {},
        int importance = 1,
        std::string_view stage_id = {});

    // Appends tasks to an existing plan (ordinals continue after the
    // current maximum), or — with nullopt — creates parentless todos
    // (ordinal NULL; a "todo" is a task with no plan,
    // which is the entirety of ContextStream's separate Todos feature).
    // With a plan, the tasks land in the PLAN's workspace regardless of
    // provenance.workspace_id — the container already decided where it
    // lives; provenance still supplies author/repo.
    [[nodiscard]] std::expected<std::vector<std::string>, Error> add_tasks(
        Database& db,
        std::optional<std::string_view> plan_id,
        const std::vector<TaskDraft>& tasks,
        const WorkProvenance& provenance);

    // Fields to change on a task; nullopt = leave untouched. `links` are
    // always appended (idempotent — the five-column PK dedups); `unlinks`
    // (F-B3a) removes waits_on links, the one removable relation.
    //
    // Transition rules enforced here (the schema's CHECK only closes the
    // vocabulary):
    //  - status "blocked" requires a 'blocks' link — either already on
    //    the task or in this call's `links` — or a non-empty `note`
    //    (ContextStream's Blocked is a bare flag with no edge; Kaarne's
    //    must say what it's blocked ON).
    //  - "done"/"cancelled" stamp closed_at and store `note` as
    //    close_note ("why cancelled / what shipped").
    //  - moving OUT of done/cancelled clears closed_at (close_note stays
    //    — an honest record that it was once closed and why).
    //  - `note` outside a closing transition lands in close_note too: it
    //    is the "why is this task in the state it's in" column, of which
    //    closure is one case (a blocked note reads "waiting on X").
    struct TaskUpdate
    {
        std::optional<std::string> status;
        std::optional<std::string> note;
        // `note` was written by a
        // TOOL (the build tool's "[build bj_..] ..." finish line), not a
        // person/agent. It is then recorded as a work_edit_history row
        // (field "attestation", text in `reason`) and close_note — the
        // human-facing note — is left untouched, so a worker's design/
        // handoff note is never displaced by an automatic status line.
        // Ignored when `note` is unset.
        bool note_is_attestation = false;
        // An APPEND-style note (the GUARD
        // refusal route): close_note becomes "<old>\n\n<note>" (just
        // `note` when empty) instead of being replaced, while the notes
        // log still gets only `note` itself — never a copy of every
        // earlier line. Ignored when `note` is unset or an attestation.
        bool note_appends = false;
        // The kind and headline of THIS
        // call's note row (validate_note_type). Either needs a non-empty
        // person/agent `note` (not an attestation); nullopt = untyped, the
        // note is stored as before.
        std::optional<std::string> note_kind;
        std::optional<std::string> note_title;
        std::optional<int> priority;
        std::vector<WorkLink> links;
        // waits_on
        // links to REMOVE from this task, each by its exact relation +
        // target_kind + target_id. Applied inside this update's transaction
        // BEFORE the blocked rule is judged and before `links` are added, so
        // a removed link no longer satisfies `blocked` and "replace the wrong
        // link" is one atomic call. Any relation other than "waits_on" is
        // refused (kLinkNotRemovableRefusal); a link the task does not carry
        // is refused too (never a silent success) -- either refusal leaves the
        // whole update unapplied. Each removal writes one edit-trail row
        // (kWaitsOnRemovedField). The target is NOT judged: a link whose
        // target has since been deleted or hidden must stay removable.
        std::vector<WorkLink> unlinks;
        // nullopt = untouched; empty string = unbind (falls back
        // to the plan's own goal_id again, live); non-empty = override,
        // validated to name a real goal — same convention as
        // PlanUpdate::goal_id below.
        std::optional<std::string> goal_id;
        // Same convention one tier down — nullopt = untouched;
        // empty string = unbind (falls back to the plan's own stage_id
        // again, live, or to nothing if the plan has none either);
        // non-empty = override, validated to name a real stage belonging
        // to this task's OWN resolved goal (its own goal_id override if
        // this same call sets one, else its plan's — a split task can
        // diverge to a different stage within the same goal; a loose
        // todo with its own goal_id can carry its own stage_id directly).
        std::optional<std::string> stage_id;
        // Plan membership — the goal_id override convention applied one
        // tier up: nullopt = untouched; empty string = detach (the task
        // becomes a standalone loose task — plan_id NULL, ordinal cleared
        // too, matching add_tasks' own nullopt-plan/parentless-todo
        // shape); non-empty = reassign to that plan, validated to name a
        // REAL existing plan the same way goal_id is, and re-ordinaled to
        // land after the target plan's current maximum (the same
        // continuation rule add_tasks uses when a task joins a plan
        // fresh) rather than keeping an ordinal meaningful only in the
        // OLD plan's ordering. Deliberately orthogonal to goal_id: moving
        // a task between plans never touches its (inherited or
        // overridden) goal attribution.
        std::optional<std::string> plan_id;
        // Real mutability — nullopt = untouched; a non-nullopt
        // title may not be empty (a task always needs one, create_plan's
        // own rule extended to edits); body's empty string IS a legal new
        // value (clearing it). Each records its OLD value to
        // work_edit_history before the write lands.
        std::optional<std::string> title;
        std::optional<std::string> body;
        // Who is making this edit — recorded on any history row this
        // update produces; nullopt = the operator, WorkProvenance's own
        // convention (never a tool argument the caller can spoof).
        std::optional<std::int64_t> edited_by;
    };
    [[nodiscard]] std::expected<void, Error> update_task(Database& db, std::string_view task_id, const TaskUpdate& update);

    // Plan transitions. Setting `superseded_by` forces status
    // 'superseded'; asking for status 'superseded' WITHOUT naming a
    // successor is rejected (supersession is a pointer, not a label).
    struct PlanUpdate
    {
        std::optional<std::string> status;
        std::optional<std::string> superseded_by;
        std::vector<WorkLink> links;
        // goal binding — a goal id to bind to (validated), or the
        // empty string to unbind (descope). nullopt = untouched.
        std::optional<std::string> goal_id;
        // The reason a "drop
        // from goal" dashboard action forces before it proceeds, recorded
        // on this goal_id change's own work_edit_history row (nullopt =
        // none given — the MCP tool's own callers today; a real value
        // once the dashboard modal wires one through). Only
        // meaningful alongside a non-nullopt goal_id above; ignored
        // otherwise (nothing to attach it to).
        std::optional<std::string> goal_reason;
        // This plan's own default stage — a stage id to bind
        // to (validated to belong to the SAME goal this plan resolves to
        // — `goal_id` above if this same call also rebinds the goal,
        // else the plan's current one; empty rejected if there is no
        // goal to validate against), or the empty string to unbind.
        // nullopt = untouched.
        std::optional<std::string> stage_id;
        // The within-tier weight, 0-3. nullopt = untouched.
        std::optional<int> importance;
        // Real mutability,
        // paired with the work_edit_history trail — title/summary/
        // doc_path are no longer write-once. nullopt = untouched; a
        // non-nullopt title may not be empty (create_plan's own rule,
        // extended to edits); summary/doc_path's empty string IS a legal
        // new value (clearing them, doc_path's own "attach OR change OR
        // clear" need from the friction report that motivated this).
        std::optional<std::string> title;
        std::optional<std::string> summary;
        std::optional<std::string> doc_path;
        // A plan has no close_note column (task/goal's
        // single-latest-value field doesn't fit a plan: it never closes on
        // its own account the same way, and a Chief writes one of these at
        // EVERY wave boundary, not just once at the end). Reuses the SAME
        // work_edit_history table title/summary/doc_path/goal_id/status
        // already write to instead — no new schema column — but as an
        // accumulating field_name="note" row per call (old_value left
        // empty; the note text itself rides in that row's own `reason`
        // column, already meant for "why did this change happen"), so
        // `work(get)` can list every note ever left, newest first,
        // distinct from those single-value-overwrite fields. nullopt =
        // untouched; unlike title, an empty note is refused at the tool
        // layer (a blank status update says nothing) rather than here.
        std::optional<std::string> note;
        // TaskUpdate's note_kind /
        // note_title, same rules -- each needs a non-empty `note`.
        std::optional<std::string> note_kind;
        std::optional<std::string> note_title;
        // Who is making this edit — WorkProvenance's own convention
        // (nullopt = the operator, never a tool argument).
        std::optional<std::int64_t> edited_by;
    };
    // v101 membership rules — the same in update_task:
    // binding a stage that has PASSED is refused ("stage has passed — reopen
    // it or descope the plan"); an open or planned stage is fine;
    // binding a goal that is FROZEN, when it is not already this plan's /
    // task's goal, is refused ("release is frozen — bind to the next
    // release"); unbinding (empty string) and descoping out stay allowed.
    // v21 additions to the transition rules: `done` is REFUSED while the
    // plan has open questions (a shipped plan with unruled questions is a
    // lie — answer or withdraw first; the refusal lists them), mirroring
    // the goal's own reached-refusal one tier down.
    [[nodiscard]] std::expected<void, Error> update_plan(Database& db, std::string_view plan_id, const PlanUpdate& update);

    // The exact gate update_plan's own done-close refusal above already
    // proves: true iff `plan_id` has at least one question with
    // status='open'. Exposed here (not just inline in update_plan) so
    // ToolsWork.cpp's task-close path can reuse the identical check when
    // deciding whether a draft plan just became active-worthy.
    [[nodiscard]] std::expected<bool, Error> plan_has_open_questions(Database& db, std::string_view plan_id);

    // Which entity an opaque work id names — the `work` tool's `update`
    // takes one `id` argument and dispatches on the answer. nullopt = no
    // work entity has this id. v21: four kinds.
    [[nodiscard]] std::expected<std::optional<std::string>, Error> resolve_work_id(Database& db, std::string_view id); // "plan" | "task" | "question" | "goal" | "stage"

    // The short-id form agents quote (a kind word plus
    // an 8-character prefix). `candidates` holds every plan/task/question/goal whose id
    // starts with the prefix (capped at kWorkIdPrefixCandidateCap); `match` is
    // set ONLY when exactly one does -- zero or several never guess, the
    // caller reports "not found" or the ambiguity from `candidates`. A prefix
    // that is shorter than 8 chars or not hex matches nothing. Stages are not
    // addressable this way. `workspace_id` narrows to one workspace.
    inline constexpr std::size_t kWorkIdPrefixCandidateCap = 8;
    struct WorkIdPrefixHit
    {
        std::string kind; // "plan" | "task" | "question" | "goal"
        std::string id;
    };
    struct WorkIdPrefixResolution
    {
        std::optional<WorkIdPrefixHit> match;
        std::vector<WorkIdPrefixHit> candidates;
    };
    [[nodiscard]] std::expected<WorkIdPrefixResolution, Error> resolve_work_id_prefix(
        Database& db, std::string_view prefix, std::optional<std::int64_t> workspace_id = std::nullopt);

    // ------------------------------------------------------------------
    // Backlinks: the reverse of work_link. Every chip the
    // dashboard already draws answers "what does THIS entity point at";
    // this answers "what points AT this entity" — the single load-bearing
    // piece the wiki's map and every detail view's "Linked here" card both
    // need. work_link's owner is a plan/task/question, plus (v48)
    // 'session' — orchestrator(action="launch")'s own
    // delegation link — so the title/status resolved back is always one
    // of those four kinds — never a memory, file, or symbol, which only
    // ever appear as a target, never an owner.
    // ------------------------------------------------------------------

    struct BacklinkRow
    {
        std::string owner_kind; // "plan" | "task" | "question" | "session"
        std::string owner_id;
        std::string owner_title;
        std::string owner_status;
        std::string owner_plan_id; // task/question's plan; empty = the owner IS a plan/session, or a parentless todo/loose question
        std::string relation;
    };

    // `target_kind`/`target_id` name the entity being linked TO (a memory,
    // file, symbol, session, commit, or another plan — anything the
    // link vocabulary allows as a target). Newest-linking-kind-first is not
    // a thing work_link tracks (no linked_at column) — ordered by owner
    // kind/id/relation instead, matching fetch_links' own tie-break.
    [[nodiscard]] std::expected<std::vector<BacklinkRow>, Error> list_backlinks(
        Database& db, std::string_view target_kind, std::string_view target_id);

    // The forward direction: every WorkLink `owner_kind`/`owner_id` itself
    // points AT (target_kind/target_id/relation), ordered the same way
    // add_work_links' own callers already read them back (target_kind,
    // target_id, relation). The need: given a
    // session id, "what has this session's own `spawned_by` link pointed
    // at" (its children) — a plain `owner_kind='session'` query
    // list_backlinks can't answer (that walks the OTHER direction). No
    // existence check on the owner (same as list_backlinks itself) — an
    // unknown or deleted owner id just returns an empty list, not an
    // error.
    [[nodiscard]] std::expected<std::vector<WorkLink>, Error> list_links(
        Database& db, std::string_view owner_kind, std::string_view owner_id);

    // The bulk cousin of list_backlinks — "how much work touched EACH of
    // these" rather than "what touched this one." Grouped over the whole
    // work_link table for the given target_kind (not scoped to an id
    // list — dogfood scale makes a full grouped scan cheaper than
    // building a dynamic IN(...) clause, and the caller only looks up the
    // ids it cares about). Powers the wiki map's provenance annotations:
    // a file or symbol with a nonzero count is
    // where work concentrated.
    [[nodiscard]] std::expected<std::unordered_map<std::string, std::int64_t>, Error> backlink_counts(
        Database& db, std::string_view target_kind);

    // ------------------------------------------------------------------
    // Session ancestry (delegation
    // depth up to 5). work_link's own 'spawned_by'
    // relation IS the parent chain: a row {owner_kind='session',
    // owner_id=PARENT, target_kind='session', target_id=CHILD,
    // relation='spawned_by'} means CHILD was spawned by PARENT (see the
    // launch site's own comment, ToolsOrchestrator.cpp, and
    // list_backlinks' own doc comment above — this reuses the exact same
    // relation string). Walking that chain per row (agent_session_row_json
    // used to, via list_backlinks) is an O(n) queries-for-n-sessions
    // pattern that doesn't scale to `?workspace=all` at
    // 5-level fan-out — these two entry points are the single-recursive-
    // CTE replacement, the same "one real query, not N+1" discipline
    // list_agent_sessions_for_workspaces already established for the
    // workspace-scoping case.
    // ------------------------------------------------------------------

    struct SessionAncestry
    {
        // 0 = root (operator-launched — no spawned_by parent at all).
        int depth = 0;
        // The top-of-chain ancestor; the session's own id when depth == 0.
        std::string root_session_id;
    };

    // depth/rootSessionId for every id in `session_ids`, in ONE query.
    // Walks UP each id's own spawned_by chain, so cost scales with the
    // LISTED set's own ancestor-chain lengths (bounded by the platform's
    // own delegation-depth cap), not with how many sessions have ever
    // existed. Cycle-safe: a corrupt spawned_by loop is caught by an
    // in-path guard (the walk simply stops re-entering a session id
    // already visited on that branch) rather than relying on SQLite's own
    // recursion budget to save it — the query always terminates. An id
    // absent from the returned map (shouldn't happen — the base case seeds
    // one row per input id) means "unknown, treat as its own root."
    [[nodiscard]] std::expected<std::unordered_map<std::string, SessionAncestry>, Error> compute_session_ancestry(
        Database& db, const std::vector<std::string>& session_ids);

    // The other direction — the `under=<sessionId>` subtree filter
    // (ToolsOrchestrator.cpp's `sessions` action, GET /api/agent-sessions):
    // every session that has `session_id` as an ancestor via spawned_by,
    // at ANY depth, not just direct children. Same cycle guard as
    // compute_session_ancestry. `session_id` itself is never included in
    // the result (a session is not its own descendant).
    [[nodiscard]] std::expected<std::vector<std::string>, Error> list_session_descendant_ids(
        Database& db, std::string_view session_id);

    // "Stop the whole subtree deepest-first, list every stopped
    // id": the cascade order the /stop, /kill and `delete`-refusal call
    // sites need, built on top of the two primitives above rather than a
    // third recursive CTE. `session_id` itself is never included (same
    // convention as list_session_descendant_ids) — a caller acting on the
    // whole subtree appends it last, once every descendant has been
    // handled. Ordering proof: an ancestor of any node X always has a
    // strictly smaller ABSOLUTE depth (distance from the true root of the
    // whole tree, not re-rooted at `session_id`) than X does, so sorting
    // the flat descendant set by absolute depth descending already yields
    // a valid deepest-first walk — no need to reconstruct parent/child
    // edges here to get that ordering right. A depth tie only ever occurs
    // between siblings/cousins (neither is the other's ancestor), so its
    // own tie-break order is deliberately unspecified.
    [[nodiscard]] std::expected<std::vector<std::string>, Error> list_session_descendant_ids_deepest_first(
        Database& db, std::string_view session_id);

    // ------------------------------------------------------------------
    // goal stages: a goal's own internal phases/lanes. Real
    // FK membership this time (plan.stage_id/task.stage_id resolve to
    // these rows) — an earlier near-identical table was removed
    // precisely because
    // nothing referenced it. Strictly scoped to ONE goal each; never
    // gates that goal's own reached/dropped transition.
    // Defined ahead of GoalOverview below, which embeds a vector of these.
    // ------------------------------------------------------------------

    struct GoalStageRow
    {
        std::string stage_id;
        std::string goal_id;
        std::string title;
        // Nullable ON PURPOSE — see goal_stage's own schema comment:
        // 1,2,3... reads as sequential phases; NULL/shared values read
        // as an unordered lane group, one mechanism instead of a
        // separate "track" column.
        std::optional<std::int64_t> ordinal;
        // Planned | open | passed — the stage's own lifecycle
        // (update_goal_stage owns the transitions).
        std::string status;
        std::string created_at;
        std::string updated_at;
        std::string closed_at;  // empty = not passed (stamped with passed_at)
        std::string close_note; // empty = none; a reopen's note lands here
        std::string opened_at;  // empty = never opened
        std::string passed_at;  // empty = not passed
        // The stage's scope / wording,
        // markdown; empty = none written (NULL).
        std::string body;
        // ---- derived on read — never stored ----
        // The stage-scope goal_gate rows, evaluated now.
        std::vector<GoalGateState> gates;
        // The newest Maintainer-or-above approval on this stage, if any.
        struct Review
        {
            bool approved = false;
            std::optional<std::int64_t> by;
            std::string at;
        } review;
        // This stage's member plans (plan.stage_id = this stage, split-aware:
        // a task.stage_id override moves that task's share — the
        // subset math, see compute_work_membership).
        struct Plans
        {
            std::int64_t done = 0;
            std::int64_t total = 0;
            std::vector<std::string> open_titles; // first 5
        } plans;
        // The changes landed into this stage (ChangeStore), newest first.
        std::vector<ChangeRow> landed;
        // passed_at is set and some gate no longer passes (a change landed
        // into a passed stage, a manual gate unticked or added): the read
        // says so, nothing reopens the stage (no silent state change).
        bool red_after_pass = false;
    };

    // ------------------------------------------------------------------
    // goals: the milestone tier. A grouping, never a work atom
    // (no priority, no blocked, no links in v1 — the tier test).
    // ------------------------------------------------------------------

    struct GoalOverview
    {
        std::string goal_id;
        std::string title;
        std::string summary;
        std::string status; // planned | current | frozen | reached | dropped
        std::optional<std::int64_t> ordinal;
        std::string created_at;
        std::string updated_at;
        std::string closed_at;  // empty = open
        std::string close_note; // empty = none
        std::int64_t workspace_id = 0;
        // An "unsplit" member (plan.goal_id = this goal, no task
        // on it overrides anywhere) counts done via plan.status='done',
        // exactly as before task-level ownership existed. A "split" plan
        // (some task on it carries an explicit goal_id, anywhere) counts
        // done via task math instead — THIS goal's own subset of the
        // plan's tasks, cancelled tasks excluded from both denominator
        // and numerator; a subset emptied by cancellation/override drops
        // the plan from these counts entirely (no vacuous 0/0 "done").
        std::int64_t plan_total = 0;
        std::int64_t plan_done = 0;
        // Parentless todos with their own goal_id (the "loose work"
        // convention, extended) — never folded into plan_total/plan_done,
        // a goal's own separate line. Cancelled todos excluded the same way.
        std::int64_t loose_task_total = 0;
        std::int64_t loose_task_done = 0;
        // This goal's own stages (ordinal-ordered, nulls
        // last: see list_goal_stages' own comment for why). Populated by
        // list_goals the same N+1-is-fine-at-dogfood-scale way `links`
        // already is elsewhere in this file. What the "goal detail" read
        // shape actually renders — a stage with no plan/task pointing at
        // it is still listed here (display is honest either way), but
        // nothing else in this codebase treats an unreferenced stage as
        // meaningful membership.
        std::vector<GoalStageRow> stages;
        // ---- v101 release columns ----
        std::string tag;          // empty = none (optional)
        std::string release_note; // markdown; empty = none
        std::string released_sha; // the attested primary tip the release was cut at
        std::string frozen_at;    // empty = not frozen
        // ---- derived on read ----
        // The release-scope goal_gate rows, evaluated (list_goals' tip_sha;
        // none passed -> the tip gates read 'unknown').
        std::vector<GoalGateState> gates;
        // Roll-up, SYNTHESIZED one per stage: green when the stage has
        // passed and is not red after pass, red otherwise.
        struct StagePassed
        {
            std::string stage_id;
            std::string title;
            std::string state; // green | red
            std::string detail;
        };
        std::vector<StagePassed> stage_passed;
        ReviewSummary reviews; // subject goal, newest verdict per reviewer
        ChangeCounts change_counts;
    };

    // The member facts of every goal and every stage in one workspace, in
    // ONE pass over its plans and tasks: a goal's members are the
    // reached-refusal rule's members (unsplit plans with plan.goal_id, the
    // goal's subset of split plans); a stage's are the same math keyed on
    // the resolved stage — a task's stage_id override, else its plan's
    // stage_id while the task resolves to the plan's own goal.
    struct WorkMembership
    {
        std::unordered_map<std::string, WorkScopeMembers> goals;
        std::unordered_map<std::string, WorkScopeMembers> stages;
    };
    [[nodiscard]] std::expected<WorkMembership, Error> compute_work_membership(Database& db, std::int64_t workspace_id);
    // One goal's / one stage's slice of the above (empty when it has none).
    [[nodiscard]] std::expected<WorkScopeMembers, Error> goal_members(Database& db, std::string_view goal_id);
    [[nodiscard]] std::expected<WorkScopeMembers, Error> stage_members(Database& db, std::string_view stage_id);

    // The body of the critical decision a reached goal writes (the tool's
    // side effect — ToolsWork's goal branch): the summary, the member count
    // line, and (v101) the release note appended under a "Release note"
    // heading when the goal has one.
    [[nodiscard]] std::string goal_reached_decision_body(const GoalOverview& goal);

    // Born planned or current only — a goal cannot be born reached or
    // dropped, the plan-birth rule one tier up. v101: its computed release
    // gates are created with it (ensure_computed_gate_rows).
    [[nodiscard]] std::expected<std::string, Error> create_goal(
        Database& db,
        std::string_view title,
        std::string_view summary, // empty = NULL
        std::string_view status,  // "planned" | "current"
        std::optional<std::int64_t> ordinal,
        const WorkProvenance& provenance,
        std::string_view tag = {}); // empty = no tag; set in the birth INSERT, one transaction

    // Born planned or open only (v101; the pre-v101 word "current" is still
    // accepted and stored as "open" — the `work stage` tool passes it). A
    // stage born open runs the same checks as planned→open in
    // update_goal_stage (parent goal current|frozen; an ordered stage needs
    // every lower ordinal passed and no other ordered stage open) and stamps
    // opened_at. `goal_id` must name a real goal. Its computed stage gates
    // are created with it (ensure_computed_gate_rows).
    [[nodiscard]] std::expected<std::string, Error> create_goal_stage(
        Database& db,
        std::string_view goal_id,
        std::string_view title,
        std::optional<std::int64_t> ordinal,
        std::string_view status, // "planned" | "open" (legacy "current" = "open")
        const WorkProvenance& provenance);

    // One stage by id — the same "resolve the workspace off the row
    // itself" shape get_task uses, so a caller (work(action="get"/
    // "update")) never needs its own goal_id lookup first.
    [[nodiscard]] std::expected<std::optional<GoalStageRow>, Error> get_goal_stage(Database& db, std::string_view stage_id);

    // "create/list only" was this v1's own ruled minimal
    // scope, but a stage's title turned out to need the same correction
    // path plan/task/question titles already have (a live authoring
    // slip, "&amp;" in a stage title, had no fix). Deliberately NOT
    // the full title-edit machinery: a title correction still leaves
    // no edit-history trail (v101 widened work_edit_history to admit
    // 'stage', and status transitions below use it; the title edit was left
    // as it was). Ordinal stays immutable.
    //
    // The stage lifecycle. ONE transaction
    // checks and writes; every refusal names what blocks it:
    //  - planned→open: the parent goal is current or frozen; an ORDERED stage
    //    (ordinal set) also needs every lower-ordinal stage passed and no
    //    other ordered stage open; a lane (ordinal NULL) needs only the goal
    //    open. Stamps opened_at.
    //  - open→passed: every stage gate passes (green/ticked) AND a
    //    Maintainer-or-above approve review on the stage exists
    //    (find_maintainer_approval). The refusal lists every failing gate
    //    and the missing approval. Stamps passed_at (and closed_at).
    //  - passed→open (reopen): needs a `note` (stored in close_note);
    //    clears passed_at/closed_at; refused while a later ordered stage is
    //    open.
    //  - nothing else (planned→passed, back to planned, same status).
    // A status change writes a work_edit_history row (entity 'stage', field
    // 'status', the note as its reason). `note` without `status` is refused
    // (a stage note has nowhere to live but a reopen).
    //
    // `body` — the stage's scope text
    // (nullopt = untouched, empty = cleared to NULL). A title or body edit
    // that actually changes the value writes a work_edit_history row
    // (entity 'stage', field 'title' / 'body', the old value) — the trail
    // left out for the title.
    //
    // `ordinal` — tri-state.
    // Outer nullopt = untouched (the default every existing caller keeps);
    // an inner value = set to that number; an inner nullopt = make it a lane.
    // Applied only when the value actually changes, and only while the stage
    // is 'planned' ("a stage changes its kind or number only while planned
    // (it is <status>)"); a number another ordered stage of the same goal
    // holds is refused ("stage N is taken by <title> — use reorder" —
    // reorder_goal_stages renumbers). A lane → ordered move takes the number
    // given. With a status change in the same call, the planned→open rule is
    // checked against the NEW ordinal. Each change writes a work_edit_history
    // row (entity 'stage', field 'ordinal', old_value the old number or
    // 'lane', reason "<old> → <new>").
    struct GoalStageUpdate
    {
        std::optional<std::string> title;
        std::optional<std::string> body; // nullopt = untouched, "" = cleared
        std::optional<std::string> status; // "open" | "passed"
        std::optional<std::string> note;
        std::optional<std::optional<std::int64_t>> ordinal; // nullopt = untouched; inner nullopt = lane
        std::optional<std::int64_t> edited_by; // nullopt = the operator
    };
    [[nodiscard]] std::expected<bool, Error> update_goal_stage(Database& db, std::string_view stage_id, const GoalStageUpdate& update);

    // Renumber 1…n on drag:
    // `stage_ids` is EVERY ordered stage of the goal (ordinal set) in the
    // wanted order; lanes are untouched and may not appear. ONE transaction
    // renumbers them 1…n and writes a work_edit_history row (field 'ordinal')
    // per stage whose number changes. Refused, with nothing written: an
    // unknown goal; an id that is not an ordered stage of this goal (a lane
    // is named as such); a duplicate; a missing ordered stage; an open or
    // passed stage moved off its place in the order (they keep their place;
    // planned stages move around them).
    [[nodiscard]] std::expected<void, Error> reorder_goal_stages(
        Database& db, std::string_view goal_id, const std::vector<std::string>& stage_ids, std::optional<std::int64_t> edited_by = std::nullopt);

    // Removes a planned, empty stage in ONE
    // transaction — its computed goal_gate rows go with it
    // (delete_stage_gate_rows) and the goal gains a work_edit_history row
    // (field 'stage_removed', old_value the stage title, reason
    // "stage <stage_id>"). Refused naming every blocker: a status other than
    // planned; plan.stage_id / task.stage_id rows pointing at it ("2 plans
    // still bound (…)", "1 task still bound (…)"); a manual gate on it
    // ("1 manual check (…)"). An unknown id is
    // "stage_id: no stage with id `…`".
    [[nodiscard]] std::expected<void, Error> delete_goal_stage(
        Database& db, std::string_view stage_id, std::optional<std::int64_t> edited_by = std::nullopt);

    // A MANUAL gate's title is corrected, or
    // the manual gate removed, from the Stages page. A computed kind refuses
    // ("gate: <kind> is computed on read — only a manual gate is renamed" /
    // "... removed"); an unknown id is "gate: no gate with id `…`"; an empty
    // title "gate: a gate needs a title". A rename keeps the tick state. One
    // transaction each, and each leaves a work_edit_history row on the
    // gate's SCOPE — entity 'stage' (a stage gate) or 'goal' (a release
    // gate), field 'gate_title' / 'gate_removed', old_value the title before,
    // reason "gate <gate_id>" — because work_edit_history.entity_kind has no
    // 'gate' (widening that CHECK means rebuilding the notes log), and the
    // stage's own history is where a reader looks for "who changed my gate".
    // A rename to the same title writes nothing.
    [[nodiscard]] std::expected<void, Error> rename_goal_gate(
        Database& db, std::string_view gate_id, std::string_view title, std::optional<std::int64_t> edited_by);
    [[nodiscard]] std::expected<void, Error> delete_goal_gate(
        Database& db, std::string_view gate_id, std::optional<std::int64_t> edited_by);

    // Ordinal order, NULLS LAST (a documented choice, not an SQLite
    // default: ordered phases are the primary reading — 1, 2, 3... tells
    // the sequential story top-to-bottom — so they lead; unordered rows
    // read as a trailing lane group rather than burying the phases under
    // them), then created_at/stage_id as a deterministic tie-break.
    [[nodiscard]] std::expected<std::vector<GoalStageRow>, Error> list_goal_stages(Database& db, std::string_view goal_id);

    struct GoalUpdate
    {
        std::optional<std::string> status;
        std::optional<std::int64_t> ordinal;
        std::optional<std::string> note;
        // The release fields. tag / release_note:
        // nullopt = untouched, empty = cleared. tip_sha: the primary tip the
        // CALLER resolved (Storage stays git-free) — the tip gates are
        // evaluated against it inside the transaction and a reached goal
        // stores it as released_sha; empty/nullopt = none (the tip gates
        // read 'unknown', which blocks reached).
        std::optional<std::string> tag;
        std::optional<std::string> release_note;
        std::optional<std::string> tip_sha;
        std::optional<std::int64_t> edited_by; // nullopt = the operator
        // The builder's header edit. title:
        // nullopt = untouched, empty refused; summary: nullopt = untouched,
        // empty = cleared (NULL). A real change writes a work_edit_history
        // row (entity 'goal', field 'title' / 'summary', the old value) and
        // keeps work_fts in step.
        std::optional<std::string> title;
        std::optional<std::string> summary;
    };
    // The close discipline (user-ruled): `reached` is
    // refused while member plans are open (draft/active) — the refusal
    // lists them; descope or close them first. `dropped` requires a note
    // (goals die for reasons worth recording). Both stamp closed_at;
    // moving back to planned/current clears it (note kept as history).
    // The reach auto-decision is the TOOL's side-effect, not storage's —
    // as before (goal_reached_decision_body builds its body).
    //
    // v101 release lifecycle, same single transaction:
    //  - current→frozen at any time (stamps frozen_at); only a current goal
    //    freezes. A frozen release refuses NEW member binding (update_plan /
    //    update_task / create_plan / add_tasks goal=), descoping out and
    //    stage transitions stay allowed.
    //  - frozen→current (or planned) needs a note; clears frozen_at.
    //  - reached additionally requires every stage passed and not red after
    //    pass (a goal with zero stages skips this), every release-scope gate
    //    passing (evaluated with tip_sha), and a Maintainer-or-above approve
    //    review on the goal. One refusal lists the open members (the
    //    pre-v101 message, first), every unpassed stage, every failing gate
    //    and the missing approval. A reached goal stores tip_sha as
    //    released_sha.
    //  - current→planned is refused while any stage of
    //    the goal is open ("a release goes back to planned only while no
    //    stage is open — <stage title> is open"). planned→current unchanged.
    // Status changes write a work_edit_history row (entity 'goal').
    [[nodiscard]] std::expected<void, Error> update_goal(Database& db, std::string_view goal_id, const GoalUpdate& update);

    // Ordinal order (v1 before v2), then created order. All statuses —
    // hiding reached/dropped is the presentation layer's call. `tip_sha`
    // (v101): the tip the release gates are evaluated against; empty =
    // none passed (the tip gates read 'unknown').
    // `membership_out`, when given, receives the
    // workspace's WorkMembership from the SAME plan/task scan list_goals
    // already runs, so a caller that also needs it does not scan twice.
    [[nodiscard]] std::expected<std::vector<GoalOverview>, Error> list_goals(
        Database& db, std::int64_t workspace_id, std::string_view tip_sha = {}, WorkMembership* membership_out = nullptr);

    // ------------------------------------------------------------------
    // questions: agents pose, humans rule.
    // ------------------------------------------------------------------

    // A proposed answer: any Contributor's suggestion, accumulated
    // on a still-open question ahead of the Maintainer's ruling. Write-once
    // (no edit/withdraw in v1 — see question_proposal's own schema
    // comment); author_id follows WorkProvenance's own convention (from
    // CallContext::principal, never a tool argument — nullopt = the
    // operator).
    struct ProposalRow
    {
        std::string proposal_id;
        std::string question_id;
        std::string body;
        std::optional<std::int64_t> author_id;
        std::string created_at;
        // The proposal's images, metadata
        // only, n order. Filled by every read that returns a ProposalRow.
        std::vector<QuestionAttachmentRecord> attachments;
    };

    struct QuestionRow
    {
        std::string question_id;
        std::string plan_id; // empty = loose question to the team
        std::string title;
        std::string body;
        std::string options_json; // opaque here; the tool owns the shape
        std::string anchor;
        std::string status; // open | answered | withdrawn
        int priority = 1;
        std::string answer;                       // the ruling (or the withdrawal note)
        std::optional<std::int64_t> chosen_option; // index into options_json
        std::optional<std::int64_t> answered_by;
        std::string answered_at;
        std::optional<std::int64_t> ordinal;
        std::int64_t workspace_id = 0;
        std::vector<WorkLink> links;
        // Which proposal (if any) this ruling accepted as-is —
        // empty = no proposal accepted (either zero proposals existed, or
        // the Maintainer wrote/synthesized their own text instead).
        std::string accepted_proposal_id;
        // Every proposal on this question, oldest first — the read
        // exposure a human/agent needs to see before ruling. Populated by
        // get_question/list_questions the same way `links` already is (a
        // follow-up query per row, not a JOIN — proposals are rare enough
        // that N+1 here costs nothing at dogfood scale).
        std::vector<ProposalRow> proposals;
        // title/body's edit trail, oldest first — same N+1
        // population as `proposals` above (get_question/list_questions
        // only).
        std::vector<EditHistoryEntry> edit_history;
        // The schema's own question.created_at/
        // updated_at columns existed since v21 but were never read back
        // here (a genuine gap, not a deliberate omission); needed now so
        // the derived-notification feed can order by "how recently was
        // this actually raised." empty = never set (a pre-created_at-
        // column row, none should exist in practice since the column has
        // always been written at insert time).
        std::string created_at;
        std::string updated_at;
        // See QuestionDraft. ruled_by_node "" = the user.
        int tier = 2;
        std::string tier_source = "asker";
        std::string ruled_by_node;
        // The images asked with the question
        // and the images of its ruling -- metadata only (the bytes are
        // read_question_attachment's), each in n order. Filled by get_question,
        // list_questions and list_questions_for_workspaces from ONE query per
        // call (list_question_attachments_for), never one per row. An accepted
        // proposal's images stay on that proposal (`proposals[].attachments`);
        // they are not copied here.
        std::vector<QuestionAttachmentRecord> attachments;
        std::vector<QuestionAttachmentRecord> answer_attachments;
    };

    // Batch creation, the create_plan-tasks principle: plan-scoped
    // questions inherit the plan's workspace and continue its question
    // ordinals; nullopt plan = loose questions (the todo precedent).
    // Questions are born open, always.
    [[nodiscard]] std::expected<std::vector<std::string>, Error> create_questions(
        Database& db,
        std::optional<std::string_view> plan_id,
        const std::vector<QuestionDraft>& questions,
        const WorkProvenance& provenance);

    // The ruling. At least one of `answer` text / `chosen_option` is
    // required (both allowed — an option pick plus a caveat is the common
    // real ruling). Re-answering an already-answered question is legal —
    // the ruling changes, answered_at/answered_by update; superseding the
    // earlier DECISION MEMORY is the tool layer's job (history lives
    // there, not here). chosen_option bounds are the tool's to validate
    // (options_json is opaque TEXT at this layer); storage only refuses
    // negatives.
    // The proposed-answers extension's `accepted_proposal_id` (default
    // nullopt — every prior caller stands unchanged): when given, storage
    // validates it names a real proposal ON THIS question (a real FK-shaped check, unlike
    // chosen_option's opaque-JSON bounds which stay the tool's job) and
    // stores it verbatim — the attribution pointer read back via
    // QuestionRow::accepted_proposal_id. Resolving "use the proposal's own
    // body as the answer text when the caller passed none" is the TOOL's
    // job (rule_question), same division as chosen_option's label lookup.
    // `attachments` are stored in the
    // question's 'ruling' slot and `remove_attachments` names ruling images (by
    // their n) to drop, all inside the ONE transaction that writes the ruling
    // (joined when the caller already holds one). A re-answer KEEPS the
    // ruling's images: only a listed n goes, and the new files are appended.
    // An n that is not on the ruling refuses the whole call -- nothing is
    // written, so a retried re-answer cannot add its files twice. (A caller
    // that holds the transaction itself must roll it back on an error, as for
    // every joined write.)
    [[nodiscard]] std::expected<void, Error> answer_question(
        Database& db,
        std::string_view question_id,
        std::string_view answer, // may be empty when chosen_option is set
        std::optional<std::int64_t> chosen_option,
        std::optional<std::int64_t> answered_by,
        std::optional<std::string_view> accepted_proposal_id = std::nullopt,
        const std::vector<ChannelAttachmentInput>& attachments = {},
        const std::vector<int>& remove_attachments = {});

    // Retraction needs a reason — the blocked-needs-a-note discipline.
    // The note lands in `answer` (status disambiguates its meaning).
    [[nodiscard]] std::expected<void, Error> withdraw_question(
        Database& db, std::string_view question_id, std::string_view note, std::optional<std::int64_t> withdrawn_by);

    // A question's own title/body were write-once, same as a
    // plan/task's; this is their edit path, deliberately separate from
    // answer_question/withdraw_question (those are STATUS transitions —
    // ruling/retracting — this is correcting the question's own text, an
    // orthogonal axis). options_json/anchor stay immutable — only
    // title/summary/doc_path/body are editable here, not a
    // question's structured option set. nullopt = untouched; title may
    // not be set empty (a question always needs one); body's empty string
    // IS legal (clearing it).
    struct QuestionContentUpdate
    {
        std::optional<std::string> title;
        std::optional<std::string> body;
        std::optional<std::int64_t> edited_by;
        // Move the question onto this plan id ("" = loose), in any status. Only the
        // container changes (answer, options, proposals, tier and decision memory stay); the old plan lands in the
        // edit trail (field "plan"); the new plan must be in the question's workspace.
        std::optional<std::string> plan_id;
    };
    [[nodiscard]] std::expected<void, Error> update_question_content(
        Database& db, std::string_view question_id, const QuestionContentUpdate& update);

    // A human re-tiers an OPEN question. The new tier and the node
    // that now rules it (empty = the user) are stored, tier_source becomes
    // 'human', and the OLD tier and ruled_by_node land in the edit trail (fields
    // "tier" and "ruled_by_node", editedBy). Refused for an unknown question, a
    // tier outside 1..3, or a question that is no longer open.
    [[nodiscard]] std::expected<void, Error> update_question_tier(Database& db, std::string_view question_id, int tier,
        std::string_view ruled_by_node, std::optional<std::int64_t> edited_by);

    // Any Contributor proposes an answer to a still-open
    // question. Refused once the question has left 'open' (answered or
    // withdrawn) — the standing can't-act-on-a-closed-thing rule
    // (create_plan refusing a born-done row is the same discipline one
    // tier up). `author_id` follows WorkProvenance's convention but takes
    // the bare id directly (a proposal has no other provenance to carry —
    // workspace/repo are inherited from the question itself, not restated).
    // `attachments` are stored in the
    // 'proposal' slot under the new proposal's id, in the same transaction as
    // the proposal row (joined when the caller already holds one).
    [[nodiscard]] std::expected<std::string, Error> propose_answer(
        Database& db, std::string_view question_id, std::string_view body, std::optional<std::int64_t> author_id,
        const std::vector<ChannelAttachmentInput>& attachments = {});

    // Every proposal on one question, oldest first, each with its images'
    // metadata (one extra query for the question) — the same rows QuestionRow's
    // own `proposals` carries.
    [[nodiscard]] std::expected<std::vector<ProposalRow>, Error> list_proposals(Database& db, std::string_view question_id);

    // One proposal by id; nullopt = no such id. rule_question's lookup when
    // an `answer` call names a `chosen_proposal_id` to accept.
    [[nodiscard]] std::expected<std::optional<ProposalRow>, Error> get_proposal(Database& db, std::string_view proposal_id);

    struct QuestionFilter
    {
        std::optional<std::string> plan_id;
        std::optional<std::string> status;
    };
    [[nodiscard]] std::expected<std::vector<QuestionRow>, Error> list_questions(
        Database& db, std::int64_t workspace_id, const QuestionFilter& filter);

    // Notifications rail all-workspaces mode, same idiom as
    // AgentSessionStore's list_agent_sessions_for_workspaces:
    // a real set-filtered SQL query, not the single-workspace
    // overload above N+1-looped over a workspace list at the call site.
    //   - `workspace_ids` nullopt  -> every workspace, no filter at all
    //     (the admin case).
    //   - `workspace_ids` a vector -> exactly those ids via SQL IN(...)
    //     (the non-admin case, Storage::workspaces_for_principal). An
    //     empty vector short-circuits to an empty result — "IN ()" is
    //     invalid SQLite syntax, not an edge case worth a round trip.
    // Same ordering as list_questions, merged across every included
    // workspace (not grouped by workspace first).
    [[nodiscard]] std::expected<std::vector<QuestionRow>, Error> list_questions_for_workspaces(
        Database& db, const std::optional<std::vector<std::int64_t>>& workspace_ids, const QuestionFilter& filter);

    [[nodiscard]] std::expected<std::optional<QuestionRow>, Error> get_question(Database& db, std::string_view question_id);

    struct PlanOverview
    {
        std::string plan_id;
        std::string title;
        std::string summary;
        std::string status;
        std::string superseded_by; // empty = current
        std::string doc_path;      // empty = no doc
        std::string created_at;
        std::string updated_at;
        std::int64_t task_total = 0;
        std::int64_t task_done = 0; // status 'done' only — cancelled is not progress
        // A cancelled task is a RESOLVED outcome, same terminal-ness as
        // done, just a different result — tracked separately so a plan
        // that finished with some tasks closed-for-a-reason doesn't read
        // as permanently under-filled (done + task_cancelled == task_total
        // is "fully resolved," not "cancelled is secretly progress").
        std::int64_t task_cancelled = 0;
        // Parked on purpose, with a reason. Resolved
        // like cancelled (done + task_cancelled + task_deferred == task_total is
        // "fully resolved"), but kept apart because it is not dead: it re-opens.
        std::int64_t task_deferred = 0;
        // Raw scoping ids — the /api/work routes join these to slugs
        // (workspace/author) route-side; the MCP tool ignores them.
        std::int64_t workspace_id = 0;
        std::optional<std::int64_t> repo_id;
        std::optional<std::int64_t> author_id;
        std::vector<WorkLink> links;
        // v21: goal membership (empty = none) and the stored within-tier
        // importance. The current-goal +1 boost is computed by RANKERS
        // (digest), never stored — these are the raw facts.
        std::string goal_id;
        int importance = 1;
        // This plan's own default stage within its goal —
        // empty = none. No "resolved" counterpart the way task.goal_id
        // gets one — a plan has nothing to inherit a stage FROM.
        std::string stage_id;
        // The edit trail, oldest first — populated everywhere
        // `links` already is (list_plans and get_plan alike; this
        // codebase's standing N+1-is-fine-at-dogfood-scale convention).
        std::vector<EditHistoryEntry> edit_history;
        // The name of the org chart this plan
        // names (plan.org_chart_id); empty = inherits the workspace default.
        std::string organisation;
    };

    // Plans, newest-updated first. `status` empty = every status — the
    // DEFAULT-filter rule (superseded/abandoned hidden unless asked) is
    // presentation, owned by digest/the tool/the routes, not storage.
    // `goal_id` empty = every goal (previously accepted
    // nowhere in this signature at all, so a caller's goal filter was
    // silently dropped for plans regardless of status) — matches a
    // plan's own goal_id column directly, no inheritance to resolve
    // (unlike a task, a plan has nothing to inherit a goal FROM).
    [[nodiscard]] std::expected<std::vector<PlanOverview>, Error> list_plans(
        Database& db, std::int64_t workspace_id, std::string_view status, std::string_view goal_id = {});

    // Notifications rail all-workspaces mode — same
    // set-filtered idiom as list_questions_for_workspaces above and
    // AgentSessionStore's list_agent_sessions_for_workspaces:
    // nullopt = every workspace (admin), a vector = exactly
    // those ids via SQL IN(...) (non-admin membership set), an empty
    // vector short-circuits without touching the database.
    [[nodiscard]] std::expected<std::vector<PlanOverview>, Error> list_plans_for_workspaces(
        Database& db, const std::optional<std::vector<std::int64_t>>& workspace_ids, std::string_view status);

    struct TaskOverview
    {
        std::string task_id;
        std::string plan_id; // empty = parentless todo
        std::string title;
        std::string body;
        std::string status;
        int priority = 1;
        std::optional<std::int64_t> ordinal; // NULL for parentless todos
        std::string created_at;
        std::string updated_at;
        std::string closed_at;   // empty = open
        std::string close_note;  // empty = none
        std::int64_t workspace_id = 0;
        std::optional<std::int64_t> repo_id;
        std::optional<std::int64_t> author_id;
        std::vector<WorkLink> links;
        // The raw override column — empty = inherits the owning
        // plan's goal_id live (resolution happens at the API layer,
        // which also has the plan's own goal_id in hand already).
        std::string goal_id;
        // The raw stage-override column, same convention as
        // goal_id above — empty = inherits the owning plan's stage_id
        // live (resolution happens at the API layer, mirroring
        // resolved_goal_id's own division of labor).
        std::string stage_id;
        // The edit trail, oldest first — populated everywhere
        // `links` already is (list_tasks and get_task alike).
        std::vector<EditHistoryEntry> edit_history;
        // The task's preferred execution variant key; empty = unset.
        std::string preferred_variant;
        // The name of the org chart this task
        // names (task.org_chart_id); empty = inherits its plan's, then the
        // workspace default (resolve_org_chart, OrgChartStore).
        std::string organisation;
    };

    // Tasks with their links, every filter optional and AND-ed:
    // `plan_id` (a plan's board, ordinal order), `status`, `target_id`
    // ("everything touching X" — matches a link's target_id exactly OR
    // by the stored target being a glob the queried id satisfies,
    // memory_link's file convention). No filter at all = the whole
    // workspace, open-first then ordinal/created order.
    struct TaskFilter
    {
        std::optional<std::string> plan_id;
        std::optional<std::string> status;
        std::optional<std::string> target_id;
        // Given alongside target_id, the link must match kind too — the
        // /api/work/tasks route's `target=<kind>:<id>` format.
        std::optional<std::string> target_kind;
        // ContextStream's entire Todos board as one flag: only tasks with
        // no plan (`?plan=none`). Mutually exclusive with plan_id.
        bool parentless = false;
        // A task's own EFFECTIVE goal — its own
        // goal_id override if set, else its plan's goal_id if it has a
        // plan, else no goal at all. Previously accepted nowhere in this
        // filter, so combining it with `status` silently dropped the
        // goal half of the filter (status alone still narrowed
        // correctly, but every other goal's matching tasks leaked in
        // too).
        std::optional<std::string> goal_id;
        // Exactly this task (get_task's read); AND-ed with the rest.
        std::optional<std::string> task_id;
    };
    [[nodiscard]] std::expected<std::vector<TaskOverview>, Error> list_tasks(
        Database& db, std::int64_t workspace_id, const TaskFilter& filter);

    // DISPATCH-MUTEX-7S: the columns the REST work routes'
    // link-label context needs (ApiRoutes.cpp build_work_api_context) for
    // every plan and task of one workspace — two plain SELECTs, no links,
    // no edit trail. That context used to call list_plans + list_tasks
    // (with their per-row enrichment) only to read these columns. Values
    // are spelled exactly as list_plans/list_tasks spell them (an absent
    // plan/goal/stage id is "").
    struct WorkPlanLabel
    {
        std::string plan_id;
        std::string title;
        std::string goal_id;
        std::string stage_id;
    };
    struct WorkTaskLabel
    {
        std::string task_id;
        std::string title;
        std::string plan_id;
    };
    struct WorkLabels
    {
        std::vector<WorkPlanLabel> plans;
        std::vector<WorkTaskLabel> tasks;
    };
    [[nodiscard]] std::expected<WorkLabels, Error> list_work_labels(Database& db, std::int64_t workspace_id);

    // ---- `organisation` -------------------------
    // A plan or a task may name one org chart of its workspace by NAME; empty
    // clears (back to inheriting). Which chart then governs is
    // resolve_org_chart (OrgChartStore). The name must be a chart the entity's
    // own workspace holds -- a chart of another workspace, or no chart, is
    // refused (Error::code 0, a caller mistake) and nothing is written.
    //
    // check: read-only; an empty `name` is always fine.
    [[nodiscard]] std::expected<void, Error> check_work_organisation(Database& db, std::int64_t workspace_id, std::string_view name);

    // set: `entity_kind` "plan" | "task". Records a work_edit_history row
    // (field "organisation", the old name before, "old" -> "new" in the reason)
    // and writes the column; nothing when the value is unchanged. Joins the
    // caller's transaction when one is open.
    [[nodiscard]] std::expected<void, Error> set_work_organisation(
        Database& db, std::string_view entity_kind, std::string_view entity_id, std::string_view name, std::optional<std::int64_t> edited_by);

    // One task with its links; nullopt = no such id. The PATCH route's
    // read-back (and anything else that has an id but not a workspace).
    // Reads that one row (TaskFilter::task_id) -- the work does not grow with the workspace's task count.
    [[nodiscard]] std::expected<std::optional<TaskOverview>, Error> get_task(Database& db, std::string_view task_id);

    // One plan with everything the detail screen / the tool's plan view
    // needs in a single query round: the overview row, the plan's own
    // links, and its tasks (ordinal order) with theirs.
    struct PlanDetail
    {
        PlanOverview plan;
        std::vector<WorkLink> links;
        std::vector<TaskOverview> tasks;
        std::vector<QuestionRow> questions; // v21: ordinal order, all statuses
    };
    [[nodiscard]] std::expected<std::optional<PlanDetail>, Error> get_plan(Database& db, std::string_view plan_id);

    // The plan row alone, with its task counts (total, done,
    // cancelled, deferred) -- get_plan minus its links, edit trail, tasks and questions. One statement and
    // one row whatever the plan's size; nullopt = no such plan. For a caller that renders a plan CARD.
    [[nodiscard]] std::expected<std::optional<PlanOverview>, Error> get_plan_overview(Database& db, std::string_view plan_id);

    // Accepts a real plan_id OR its short
    // doc-number ordinal ("44") wherever the `work` tool takes `plan` —
    // the numbering convention titles a plan "<ordinal> —
    // <name>" (or "<ordinal> - <name>"), so a bare ordinal immediately
    // followed by a space unambiguously means "the plan whose title
    // starts with this number," never a coincidental substring hit.
    // Mirrors JournalStore's existing resolve_journal_id (id checked
    // first, a name-based fallback second, more than one match refused
    // rather than silently picked) — prefix, not exact, since no plan is
    // ever literally titled just "44". Returns nullopt when neither an
    // id nor an ordinal match anything; the caller reports "not found"
    // in whatever shape it already used before this existed.
    [[nodiscard]] std::expected<std::optional<std::string>, Error> resolve_plan_ref(Database& db, std::string_view id_or_ordinal);

    // Appends links to an existing plan/task/question/session (validated
    // to exist — work_link has no FK to enforce it, its owner spans four
    // tables). 'session' (v48's own CHECK widening)
    // is orchestrator(action="launch")'s own `session --spawned_by-->
    // session` delegation link — the first owner_kind that isn't a work
    // item.
    [[nodiscard]] std::expected<void, Error> add_work_links(
        Database& db, std::string_view owner_kind, std::string_view owner_id, const std::vector<WorkLink>& links);

    // The only
    // link removal there is -- ONE waits_on link of a TASK, named by its
    // exact relation + target_kind + target_id (`link.target_resolved` is
    // ignored). One transaction: the row is deleted, the task's updated_at
    // moves, and the task's edit trail gains a row (field
    // kWaitsOnRemovedField, old_value "<target_kind>:<target_id>", edited_by
    // = `edited_by`, nullopt = the operator). A relation other than
    // "waits_on" is refused in words with Error.code
    // kLinkNotRemovableRefusal and nothing is read or written. NoSuchLink
    // writes nothing (no trail row), so a repeated removal answers NoSuchLink
    // rather than succeeding twice. The task's status is never changed here:
    // a task already 'blocked' stays 'blocked'. Same rule and same rows as
    // TaskUpdate::unlinks.
    inline constexpr std::string_view kWaitsOnRemovedField = "waits_on_removed";
    inline constexpr int kLinkNotRemovableRefusal = 400;
    enum class RemoveLinkResult
    {
        Removed,
        NoSuchTask,
        NoSuchLink,
    };
    [[nodiscard]] std::expected<RemoveLinkResult, Error> remove_task_link(
        Database& db, std::string_view task_id, const WorkLink& link, std::optional<std::int64_t> edited_by);

    // The Status Ledger aggregation (regenerating
    // the Ledger becomes a query). One call returns every
    // plan (all statuses — the ledger is history, filtering is the
    // renderer's call) with its OPEN tasks, plus the parentless open
    // todos; the dashboard page and `work(action="ledger")`'s generated
    // markdown both consume exactly this (one aggregation,
    // two renderings, never two implementations).
    struct LedgerEntry
    {
        PlanOverview plan;
        std::vector<TaskOverview> open_tasks;     // pending/in_progress/blocked, ordinal order
        std::vector<QuestionRow> open_questions;  // v21: awaiting ruling, ordinal order
    };
    struct Ledger
    {
        std::vector<LedgerEntry> plans;       // active, draft, done, superseded, abandoned — in that status order, then updated_at DESC
        std::vector<TaskOverview> open_todos; // parentless, open, created order
        std::vector<QuestionRow> open_loose_questions; // v21: unattached open questions to the team
    };
    [[nodiscard]] std::expected<Ledger, Error> work_ledger(Database& db, std::int64_t workspace_id);

    // recall's work rung, MemoryStore::recall_word_hits'
    // exact contract for the work corpus: one bare [a-z0-9_]+ word,
    // PREFIX-matched against work_fts (FTS5 has no stemming — the
    // standing lesson), superseded plans excluded the same way search's
    // own work arm excludes them. Every status else surfaces — "mention a
    // task's subject and it comes back WITH status attached" is the whole
    // point, and "what happened to X?" is
    // answered by a done row, not by hiding it.
    struct WorkRecallHit
    {
        std::string work_id;
        std::string work_kind; // "plan" | "task" | "question"
        std::string status;
        std::string title;
        std::string body;
        std::int64_t workspace_id = 0;
        double bm25 = 0.0;
    };
    [[nodiscard]] std::expected<std::vector<WorkRecallHit>, Error> recall_work_hits(Database& db, std::string_view word, int limit);

    // Statements moved from
    // Mcp/Tools/ToolsMemory.cpp.
    //
    // session(action="touch")'s task --worked_in--> session links: every
    // task whose updated_at falls inside the sitting (the session memory's
    // created_at), ON CONFLICT DO NOTHING. Run on the writer, as before.
    [[nodiscard]] std::expected<void, Error> link_tasks_worked_in_session(Database& db, std::string_view session_id);

    // Digest's goal boost: every DISTINCT (plan_id, goal_id) of a task in
    // `workspace_id` that has both. Best-effort: rows read before the first
    // prepare/bind/step failure (none at all on a prepare/bind failure).
    [[nodiscard]] std::vector<std::pair<std::string, std::string>> list_task_goal_overrides(Database& db, std::int64_t workspace_id);

    // Statements moved from
    // Mcp/Tools/ToolsWork.cpp.
    //
    // The workspace a plan/task/goal/stage/question lives in (`kind` is one
    // of "plan" | "task" | "goal" | "stage", anything else reads a
    // question; a stage resolves through its goal). nullopt = no such row.
    [[nodiscard]] std::expected<std::optional<std::int64_t>, Error> find_work_entity_workspace_id(
        Database& db, std::string_view kind, std::string_view id);

    // The prepare_* reads below return the statement prepared and bound,
    // never stepped: the caller steps it and holds it (and so its read
    // cursor) exactly as long as it held the inline statement before.
    //
    // "SELECT workspace_id FROM goal WHERE goal_id = ?"
    [[nodiscard]] std::expected<Statement, Error> prepare_goal_workspace_query(Database& db, std::string_view goal_id);
    // "SELECT workspace_id, repo_id FROM plan WHERE plan_id = ?"
    [[nodiscard]] std::expected<Statement, Error> prepare_plan_scope_query(Database& db, std::string_view plan_id);
    // The question's newest non-superseded `produced` decision memory id.
    [[nodiscard]] std::expected<Statement, Error> prepare_question_prior_decision_query(Database& db, std::string_view question_id);

    // Moved from Mcp/AgentSessionJson.cpp:
    // the board's batched backlinks -- list_backlinks' 4-way UNION ALL with
    // target_kind pinned to 'session' and `target_id IN (ids)`, ordered
    // (target_id, owner_kind, owner_id); each row is appended to
    // out[target_id]. The caller keeps `ids` under its own bound-param cap.
    [[nodiscard]] std::expected<void, Error> list_session_backlinks_chunk(
        Database& db, const std::vector<std::string>& ids, std::unordered_map<std::string, std::vector<BacklinkRow>>& out);

    // Moved from Mcp/AgentSessionJson.cpp
    // (resolve_release_for_origin): the release a session's origin resolves
    // to -- a task via COALESCE(task.goal_id, plan.goal_id) and its stage
    // override else the plan's; a plan its own goal and stage; a question
    // its plan's. The stage counts only when it belongs to that goal.
    // nullopt for any other `kind`, no goal, or ANY read failure.
    struct ReleaseOriginRow
    {
        std::string goal_id;
        std::string tag; // "" = none
        std::string title;
        std::string status;
        std::string stage_id; // "" = none
        std::string stage_title;
        std::string stage_status;
    };
    [[nodiscard]] std::optional<ReleaseOriginRow> find_release_for_origin(Database& db, std::string_view kind, std::string_view id);

    // Moved from Mcp/StaleSessions.cpp:
    // every 'spawned' / 'spawned_by' work_link targeting one of
    // `session_ids` (one IN (...) query; the caller keeps the list under its
    // own bound-param cap), ORDER BY rowid.
    struct SessionSpawnLinkRow
    {
        std::string target_id;
        std::string owner_kind;
        std::string owner_id;
        std::string relation;
    };
    [[nodiscard]] std::expected<std::vector<SessionSpawnLinkRow>, Error> list_session_spawn_links(
        Database& db, std::span<const std::string> session_ids);

    // Moved from Mcp/ApiRoutes.cpp
    // (find_goal_workspace_id): the workspace a goal lives in, via
    // "SELECT workspace_id FROM goal WHERE goal_id = ?1"; nullopt = no row.
    [[nodiscard]] std::expected<std::optional<std::int64_t>, Error> lookup_goal_workspace_id(Database& db, std::string_view goal_id);
} // namespace kaarne::Storage
