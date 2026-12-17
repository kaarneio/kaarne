// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// The daemon's auto-resume pass. A Claude session whose turn ended because the harness gave up on a model API error
// (the turn's `result` line, TranscriptEvents::api_error_of) is resumed by the daemon after a wait, a bounded
// number of times, and the user hears of it once when it cannot be.
//
// THE WINDOW STARTS WHEN THE HARNESS GIVES UP. T = the error result line's chunk stamp. The harness's
// own in-turn retries (api_retry lines) are not ours: they only give the "N/M harness retries" shown in the texts.
//
// STATES (durable on agent_session's api_resume_* columns, the in-memory ApiResumeState only holds
// what a daemon restart may lose):
//   NULL --(error result, healable class)------------------> scheduled(n=1, next = T + gap1 +-30 s)
//   NULL --(error result, auth / bad_request / usage cap notify_only)--> needs_owner   [one notification, at once]
//   NULL --(usage cap, setting resume_at_reset)-------------> scheduled(n=1, next = the reset the text names, else
//                                                              T + 60 min)          [one notification, at once]
//   scheduled --(due, guards hold)------> resuming(n)    [the daemon message; exited process: resumed first]
//   scheduled --(due, a guard defers)---> scheduled      (same n, next = now + 60 s; the rate cap: next pass)
//   resuming --(a real turn: a normal result or a real assistant line)--> NULL   [episode over]
//   (whatever the same scan batch holds AFTER the real turn or the message that ended or cancelled an episode
//    is then read as for a row with no episode: an error there starts the next episode, it is never dropped.)
//   resuming --(the error again)--------> scheduled(n+1, next = that error + gap n+1) | gave_up after the last
//   resuming --(no turn in kWakeFirstTurnDeadlineMs, or the process ended first)--> a failed attempt, as above
//   scheduled|resuming --(a human / lead / operator message, stop or kill, rotated, sleeping, feature off)--> cancelled
//   gave_up|needs_owner|cancelled --(a real turn)--> NULL
//   daemon restart: the columns are read again; an overdue 'scheduled' row is delivered on the first pass, a
//   'resuming' row is judged by its transcript (error after the send / a real turn / past its deadline).
//
// GUARDS at the due time (evaluate_safe_point's inputs, read the same way): live and idle between turns, or exited
// (resumable); the rotation head; not sleeping; no queued follow-up; no own build job queued or running; not
// holding the gate lock, no merge in progress; its daily cap not reached; at most kApiResumeMaxPerMinute sends a
// minute across the instance. An unacked inbound message does not hold a resume back: it is listed in the resume
// message instead (it arrived before T -- one delivered after T cancels the episode). No
// deferral for queued/unacked messages. The gate probe releases the lock, so
// after it the live / idle / queued-follow-up guards are read again on the fresh row (a message that started a turn
// in that window defers the resume; the next pass reads it on the transcript and cancels).
//
// CHILDREN (they SLEEP -- free, and it keeps their cache warm): at gave_up each direct live child gets one
// daemon line telling it to finish its step, report and sleep; "your lead is back" goes to exactly the children told,
// a sleeping one through record_message_for_sleeper (a message wake event: the wake pass wakes it).
//
// WHO: every role (the setting auto_resume_roles may narrow it to leads) EXCEPT the internal Ask AI card,
// which never auto-resumes: role "Ask AI" (Mcp::kAskAiRoleLabel), the right-rail quick chat (is_quick) or policy
// "ask-ai" (api_resume_excluded_role).
//
// CODEX: a Codex row runs the same machine. Its turn ends are kaarne_event lines
// (TranscriptEvents::codex_api_error_of): a turn_end with outcome error, or an `error` transport_failed naming a turn
// (-> network), is the harness giving up; a turn_end success/interrupted or an assistant `text` is a real turn. A
// transport failure ends the process and the reap pass erases it, so the pass watches a registry id whose harness
// pumps a protocol for kApiResumeEndedWatchMs after it stops running. At the due time a Codex row with a delivery
// attempt the restart gate would still refuse (codex_resume_blocking_attempts) is not resumed: needs_owner, one
// notification naming the reconciliation path. A live session's dispatch_begun attempt is still settling: deferred.
//
// LOCKS (run_wake_pass's discipline): runs on the drain thread with dispatch_mutex_ HELD and
// deps.dispatch_mutex_held_by_caller naming it. deps.db is read under it; every write is ONE write_queue job waited
// on inside UnlockForSlowIo; queue_message and the resume route run with the lock released, never inside a writer
// job, never under AgentSessionRegistry's own mutex. After every release the row is read again: a row deleted
// meanwhile drops its memory and is skipped (set_api_resume_state answering false = gone).

#include "kaarne/Error.hpp"
#include "kaarne/Mcp/ToolDeps.hpp"
#include "kaarne/Storage/AutoResumeSettings.hpp"
#include "kaarne/Storage/DeliveryAttemptStore.hpp"
#include "kaarne/Storage/TranscriptEvents.hpp"

#include <chrono>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <optional>
#include <random>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace kaarne::Mcp::Tools
{
    // ---- the pure half ------------------------------------------------------------------------------------------

    inline constexpr std::int64_t kApiResumeJitterSeconds = 30;          // +-, per scheduled attempt
    inline constexpr std::int64_t kApiResumeMaxPerMinute = 4;            // sends a minute, instance-wide
    inline constexpr std::int64_t kApiResumeDeferSeconds = 60;           // a guard that holds a due row back
    inline constexpr std::int64_t kApiResumeBurstSessions = 3;           // This many on one endpoint + class ...
    inline constexpr std::int64_t kApiResumeBurstWindowSeconds = 5 * 60; // ... within this window is one burst
    inline constexpr std::int64_t kApiResumeUsageCapFallbackSeconds = 60 * 60; // No reset time in the text
    inline constexpr std::int64_t kApiResumeAfterResetSeconds = 60;      // resume this long after the named reset
    // An error found on a row with no record (after a restart, or the first daemon with this pass) older than this
    // is history, not an episode: a deploy never resumes a session that errored long ago.
    inline constexpr std::int64_t kApiResumeDetectMaxAgeSeconds = 60 * 60;
    inline constexpr std::size_t kApiResumeMeanwhileMaxBytes = 2048;     // the "arrived meanwhile" list
    inline constexpr std::string_view kApiResumeDaemonAuthor = "kaarne-daemon";
    inline constexpr std::string_view kApiResumeMessagePrefix = "[kaarne-daemon] Auto-resume ";
    // The in-memory principal slugs the daemon resumes a session under (ApiRoutes.cpp): the wake / auto-resume launcher
    // (Server::wire_resume_session_for_wake) and the startup resume (Server::run_startup_resumes). Never stored.
    inline constexpr std::string_view kWakeResumePrincipalSlug = "kaarne-heartbeat";
    inline constexpr std::string_view kStartupResumePrincipalSlug = "kaarne-startup-resume";
    // How long a Codex session whose process stopped is still read for the error that ended it (its last
    // transcript chunk may be persisted a pass or two after the reap pass erased the process).
    inline constexpr std::int64_t kApiResumeEndedWatchMs = 120 * 1000;

    enum class ApiResumePolicy
    {
        Resume,     // overloaded, server, network, rate_limit: the setting's delays
        ResumeOnce, // unknown: heals at most once (classifier)
        AtReset,    // usage cap with auto_resume_usage_cap = resume_at_reset: one resume at the reset
        NeedsOwner, // auth, bad_request, usage cap with notify_only: never retried
    };

    [[nodiscard]] ApiResumePolicy api_resume_policy(Storage::TranscriptEvents::ApiErrorClass cls, const Storage::AutoResumeSettings& settings);

    // How many resume attempts one episode of this class gets: the delay count, 1, 1, 0.
    [[nodiscard]] std::int64_t api_resume_max_attempts(Storage::TranscriptEvents::ApiErrorClass cls, const Storage::AutoResumeSettings& settings);

    // The wait in seconds before attempt `attempt` (1-based) of a Resume / ResumeOnce class, measured from the error
    // that ended the previous turn; nullopt past the class's cap.
    [[nodiscard]] std::optional<std::int64_t> api_resume_gap_seconds(
        Storage::TranscriptEvents::ApiErrorClass cls, const Storage::AutoResumeSettings& settings, std::int64_t attempt);

    // The clock time a usage-cap text names as its reset, in minutes after local midnight: "It resets at 5pm." ->
    // 1020, "resets 5:30 am" -> 330, "resets at 17:00" -> 1020. nullopt when the text names none.
    [[nodiscard]] std::optional<int> usage_cap_reset_minutes(std::string_view text);

    // The first instant strictly after `t_unix` at which the local wall clock (UTC + `utc_offset_seconds`) reads
    // `minutes_of_day`.
    [[nodiscard]] std::int64_t next_local_clock_after(std::int64_t t_unix, int minutes_of_day, std::int64_t utc_offset_seconds);

    // This machine's UTC offset at `t_unix` (the CLI writes its reset in the same local time), portable C only.
    [[nodiscard]] std::int64_t local_utc_offset_seconds(std::int64_t t_unix);

    // The Ask AI card never auto-resumes: role "Ask AI", a quick chat, or policy "ask-ai".
    [[nodiscard]] bool api_resume_excluded_role(std::string_view role, bool is_quick, std::string_view policy_key);

    // What the daemon tells the session (the message body's wording):
    // "[kaarne-daemon] Auto-resume n/M: your last turn ended at HH:MMZ after the harness gave up on a model API error
    //  (529 overloaded, 7/7 harness retries). Continue where you stopped." + "\n" + meanwhile (when not empty).
    struct ApiResumeMessageInputs
    {
        std::int64_t attempt = 1;
        std::int64_t max_attempts = 1;
        std::int64_t error_at_unix = 0;
        std::int64_t status = 0;
        std::string error_class;
        std::int64_t harness_retries = 0;
        std::int64_t harness_max_retries = 0;
        std::string meanwhile;
    };
    [[nodiscard]] std::string api_resume_message_text(const ApiResumeMessageInputs& inputs);

    // How many of a Codex session's delivery attempts (its "<id>:delivery" queue) block a resume -- what the
    // restart gate still refuses after Resume's own discard of rejected/uncertain tool-result ("tr_") attempts: every
    // dispatch_begun row, and every other rejected or uncertain one.
    [[nodiscard]] std::int64_t codex_resume_blocking_attempts(const std::vector<Storage::DeliveryAttempt>& attempts);

    // The "arrived meanwhile" list, at most kApiResumeMeanwhileMaxBytes: a header, then the lines in order; a line
    // that would cross the cap ends the list with "... N more". "" when both lists are empty.
    [[nodiscard]] std::string api_resume_meanwhile(const std::vector<std::string>& child_lines, const std::vector<std::string>& message_lines);

    // One classified stdout line (the scan of a session's new transcript rows).
    struct ApiResumeLineEvent
    {
        enum class Kind
        {
            ApiError,     // a result line api_error_of reads as an API error: the harness gave up
            RealTurn,     // a normal result line or a real (non-synthetic) assistant line
            OtherMessage, // a kaarne_user_message not written by the daemon: a human, a lead, the operator
        };
        Kind kind = Kind::RealTurn;
        Storage::TranscriptEvents::ApiError error; // ApiError only
        std::int64_t harness_retries = 0;          // ApiError only: the turn's newest api_retry
        std::int64_t harness_max_retries = 0;
        std::string author;                        // OtherMessage only ("" = a lead's send, which has none)
        std::int64_t event_id = 0;                 // the transcript row it came from
        std::string created_at;                    // that row's stamp
    };

    // Classifies every COMPLETE line of `text` ("\n"-terminated); the unfinished tail is returned for the next call.
    // `retry_attempt`/`retry_max` carry the newest api_retry across calls (a result line resets them). `codex`
    // reads a Codex row's kaarne_event lines instead of Claude stream-json.
    [[nodiscard]] std::string scan_api_resume_lines(
        std::string_view text, std::int64_t event_id, const std::string& created_at, std::int64_t& retry_attempt, std::int64_t& retry_max,
        std::vector<ApiResumeLineEvent>& out, bool codex = false);

    // ---- the pass -------------------------------------------------------------------------------------------------

    // What the pass remembers of one session between ticks. Lost on a restart, by design (see the header).
    struct ApiResumeSessionMemory
    {
        bool initialised = false;
        std::int64_t cursor = 0; // newest transcript row already scanned
        std::string carry;       // an unfinished line at the cursor
        std::int64_t retry_attempt = 0;
        std::int64_t retry_max = 0;
        // The newest error of the episode (the message text names it).
        std::int64_t error_at_unix = 0;
        std::int64_t status = 0;
        std::string error_class;
        std::int64_t harness_retries = 0;
        std::int64_t harness_max_retries = 0;
        // A resume turn waiting for its first real line.
        bool in_flight = false;
        std::int64_t deadline_ms = 0;
        std::string last_defer_reason; // a deferral is noted on the transcript only when its reason changes
    };

    // One endpoint + class, for the combined notices.
    struct ApiResumeGroup
    {
        std::int64_t first_unix = 0;
        std::vector<std::string> members;
        bool burst_notified = false;
    };

    // The lead-down notices of one lead that gave up. `told` got the notice in this down
    // period (never twice; the only ones a "lead is back" line goes to); `pending` maps a child to the text held back
    // while that child holds the gate or has its own build job (`back` = the "lead is back" line), delivered on a
    // later pass. In memory only (no schema step): a daemon restart forgets both.
    struct ApiResumeLeadNotices
    {
        std::set<std::string> told;
        struct Held
        {
            std::string text;
            bool back = false;
        };
        std::map<std::string, Held> pending;
    };

    struct ApiResumeState
    {
        std::map<std::string, ApiResumeSessionMemory> sessions;
        std::map<std::string, ApiResumeLeadNotices> lead_notices; // Lead id -> its children's notices
        std::deque<std::int64_t> sends;                      // unix seconds of the recent sends (the per-minute cap)
        std::map<std::string, ApiResumeGroup> groups;        // healable episodes per endpoint|class (bursts)
        std::map<std::string, std::string> owner_notices;    // endpoint|class|kind -> the session carrying the notice
        // Per registry id, whether its harness pumps a protocol (Codex); the ones running at the last pass; the
        // ones that stopped, watched until the given now_ms.
        std::map<std::string, bool> protocol_kind;
        std::set<std::string> protocol_live;
        std::map<std::string, std::int64_t> protocol_ended;
        std::mt19937 rng{std::random_device{}()};
        // Test seams: the clocks, the jitter (seconds, in [-30, 30]) and the UTC offset of the local clock.
        std::function<std::int64_t()> now_ms_override;
        std::function<std::int64_t()> now_unix_override;
        std::function<std::int64_t()> jitter_override;
        std::function<std::int64_t(std::int64_t unix_seconds)> utc_offset_override;
        // Test seam: runs, with the dispatch lock RELEASED, right after a due row's gate probe (the window in
        // which the probe releases the lock in production), before the row is read again and resumed.
        std::function<void(const std::string& session_id)> after_gate_probe_for_test;

        [[nodiscard]] std::int64_t now_ms() const
        {
            if (now_ms_override)
            {
                return now_ms_override();
            }
            return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
        }
        [[nodiscard]] std::int64_t now_unix() const
        {
            if (now_unix_override)
            {
                return now_unix_override();
            }
            return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
        }
        [[nodiscard]] std::int64_t jitter()
        {
            if (jitter_override)
            {
                return jitter_override();
            }
            return std::uniform_int_distribution<std::int64_t>(-kApiResumeJitterSeconds, kApiResumeJitterSeconds)(rng);
        }
    };

    struct ApiResumePassReport
    {
        std::vector<std::pair<std::string, std::string>> scheduled;   // (session, next_at stamp)
        std::vector<std::pair<std::string, std::int64_t>> sent;       // (session, attempt)
        std::vector<std::pair<std::string, std::string>> deferred;    // (session, why)
        std::vector<std::string> rate_limited;                        // due, held by the per-minute cap
        std::vector<std::pair<std::string, std::string>> cancelled;   // (session, why)
        std::vector<std::string> recovered;                           // a real turn ended the episode
        std::vector<std::string> gave_up;
        std::vector<std::string> needs_owner;
        std::vector<std::string> notified;                            // sessions a new notification was raised on
        std::vector<std::string> children_told;                       // children sent the lead-down notice
        std::vector<std::string> children_held;                       // A notice held back (the child is mid-gate)
        std::vector<std::string> children_told_back;                  // Children sent "your lead is back"
    };

    // One pass. A no-op in a nested per-session process and without a registry (only the daemon owns the
    // processes). Re-reads the settings every pass. See the header for the lock rules.
    [[nodiscard]] ApiResumePassReport run_api_resume_pass(ToolDeps& deps, ApiResumeState& state);
} // namespace kaarne::Mcp::Tools
