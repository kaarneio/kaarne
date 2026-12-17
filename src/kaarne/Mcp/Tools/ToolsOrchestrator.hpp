// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include "kaarne/Mcp/CallContext.hpp"
#include "kaarne/Mcp/Server.hpp"
#include "kaarne/Mcp/Tools/ContextRotation.hpp"
#include "kaarne/Orchestrator/ProcessSupervisor.hpp"
#include "kaarne/Orchestrator/Worktree.hpp" // check_launch_worktree_cap
#include "kaarne/Orchestrator/UserMessage.hpp" // deliver_question_ruling's images
#include "kaarne/Storage/Database.hpp"
#include "kaarne/Storage/AgentSessionStore.hpp" // purge_finished_session's row
#include "kaarne/Storage/AgentWatchStore.hpp"
#include "kaarne/Storage/WorkStore.hpp" // deliver_question_ruling's links

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

namespace kaarne::Mcp::Tools
{
    // The `orchestrator` grouped tool: deliberate
    // cross-session agentic ops, distinct from `session` (self-scoped,
    // hook-driven). Born small with a single action:
    // action="transcript", a tail-bounded read of another session's own
    // conversation — the "read the Main Programmer's last N turns" need,
    // otherwise met only by falling back to the raw .jsonl file. It also has
    // "sessions" (list, filterable by status/
    // origin/mine) and "get" (single-session read, resolve-by-id-or-title
    // like transcript); the single-session HTTP read is
    // GET /api/agent-sessions/:id in ApiRoutes.cpp. It also has
    // "changes" (git status/diff of the session's working
    // dir, plus files touched per transcript tool_use) and "summary"
    // (one-paragraph distillation via the "summarization" role_default,
    // or via="self" to skip generation and hand the raw digest to the
    // calling agent). It also has "launch"
    // (spawns a real session, links it back as spawned_by, enforces the
    // depth-2/8-concurrent-children limits), "send" (queues a follow-up
    // message), "wait" (bounded 200ms poll, cap 600s, waits for every
    // given session to satisfy idle/needs_input/exited/any), and
    // "interrupt"/"stop" (thin AgentSessionRegistry wrappers — "kill" is
    // deliberately never exposed). It also has
    // "roster" (lists profiles) and role= on "launch", and
    // "report" (a structured end-of-run session_report row) and
    // "handoff" ("Implementer done -> Verifier starts" as one call:
    // launches a role seeded with summary+changes, links it back as
    // verifies; to="human" raises a question instead). It also has
    // "fanout" (plan/taskIds + role -> one session per task, each
    // in its own worktree, auto-claimed) and "claim"/"release" (a lease
    // on a task, work_claim, so two fanned-out workers never collide).
    // And "watch" (agent_watch, a one-shot subscription:
    // watcher session asks to be told when a target session reaches
    // needs_input/exited/question). And "vote" (question
    // + roles[] -> one session per role, each told to work(action=
    // "propose"), never "answer" -- fans the proposing out, not the
    // ruling) and "broadcast" (message + origin?/role? filters -> send
    // to every matching running session at once). Registered via
    // KAARNE_TOOL_GROUPS.
    void register_orchestrator_tools(std::vector<Server::Tool>& tools);

    // The per-repo worktree cap of `orchestrator launch
    // worktree:true`, as one function.
    //
    // WHERE THE TIME GOES: counting a repo's running worktrees is `git worktree list` over every linked worktree (slow
    // with ~1,000 of them) plus a join against the session rows. It must not run with the CALLER's dispatch_mutex_ held.
    // So the session-row snapshot (one DB read, milliseconds) is taken
    // under the lock, the git listing and the join run inside UnlockForSlowIo (they read only their arguments and git; they
    // never touch deps.db), and the verdict is built after the relock.
    //
    // THE RACE, AND WHAT BOUNDS IT: two launches could both count "below the cap" before either has a session row. That
    // window already existed (the check ran before create_worktree/provision, whose own windows are unlocked, and the row is
    // written much later; and a nested stdio process has its OWN dispatch_mutex_, so the lock never serialised launches across
    // processes). This function narrows it for launches of one process: a passing check returns a LaunchWorktreeCapReservation
    // that the handler keeps until the session row is written; every later check of the same repo counts the reservations
    // taken before it as worktrees. Ordering is by arrival at the reservation (a launch sees only EARLIER ones), so two
    // concurrent launches one slot below the cap cannot both pass, nor both be refused. A launch that fails after its
    // reservation releases it (RAII). Across processes the cap stays the soft guard it always was.
    // cap <= 0 = unlimited: no listing, no reservation.
    class LaunchWorktreeCapReservation
    {
    public:
        LaunchWorktreeCapReservation() = default;
        explicit LaunchWorktreeCapReservation(std::string key) : key_(std::move(key)) {}
        LaunchWorktreeCapReservation(LaunchWorktreeCapReservation&& other) noexcept : key_(std::exchange(other.key_, std::string{})) {}
        LaunchWorktreeCapReservation& operator=(LaunchWorktreeCapReservation&& other) noexcept
        {
            if (this != &other)
            {
                release();
                key_ = std::exchange(other.key_, std::string{});
            }
            return *this;
        }
        LaunchWorktreeCapReservation(const LaunchWorktreeCapReservation&) = delete;
        LaunchWorktreeCapReservation& operator=(const LaunchWorktreeCapReservation&) = delete;
        ~LaunchWorktreeCapReservation() { release(); }

        void release() noexcept; // idempotent
        [[nodiscard]] bool active() const { return !key_.empty(); }

    private:
        std::string key_;
    };

    // Test seam: replaces the git listing + join (default Orchestrator::list_running_worktrees_for_repo).
    struct LaunchWorktreeCapSeams
    {
        std::function<std::vector<Orchestrator::RunningWorktreeEntry>(
            const std::filesystem::path& repo_root, const std::vector<Orchestrator::ReapSessionRecord>& records)>
            list_running;
    };

    // The caller holds dispatch_mutex_ (deps.dispatch_mutex_held_by_caller; null in a direct-handler test = no-op unlock).
    // Refusal text is the launch handler's, unchanged: "... already has <n> of max <cap> worktrees; ..." (+ the counted rows).
    [[nodiscard]] std::expected<LaunchWorktreeCapReservation, Error> check_launch_worktree_cap(
        ToolDeps& deps, const std::filesystem::path& repo_root, int cap, const LaunchWorktreeCapSeams* seams = nullptr);

    // The same check for a caller that is not a tool
    // handler: POST /api/agent-sessions runs under authed()'s hold of Server::dispatch_mutex_. `db` is the caller's own
    // connection, read ONLY while the lock is held (the snapshot); `lock` names the mutex the caller holds (null = no-op
    // unlock), released for the git listing + join exactly as above. Same reservation registry as the tool path, so a tool
    // launch and an HTTP launch of one repo in one process count each other. A refusal is the message BODY with no caller
    // prefix ("repo \"<name>\" already has <n> of max <cap> worktrees; ..." + the counted rows): the tool overload above
    // prefixes it with "orchestrator(action=\"launch\"): " and makes it forbidden, the route answers 409.
    struct LaunchWorktreeCapLock
    {
        std::mutex* held_by_caller = nullptr;
        std::function<void(std::chrono::milliseconds)> note_unlocked_ms;
        Storage::ActivityMarker* holder = nullptr;
    };
    [[nodiscard]] std::expected<LaunchWorktreeCapReservation, std::string> check_launch_worktree_cap_body(Storage::Database& db,
        const LaunchWorktreeCapLock& lock, const std::filesystem::path& repo_root, int cap, const LaunchWorktreeCapSeams* seams = nullptr);

    // Reservations currently held for `repo_root` (tests).
    [[nodiscard]] std::size_t launch_worktree_cap_reservations(const std::filesystem::path& repo_root);

    // Exposed so ToolsMemory.cpp's digest hook can deliver a fired
    // watch on the watcher's own next UserPromptSubmit — the only
    // place a Claude Code hook actually reaches every subsequent
    // prompt, not just the first (see that file's own comment). Not
    // part of the tool dispatch table itself.
    [[nodiscard]] std::expected<std::vector<Storage::AgentWatchRow>, Error> evaluate_watches_for_watcher(
        ToolDeps& deps, const std::string& watcher_session_id);

    // The exact drain this file's own tool-call sites already
    // perform (find the live process, read_output(), persist a non-empty
    // chunk via Storage::append_transcript_event with a logged failure
    // instead of a silently swallowed one, then feed the chunk to
    // drain_follow_ups so turn-boundary detection never depends on which
    // call site happened to see a given chunk first), factored out to
    // this lower-level (WriteQueue&, AgentSessionRegistry&) signature
    // specifically so Server's background transcript-drain thread
    // (Server.cpp) can reuse the SAME logic without needing a full
    // ToolDeps — which isn't safely buildable off the request-handling
    // thread (ToolDeps::db is a reference into Server's own db_, and
    // Server can still move, per Server::create()'s own contract, up
    // until the moment it settles at its final address; a background
    // thread must not capture that reference before then). The
    // ToolDeps-taking overload (still internal-linkage, unchanged call
    // sites throughout this file) now just unwraps deps.write_queue/
    // deps.agent_session_registry and delegates here with reason=
    // "tool-drain"; the background drain thread passes "background-drain"
    // — both land in the SAME failure log line (log_append_transcript_
    // failure) so a persist failure is traceable to which path produced
    // it. No-op for an unknown or already-exited session id (find()
    // returns nullptr), same as the ToolDeps overload always was.
    //
    // Takes `Storage::WriteQueue&`, not a `Storage::Database&`: the ONE
    // write inside (Storage::append_transcript_event) routes through a
    // WriteQueue. Same move-safety
    // argument as a `Database&` parameter would have: Server::
    // write_queue_ is heap-stable (a unique_ptr member), constructed
    // eagerly in Server::Server()
    // so a raw `WriteQueue*` is exactly as safe for the
    // background thread to capture as `dispatch_mutex_.get()` already is.
    //
    // THE call at issue
    // ("drain_and_persist_session_output ->
    // write_queue.submit(append_transcript_event).get()"): the persist
    // below is now `write_queue.post(...)` — fire-and-forget, enqueue and
    // return, never blocking on the writer thread's own retry budget — so
    // this function itself returns in the low tens of ms regardless of how
    // long a cross-connection BUSY takes to clear, and (unlike the
    // "release the mutex around .get()" idiom used elsewhere)
    // never touches dispatch_mutex_ at all: there is nothing to release
    // because there is no wait. See this function's own definition comment
    // for the in-flight-tracking addition to pending_unpersisted_output
    // (ToolsOrchestrator.cpp) that makes this safe against a later tick
    // re-posting bytes an earlier tick's still-unresolved post() might yet
    // successfully commit.
    void drain_and_persist_session_output(
        Storage::WriteQueue& write_queue, Orchestrator::AgentSessionRegistry& registry, const std::string& session_id,
        std::string_view reason);

    // The hold-and-retry-on-BUSY core
    // drain_and_persist_session_output (above) folds `chunk` through:
    // takes ownership of everything now pending for `session_id` (this
    // chunk plus anything an earlier, still-BUSY tick already held) unless
    // an earlier post()'d job for the same session_id is still in flight,
    // then fires the actual sqlite write via WriteQueue::post() —
    // fire-and-forget, so this call itself returns in the low tens of ms,
    // never blocking the caller's own dispatch_mutex_ hold on the writer's
    // retry budget. On a real (non-BUSY) failure the bytes are logged and
    // dropped, same as always; on BUSY they are folded back into the
    // pending map for the NEXT tick — through EITHER this function or
    // drain_and_persist_session_output — to pick up, never silently lost.
    //
    // Exposed here (rather than staying file-local to ToolsOrchestrator.cpp)
    // specifically so ApiRoutes.cpp's own SSE-tick drain loop can call it
    // directly with a byte-budgeted chunk it already read itself (see that
    // call site's own comment for why it caps read_output() per tick,
    // something this lower-level function deliberately has no opinion on)
    // instead of running a second, hand-rolled persist loop with its own
    // drop-on-BUSY-exhaustion behaviour — unifying the two drain paths onto
    // the one mechanism. `chunk` is read-only here (a
    // string_view): the pending-output map copies whatever bytes it folds
    // in, so the caller's own copy of `chunk` is left untouched for
    // whatever it still needs to do with it afterwards (turn-boundary
    // scanning, external-session-id capture, ...). `reason` is attribution
    // for a REAL (non-BUSY) failure's log line only, same meaning as
    // drain_and_persist_session_output's own `reason`.
    void persist_session_output_chunk(
        Storage::WriteQueue& write_queue, const std::string& session_id, std::string_view chunk, std::string_view reason);

    // The bounded, unit-testable core of Server's
    // background transcript-drain loop (run_transcript_drain, Server.cpp).
    // That loop used to call drain_and_persist_session_output above for
    // EVERY id in registry.list_session_ids(), in one unbroken pass, while
    // holding dispatch_mutex_ — the SAME mutex every tool call and HTTP
    // route also takes (Server::dispatch). Since AgentSessionRegistry::
    // stop() never erase()s (that's a deliberate two-step: a caller
    // erase()s once it has separately observed the process really exited),
    // that list only ever grows for the life of the process, so the lock
    // hold time was unbounded by construction, not just "usually fine".
    //
    // This drains AND reaps at most `budget` sessions per call, starting at
    // `cursor` into list_session_ids()'s own ordering (wrapping around) —
    // worst-case cost per call is `budget` cheap iterations
    // (drain_and_persist_session_output's own header comment: a
    // mutex+buffer-move, not a blocking read) regardless of how large the
    // registry's total backlog has grown. Immediately after a session is
    // drained, a status() of ProcessStatus::Exited is reaped right here via
    // registry.erase() — CONFIRMED SAFE: erase() only forgets the
    // in-memory AgentProcess entry, never the DB row or `worked_in`
    // provenance links (that's the separate, hard orchestrator(action=
    // "delete") path) — so it stops costing this sweep anything on every
    // future call. read_output() (which drain_and_persist_session_output
    // just called) always returns EVERYTHING captured since the last call
    // and never blocks, so once a process has actually exited there is by
    // construction nothing left buffered that this drain-then-check-status
    // ordering could race past — no separate "still draining" check is
    // needed. `reason` threads straight through to drain_and_persist_
    // session_output for its own failure-log attribution.
    //
    // Returns the cursor the NEXT call should pass in, so repeated calls
    // (e.g. once per background-drain tick) sweep every id in the registry
    // over time instead of only ever revisiting the same front slice — 0
    // once list_session_ids() comes back empty (nothing left to cycle
    // through).
    // `Storage::Database& db`
    // replaced by `Storage::WriteQueue&` — see drain_and_persist_session_
    // output's own comment just above for why this is safe for the
    // background transcript-drain thread to hold. The batched multi-
    // session transcript-append transaction this function builds (its own
    // definition comment) now runs as ONE WriteQueue job, not N individual
    // ones — batching stays exactly where it already was,
    // only its outer retry_on_busy wrapper moved into the
    // queue.
    // `exited_session_ids`, when non-null,
    // receives the id of every session THIS call's own erase() loop just
    // reaped (status() observed Exited, drained, then removed from the
    // registry) — appended in the same order erase() ran, never cleared
    // first (a caller reusing one vector across ticks accumulates; the
    // background-drain loop instead passes a fresh one per tick). This is
    // the natural-exit signal Server::try_cleanup_worktree (ApiRoutes.cpp)
    // has no other way to observe: AgentSessionRegistry is purely in-
    // memory/per-process, so nothing durable ever recorded "this session's
    // process just exited" on its own — the caller (Server::
    // run_transcript_drain) uses this list to run the SAME worktree reap
    // this session's own /stop route would have, once dispatch_mutex_ is
    // released for the slow part (see that call site's own comment).
    // Default nullptr: every OTHER existing caller (the shutdown-drain
    // final pass, ~Server()) is unaffected, same signature-compatible
    // opt-in every other optional-output-parameter in this codebase uses.
    //
    // `dispatch_mutex_held_by_caller`/
    // `note_dispatch_unlocked_ms` — same two fields, same meaning, as
    // ToolDeps::dispatch_mutex_held_by_caller/note_dispatch_unlocked_ms
    // (ToolDeps.hpp) — thread through to this function's own TWO remaining
    // internal `.get()` waits: the batched multi-session persist (this
    // function's own definition comment) and the per-session "leftover"
    // flush its reap pass runs for a session that's exiting THIS tick
    // (no "next tick" left to hold pending bytes for, so this one still
    // needs a confirmed result, unlike the fire-and-forget fix (a) now used
    // by the per-session drain_and_persist_session_output call this same
    // reap pass also makes — see that function's own comment for why it no
    // longer takes this pair at all). Both default to "no mutex, no-op
    // note" — every existing call site (every test, the shutdown-drain
    // final pass in ~Server()) keeps behaving exactly as before unless it
    // opts in. Server::run_transcript_drain (Server.cpp) is the one real
    // caller that passes the real mutex/note.
    //
    // Passing `exited_session_ids` also means "this caller
    // runs the natural-exit cleanup for what it reaps" -- for such a caller
    // an exit no stop/kill requested has its agent_session row closed
    // 'exited' + the real exit code, committed BEFORE the registry entry is
    // erased (same tick). Without it (the shutdown-drain final pass) the row
    // stays 'running' for the next startup's reconcile, as before.
    std::size_t drain_and_reap_sessions(
        Storage::WriteQueue& write_queue, Orchestrator::AgentSessionRegistry& registry, std::string_view reason,
        std::size_t cursor, std::size_t budget, std::vector<std::string>* exited_session_ids = nullptr,
        std::mutex* dispatch_mutex_held_by_caller = nullptr,
        std::function<void(std::chrono::milliseconds)> note_dispatch_unlocked_ms = [](std::chrono::milliseconds) {});

    // `orchestrator(action="wait")`'s own poll
    // interval, pulled out to a pure function of "how long has this wait
    // call been polling" so a doctest can drive it with a synthetic,
    // ever-increasing `elapsed` and count iterations to a simulated
    // 1500s wait with no real sleeping at all (an injectable
    // clock/interval, so the test runs in seconds). 200ms for the first 10s (a lead's own short waits — the
    // common case, e.g. "did that quick fanout finish" — stay just as
    // responsive as the old flat 200ms poll), then a flat 2000ms for the
    // rest of a long wait: over a full 1500s wait that's 50 fast-phase
    // ticks + 745 slow-phase ticks = 795, under 800, down from the old flat-200ms shape's ~7500.
    // Exported (not file-local/anonymous-namespace) specifically so
    // tests/orchestrator_tool_test.cpp can call it directly.
    [[nodiscard]] std::chrono::milliseconds adaptive_wait_poll_interval(std::chrono::steady_clock::duration elapsed);

    // The recorded-snapshot kill:
    // reads every session_process row of `session_id` (Storage::
    // list_session_processes, one DB-only WriteQueue job that never touches
    // AgentSessionRegistry) and hands them to Orchestrator::
    // terminate_recorded_processes, which kills a row ONLY when its pid is
    // still alive with the EXACT recorded start time (pid reuse never
    // matches), never by image name, and refuses the never-kill set (self,
    // shared build servers, the live http daemon). Best-effort: a failed read
    // is logged and yields an empty result. `dispatch_mutex_held_by_caller`
    // is released around the WriteQueue wait and the kills (UnlockForSlowIo);
    // pass nullptr when the caller does not hold it. Used by `stop`/reap
    // (ToolsOrchestrator.cpp), and — the paths that end a session with no
    // live AgentProcess to kill through — Server::create's startup
    // reconcile, DELETE /api/agent-sessions/:id and orchestrator(action=
    // "delete").
    Orchestrator::TerminateTrackedResult terminate_recorded_session_processes(
        Storage::WriteQueue& write_queue, const std::string& session_id, std::string_view reason,
        std::mutex* dispatch_mutex_held_by_caller = nullptr,
        std::function<void(std::chrono::milliseconds)> note_dispatch_unlocked_ms = [](std::chrono::milliseconds) {});

    // See
    // ContextRotation.hpp for the policy. One pass of the daemon's rotation
    // driver: advances every in-flight rotation/compaction and starts one
    // for each running session over its profile's threshold that is at a
    // safe point. Called by Server's transcript-drain thread with
    // dispatch_mutex_ HELD and deps.dispatch_mutex_held_by_caller set to it
    // (every write/registry wait inside releases it via UnlockForSlowIo).
    // A no-op in a nested per-session process (deps.own_agent_session_id).
    [[nodiscard]] ContextRotationPassReport run_context_rotation_pass(ToolDeps& deps, ContextRotationState& state);

    // A user's force-rotate
    // (POST /api/agent-sessions/:id/rotate). Records the request on the row;
    // the pass above acts on it (rotate_session, the same routine as a threshold
    // rotation; no note is asked for, the handoff is synthetic and marked so),
    // under its threshold too, ignoring every safe-point
    // exclusion except the gate lock, a merge in progress and an unmerged
    // attestation of this session. Never touches the pass's state.
    // `requested_by` goes to the log. Called with dispatch_mutex_ HELD; every
    // write and git step releases it (UnlockForSlowIo).
    [[nodiscard]] std::expected<ForceRotateResult, Error> force_rotate_session(
        ToolDeps& deps, const std::string& session_id, std::string_view requested_by);

    // One pass of the wake scheduler, on
    // the same tick and under the same lock discipline as the rotation pass, and
    // ahead of it (a first turn seen here disarms the wake's sleep request before
    // the sleep pass could act on it). See ContextRotation.hpp for the rules. A
    // no-op in a nested per-session process.
    [[nodiscard]] WakePassReport run_wake_pass(ToolDeps& deps, WakeSchedulerState& state);

    // Does the machine-wide gate lock or a git merge in
    // progress in its checkout hold a daemon auto-resume of `session_id` back? The rotation pass's own reading
    // (gather_gate_and_merge_state); "" = nothing holds it, else why. Called with the dispatch lock held (a
    // file read of the lock owner and the checkout's MERGE_HEAD, plus one deps.db read).
    [[nodiscard]] std::string api_resume_gate_hold(ToolDeps& deps, const std::string& session_id);

    // Resume-or-rotate: when `session_id` is NOT live and its recorded
    // context is over its own profile's threshold (mode rotate or compact),
    // launches a rotation successor (handoff note = its latest report) and
    // returns what happened; nullopt when not applicable (the caller then
    // resumes/refuses exactly as before). Used by orchestrator(send) and
    // POST /api/agent-sessions/:id/resume.
    [[nodiscard]] std::expected<std::optional<ContextRotationOutcome>, Error> rotate_stopped_session_if_over_threshold(
        ToolDeps& deps, const std::string& session_id, std::string_view trigger, const CallContext& context);

    // The head of `session_id`'s rotation
    // chain (follows the v89 lineage columns, falling back to rotated_to
    // work_links; a deleted successor does not count). nullopt = the session
    // has no live successor, i.e. it IS the head (or never rotated). Used by
    // POST /api/agent-sessions/:id/resume to refuse resuming a non-head.
    [[nodiscard]] std::optional<std::string> rotation_head_of(Storage::Database& db, const std::string& session_id);

    // Delivers a ruling on question
    // `question_id` to the session(s) that raised it (its `raised_by` links,
    // each followed to its live rotation head) AND each one's spawned_by
    // parent, through the SAME registry queue_message path a user's thread
    // reply / a lead's send takes (proxied to the daemon for a nested
    // caller): MessageOrigin{from="user", question_id}. A session inside
    // orchestrator wait / build wait is woken with reason="message" (the
    // result carries questionId and a RULING RECEIVED ACTION_REQUIRED); any
    // other running session gets it as its next user turn. The answering
    // session itself is never messaged; a recipient whose agent_session row
    // is not "running" (or that the registry refuses) is skipped -- listed
    // in `skipped`, never an error. Best-effort by design: called by
    // Tools::rule_question after the answer is durable. Must be called with
    // deps.dispatch_mutex_held_by_caller naming a mutex the caller holds
    // (or nullptr when it holds none) -- each delivery releases it.
    //
    // `images` are the ruling's images
    // (base64; `image_count` = how many the ruling has, also when their bytes
    // could not be read). Where this process owns the registry (the daemon:
    // the dashboard's PATCH route, the operator) they are handed to
    // queue_message with the text, so the existing delivery applies: a
    // recipient inside a wait gets each as a file with its path in that same
    // wait result (WaitAttachments.hpp), any other as its next turn's images.
    // A NESTED answerer's proxy channel is text-only, so its message carries
    // one line with the count and the `work get saveAttachments` call that
    // writes them. `images_note` (may be empty) is one more line of the text.
    struct QuestionRulingDelivery
    {
        std::vector<std::string> notified;
        std::vector<std::string> skipped;
    };
    [[nodiscard]] QuestionRulingDelivery deliver_question_ruling(
        ToolDeps& deps, const std::string& question_id, const std::string& title, const std::vector<Storage::WorkLink>& links,
        const std::string& answer, const std::string& chosen_label, const std::vector<Orchestrator::UserImageAttachment>& images = {},
        std::size_t image_count = 0, const std::string& images_note = {});

    // The session's last compaction
    // step, derived from the newest compact_* kaarne_context_note in its
    // transcript (Storage::find_last_compaction_note; no schema column):
    //   {at, outcome, preTokens, postTokens, thresholdTokens, deferredReason}
    // outcome = requested | deferred | done | insufficient | timeout;
    // postTokens/thresholdTokens/deferredReason are null when the step has
    // none. nullptr (json null) when the session never had one. Shared by
    // `orchestrator get` and GET /api/agent-sessions/:id.
    [[nodiscard]] std::expected<nlohmann::json, Error> last_compaction_json(Storage::Database& db, std::string_view session_id);

    // The per-row
    // body of orchestrator(action="delete") (purge_one_session: registry kill,
    // recorded-process kill, build-job cancel, usage fold + row purge with the
    // rotation splice, then the worktree/build-dir reap behind the
    // shared-worktree + lineage-survivor guard, force=false), exposed
    // for POST /api/agent-sessions/purge so a purge never grows its own
    // delete. The caller has already done the permission and live checks;
    // called with dispatch_mutex_ HELD and deps.dispatch_mutex_held_by_caller
    // set to it (every wait inside releases it).
    struct FinishedSessionPurgeOutcome
    {
        bool build_dir_reaped = false;
        bool worktree_removed = false;
        std::string shared_with_session_id; // non-empty = reap skipped, this live/lineage row owns the dir
    };
    [[nodiscard]] std::expected<FinishedSessionPurgeOutcome, Error> purge_finished_session(
        ToolDeps& deps, const Storage::AgentSessionRow& row);

    // ---- Session snapshot (the snapshot wins). agent_session.prompt_resolution
    // is a JSON string built HERE (Storage stores it verbatim):
    //   {"version":1,
    //    "policy_rev": {"policy_id","revision","variant_id","variant_revision"} | null,
    //    "brief_ref": "<name>@v<N>" | null, "brief_source": "db"|"file"|null,
    //    "brief_revision": N | null, "brief_sha256": "<hex of the raw bytes>" | null,
    //    "macros": {name: value},  -- the SYSTEM-channel context the launch built
    //    "system_sha256": "<hex>"}  -- prompt_resolution_system_sha256 below
    // `macros` holds only names valid in the system channel: the free-text
    // titles and session_id are prompt-only and never stored. Every value is a
    // path, an id or a word -- the vocabulary has no secret (PromptMacros.hpp),
    // so the snapshot carries no token. Written at launch (orchestrator launch,
    // POST /api/agent-sessions); interrupt-respawn, /resume, both preflights,
    // launch-payload ?session= and the rotation successor build their system
    // MacroContext FROM `macros` -- with the I-scope entries re-derived live
    // (below; the live values are recorded
    // as "resolved_at_respawn": {"at","macros"} beside the frozen `macros`);
    // a NULL column (a pre-v114 row) derives everything live.
    struct PromptResolutionSnapshot
    {
        std::string policy_id; // "" = no binding (policy_rev null)
        std::int64_t policy_revision = 0;
        std::string variant_id;
        std::int64_t variant_revision = 0;
        std::string brief_ref; // "" = no brief
        std::string brief_source;
        std::int64_t brief_revision = 0;
        std::string brief_sha256;
        std::map<std::string, std::string> macros;
        std::string system_sha256;
        // The live-derived I-scope values a rotation successor expanded with (empty = they equal
        // `macros`); written as "resolved_at_respawn" by prompt_resolution_json.
        std::map<std::string, std::string> resolved_at_respawn;
    };

    // ---- Daemon URL in the snapshot (hybrid). The snapshot
    // freezes the S/O/P identity values; the I-scope values (the table entries with Scope::install: daemon_url,
    // roots.*, kaarne_home, install_dir, os, workspace*, repo*) are re-derived live on every respawn, resume and
    // rotation. The class of a name comes from PromptMacros::macro_table(), never from a list kept here.

    // The entries of `values` whose macro carries the install scope bit.
    [[nodiscard]] std::map<std::string, std::string> install_scope_macro_values(
        const std::map<std::string, std::string>& values);

    // `frozen` with every install-scope entry of `live` laid over it. A name `live` cannot derive keeps its
    // frozen value; a non-install name in `live` is ignored.
    [[nodiscard]] std::map<std::string, std::string> overlay_install_scope_values(
        const std::map<std::string, std::string>& frozen, const std::map<std::string, std::string>& live);

    // The stored snapshot with "resolved_at_respawn": {"at": <utc>, "macros": <live install-scope values>} set.
    // Every other key stays byte-for-byte what it was. nullopt (nothing to write) when `stored` is not a
    // snapshot object, or when `live` adds nothing over what the snapshot already holds (its frozen install
    // values, or the previous resolved_at_respawn values when present).
    [[nodiscard]] std::optional<std::string> prompt_resolution_with_respawn_values(
        const std::optional<std::string>& stored, const std::map<std::string, std::string>& live);

    // The system-channel subset of a context's values (names the macro table
    // allows in the system channel; anything else dropped).
    [[nodiscard]] std::map<std::string, std::string> system_channel_macro_values(
        const std::map<std::string, std::string>& values);

    // sha256 (lowercase hex) of the system text handed to the harness:
    // `base`, plus a blank line and `developer` when the append mode put
    // text there (the same "\n\n" join resolve_launch_instructions uses).
    [[nodiscard]] std::string prompt_resolution_system_sha256(std::string_view base, std::string_view developer);

    [[nodiscard]] std::string prompt_resolution_json(const PromptResolutionSnapshot& snapshot);

    // The stored snapshot's `macros` as a context; nullopt for a NULL/empty
    // column, text that is not a JSON object, or one without a `macros` object
    // of strings (all of which derive live, as a pre-v114 row does).
    [[nodiscard]] std::optional<std::map<std::string, std::string>> prompt_resolution_macros(
        const std::optional<std::string>& stored);

    // The column as JSON for `orchestrator get` / GET /api/agent-sessions/:id
    // (`promptResolution`): the stored object, or null.
    [[nodiscard]] nlohmann::json prompt_resolution_view(const std::optional<std::string>& stored);

    // The one command-line redaction every process listing uses (the `--system-prompt "..."`
    // value becomes `<system-prompt N chars>`, the rest is length-capped), reachable from the daemon's commit watchdog.
    [[nodiscard]] std::string redact_process_command_line(std::string command_line);

    // The text the daemon queues to a session it resumes or relaunches, built from
    // the PREDECESSOR's closed row (read BEFORE resume_agent_session clears its exit code): nullopt when that process did
    // not end abnormally (CommitWatchdog.hpp ended_abnormally). Carries the exit code, the last tool call (name + bounded
    // input preview; "in flight" when it never reported back) and, when the commit watchdog named a process of the session
    // within the last 5 minutes, that line. One bounded tool_call read; the caller's connection, under the caller's lock.
    [[nodiscard]] std::optional<std::string> resume_cause_message(
        Storage::Database& db, const Storage::AgentSessionRow& predecessor, std::chrono::system_clock::time_point now);
} // namespace kaarne::Mcp::Tools
