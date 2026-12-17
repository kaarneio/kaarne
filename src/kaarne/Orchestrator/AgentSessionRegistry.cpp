// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Orchestrator/AgentSessionRegistry.hpp"

#include "kaarne/Orchestrator/AgentHostClient.hpp" // start()/restart()'s launch scope

#include "kaarne/Env.hpp"
#include "kaarne/LogPath.hpp"
#include "kaarne/Orchestrator/ClaudeHarness.hpp"
#include "kaarne/Orchestrator/ClockSeam.hpp" // wait_for_exit's deadline/poll go through the test-injectable clock
#include "kaarne/Orchestrator/CodexSessionHarness.hpp" // make_session_harness's codex adapter
#include "kaarne/Orchestrator/HarnessRegistry.hpp" // normalize_harness_key (make_session_harness)
#include "kaarne/Orchestrator/SecretRedaction.hpp" // the marker of an auto-discarded attempt
#include "kaarne/Orchestrator/UserMessage.hpp" // the marker of an auto-discarded attempt
#include "kaarne/TextUtils.hpp" // the marker of an auto-discarded attempt
#include "kaarne/Orchestrator/WaitAttachments.hpp" // images delivered into a wait window become files
#include "kaarne/Orchestrator/Worktree.hpp" // refuse_checkout_without_hook_files
#include "kaarne/Storage/DeliveryAttemptStore.hpp" // SessionDelivery's delivery-outcome opt-in
#include "kaarne/Storage/AgentSessionStore.hpp" // set_agent_session_codex_cli_version (persist_launch_facts)
#include "kaarne/Storage/Mailbox.hpp" // SessionDelivery's own mailbox_send/receive/extend calls
#include "kaarne/Storage/MessageThreadStore.hpp" // A re-queued message's old inbound row
#include "kaarne/Storage/WakeEventStore.hpp" // A message for a session wakes it
#include "kaarne/Storage/MemoryStore.hpp" // apply_deferred_served_marks at acceptance
#include "kaarne/Storage/TranscriptStore.hpp" // the marker of an auto-discarded attempt
#include "kaarne/Storage/ToolResultDeliveryStore.hpp" // receipt settlement
#include "kaarne/Storage/WriteQueue.hpp" // Real Storage::WriteQueue type, only needed here (the .cpp)

#include <nlohmann/json.hpp> // the marker of an auto-discarded attempt

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <deque>
#include <iomanip>
#include <random>
#include <sstream>
#include <stdexcept>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace kaarne::Orchestrator
{
    namespace
    {
        // Test seam — see
        // snapshot_live_sessions_call_count_for_test's own header comment
        // (AgentSessionRegistry.hpp).
        std::atomic<int> g_snapshot_live_sessions_call_count_for_test{0};

        // Same SHAPE as WorkStore/JournalStore's generate_*_id (32
        // lowercase hex characters — SQLite's own `lower(hex(randomblob(16)))`),
        // so a session_id reads exactly like every other Kaarne-minted id,
        // but sourced from std::random_device instead of a Database
        // connection: this registry has no Database of its own (it is a
        // pure process-tracking layer — Storage::TranscriptStore is the
        // separate module that persists this id's OUTPUT, not this
        // registry's job), so there is no `SELECT lower(hex(randomblob(16)))`
        // to run against. Same entropy source as
        // IngestSessionRegistry::generate_session_id, just hex-formatted
        // to match the shorter 16-byte shape instead of that module's own
        // 32-byte bearer-token-strength id (a runner session id isn't an
        // auth credential — it's an opaque lookup key, same trust tier as
        // a work_id/journal_id).
        [[nodiscard]] std::string generate_agent_session_id()
        {
            std::random_device rd;
            std::array<unsigned char, 16> bytes{};
            for (auto& byte : bytes)
            {
                byte = static_cast<unsigned char>(rd() & 0xFFu);
            }
            std::ostringstream oss;
            for (const auto byte : bytes)
            {
                oss << std::hex << std::setw(2) << std::setfill('0') << static_cast<int>(byte);
            }
            return oss.str();
        }

        // Same fopen/fallback/timestamp
        // shape as ProcessSupervisor.cpp's own write_process_log and
        // ToolsOrchestrator.cpp's own write_tools_log, writing into the
        // SAME .kaarne/server.log file for one unified chronological trail.
        // Deliberately DUPLICATED rather than shared — see write_process_
        // log's own comment (ProcessSupervisor.cpp) for the established
        // precedent this follows: this registry has no dependency on Mcp
        // (this file's own header comment on what it deliberately doesn't
        // own) and must not gain one just for a few lines of fopen/fprintf.
        void write_registry_log(std::string_view line)
        {
            // Never plain cwd-relative (no env resolution at all): shares the
            // same root-candidate chain (KAARNE_HOME/KAARNE_REPO_ROOT/KAARNE_PROJECT_ROOT/
            // CLAUDE_PROJECT_DIR, cwd only when none resolves) every other
            // ".kaarne/server.log" writer in this codebase uses.
            kaarne::append_server_log_line(line);
        }

        // A protocol-pumping
        // adapter (Codex) is driven ONLY by its SessionDelivery worker, which
        // exists only with a durable write queue -- an in-memory registry
        // would spawn an app-server nobody ever initializes (permanently
        // unready, raw writes refused). Refused BEFORE the spawn, so nothing
        // is left running. `write_queue` is set once at construction: no lock.
        [[nodiscard]] std::expected<void, Error> refuse_pumping_harness_without_queue(
            bool pumps, const Storage::WriteQueue* write_queue, std::string_view operation)
        {
            if (pumps && write_queue == nullptr)
            {
                return std::unexpected(Error{.code = 0,
                    .message = "AgentSessionRegistry::" + std::string(operation) +
                        ": a protocol-driven (Codex) session needs a registry with a write queue; this registry is in-memory"});
            }
            return {};
        }

        // One server.log line per protocol-pumping (Codex)
        // spawn stating whether its waits are receipt-tracked -- the
        // diagnosis ("why did this wait use the ordinary window?") becomes a
        // log grep. Called after a successful spawn with NO registry mutex
        // held (file I/O). Claude spawns log nothing here.
        void log_protocol_session_spawn(const SessionHarness& harness, const std::string& session_id, std::string_view via)
        {
            if (!harness.pumps_protocol())
            {
                return;
            }
            write_registry_log("codex-session-spawn session=" + session_id + " via=" + std::string(via) +
                               " toolReceipts=" + (harness.tracks_tool_result_receipts() ? "on" : "off"));
        }

        // An image-bearing message delivered INTO a wait window carries its
        // images as files (WaitAttachments.hpp), never as a pointer
        // ("[attachment message queued for your next turn: ...]" pushed into
        // the window WHILE the real message also went the ordinary next-turn
        // path: the image reached a waiting agent twice, and only after it
        // ended its turn). This builds that one window entry --
        // the full text plus one "[attachment saved for you: ... <path> ...]"
        // line per file, and the structured {name, bytes, kind, path} list in
        // the same order. The lines are part of `text` on purpose: every
        // text-only consumer of a window entry (exit_wait()'s leftover
        // re-queue, a dead window's stash, the orphaned stash, an inbound
        // re-delivery, an older proxy client) keeps the paths unchanged.
        [[nodiscard]] AgentSessionRegistry::WaitMessage make_attachment_wait_message(
            std::string text, const std::vector<SavedWaitAttachment>& saved, const AgentSessionRegistry::MessageOrigin& origin)
        {
            AgentSessionRegistry::WaitMessage message{.text = std::move(text) + wait_attachment_lines(saved),
                .attachments = {},
                .from = origin.from,
                .thread_id = origin.thread_id,
                .question_id = origin.question_id,
                .channel_id = origin.channel_id,
                .post_id = origin.post_id};
            message.attachments.reserve(saved.size());
            for (const auto& attachment : saved)
            {
                message.attachments.push_back(AgentSessionRegistry::AttachmentSummary{
                    .name = attachment.name, .bytes = attachment.bytes, .kind = attachment.kind, .path = attachment.path});
            }
            return message;
        }

        // SessionDelivery uses the same tuning constants FollowUpQueue.cpp's
        // own mailbox-backed drain already uses for its mid-turn flush,
        // reused here rather than re-derived: a SessionDelivery-claimed
        // message is deleted (success) or extended-to-now (failure)
        // immediately, in the SAME worker iteration, so `received` never
        // meaningfully accumulates past 1 in ordinary operation either —
        // see FollowUpQueue.cpp's own kMailboxMaxReceive comment for why a
        // generous ceiling, not a tight one, is the right call here too.
        constexpr int kSessionDeliveryMaxReceive = 1'000'000;
        constexpr auto kSessionDeliveryVisibilityTimeout = std::chrono::seconds(30);
        // How many claimed rows' memory contexts a SessionDelivery
        // worker remembers for a re-claim (one unsettled turn at a time, so a
        // handful is plenty; the oldest is forgotten first).
        constexpr std::size_t kMemoryContextCacheCap = 16;

        // The ONE delivery boundary every stdin write
        // of a stored body goes through: SessionDelivery's claimed rows,
        // drain_follow_ups' flush, and the in-memory immediate writes of
        // queue_message()/requeue_pending(). The session's adapter turns the
        // stored body into wire bytes only here (Claude: the same bytes it
        // stored). An encode failure is returned exactly like a failed
        // write, so each caller's existing failed-write path (extend the
        // claim / requeue_front / propagate) keeps the stored body -- never
        // a frame -- for a later attempt. Called with no lock held.
        [[nodiscard]] std::expected<void, Error> write_queued_message(
            AgentProcess& process, SessionHarness& harness, std::string_view stored)
        {
            // An
            // adapter that tracks delivery outcomes is written ONLY by its
            // SessionDelivery worker, which commits the durable attempt
            // first. A raw write here would bypass that -- refused; every
            // caller's failed-write path keeps the stored body.
            if (harness.tracks_delivery_outcomes())
            {
                return std::unexpected(Error{.code = 0, .message = "Acknowledged input requires the durable delivery worker"});
            }
            auto wire = harness.encode_message(stored);
            if (!wire)
            {
                return std::unexpected(wire.error());
            }
            return process.write_input(*wire);
        }

        // The control_harness start()/restart() hand to
        // AgentProcess::spawn: the injected adapter itself when the caller
        // supplied one and either asked for protocol interrupts or the
        // adapter pumps a protocol; empty otherwise -- in particular for the
        // default Claude session, which keeps the original spawn arguments
        // exactly (spawn builds its own Claude interrupt adapter from the
        // flag). Evaluated BEFORE the caller's pointer is moved from.
        [[nodiscard]] std::shared_ptr<SessionHarness> control_harness_for_spawn(
            const std::shared_ptr<SessionHarness>& injected, bool supports_control_request_interrupt)
        {
            if (injected && (supports_control_request_interrupt || injected->pumps_protocol()))
            {
                return injected;
            }
            return nullptr;
        }

        // run_protocol()'s bounded poll interval.
        constexpr auto kProtocolPumpInterval = std::chrono::milliseconds(10);

        // The tool-wait error vocabulary.
        // Every owner-operation failure carries one of these codes (never a
        // raw Storage/sqlite code, which could collide with Unsupported).
        [[nodiscard]] Error tool_wait_error(AgentSessionRegistry::ToolWaitErrorKind kind, std::string message)
        {
            return Error{.code = static_cast<int>(kind), .message = std::move(message)};
        }
        [[nodiscard]] Error tool_wait_failed(const Error& error)
        {
            return tool_wait_error(AgentSessionRegistry::ToolWaitErrorKind::Failed, error.message);
        }
        // Same bound mailbox_transfer_prefix enforces.
        constexpr std::size_t kToolWaitTransferLimit = 64;
        // mark_delivery_uncertain's receipt branch: the most each exit-path
        // store step may wait (see there).
        constexpr auto kToolWaitExitStoreBound = std::chrono::seconds(2);
        // restart()'s pre-spawn read of the unresolved count (see there).
        constexpr auto kRestartDeliveryReadBound = std::chrono::seconds(5);
        // How much of a discarded message its marker keeps.
        constexpr std::size_t kDiscardedMessagePreviewBytes = 2048;

        // The one line a receipt
        // timeout leaves behind. Ids and counts only -- never a token or a
        // message body. `diagnostics` is empty for an adapter that keeps none.
        [[nodiscard]] std::string receipt_timeout_log_line(const std::string& session, const ToolResultHandoffs::ReceiptTimeout& timeout,
            const std::optional<ToolResultReceiptDiagnostics>& diagnostics, std::chrono::steady_clock::time_point now)
        {
            std::string line = "codex-receipt-timeout session=" + session + " attempt=" + timeout.attempt_id +
                               " elapsedMs=" + std::to_string(timeout.elapsed.count()) + " timeoutMs=" + std::to_string(timeout.limit.count()) +
                               " thread=" + timeout.thread_id + " turn=" + timeout.turn_id + " expired=" + std::to_string(timeout.expired) +
                               " pending=" + std::to_string(timeout.pending);
            if (!diagnostics)
            {
                return line + " lastItem=unavailable receiptFramesIgnored=unavailable";
            }
            if (const auto& last = diagnostics->last_item_completed)
            {
                const auto age = std::chrono::duration_cast<std::chrono::milliseconds>(now - diagnostics->last_item_completed_at);
                line += " lastItem.type=" + last->type + " lastItem.tool=" + last->tool + " lastItem.action=" + last->action +
                        " lastItem.status=" + last->status + " lastItem.id=" + last->item_id + " lastItem.turn=" + last->turn_id +
                        " lastItem.marker=" + (last->has_receipt_marker ? "1" : "0") + " lastItem.ageMs=" + std::to_string(age.count());
            }
            else
            {
                line += " lastItem=none";
            }
            const auto& ignored = diagnostics->ignored;
            return line + " receiptFramesIgnored.notCompleted=" + std::to_string(ignored.not_completed) +
                   " receiptFramesIgnored.error=" + std::to_string(ignored.error) +
                   " receiptFramesIgnored.missingMeta=" + std::to_string(ignored.missing_meta) +
                   " receiptFramesIgnored.notWait=" + std::to_string(ignored.not_wait);
        }

        // A start or resume in a checkout from before the hook rename is
        // refused before anything else -- no lock, no id, no spawn (Worktree.hpp refuse_checkout_without_hook_files;
        // filesystem stats only, so it runs outside every mutex of this class). The message is the sentence itself.
        [[nodiscard]] std::optional<Error> refused_checkout(const std::filesystem::path& working_dir)
        {
            if (auto refused = refuse_checkout_without_hook_files(working_dir))
            {
                return Error{.code = 0, .message = std::move(*refused)};
            }
            return std::nullopt;
        }

        // start()/restart()'s refusal once
        // stop_deliveries() has run (see deliveries_stopped_).
        [[nodiscard]] Error deliveries_stopped_error(std::string_view method)
        {
            return Error{.code = AgentSessionRegistry::kDeliveriesStoppedErrorCode,
                .message = "AgentSessionRegistry::" + std::string(method) +
                    ": refused -- stop_deliveries() already ran (teardown has begun); no session or delivery worker may "
                    "start after it"};
        }

        [[nodiscard]] StoredMessageOrigin stored_origin(const AgentSessionRegistry::MessageOrigin& origin)
        {
            return StoredMessageOrigin{.from = origin.from, .thread_id = origin.thread_id};
        }

        // owns a child whose start()/restart() was refused at
        // the insertion-time check. Declared BEFORE that lock, so it is
        // destroyed (and kills the child) only after mutex_ is released:
        // kill() may settle for up to ~1 s, never under mutex_.
        struct KillAfterUnlock
        {
            std::unique_ptr<AgentProcess> process;
            ~KillAfterUnlock()
            {
                if (process)
                {
                    process->kill();
                }
            }
        };
    } // namespace

    std::string unresolved_delivery_attempts_refusal(std::string_view session_id, std::int64_t count)
    {
        const std::string id(session_id);
        return "This Codex session has " + std::to_string(count) + " unresolved delivery attempt" + (count == 1 ? "" : "s") +
               "; nothing was resumed and no process was started. Retry or discard each one first, through any of: the Delivery attempts "
               "panel on this session's page; orchestrator(action=\"delivery_attempts\", sessionId=\"" + id +
               "\", attemptId=<attempt>, resolution=retry|discard); GET /api/agent-sessions/" + id +
               "/delivery-attempts, then POST /api/agent-sessions/" + id +
               "/delivery-attempts/<attempt>/resolve with {\"resolution\":\"retry\"|\"discard\"}. An attempt still in dispatch_begun cannot "
               "be resolved until it settles.";
    }

    std::future<std::expected<std::int64_t, Error>> discard_tool_result_attempts_at_resume(
        Storage::WriteQueue& write_queue, const std::string& session_id)
    {
        static constexpr std::string_view kReason = "wait result not confirmed delivered when the generation ended";
        // WriteQueue re-runs a job on BUSY, and a re-run finds nothing left to
        // discard: what still needs its marker survives in here.
        struct Discarded
        {
            Storage::DeliveryAttempt attempt;
            std::string requeued; // "message re-queued (...)"; empty = nothing to re-queue
            std::string requeued_id;
        };
        auto unmarked = std::make_shared<std::deque<Discarded>>();
        return write_queue.submit([session_id, unmarked](Storage::Database& db) -> std::expected<std::int64_t, Error> {
            const std::string queue = session_id + ":delivery";
            const auto remaining = [&]() -> std::expected<std::int64_t, Error> {
                auto counts = Storage::count_unresolved_delivery_attempts_by_queue(db, {queue});
                if (!counts)
                {
                    return std::unexpected(counts.error());
                }
                return counts->empty() ? std::int64_t{0} : counts->front().second;
            };
            auto before = remaining();
            if (!before)
            {
                return before;
            }
            if (*before > 0)
            {
                // A message with a known
                // sender comes back as a fresh row, in the discard's own
                // transaction -- the body is gone once that commits, and a re-run
                // finds nothing left to re-queue. Priority 1: it was sent before
                // anything still queued. Its old inbound row is acknowledged, or
                // the wait guard would show the same message a second time. Being
                // uncertain, it may have reached the model: a duplicate beats a loss.
                std::unordered_map<std::string, std::string> requeued_ids;
                auto discarded = Storage::discard_tool_result_attempts(db, queue,
                    [&](Storage::Database& tx, const Storage::DeliveryAttempt& attempt) -> std::expected<void, Error> {
                        const auto origin = stored_message_origin(attempt.body);
                        if (origin.empty())
                        {
                            return {};
                        }
                        auto sent = Storage::mailbox_send(tx, queue, attempt.body, {}, 1);
                        if (!sent)
                        {
                            return std::unexpected(sent.error());
                        }
                        if (const auto text = stored_text_only_message(attempt.body))
                        {
                            auto acked = Storage::ack_inbound_matching(tx, session_id, *text, origin.from, origin.thread_id);
                            if (!acked)
                            {
                                return std::unexpected(acked.error());
                            }
                        }
                        requeued_ids[attempt.id] = std::move(*sent);
                        return {};
                    });
                if (!discarded)
                {
                    return std::unexpected(discarded.error());
                }
                for (auto& attempt : *discarded)
                {
                    Discarded entry{.attempt = std::move(attempt), .requeued = {}, .requeued_id = {}};
                    if (const auto id = requeued_ids.find(entry.attempt.id); id != requeued_ids.end())
                    {
                        const auto origin = stored_message_origin(entry.attempt.body);
                        entry.requeued = "message re-queued (" + (origin.from.empty() ? std::string("-") : origin.from) + ", thread " +
                                         (origin.thread_id.empty() ? std::string("-") : origin.thread_id) + ")";
                        entry.requeued_id = id->second;
                    }
                    // Ids only: never the receipt token (request_id) or the body.
                    write_registry_log("delivery-attempt-auto-discarded session=" + session_id + " attempt=" + entry.attempt.id + " kind=tool_result state=" +
                                       entry.attempt.state + " reason=\"" + std::string(kReason) + "\"" +
                                       (entry.requeued.empty() ? std::string{} : " " + entry.requeued));
                    unmarked->push_back(std::move(entry));
                }
            }
            while (!unmarked->empty())
            {
                const auto& entry = unmarked->front();
                const auto& attempt = entry.attempt;
                // The audit trail: the row just lost its body, and a message with
                // no known sender has nothing but this marker left.
                std::string text = "A wait result was discarded at Resume (attempt " + attempt.id + "): " + std::string(kReason) + ". It is not delivered again. " +
                                   (entry.requeued.empty() ? std::string("Reports come back on the next orchestrator wait; a message in it does not.")
                                                           : "Its " + entry.requeued + ": the next orchestrator wait or the next turn returns it.");
                if (auto message = stored_text_only_message(attempt.body); message && !message->empty())
                {
                    text += " Its message: " + kaarne::truncate_utf8_safe(redact_secrets(*message).text, kDiscardedMessagePreviewBytes);
                }
                nlohmann::json note{{"type", "kaarne_context_note"}, {"phase", "delivery_attempt_discarded"}, {"attemptId", attempt.id},
                    {"reason", std::string(kReason)}, {"text", text}};
                if (!entry.requeued_id.empty())
                {
                    note["requeuedMessageId"] = entry.requeued_id;
                }
                auto appended = Storage::append_transcript_event(db, session_id, note.dump() + "\n");
                if (!appended && Storage::is_busy(appended.error()))
                {
                    return std::unexpected(appended.error());
                }
                if (!appended)
                {
                    // The discard stands and its log line is written: not worth a refused Resume.
                    write_registry_log("delivery-attempt-discard-marker-failed session=" + session_id + " attempt=" + attempt.id +
                                       " message=" + appended.error().message);
                }
                unmarked->pop_front();
            }
            return remaining();
        });
    }

    AgentSessionRegistry::AgentSessionRegistry(Storage::WriteQueue* write_queue) : write_queue_(write_queue)
    {
    }

    void AgentSessionRegistry::set_memory_context_provider(MemoryContextProvider provider)
    {
        auto lock = lock_sessions_mutex();
        memory_context_provider_ = std::move(provider);
    }

    void AgentSessionRegistry::set_spawn_env_provider(SpawnEnvProvider provider)
    {
        auto lock = lock_sessions_mutex();
        spawn_env_provider_ = std::move(provider);
    }

    std::vector<std::pair<std::string, std::string>> AgentSessionRegistry::spawn_env_for(
        const std::string& session_id, const std::filesystem::path& working_dir)
    {
        SpawnEnvProvider provider;
        {
            auto lock = lock_sessions_mutex();
            provider = spawn_env_provider_;
        }
        if (!provider)
        {
            return {};
        }
        try
        {
            return provider(session_id, working_dir);
        }
        catch (...)
        {
            return {};
        }
    }

    std::lock_guard<std::mutex> AgentSessionRegistry::lock_sessions_mutex()
    {
        // See this method's own header comment (AgentSessionRegistry.hpp)
        // for the full reasoning. `write_queue_` nullptr (test-only,
        // in-memory registry) means there is no writer thread to compare
        // against at all -- nothing to assert.
        if (write_queue_ != nullptr && write_queue_->is_writer_thread())
        {
            throw std::logic_error(
                "AgentSessionRegistry: mutex_ acquisition attempted FROM the WriteQueue writer thread -- exactly "
                "the AB-BA deadlock shape: a job "
                "running ON the writer thread must never reach into this mutex_, because any other thread already "
                "holding it while blocked on write_queue.submit(...).get() would then have nothing left to ever "
                "unblock it");
        }
        return std::lock_guard<std::mutex>(mutex_);
    }

    AgentSessionRegistry::SessionDelivery::SessionDelivery(Storage::WriteQueue& write_queue, std::string queue_name,
        std::shared_ptr<AgentProcess> process, std::shared_ptr<SessionHarness> harness, std::chrono::milliseconds acknowledgement_timeout,
        std::string session_id, std::chrono::milliseconds launch_facts_window, MemoryContextProvider memory_context)
        : write_queue_(&write_queue), queue_name_(std::move(queue_name)), process_(std::move(process)),
          harness_(harness ? std::move(harness) : make_claude_session_harness()), acknowledgement_timeout_(acknowledgement_timeout),
          persist_session_id_(std::move(session_id)), launch_facts_window_(launch_facts_window), memory_context_(std::move(memory_context))
    {
        // A fresh ownership generation per worker/process pair
        // (DeliveryAttemptStore fences every settle on it), minted before
        // the worker thread exists. Claude never opts in, never gets one.
        if (harness_->tracks_delivery_outcomes())
        {
            delivery_generation_ = generate_agent_session_id();
            // receipt-published wait results
            // ride on the same generation fence. Only an adapter that also
            // tracks tool-result receipts (Codex with a configured receipt
            // server) gets it -- never Claude, never Codex without one.
            if (harness_->tracks_tool_result_receipts())
            {
                tool_handoffs_ = std::make_unique<ToolResultHandoffs>(write_queue, queue_name_, delivery_generation_, acknowledgement_timeout_);
            }
        }
        // Same "assign a std::jthread inside the constructor body, after
        // every OTHER member is already fully initialized" shape
        // Storage::WriteQueue's own constructor already establishes
        // (WriteQueue.cpp) — safe because write_queue_/queue_name_/process_
        // are all set via the member-initializer list above, strictly
        // BEFORE this body (and therefore the started thread) can possibly
        // run.
        worker_ = std::jthread([this](std::stop_token stop_token) { run(stop_token); });
    }

    AgentSessionRegistry::SessionDelivery::~SessionDelivery()
    {
        stop();
    }

    void AgentSessionRegistry::SessionDelivery::stop()
    {
        // This class's own robustness
        // fix, independent of any caller's locking discipline around it
        // (only closed the production hang by keeping
        // every CALLER's own AgentSessionRegistry::mutex_ held around
        // send_and_wake() too; that remains true and load-bearing, but this
        // method no longer NEEDS it to avoid abandoning a completion).
        // request_stop() and the pending_completions_ drain both happen
        // under `m_` -- the SAME mutex send_and_wake() now checks
        // stop_requested() under (see that method's own updated comment) --
        // so the two orderings are the only two possible ones, and BOTH are
        // safe: a send_and_wake() call that hasn't reached `m_` yet by the
        // time this runs will see stop_requested() already true and never
        // push anything here to abandon; a send_and_wake() call that
        // already pushed a completion before this runs gets it fulfilled
        // right here, with an honest Error rather than silence. `m_` is
        // released again BEFORE join() -- run()/drain_once() need `m_` for
        // their own brief, non-blocking bookkeeping to ever make progress
        // toward exiting, so holding it across the join() would deadlock
        // against the very thread this is trying to join.
        //
        // Idempotent: a second call's request_stop()/drain (pending_
        // completions_ already empty) are no-ops, and a non-joinable
        // worker_ (already joined, or never started) skips join() below --
        // see this method's own header comment (AgentSessionRegistry.hpp)
        // for why erase() calls this explicitly rather than only relying on
        // ~SessionDelivery() to run it eventually.
        {
            std::lock_guard<std::mutex> lock(m_);
            worker_.request_stop();
            fail_pending_locked();
            cv_.notify_one();
        }
        // stop() now has a caller that does
        // NOT hold AgentSessionRegistry::mutex_ (stop_deliveries(), from
        // ~Server), so two stop() calls (it and an erase()) can overlap:
        // only one may join. The second waits here until the first has
        // joined, then sees a non-joinable worker. The worker never takes
        // this mutex (nor the registry's), so waiting on it cannot cycle.
        const std::lock_guard<std::mutex> join_lock(stop_join_mutex_);
        if (worker_.joinable())
        {
            // See stop()'s header comment:
            // wake a write_input() blocked on a
            // full pipe before joining the thread that called it. Outside
            // `m_` (the woken worker needs `m_` to finish). Best-effort: an
            // Error here only means the kernel I/O did not settle within
            // close_input()'s own bound; stdin refuses new writes either way.
            //
            // NOT for a host-backed
            // session. There close_input() is a CLOSE_INPUT frame -- the
            // child's real stdin closes and `claude -p` exits on EOF -- and
            // stop_deliveries() (~Server: --stop, --restart, redeploy) runs
            // this on LIVE sessions, which must survive the daemon. The
            // host client's abandon_input() wakes the blocked writer locally
            // and leaves the child's stdin alone. Every erase() caller has
            // already killed the child (KILL) or seen it exit, so nothing is
            // lost there. find_agent_host_client: its own mutex then the
            // client's, never the write queue (safe under mutex_ in erase()).
            // abandon_input() also wakes a writer
            // blocked INSIDE the pipe write (cancels the connection, waits
            // at most ~1 s for that writer to leave -- the client's own
            // mutex only, still nothing that touches the write queue).
            // abandon_input() no longer waits at
            // all (its bounded re-cancel runs on the client's canceller
            // thread), and erase() already abandoned and waited before it
            // took mutex_ -- so the join below finds the writer gone.
            if (process_)
            {
                if (auto host = find_agent_host_client(persist_session_id_); host != nullptr)
                {
                    host->abandon_input();
                }
                else
                {
                    (void)process_->close_input();
                }
            }
            worker_.join();
        }
    }

    void AgentSessionRegistry::SessionDelivery::fail_pending_locked(const Error& error)
    {
        while (!pending_completions_.empty())
        {
            pending_completions_.front().second.set_value(std::unexpected(error));
            pending_completions_.pop_front();
        }
    }

    std::future<std::expected<void, Error>> AgentSessionRegistry::SessionDelivery::send_and_wake(std::string text)
    {
        if (write_queue_ == nullptr)
        {
            // In-memory mode -- no real caller should ever reach this;
            // defensive only. An already-satisfied success future, not an
            // empty/default one (which would have no shared state at all
            // and make `.get()` undefined behavior).
            std::promise<std::expected<void, Error>> promise;
            promise.set_value({});
            return promise.get_future();
        }

        // `m_` is held
        // for THIS WHOLE call, not just around the pending_completions_
        // push/pop below: this guarantees the FIFO ordering between a
        // pending_completions_ push and its own mailbox_send() insert
        // stays matched across concurrent send_and_wake() calls on the
        // SAME session, independent of whatever lock (if any) the caller
        // itself happens to hold — belt-and-braces alongside
        // AgentSessionRegistry::mutex_, not a replacement for it (as the
        // only lock it would let a concurrent erase()/SessionDelivery::stop()
        // interleave with an in-flight send_and_wake(), hanging the caller
        // forever — callers therefore also hold mutex_ around this whole
        // call, which is what actually keeps stop() from running mid-send;
        // see queue_message()'s own comment). Safe to hold
        // `m_` across the blocking write_queue_->submit(...).get() below,
        // specifically: drain_once() (the ONLY other code that ever takes
        // `m_`) only ever holds it for tiny, non-blocking
        // front()/pop_front() bookkeeping around ITS OWN separate
        // write_queue calls, never while itself blocked on one — so the
        // writer thread never needs `m_`, and `m_` never needs the writer
        // thread to already be past some other job. Slot still pushed
        // BEFORE mailbox_send() runs below, same ordering this method's
        // own header comment
        // (AgentSessionRegistry.hpp) has always required.
        std::lock_guard<std::mutex> lock(m_);

        // Checked under the SAME `m_`
        // stop() now takes for its own request_stop()+drain (see stop()'s
        // own updated comment): if stop() has already run (or is
        // guaranteed to run its drain AFTER this call releases `m_`, since
        // the two are mutually exclusive on `m_`), a completion pushed here
        // would either never be serviced (worker_ already joined and gone)
        // or get fulfilled twice over for no reason -- either way, there is
        // no point durably recording the message or blocking on
        // mailbox_send() below at all. Fulfil immediately instead, exactly
        // the "never block on something that will never be serviced"
        // property.
        // A protocol-pumping worker that already failed
        // (worker_failure_, set under this same `m_`) will never claim
        // another row either -- fail fast with its real error.
        if (worker_.get_stop_token().stop_requested() || worker_failure_)
        {
            std::promise<std::expected<void, Error>> promise;
            promise.set_value(
                std::unexpected(worker_failure_.value_or(Error{.code = 0, .message = "session delivery stopped"})));
            return promise.get_future();
        }

        std::promise<std::expected<void, Error>> completion;
        std::future<std::expected<void, Error>> future = completion.get_future();

        // Durable record (the discipline: `.get()`,
        // never post()). This closes the actual gap: before this,
        // the caller (queue_message()/requeue_pending()) wrote straight to
        // the child's stdin with nothing recorded anywhere first.
        auto sent = write_queue_
                        ->submit([queue = queue_name_, text](Storage::Database& db) { return Storage::mailbox_send(db, queue, text); })
                        .get();
        if (!sent)
        {
            // No row was ever created, so nothing will ever claim (and
            // thus fulfill) this caller -- fulfill it here instead, with
            // the real mailbox_send() failure, so the caller's own `.get()`
            // sees an honest Error rather than hanging.
            completion.set_value(std::unexpected(sent.error()));
            return future;
        }
        // The slot is keyed by the row id just created (see
        // this method's header comment). Registered while `m_` is still
        // held, and the worker takes `m_` before resolving any row, so a
        // delivery of this row cannot be resolved before this line runs.
        pending_completions_.emplace_back(std::move(*sent), std::move(completion));

        pending_ = true;
        // Notified while still holding `m_` (unlike the old
        // push-lock/submit/pop-lock shape, there is no later point to
        // unlock first from) -- functionally identical to notifying after
        // unlock, just wakes the worker a moment before it can actually
        // acquire `m_` for its own cv_.wait() re-check; harmless, and
        // there is only ever one waiter per SessionDelivery.
        cv_.notify_one();
        return future;
    }

    std::expected<void, Error> AgentSessionRegistry::SessionDelivery::hand_off(std::string text)
    {
        // See the header comment. The body moved verbatim into
        // record_slotless() (which also returns the new row's id).
        auto recorded = record_slotless(std::move(text));
        if (!recorded)
        {
            return std::unexpected(recorded.error());
        }
        return {};
    }

    std::expected<std::string, Error> AgentSessionRegistry::SessionDelivery::record_slotless(std::string text, int priority)
    {
        // Same `m_` shape as send_and_wake(): checked and
        // recorded under `m_`, so stop() either sees nothing of this call or
        // the row is already durable (a stopped worker's successor drains it
        // on startup).
        if (write_queue_ == nullptr)
        {
            return std::unexpected(Error{.code = 0, .message = "session delivery has no durable queue"});
        }
        std::lock_guard<std::mutex> lock(m_);
        if (worker_.get_stop_token().stop_requested() || worker_failure_)
        {
            return std::unexpected(worker_failure_.value_or(Error{.code = 0, .message = "session delivery stopped"}));
        }
        auto sent = write_queue_
                        ->submit([queue = queue_name_, body = std::move(text), priority](Storage::Database& db) {
                            return Storage::mailbox_send(db, queue, body, {}, priority);
                        })
                        .get();
        if (!sent)
        {
            return std::unexpected(sent.error());
        }
        pending_ = true;
        cv_.notify_one();
        return std::move(*sent);
    }

    std::unique_lock<std::mutex> AgentSessionRegistry::SessionDelivery::lock_protocol_dispatch()
    {
        // The ONE acquisition site of protocol_dispatch_mutex_
        // (counted: protocol_dispatch_acquisitions_for_test()).
        //
        // The same mechanical guard
        // AgentSessionRegistry::lock_sessions_mutex() has: the worker and
        // every owner op hold this mutex across WriteQueue `.get()` calls,
        // so a writer-thread job that waited for it would be the writer half
        // of an AB-BA deadlock cycle. Checked before the counter so a
        // refused attempt is not counted as an acquisition.
        if (write_queue_ != nullptr && write_queue_->is_writer_thread())
        {
            throw std::logic_error(
                "SessionDelivery: protocol_dispatch_mutex_ acquisition attempted FROM the WriteQueue writer thread -- the "
                "worker and owner operations hold it across write_queue.submit(...).get(), so the writer must never wait "
                "for it (the AB-BA deadlock shape)");
        }
        protocol_dispatch_acquisitions_.fetch_add(1, std::memory_order_relaxed);
        return std::unique_lock<std::mutex>(protocol_dispatch_mutex_);
    }

    std::expected<ToolResultContext, Error> AgentSessionRegistry::SessionDelivery::tool_wait_context()
    {
        // protocol_dispatch_mutex_ is held by the caller; `m_` only for the
        // stop/failure check (order protocol_dispatch_mutex_ -> m_).
        {
            std::lock_guard<std::mutex> lock(m_);
            if (worker_.get_stop_token().stop_requested() || worker_failure_)
            {
                return std::unexpected(tool_wait_failed(worker_failure_.value_or(Error{.code = 0, .message = "session delivery stopped"})));
            }
        }
        if (process_->output_closed())
        {
            return std::unexpected(tool_wait_error(ToolWaitErrorKind::Failed, "Session cannot publish tool-result handoffs (output closed)"));
        }
        auto context = harness_->tool_result_context(); // adapter leaf lock
        if (!context)
        {
            return std::unexpected(tool_wait_error(ToolWaitErrorKind::Failed, "Tool-result handoff requires an active owned turn"));
        }
        return *context;
    }

    std::expected<AgentSessionRegistry::SessionDelivery::RoutedMessage, Error> AgentSessionRegistry::SessionDelivery::route_message(
        FollowUpQueue& follow_ups, std::string_view follow_up_queue, std::string text, bool text_only)
    {
        // Never
        // reached for a non-publishing session (queue_message checks
        // publishes_tool_results() first); defensive only.
        if (!tool_handoffs_)
        {
            return RoutedMessage{.routed = false, .write_now = follow_ups.enqueue(std::move(text))};
        }
        auto dispatch = lock_protocol_dispatch();
        if (text_only && tool_handoffs_->has_open_windows())
        {
            // An image, unknown body or anything else still in the
            // FollowUpQueue's mailbox is a FIFO barrier: later text stays
            // behind it there, for the turn boundary.
            const auto backlog = write_queue_
                                     ->submit([queue = std::string(follow_up_queue)](Storage::Database& db) {
                                         return Storage::mailbox_stats(db, queue, kSessionDeliveryMaxReceive);
                                     })
                                     .get();
            if (backlog && backlog->ready == 0 && backlog->delayed == 0 && backlog->in_flight == 0 && backlog->dead == 0)
            {
                auto recorded = record_slotless(text);
                if (recorded)
                {
                    return RoutedMessage{.routed = true, .write_now = false};
                }
                // Not recorded (worker stopped/failed): fall through to the
                // ordinary path, which keeps the message.
                write_registry_log("tool-wait-route-failed queue=" + queue_name_ + " message=" + recorded.error().message);
            }
        }
        // Still under protocol_dispatch_mutex_: a send cannot choose the
        // FollowUpQueue, then land there just after open's prefix transfer
        // passed it (which would bar every later send from this wait).
        return RoutedMessage{.routed = false, .write_now = follow_ups.enqueue(std::move(text))};
    }

    bool AgentSessionRegistry::SessionDelivery::route_message_first(std::string stored)
    {
        // See the header comment.
        // A non-publishing session (Claude) never touches
        // protocol_dispatch_mutex_ (queue_message_first does not even call
        // this for one; defensive only).
        if (!tool_handoffs_)
        {
            return false;
        }
        // The same decision lock route_message/open/reserve/prepare/close
        // take: either this text is durable in the receipt mailbox while a
        // registration is open (a close that follows releases it there,
        // priority kept), or no registration was open and nothing was
        // recorded -- never both, never neither.
        auto dispatch = lock_protocol_dispatch();
        if (!tool_handoffs_->has_open_windows())
        {
            return false;
        }
        // No FollowUpQueue backlog check (A1): "first" overtakes an image
        // barrier still parked there, like the FollowUpQueue's own
        // requeue_front would. Priority 1 sorts it ahead of every row the
        // registration has not reserved yet, and ahead of priority-0 rows
        // for the worker if the wait closes without publishing.
        auto recorded = record_slotless(std::move(stored), 1);
        if (!recorded)
        {
            // Worker stopped/failed: nothing recorded -- the caller falls
            // back to its ordinary cases, which keep the message.
            write_registry_log("tool-wait-route-first-failed queue=" + queue_name_ + " message=" + recorded.error().message);
            return false;
        }
        return true;
    }

    std::expected<std::string, Error> AgentSessionRegistry::SessionDelivery::open_tool_wait(
        std::chrono::milliseconds timeout, std::string_view follow_up_queue)
    {
        if (!tool_handoffs_)
        {
            return std::unexpected(tool_wait_error(ToolWaitErrorKind::Unsupported, "Session does not publish tool-result receipts"));
        }
        auto dispatch = lock_protocol_dispatch();
        auto context = tool_wait_context();
        if (!context)
        {
            return std::unexpected(context.error());
        }
        if (!follow_up_queue.empty())
        {
            // Already-queued text first, in order, ids kept (one Store
            // transaction; stops at an image/unknown body or a claimed row).
            auto transferred = write_queue_
                                   ->submit([from = std::string(follow_up_queue), to = queue_name_](Storage::Database& db) {
                                       return Storage::mailbox_transfer_prefix(db, from, to, kToolWaitTransferLimit,
                                           [](std::string_view body) { return stored_text_only_message(body).has_value(); });
                                   })
                                   .get();
            if (!transferred)
            {
                return std::unexpected(tool_wait_failed(transferred.error()));
            }
        }
        const auto now = ToolResultHandoffs::Clock::now();
        auto opened = tool_handoffs_->open(*context, now + timeout, now);
        if (!opened)
        {
            return std::unexpected(tool_wait_failed(opened.error()));
        }
        return opened;
    }

    std::expected<std::vector<AgentSessionRegistry::ToolWaitReserved>, Error> AgentSessionRegistry::SessionDelivery::reserve_tool_wait(
        std::string_view handle)
    {
        if (!tool_handoffs_)
        {
            return std::unexpected(tool_wait_error(ToolWaitErrorKind::Unsupported, "Session does not publish tool-result receipts"));
        }
        auto dispatch = lock_protocol_dispatch();
        auto context = tool_wait_context();
        if (!context)
        {
            return std::unexpected(context.error());
        }
        auto reserved = tool_handoffs_->reserve(handle, *context, ToolResultHandoffs::Clock::now());
        if (!reserved)
        {
            return std::unexpected(tool_wait_failed(reserved.error()));
        }
        std::vector<ToolWaitReserved> out;
        out.reserve(reserved->size());
        for (auto& message : *reserved)
        {
            out.push_back(ToolWaitReserved{
                .id = message.id, .text = std::move(message.text), .from = std::move(message.from), .thread_id = std::move(message.thread_id)});
        }
        return out;
    }

    std::expected<std::string, Error> AgentSessionRegistry::SessionDelivery::prepare_tool_result(std::string_view handle, std::string_view result)
    {
        if (!tool_handoffs_)
        {
            return std::unexpected(tool_wait_error(ToolWaitErrorKind::Unsupported, "Session does not publish tool-result receipts"));
        }
        auto dispatch = lock_protocol_dispatch();
        auto context = tool_wait_context();
        if (!context)
        {
            return std::unexpected(context.error());
        }
        auto prepared = tool_handoffs_->prepare(handle, *context, result, ToolResultHandoffs::Clock::now());
        if (!prepared)
        {
            return std::unexpected(tool_wait_failed(prepared.error()));
        }
        return prepared;
    }

    std::expected<void, Error> AgentSessionRegistry::SessionDelivery::close_tool_wait(std::string_view handle)
    {
        if (!tool_handoffs_)
        {
            return std::unexpected(tool_wait_error(ToolWaitErrorKind::Unsupported, "Session does not publish tool-result receipts"));
        }
        auto dispatch = lock_protocol_dispatch();
        auto closed = tool_handoffs_->close(handle);
        {
            // Released rows are immediately visible: let the worker rescan
            // (they become the next turn once the current one ends).
            std::lock_guard<std::mutex> lock(m_);
            pending_ = true;
            cv_.notify_one();
        }
        if (!closed)
        {
            return std::unexpected(tool_wait_failed(closed.error()));
        }
        return {};
    }

    bool AgentSessionRegistry::SessionDelivery::has_open_tool_wait()
    {
        if (!tool_handoffs_)
        {
            return false; // never touches protocol_dispatch_mutex_
        }
        auto dispatch = lock_protocol_dispatch();
        return tool_handoffs_->has_open_windows();
    }

    std::expected<void, Error> AgentSessionRegistry::SessionDelivery::persist_tool_result_receipts()
    {
        // Worker thread, protocol_dispatch_mutex_ held. The reader thread
        // only parsed these; settlement is ONE WriteQueue job, one
        // transaction: a failed write rolls the whole batch back and the
        // worker fails, so the generation's begun input turns uncertain.
        auto receipts = harness_->take_tool_result_receipts();
        if (receipts.empty())
        {
            return {};
        }
        // What one event's batch settled, logged AFTER commit.
        struct BatchOutcome
        {
            std::string thread_id;
            std::string turn_id;
            std::size_t receipts = 0;
            std::size_t accepted = 0;
        };
        struct Persisted
        {
            std::vector<std::string> accepted_ids;
            std::vector<BatchOutcome> batches;
        };
        auto persisted = write_queue_
                             ->submit([queue = queue_name_, generation = delivery_generation_, receipts = std::move(receipts)](
                                          Storage::Database& db) -> std::expected<Persisted, Error> {
                                 Persisted outcome;
                                 auto& accepted_ids = outcome.accepted_ids;
                                 auto transaction = Storage::Transaction::begin(db);
                                 if (!transaction)
                                 {
                                     return std::unexpected(transaction.error());
                                 }
                                 for (const auto& event : receipts)
                                 {
                                     BatchOutcome batch{event.thread_id, event.turn_id, event.batch.receipts.size(), 0};
                                     for (const auto& receipt : event.batch.receipts)
                                     {
                                         auto accepted = Storage::accept_tool_result_delivery(
                                             db, queue, generation, event.thread_id, event.turn_id, event.batch.payload_sha256, receipt);
                                         if (!accepted)
                                         {
                                             return std::unexpected(accepted.error());
                                         }
                                         // A duplicate already reaped, a foreign token or a late
                                         // receipt after uncertainty has no authority: false.
                                         if (*accepted)
                                         {
                                             accepted_ids.push_back(receipt.message_id);
                                             ++batch.accepted;
                                         }
                                     }
                                     outcome.batches.push_back(std::move(batch));
                                 }
                                 if (auto committed = transaction->commit(); !committed)
                                 {
                                     return std::unexpected(committed.error());
                                 }
                                 return outcome;
                             })
                             .get();
        if (!persisted)
        {
            return std::unexpected(persisted.error());
        }
        // One line per persisted batch (the only direct evidence a receipt round-trip
        // succeeded). Key NAMES and counts only -- never a token or a message body
        // (ToolResultReceipt.cpp:17). The store reports a bare false for every
        // refusal (no dispatch_begun row for this queue/message/generation/token/
        // thread/turn/digest): a duplicate already reaped, a foreign token and a
        // late receipt after uncertainty are indistinguishable there, so the one
        // honest reason is "unmatched".
        const std::string log_session = persist_session_id_.empty() ? queue_name_ : persist_session_id_;
        for (const auto& batch : persisted->batches)
        {
            const std::string where = " session=" + log_session + " thread=" + batch.thread_id + " turn=" + batch.turn_id +
                                      " receipts=" + std::to_string(batch.receipts) + " accepted=" + std::to_string(batch.accepted);
            if (batch.accepted > 0)
            {
                write_registry_log("codex-receipt-accepted" + where);
            }
            if (batch.accepted < batch.receipts)
            {
                write_registry_log("codex-receipt-rejected" + where + " reason=unmatched");
            }
        }
        tool_handoffs_->accepted(persisted->accepted_ids);
        // A write-now row
        // (send_and_wake: durable row + completion slot) that lands while the
        // session is mid-turn with no wait open is not dispatched by this
        // worker (delivery_ready() is false) -- the session's NEXT wait can
        // reserve it instead (ToolResultHandoffs::reserve takes any ready
        // text row of this queue), and the receipt accepted above settles
        // it. That receipt is the row's delivery, so its sender is settled
        // here, AFTER the commit, exactly like persist_delivery_replies()
        // settles an accepted turn. Without this, nothing would fulfil the
        // slot: deliver_ordinary's caller (POST /internal/agent-processes/
        // :id/messages) would wait until stop().
        // A slotless row (hand_off, a tool-wait-routed send) has no entry:
        // the lookup is a no-op; a slot is erased once, so a later receipt
        // replay (the store refuses it anyway) cannot fulfil it twice.
        //
        // Lock order: this worker holds protocol_dispatch_mutex_ (run_protocol)
        // and takes `m_` only here, for the lookup -- the same
        // protocol_dispatch_mutex_ -> `m_` order tool_wait_context() and
        // close_tool_wait() use. No WriteQueue call and no registry mutex_
        // under `m_`; set_value only wakes the waiting sender.
        if (!persisted->accepted_ids.empty())
        {
            std::lock_guard<std::mutex> lock(m_);
            for (const auto& id : persisted->accepted_ids)
            {
                const auto slot = std::find_if(
                    pending_completions_.begin(), pending_completions_.end(), [&](const auto& entry) { return entry.first == id; });
                if (slot != pending_completions_.end())
                {
                    slot->second.set_value(std::expected<void, Error>{});
                    pending_completions_.erase(slot);
                }
            }
        }
        return {};
    }

    void AgentSessionRegistry::SessionDelivery::mark_delivery_uncertain()
    {
        // Worker
        // thread, no lock held. A failed persistence still leaves the
        // attempt dispatch_begun OUTSIDE the mailbox: recovery must
        // reconcile it, it can never become a blind retry.
        if (tool_handoffs_)
        {
            // protocol_dispatch_mutex_ is held (every caller is the worker's
            // run_protocol). Unpublished reservations go back to the
            // mailbox; then this worker ends its OWN exact generation: every
            // dispatch_begun row of it -- the active turn/start AND each
            // handed-out tool result still waiting for its receipt -- turns
            // uncertain, thread/turn binding kept. Never another
            // generation's rows, never a blind retry.
            //
            // Both store steps are BOUNDED (kToolWaitExitStoreBound each):
            // this runs on the worker's exit path, which Mcp::Server's
            // destructor can reach only after it has already stopped the
            // WriteQueue (a submitted job is then never serviced -- an
            // unbounded .get() would hang shutdown). Abandoning the wait is
            // safe: the recovery job is generation-scoped and idempotent if
            // it still runs later, and until it does the rows stay
            // dispatch_begun, which a fresh worker refuses to dispatch past
            // (never a blind replay).
            if (auto stopped = tool_handoffs_->stop(kToolWaitExitStoreBound); !stopped)
            {
                write_registry_log("tool-wait-release-failed queue=" + queue_name_ + " message=" + stopped.error().message);
            }
            auto recovery = write_queue_->submit([queue = queue_name_, generation = delivery_generation_](Storage::Database& db) {
                return Storage::recover_delivery_attempts(db, queue, generation);
            });
            if (recovery.wait_for(kToolWaitExitStoreBound) != std::future_status::ready)
            {
                write_registry_log("session-delivery-outcome-persist-pending queue=" + queue_name_ + " outcome=uncertain (write queue not servicing)");
            }
            else if (auto recovered = recovery.get(); !recovered)
            {
                write_registry_log("session-delivery-outcome-persist-failed queue=" + queue_name_ + " outcome=uncertain");
            }
            active_delivery_.reset();
            return;
        }
        if (!active_delivery_)
        {
            return;
        }
        auto persisted = write_queue_
                             ->submit([queue = queue_name_, id = active_delivery_->message_id, generation = delivery_generation_](
                                          Storage::Database& db) {
                                 return Storage::finish_delivery_attempt(db, queue, id, generation, Storage::DeliveryOutcome::Uncertain);
                             })
                             .get();
        if (!persisted || !*persisted)
        {
            write_registry_log("session-delivery-outcome-persist-failed queue=" + queue_name_ + " outcome=uncertain");
        }
        active_delivery_.reset();
    }

    std::expected<void, Error> AgentSessionRegistry::SessionDelivery::persist_delivery_replies()
    {
        // Worker
        // thread; the adapter call and every store call run with no lock
        // held, `m_` only around the slot. The sender is settled ONLY after
        // its outcome is durable: an accepted reply that cannot be
        // persisted fails the worker (the attempt then turns uncertain).
        for (const auto& reply : harness_->take_delivery_replies())
        {
            if (!active_delivery_ || reply.request_id != active_delivery_->request_id)
            {
                return std::unexpected(Error{.code = 0, .message = "Unmatched delivery acknowledgement"});
            }
            const auto id = active_delivery_->message_id;
            auto persisted = write_queue_
                                 ->submit([queue = queue_name_, id, generation = delivery_generation_, reply](Storage::Database& db) {
                                     return Storage::finish_delivery_attempt(db, queue, id, generation,
                                         reply.accepted ? Storage::DeliveryOutcome::Accepted : Storage::DeliveryOutcome::Rejected,
                                         reply.turn_id);
                                 })
                                 .get();
            if (!persisted)
            {
                return std::unexpected(persisted.error());
            }
            if (!*persisted)
            {
                return std::unexpected(Error{.code = 0, .message = "Delivery attempt no longer owns the acknowledgement"});
            }
            // The turn is delivered, so what
            // its context showed is served from here on, and not before: a turn
            // lost earlier asks again and gets all of it. Before the sender is
            // settled and before the next claim, whose context must see this.
            // Its own job: WriteQueue re-runs a job on BUSY, and a re-run of the
            // finish above would read as lost ownership. A failed mark costs a
            // repeat on the next turn, so it never ends a working session.
            if (reply.accepted && active_delivery_->memory && !active_delivery_->memory->served.empty())
            {
                auto marked = write_queue_
                                  ->submit([memory = *active_delivery_->memory](Storage::Database& db) {
                                      return Storage::apply_deferred_served_marks(db, memory.thread_id, memory.served);
                                  })
                                  .get();
                if (!marked)
                {
                    write_registry_log("codex-memory-served-mark-failed session=" + persist_session_id_ + " queue=" + queue_name_ +
                                       " message=" + marked.error().message);
                }
            }
            active_delivery_.reset();
            const Error rejected{.code = 0, .message = "Harness rejected input; delivery attempt retained for resolution"};
            {
                std::lock_guard<std::mutex> lock(m_);
                const auto slot = std::find_if(pending_completions_.begin(), pending_completions_.end(),
                    [&](const auto& entry) { return entry.first == id; });
                if (slot != pending_completions_.end())
                {
                    if (reply.accepted)
                    {
                        slot->second.set_value(std::expected<void, Error>{});
                    }
                    else
                    {
                        slot->second.set_value(std::unexpected(rejected));
                    }
                    pending_completions_.erase(slot);
                }
            }
            if (!reply.accepted)
            {
                return std::unexpected(rejected); // a rejection halts dispatch: the attempt waits for an explicit resolution
            }
        }
        // Observed tool-result receipts, same worker tick.
        if (tool_handoffs_)
        {
            return persist_tool_result_receipts();
        }
        return {};
    }

    void AgentSessionRegistry::SessionDelivery::persist_launch_facts()
    {
        // See the header comment.
        // Worker thread only, called with NO lock held: launch_facts() is the
        // adapter's leaf call (its own mutex_, taken and released inside);
        // post() only enqueues (WriteQueue's own leaf mutex). Never a
        // .get(), never the registry, never m_ / protocol_dispatch_mutex_.
        constexpr auto kLaunchFactsRetry = std::chrono::milliseconds(500);
        const auto kLaunchFactsWindow = launch_facts_window_;
        auto& state = launch_facts_persist_;
        if (state.done || persist_session_id_.empty() || write_queue_ == nullptr)
        {
            return;
        }
        const auto now = std::chrono::steady_clock::now();
        if (state.outcome)
        {
            const int outcome = state.outcome->load(std::memory_order_acquire);
            if (outcome == 0)
            {
                return; // the posted job has not run yet: one in flight at a time
            }
            state.outcome.reset();
            if (outcome == 1)
            {
                state.done = true; // a row matched: recorded
                return;
            }
            // 2 (no row yet) or 3 (write error): retry later, inside the window.
            if (state.first_attempt && now - *state.first_attempt >= kLaunchFactsWindow)
            {
                // The window closed with no row to write to (or the
                // write kept failing) -- the version is lost; say so once.
                const auto lost = harness_->launch_facts();
                log_launch_version_lost(outcome == 2 ? "no-session-row-within-window" : "write-failed-within-window",
                    lost ? std::string_view(lost->cli_version) : std::string_view{}, "retries-exhausted");
                return;
            }
            state.next_attempt = now + kLaunchFactsRetry;
            return;
        }
        if (now < state.next_attempt)
        {
            return;
        }
        const auto facts = harness_->launch_facts();
        if (!facts)
        {
            state.done = true; // this harness reports no launch facts (Claude)
            return;
        }
        if (!state.stale_cleared)
        {
            // A Codex worker that starts on an existing row (resume /
            // respawn) must not leave the PREVIOUS process's cli version on it as if
            // it were current -- clear it before anything else is posted from here
            // (the queue is FIFO and this worker posts one job at a time, so the
            // new process's own version write always lands after this). A first
            // launch has no row yet (or a NULL one): a harmless no-op.
            state.stale_cleared = true;
            write_queue_->post(
                [session_id = persist_session_id_](Storage::Database& db) -> std::expected<void, Error> {
                    auto cleared = Storage::set_agent_session_codex_cli_version(db, session_id, std::string_view{});
                    if (!cleared)
                    {
                        return std::unexpected(cleared.error());
                    }
                    return {};
                },
                [session_id = persist_session_id_](const Error& error) {
                    write_registry_log("codex-cli-version-clear-failed session=" + session_id + " message=" + error.message);
                });
        }
        if (facts->cli_version.empty())
        {
            // initialize answers before the thread opens, so a session that is
            // ready with no version has a userAgent without one: nothing to record.
            if (harness_->delivery_ready())
            {
                state.done = true;
            }
            return;
        }
        if (!state.first_attempt)
        {
            state.first_attempt = now;
        }
        auto outcome = std::make_shared<std::atomic<int>>(0);
        state.outcome = outcome;
        write_queue_->post(
            [session_id = persist_session_id_, version = facts->cli_version, outcome](Storage::Database& db) -> std::expected<void, Error> {
                auto matched = Storage::set_agent_session_codex_cli_version(db, session_id, version);
                if (!matched)
                {
                    return std::unexpected(matched.error());
                }
                outcome->store(*matched ? 1 : 2, std::memory_order_release);
                return {};
            },
            [outcome](const Error&) { outcome->store(3, std::memory_order_release); });
    }

    void AgentSessionRegistry::SessionDelivery::log_launch_version_lost(
        std::string_view reason, std::string_view version, std::string_view write_state)
    {
        launch_facts_persist_.done = true; // one line per session: the exit guard sees done and stays quiet
        write_registry_log("codex-cli-version-not-recorded session=" + persist_session_id_ + " version=" + std::string(version)
                           + " reason=" + std::string(reason) + " write=" + std::string(write_state));
    }

    void AgentSessionRegistry::SessionDelivery::log_launch_version_lost_on_exit(bool stop_requested)
    {
        auto& state = launch_facts_persist_;
        if (state.done || persist_session_id_.empty() || write_queue_ == nullptr)
        {
            return;
        }
        // A posted job that already reported a row matched: recorded.
        if (state.outcome && state.outcome->load(std::memory_order_acquire) == 1)
        {
            state.done = true;
            return;
        }
        // The version is read here, not from state: the worker can leave before its
        // first persist_launch_facts() pass ever ran.
        const auto facts = harness_->launch_facts();
        if (!facts || facts->cli_version.empty())
        {
            return; // nothing was ever known, so nothing was lost
        }
        std::string_view write_state = "not-posted";
        if (state.outcome)
        {
            write_state = state.outcome->load(std::memory_order_acquire) == 0 ? "in-flight" : "retrying";
        }
        else if (state.first_attempt)
        {
            write_state = "retrying";
        }
        log_launch_version_lost(stop_requested ? "session-stopped-first" : "process-exited-first", facts->cli_version, write_state);
    }

    void AgentSessionRegistry::SessionDelivery::run(std::stop_token stop_token)
    {
        // A protocol-pumping adapter (never Claude) gets its
        // own loop; the Claude path below is unchanged and event-driven.
        // So does a delivery-tracking one (its acceptance is
        // persisted only by that loop).
        if (harness_->pumps_protocol() || harness_->tracks_delivery_outcomes())
        {
            run_protocol(stop_token);
            // Every lock run_protocol() took is
            // released by now (its locals are gone).
            end_session_after_protocol_failure(stop_token);
            return;
        }
        // Crash recovery: a prior instance of this SAME
        // queue name (this exact process before a crash, or a genuinely
        // different process, resumed via restart() with the same
        // session_id — see FollowUpQueue's own comment on why the mailbox
        // queue name is unchanged across a resume) may have left an
        // already-`mailbox_send()`d row behind whose write_input() half
        // never ran. Drained unconditionally, once, before ever waiting on
        // the CV, so this is discovered and delivered without needing a
        // fresh send_and_wake() call to kick it off first.
        drain_once(stop_token);
        while (!stop_token.stop_requested())
        {
            std::unique_lock<std::mutex> lock(m_);
            cv_.wait(lock, stop_token, [this] { return pending_; });
            if (stop_token.stop_requested())
            {
                // belt-and-suspenders
                // alongside stop()'s own m_-guarded drain (this thread's
                // caller, request_stop()'d from another thread): fulfil
                // anything still pending rather than returning and letting
                // it be silently abandoned. Ordinarily a no-op here (stop()
                // already drained everything before this wait even woke),
                // but costs nothing to double-check under the same lock
                // this branch already holds.
                fail_pending_locked();
                return;
            }
            pending_ = false;
            lock.unlock();
            drain_once(stop_token);
        }
        // The loop condition itself (not the cv_.wait
        // early-return above) can also be the one to notice stop_requested,
        // right after a drain_once() call returns -- same defensive sweep,
        // same reasoning.
        std::lock_guard<std::mutex> lock(m_);
        fail_pending_locked();
    }

    void AgentSessionRegistry::SessionDelivery::run_protocol(std::stop_token stop_token)
    {
        // Startup recovery scan even without a new sender, like run().
        bool scan_needed = true;
        // A receipt-publishing session serializes this loop with its owner
        // operations (open/reserve/prepare/close, route_message) on
        // protocol_dispatch_mutex_ -- held for each iteration, released for
        // the bounded cv wait below. Every `fail` and the exit path run with
        // it held (mark_delivery_uncertain stops the handoffs). Any other
        // adapter never takes it: the lock stays empty.
        std::unique_lock<std::mutex> dispatch_lock;
        if (tool_handoffs_)
        {
            dispatch_lock = lock_protocol_dispatch();
        }
        const auto fail = [this](const Error& error) {
            protocol_failed_ = true; // Read by end_session_after_protocol_failure() after this loop
            // transport_failed() is a leaf adapter call -- made BEFORE `m_`.
            harness_->transport_failed(error.message);
            // An in-flight tracked attempt becomes uncertain
            // (store call, no lock held) before any sender is settled.
            mark_delivery_uncertain();
            std::lock_guard<std::mutex> lock(m_);
            worker_failure_ = error;
            fail_pending_locked(error);
        };
        // However this worker leaves (child gone, transport
        // failure, stop), a CLI version the adapter reported but the row never
        // got is logged once -- a local type, so it reaches the private members.
        struct LostVersionGuard
        {
            SessionDelivery* self;
            std::stop_token token;
            ~LostVersionGuard()
            {
                try
                {
                    self->log_launch_version_lost_on_exit(token.stop_requested());
                }
                catch (...)
                {
                }
            }
        } lost_version_guard{this, stop_token};
        const bool tracks = harness_->tracks_delivery_outcomes();
        if (tracks)
        {
            // A fresh
            // worker never dispatches past an earlier process's unresolved
            // (dispatch_begun / rejected / uncertain) attempt -- the queue
            // waits for an explicit resolution, never a blind replay.
            if (acknowledgement_timeout_ <= std::chrono::milliseconds::zero())
            {
                fail(Error{.code = 0, .message = "Delivery acknowledgement timeout must be positive"});
                return;
            }
            auto unresolved = write_queue_
                                  ->submit([queue = queue_name_](Storage::Database& db) {
                                      return Storage::has_unresolved_delivery_attempts(db, queue);
                                  })
                                  .get();
            if (!unresolved)
            {
                fail(unresolved.error());
                return;
            }
            if (*unresolved)
            {
                fail(Error{.code = 0, .message = std::string(kDeliveryReconciliationGateMessage)});
                return;
            }
        }
        while (!stop_token.stop_requested())
        {
            {
                std::lock_guard<std::mutex> lock(m_);
                scan_needed = pending_ || scan_needed;
                pending_ = false;
            }
            if (tracks)
            {
                // persist final acknowledgements BEFORE reacting
                // to EOF -- acceptance may arrive immediately before exit.
                if (auto replies = persist_delivery_replies(); !replies)
                {
                    fail(replies.error());
                    return;
                }
                if (active_delivery_ && std::chrono::steady_clock::now() >= active_delivery_->deadline)
                {
                    fail(Error{.code = 0, .message = "Delivery acknowledgement timed out; outcome is uncertain"});
                    return;
                }
            }
            // The reader observes every chunk before it publishes
            // output_closed(), so the adapter has seen the final frame.
            if (process_->output_closed())
            {
                if (tracks)
                {
                    // EOF can race the take above; its publication fences
                    // the reader's final observation, so drain once more.
                    if (auto replies = persist_delivery_replies(); !replies)
                    {
                        fail(replies.error());
                        return;
                    }
                }
                fail(Error{.code = 0, .message = "session protocol stdout closed"});
                return;
            }
            if (tool_handoffs_)
            {
                // An unsettled receipt past its deadline fails
                // the generation (uncertain) even while the child lives;
                // registrations whose turn ended or grace expired release
                // their claims. A tick that unblocked dispatch rescans.
                const bool was_blocked = tool_handoffs_->blocks_dispatch();
                if (auto ticked = tool_handoffs_->tick(harness_->tool_result_context(), std::chrono::steady_clock::now()); !ticked)
                {
                    // Observation only, before the unchanged
                    // fail-closed path. A leaf adapter call, then one log line.
                    if (const auto timeout = tool_handoffs_->receipt_timeout())
                    {
                        const auto codex = std::dynamic_pointer_cast<CodexSessionHarness>(harness_);
                        write_registry_log(receipt_timeout_log_line(persist_session_id_.empty() ? queue_name_ : persist_session_id_, *timeout,
                            codex ? std::optional(codex->tool_result_receipt_diagnostics()) : std::nullopt, std::chrono::steady_clock::now()));
                    }
                    fail(ticked.error());
                    return;
                }
                if (was_blocked && !tool_handoffs_->blocks_dispatch())
                {
                    scan_needed = true;
                }
            }
            auto frames = harness_->pump_protocol(std::chrono::steady_clock::now());
            if (!frames)
            {
                fail(frames.error());
                return;
            }
            for (const auto& frame : *frames)
            {
                if (stop_token.stop_requested())
                {
                    break;
                }
                // A tracking adapter's
                // control frame is bounded like a turn -- a child that stops
                // reading cannot hold this worker forever.
                const auto written = tracks ? process_->write_input(frame, std::chrono::steady_clock::now() + acknowledgement_timeout_)
                                            : process_->write_input(frame);
                if (!written)
                {
                    fail(written.error());
                    return;
                }
            }
            // open wait registrations, unsettled receipts or a
            // failed handoff hold back the next turn/start (its input would
            // otherwise overtake them); scan_needed stays set meanwhile.
            if (!stop_token.stop_requested() && scan_needed && harness_->delivery_ready()
                && (!tool_handoffs_ || !tool_handoffs_->blocks_dispatch()))
            {
                scan_needed = drain_once(stop_token);
            }
            if (dispatch_lock.owns_lock())
            {
                dispatch_lock.unlock();
            }
            // No lock is held here (see the header).
            persist_launch_facts();
            {
                std::unique_lock<std::mutex> lock(m_);
                // Bounded: keeps every write off the reader thread and still
                // advances handshake deadlines when the child is silent.
                cv_.wait_for(lock, stop_token, kProtocolPumpInterval, [this] { return pending_; });
            }
            if (tool_handoffs_)
            {
                dispatch_lock = lock_protocol_dispatch();
            }
        }
        // A stop that lands after the child already
        // died (the reap pass erases within one pass of the exit, possibly
        // before this loop's next 10 ms poll saw EOF) reports the death, not
        // "delivery stopped" -- the reason the row keeps is the real one.
        harness_->transport_failed(process_->output_closed() ? "session protocol stdout closed" : "session delivery stopped");
        mark_delivery_uncertain(); // stopped before acceptance = uncertain
        std::lock_guard<std::mutex> lock(m_);
        fail_pending_locked();
    }

    void AgentSessionRegistry::SessionDelivery::end_session_after_protocol_failure(std::stop_token stop_token)
    {
        // See the header. Before this, a Codex
        // session whose adapter failed while its app-server lived on kept a
        // dead worker (every send refused), a live child nobody observed (a
        // 37-minute goal turn ran unseen) and a "running" row.
        if (!protocol_failed_ || stop_token.stop_requested() || !process_ || !harness_ || !harness_->pumps_protocol())
        {
            return;
        }
        if (process_->output_closed() || process_->status() != ProcessStatus::Running)
        {
            return; // the child is already gone: the process-death path (EOF) owns this
        }
        const auto pid = process_->pid();
        // The session's own AgentProcess: its tracked handle, plus its
        // exact-pid descendant walk and Job members -- never by image name.
        process_->kill();
        write_registry_log("codex-session-ended-after-protocol-failure session=" + persist_session_id_ + " queue=" + queue_name_ +
                           " pid=" + (pid ? std::to_string(*pid) : std::string("unknown")) +
                           " action=killed status=" + (persist_session_id_.empty() || write_queue_ == nullptr ? "not-recorded" : "exited"));
        if (persist_session_id_.empty() || write_queue_ == nullptr)
        {
            return;
        }
        // post(), not submit().get(): no wait on the writer from this thread
        // (erase() joins it under AgentSessionRegistry::mutex_). FIFO with the
        // queue: a resume's own row write is submitted only after erase()
        // joined this worker, so it lands after this one.
        write_queue_->post(
            [session_id = persist_session_id_](Storage::Database& db) -> std::expected<void, Error> {
                return Storage::update_agent_session(db, session_id, Storage::AgentSessionUpdate{.status = std::string("exited")});
            },
            [session_id = persist_session_id_](const Error& error) {
                // Already closed (a /kill or reconcile won the race) or a DB error: the
                // child is dead either way.
                write_registry_log("codex-session-exit-status-not-written session=" + session_id + " message=" + error.message);
            });
    }

    std::optional<MemoryContext> AgentSessionRegistry::SessionDelivery::memory_context_for(
        const std::string& message_id, std::string_view stored, std::stop_token stop_token)
    {
        // See the header. Claude's
        // adapter reports no thread (its hooks carry the memory layer), so
        // this is a no-op there; so is a standalone shim without a row id.
        if (!memory_context_ || persist_session_id_.empty())
        {
            return std::nullopt;
        }
        const auto thread = harness_->memory_context_thread();
        if (thread.empty())
        {
            return std::nullopt;
        }
        auto message = read_user_message(stored);
        if (!message || message->text.empty())
        {
            return std::nullopt; // prepare_delivery reports the unreadable body itself
        }
        const auto cached = std::find_if(
            memory_context_cache_.begin(), memory_context_cache_.end(), [&](const auto& entry) { return entry.first == message_id; });
        MemoryContext context;
        if (cached != memory_context_cache_.end())
        {
            context = cached->second;
        }
        else
        {
            auto provided = memory_context_(
                MemoryContextRequest{.session_id = persist_session_id_, .thread_id = thread, .agent_id = {}, .prompt = message->text},
                stop_token);
            if (!provided)
            {
                // Never cached: a later re-claim may still get its context.
                write_registry_log("codex-memory-context-skipped session=" + persist_session_id_ + " queue=" + queue_name_ +
                                   " message=" + provided.error().message);
                return std::nullopt;
            }
            context = std::move(*provided);
            context.text = bound_memory_context(context.text);
            context.thread_id = thread;
            memory_context_cache_.emplace_back(message_id, context);
            while (memory_context_cache_.size() > kMemoryContextCacheCap)
            {
                memory_context_cache_.pop_front();
            }
        }
        if (context.text.empty() && context.served.empty())
        {
            return std::nullopt;
        }
        return context;
    }

    void AgentSessionRegistry::SessionDelivery::append_refusal_note(const std::string& id, const std::string& body, const Error& error)
    {
        // moved verbatim out of refuse_claimed_message(); a
        // message refused before it was queued has no row id (no messageId).
        if (write_queue_ == nullptr || persist_session_id_.empty())
        {
            return;
        }
        std::string text = "A message was not delivered: " + error.message + ". Send it again without the attachment.";
        if (auto stored = read_user_message(body); stored && !stored->text.empty())
        {
            text += " Its text: " + kaarne::truncate_utf8_safe(redact_secrets(stored->text).text, kDiscardedMessagePreviewBytes);
        }
        auto json = nlohmann::json{{"type", "kaarne_context_note"}, {"phase", "delivery_refused"}};
        if (!id.empty())
        {
            json["messageId"] = id;
        }
        json["reason"] = error.message;
        json["text"] = std::move(text);
        const auto note = json.dump();
        auto appended = write_queue_
                            ->submit([session_id = persist_session_id_, note](Storage::Database& db) {
                                return Storage::append_transcript_event(db, session_id, note + "\n");
                            })
                            .get();
        if (!appended)
        {
            write_registry_log("session-delivery-refused-marker-failed queue=" + queue_name_ + " message=" + appended.error().message);
        }
    }

    void AgentSessionRegistry::SessionDelivery::note_unqueued_refusal(const std::string& stored, const Error& error)
    {
        // See the header. No row, no slot: nothing to delete
        // or settle; the caller returns `error` to the sender itself.
        append_refusal_note({}, stored, error);
        // Ids and the reason only, never the body.
        write_registry_log("session-delivery-refused queue=" + queue_name_ + " id=- dropped=not-queued reason=" + error.message);
    }

    void AgentSessionRegistry::SessionDelivery::refuse_claimed_message(
        const std::string& id, std::int64_t received, const std::string& body, const Error& error)
    {
        // See the header. Delivery worker thread; only
        // write-queue jobs (never the registry) and m_ for the slot pop.
        auto deleted = write_queue_
                           ->submit([queue = queue_name_, id, received](Storage::Database& db) {
                               return Storage::mailbox_delete(db, queue, id, received);
                           })
                           .get();
        append_refusal_note(id, body, error);
        {
            std::lock_guard<std::mutex> lock(m_);
            const auto slot = std::find_if(
                pending_completions_.begin(), pending_completions_.end(), [&](const auto& entry) { return entry.first == id; });
            if (slot != pending_completions_.end())
            {
                slot->second.set_value(std::unexpected(error));
                pending_completions_.erase(slot);
            }
        }
        // Ids and the reason only, never the body.
        write_registry_log("session-delivery-refused queue=" + queue_name_ + " id=" + id + " dropped=" + (deleted ? "yes" : "no") +
                           " reason=" + error.message);
    }

    bool AgentSessionRegistry::SessionDelivery::drain_once(std::stop_token stop_token)
    {
        // delivery_ready() is always true for Claude, so this
        // loop is unchanged there; a gated adapter stops claiming the
        // moment it is not ready (rows stay queued, in order).
        while (!stop_token.stop_requested() && harness_->delivery_ready())
        {
            // One unsettled turn -- nothing new is claimed while
            // a tracked attempt still waits for its acceptance.
            if (active_delivery_)
            {
                return true;
            }
            auto claimed = write_queue_
                               ->submit([queue = queue_name_](Storage::Database& db) {
                                   return Storage::mailbox_receive(
                                       db, queue, kSessionDeliveryVisibilityTimeout, kSessionDeliveryMaxReceive);
                               })
                               .get();
            if (!claimed)
            {
                // A REAL
                // Storage::Error from the mailbox_receive() job itself
                // (e.g. a genuine DB I/O failure) is not the same thing as
                // "queue empty" (mailbox_receive's own std::nullopt, the
                // branch below) and must not be treated as a silent no-op
                // here -- FollowUpQueue.cpp's own equivalent drain loop
                // (mailbox_drain_all) already gets this right by
                // propagating a real error via `return
                // std::unexpected(claimed.error())` rather than folding it
                // into "nothing to do". Left uncaught here, a send_and_wake()
                // caller blocked on this exact row's future would hang
                // indefinitely (no log line, nothing to ever fulfill its
                // promise) instead of seeing the real error the
                // synchronous contract is supposed
                // to guarantee it gets. Fulfilled with the SAME error (not
                // dropped), logged (same write_registry_log pattern the
                // write-input-failure branch below already uses), and
                // popped -- a no-op fulfillment when nothing is waiting
                // (a crash-recovery startup scan hitting a real DB error,
                // for instance).
                //
                // The failing row is unknown here (nothing was
                // claimed), so -- as before -- the OLDEST waiting caller is
                // failed (pending_completions_ keeps registration order).
                if (harness_->pumps_protocol())
                {
                    harness_->transport_failed(claimed.error().message);
                }
                {
                    std::lock_guard<std::mutex> lock(m_);
                    if (!pending_completions_.empty())
                    {
                        pending_completions_.front().second.set_value(std::unexpected(claimed.error()));
                        pending_completions_.pop_front();
                    }
                }
                write_registry_log("session-delivery-claim-failed queue=" + queue_name_ + " message=" + claimed.error().message);
                return false;
            }
            if (!claimed->has_value())
            {
                return false; // genuine empty queue (mailbox_receive's own std::nullopt) -- nothing to deliver right now, nothing waiting to fulfill.
            }
            const auto& message = **claimed;
            if (harness_->tracks_delivery_outcomes())
            {
                // Under the write deadline:
                // prepare (no I/O), commit the fenced
                // mailbox claim into a dispatch_begun attempt, THEN write.
                // The sender's slot is settled later, by
                // persist_delivery_replies(), only on a persisted outcome.
                // The turn carries the
                // session's digest/recall as its own input item after the
                // ORIGINAL text; the claimed row, the stored text and the
                // attempt's body below stay the original.
                auto memory = memory_context_for(message.id, message.body, stop_token);
                if (memory_context_ && stop_token.stop_requested())
                {
                    // Stopped while asking (the provider returns early on a
                    // stop): nothing was written -- hand the claim straight
                    // back. Without a provider this path is unchanged.
                    (void)write_queue_
                        ->submit([queue = queue_name_, id = message.id, received = message.received](Storage::Database& db) {
                            return Storage::mailbox_extend(db, queue, id, received, std::chrono::milliseconds(0));
                        })
                        .get();
                    return false;
                }
                const bool has_memory_text = memory && !memory->text.empty();
                auto prepared = has_memory_text ? harness_->prepare_delivery_with_memory(message.body, format_memory_context_item(memory->text))
                                                : harness_->prepare_delivery(message.body);
                if (!prepared && prepared.error().code == kDeliveryRefusedErrorCode)
                {
                    // The adapter can
                    // never take THIS message (a Codex message with images).
                    // Returning it to the mailbox made it a poison row: the
                    // `:delivery` queue survives erase(), so every Resume's
                    // first drain claimed it again and the transport failure
                    // below killed the new child too. Dropped instead, with a
                    // visible transcript line; its own sender hears the
                    // refusal; the session lives and the loop goes on to the
                    // next row. Nothing was written and no attempt was begun.
                    refuse_claimed_message(message.id, message.received, message.body, prepared.error());
                    continue;
                }
                if (!prepared)
                {
                    // Nothing was written: the row goes straight back to the
                    // mailbox (immediately reclaimable), and the adapter's
                    // failure ends this worker on its next tick.
                    (void)write_queue_
                        ->submit([queue = queue_name_, id = message.id, received = message.received](Storage::Database& db) {
                            return Storage::mailbox_extend(db, queue, id, received, std::chrono::milliseconds(0));
                        })
                        .get();
                    harness_->transport_failed(prepared.error().message);
                    write_registry_log("session-delivery-prepare-failed queue=" + queue_name_ + " message=" + prepared.error().message);
                    return false;
                }
                auto recorded = write_queue_
                                    ->submit([queue = queue_name_, id = message.id, received = message.received,
                                                 generation = delivery_generation_, request = prepared->request_id,
                                                 thread = prepared->external_session_id](Storage::Database& db) {
                                        return Storage::begin_delivery_attempt(db, queue, id, received, generation, request, thread);
                                    })
                                    .get();
                if (!recorded || !*recorded)
                {
                    // Not committed -> never written. The claim stays in the
                    // mailbox (its visibility timeout returns it).
                    harness_->transport_failed("Could not commit delivery attempt before dispatch");
                    return false;
                }
                active_delivery_ = PendingDelivery{
                    .message_id = message.id,
                    .request_id = prepared->request_id,
                    .deadline = std::chrono::steady_clock::now() + acknowledgement_timeout_,
                    .memory = memory};
                if (stop_token.stop_requested())
                {
                    return false; // run_protocol's exit marks it uncertain
                }
                if (has_memory_text)
                {
                    harness_->note_memory_context(memory->text);
                }
                if (auto written = process_->write_input(prepared->wire, active_delivery_->deadline); !written)
                {
                    harness_->transport_failed(written.error().message);
                    return false; // the next tick fails the worker -> uncertain
                }
                return true; // acceptance is persisted on a later worker tick
            }
            // encoded by the session's adapter only now (an
            // encode failure takes the failed-write path below: the row is
            // retained, never written raw).
            auto written = write_queued_message(*process_, *harness_, message.body);

            // Fulfill the send_and_wake() call waiting for THIS row, if any
            // -- matched by row id (see send_and_wake()'s own
            // header comment), a no-op for a crash-recovery leftover row
            // nobody is waiting for, which can therefore never resolve a
            // newer caller's promise. Done BEFORE the delete/extend
            // housekeeping below so a blocked caller isn't made to wait for
            // that too -- it only cares whether write_input itself
            // resolved, not this class's own bookkeeping after the fact.
            {
                std::lock_guard<std::mutex> lock(m_);
                const auto slot = std::find_if(pending_completions_.begin(), pending_completions_.end(),
                    [&](const auto& entry) { return entry.first == message.id; });
                if (slot != pending_completions_.end())
                {
                    slot->second.set_value(written);
                    pending_completions_.erase(slot);
                }
            }

            if (!written)
            {
                if (harness_->pumps_protocol())
                {
                    harness_->transport_failed(written.error().message);
                }
                // A write_input failure after
                // a successful mailbox_receive() claim must not silently
                // lose the message. Extending the claim's visibility to
                // "now" (delay=0) makes it IMMEDIATELY reclaimable — by the
                // next send_and_wake() on this same queue, by a fresh
                // SessionDelivery's own startup drain_once() after a
                // restart, or by FollowUpQueue::discard_queue()'s own sweep
                // if this session is being torn down — rather than staying
                // invisible for the full visibility timeout, or (worse)
                // simply deleted and gone. Deliberately does NOT retry
                // synchronously in a loop here — same "there's nothing to
                // usefully retry immediately" restraint AgentSessionRegistry::
                // drain_follow_ups' own write-input-failed comment already
                // documents for the mid-turn flush path.
                (void)write_queue_
                    ->submit([queue = queue_name_, id = message.id, received = message.received](Storage::Database& db) {
                        return Storage::mailbox_extend(db, queue, id, received, std::chrono::milliseconds(0));
                    })
                    .get();
                write_registry_log(
                    "session-delivery-write-failed queue=" + queue_name_ + " message=" + written.error().message);
                return false;
            }
            (void)write_queue_
                ->submit([queue = queue_name_, id = message.id, received = message.received](Storage::Database& db) {
                    return Storage::mailbox_delete(db, queue, id, received);
                })
                .get();
        }
        // Reached only when stopping or when delivery_ready() turned false
        // (a gated adapter mid-turn) -- the latter means "rows may remain".
        return !stop_token.stop_requested();
    }

    namespace
    {
        // The row
        // writer start()/restart() hand their AgentHostLaunchScope: the five
        // agent_session host columns through this registry's own write queue
        // (a DB-only job: never the registry, never an AgentProcess). Called
        // from the spawning thread (unlocked: spawn() runs outside mutex_) or
        // from the host client's own persist thread. Empty without a queue
        // (the in-memory mode): the host still runs, nothing is recorded.
        [[nodiscard]] AgentHostRowWriter host_row_writer(Storage::WriteQueue* write_queue)
        {
            if (write_queue == nullptr)
            {
                return {};
            }
            return [write_queue](const std::string& session_id, const std::optional<AgentHostRow>& row) -> std::expected<bool, Error> {
                return write_queue
                    ->submit([session_id, row](Storage::Database& db) -> std::expected<bool, Error> {
                        if (!row)
                        {
                            return Storage::clear_agent_session_host(db, session_id);
                        }
                        Storage::AgentSessionHost host;
                        host.host_pid = row->host_pid ? std::optional<std::int64_t>(*row->host_pid) : std::nullopt;
                        host.host_start_time = row->host_start_time
                            ? std::optional<std::int64_t>(static_cast<std::int64_t>(*row->host_start_time))
                            : std::nullopt;
                        host.host_pipe = row->host_pipe;
                        host.host_token = row->host_token;
                        host.host_acked_offset = static_cast<std::int64_t>(row->host_acked_offset);
                        return Storage::set_agent_session_host(db, session_id, host);
                    })
                    .get();
            };
        }

        // The token-only writer a host
        // client's in-process re-attach persists its rotated token with
        // (never the acked offset, which only the persist
        // sites move). Same queue, same "DB-only job" rule as above; called
        // from the client's reader thread, never under a registry lock.
        [[nodiscard]] AgentHostTokenWriter host_token_writer(Storage::WriteQueue* write_queue)
        {
            if (write_queue == nullptr)
            {
                return {};
            }
            return [write_queue](const std::string& session_id, const std::string& pipe, const std::string& token) -> std::expected<bool, Error> {
                return write_queue
                    ->submit([session_id, pipe, token](Storage::Database& db) -> std::expected<bool, Error> {
                        return Storage::set_agent_session_host_token(db, session_id, pipe, token);
                    })
                    .get();
            };
        }
    } // namespace

    std::expected<std::string, Error> AgentSessionRegistry::start(
        const std::string& command_line, const std::filesystem::path& working_dir,
        const std::vector<std::pair<std::string, std::string>>& env_overrides, bool supports_control_request_interrupt,
        std::shared_ptr<SessionHarness> session_harness)
    {
        if (auto refused = refused_checkout(working_dir))
        {
            return std::unexpected(std::move(*refused));
        }
        return start_spawned(
            [&](const std::string& id, std::shared_ptr<SessionHarness> control, bool pumps) {
                auto full_env_overrides = env_overrides;
                full_env_overrides.emplace_back("KAARNE_AGENT_SESSION_ID", id);
                for (auto& extra : spawn_env_for(id, working_dir))
                {
                    full_env_overrides.push_back(std::move(extra));
                }
                return AgentProcess::spawn(command_line, working_dir, full_env_overrides, id, supports_control_request_interrupt,
                    /*env_removals*/ {}, /*separate_stderr*/ pumps, std::move(control));
            },
            supports_control_request_interrupt, std::move(session_harness));
    }

    // The argv entry (header).
    std::expected<std::string, Error> AgentSessionRegistry::start(
        const Platform::CommandSpec& command, bool supports_control_request_interrupt, std::shared_ptr<SessionHarness> session_harness)
    {
        if (auto refused = refused_checkout(command.cwd))
        {
            return std::unexpected(std::move(*refused));
        }
        return start_spawned(
            [&](const std::string& id, std::shared_ptr<SessionHarness> control, bool pumps) {
                Platform::CommandSpec spec = command;
                spec.env_overrides.emplace_back("KAARNE_AGENT_SESSION_ID", id);
                for (auto& extra : spawn_env_for(id, spec.cwd))
                {
                    spec.env_overrides.push_back(std::move(extra));
                }
                spec.separate_stderr = spec.separate_stderr || pumps;
                return AgentProcess::spawn(spec, id, supports_control_request_interrupt, std::move(control));
            },
            supports_control_request_interrupt, std::move(session_harness));
    }

    std::expected<std::string, Error> AgentSessionRegistry::start_spawned(
        const StartSpawn& spawn, bool supports_control_request_interrupt, std::shared_ptr<SessionHarness> session_harness)
    {
        // Minted BEFORE spawn (not after, as this used to read) so it can
        // ride along in env_overrides as KAARNE_AGENT_SESSION_ID — the
        // nested per-session Kaarne MCP server this spawn loads (if any)
        // reads that env var at ITS OWN startup (Server::create) to learn
        // which orchestrator session it belongs to. A permission-prompt
        // tool call is the first real
        // consumer; nothing downstream breaks if nobody reads it.
        //
        // Refuse before spawning once teardown has
        // begun; re-checked at insertion below, since stop_deliveries() can
        // land while the spawn runs unlocked.
        {
            auto lock = lock_sessions_mutex();
            if (deliveries_stopped_)
            {
                return std::unexpected(deliveries_stopped_error("start"));
            }
        }
        std::string id = generate_agent_session_id();

        // One fresh adapter for this session (header comment).
        // An INJECTED adapter is handed to the process as its
        // control_harness when the interrupt flag is set or it pumps a
        // protocol, so interrupt correlation and readiness share its state.
        // The DEFAULT (Claude) path keeps the tip's exact spawn arguments
        // (empty control_harness + the flag), so AgentProcess still builds
        // its own Claude interrupt adapter and every ProcessBackend seam
        // (FakeProcess's legacy interrupt) sees what it saw before -- the
        // Claude adapter's interrupt state and its turn-end scanner are
        // disjoint, so a second Claude instance there is behaviour-identical.
        const auto control = control_harness_for_spawn(session_harness, supports_control_request_interrupt);
        auto harness = session_harness ? std::move(session_harness) : make_claude_session_harness();
        const bool pumps = harness->pumps_protocol();
        if (auto refused_in_memory = refuse_pumping_harness_without_queue(pumps, write_queue_, "start"); !refused_in_memory)
        {
            return std::unexpected(refused_in_memory.error());
        }
        // A fresh launch -- the host backend
        // when agent_host_backend is new|all (AgentHostClient.hpp).
        const AgentHostLaunchScope host_scope(AgentHostLaunchKind::Fresh, host_row_writer(write_queue_), host_token_writer(write_queue_));
        auto process = spawn(id, control, pumps);
        if (!process)
        {
            return std::unexpected(process.error());
        }
        log_protocol_session_spawn(*harness, id, "start");

        KillAfterUnlock refused; // must precede `lock` (see KillAfterUnlock)
        auto lock = lock_sessions_mutex();
        if (deliveries_stopped_)
        {
            refused.process = std::move(*process);
            return std::unexpected(deliveries_stopped_error("start"));
        }
        // try_emplace constructs Session directly in the map's own node
        // rather than building a temporary Session and moving it in —
        // Session contains a FollowUpQueue, which owns a std::mutex, so it
        // has no move constructor at all. Which Session
        // constructor overload gets selected (AgentSessionRegistry.hpp's
        // own comment on why there are two, not one aggregate-style
        // member list) decides durable vs. in-memory for this session's
        // FollowUpQueue, from the moment it's created.
        if (write_queue_ != nullptr)
        {
            sessions_.try_emplace(id, std::make_shared<Session>(std::move(*process), std::move(harness), *write_queue_, id, memory_context_provider_));
        }
        else
        {
            sessions_.try_emplace(id, std::make_shared<Session>(std::move(*process), std::move(harness)));
        }
        return id;
    }

    std::expected<std::string, Error> AgentSessionRegistry::restart(
        const std::string& session_id, const std::string& command_line, const std::filesystem::path& working_dir,
        const std::vector<std::pair<std::string, std::string>>& env_overrides, bool supports_control_request_interrupt,
        std::shared_ptr<SessionHarness> session_harness)
    {
        // Same KAARNE_AGENT_SESSION_ID injection as start() — here the id is
        // already known (the caller's own, being resumed under), not minted.
        // The same checkout refusal as start(), first and lock-free.
        if (auto refused = refused_checkout(working_dir))
        {
            return std::unexpected(std::move(*refused));
        }
        // Same two-point refusal as start().
        {
            auto lock = lock_sessions_mutex();
            if (deliveries_stopped_)
            {
                return std::unexpected(deliveries_stopped_error("restart"));
            }
        }
        auto full_env_overrides = env_overrides;
        full_env_overrides.emplace_back("KAARNE_AGENT_SESSION_ID", session_id);
        for (auto& extra : spawn_env_for(session_id, working_dir))
        {
            full_env_overrides.push_back(std::move(extra));
        }

        // A NEW adapter for the respawned process, never the
        // replaced Session's (start()'s comment covers the spawn mapping).
        const auto control = control_harness_for_spawn(session_harness, supports_control_request_interrupt);
        auto harness = session_harness ? std::move(session_harness) : make_claude_session_harness();
        const bool pumps = harness->pumps_protocol();
        if (auto refused_in_memory = refuse_pumping_harness_without_queue(pumps, write_queue_, "restart"); !refused_in_memory)
        {
            return std::unexpected(refused_in_memory.error());
        }
        // The new worker's gate (run_protocol) would refuse this
        // queue right after the child spawned, and the child would be killed
        // again in the same second. Same read, BEFORE the spawn. No registry
        // mutex_ here; both production callers hold UnlockForSlowIo. The bound
        // only avoids waiting on a writer that is not servicing: then the spawn
        // goes ahead and the gate, which stays the authority, still decides.
        // Here as well as at the route's own check, because stopping the
        // old process can turn its in-flight wait result uncertain after that
        // check. A job that outlives the bound still finishes its discard.
        if (harness->tracks_delivery_outcomes() && write_queue_ != nullptr)
        {
            auto counted = discard_tool_result_attempts_at_resume(*write_queue_, session_id);
            if (counted.wait_for(kRestartDeliveryReadBound) != std::future_status::ready)
            {
                write_registry_log("restart-delivery-precheck-skipped session=" + session_id + " reason=write-queue-not-servicing");
            }
            else if (auto unresolved = counted.get(); !unresolved)
            {
                write_registry_log("restart-delivery-precheck-skipped session=" + session_id + " reason=" + unresolved.error().message);
            }
            else if (*unresolved > 0)
            {
                write_registry_log("restart-refused-unresolved-delivery session=" + session_id + " unresolved=" + std::to_string(*unresolved));
                return std::unexpected(Error{.code = kUnresolvedDeliveryAttemptsErrorCode,
                    .message = unresolved_delivery_attempts_refusal(session_id, *unresolved)});
            }
        }
        // A resume/respawn under an existing
        // row -- the host backend only when agent_host_backend is all.
        const AgentHostLaunchScope host_scope(AgentHostLaunchKind::Restart, host_row_writer(write_queue_), host_token_writer(write_queue_));
        auto process = AgentProcess::spawn(command_line, working_dir, full_env_overrides, session_id,
            supports_control_request_interrupt, /*env_removals*/ {}, /*separate_stderr*/ pumps, control);
        if (!process)
        {
            return std::unexpected(process.error());
        }
        log_protocol_session_spawn(*harness, session_id, "restart");

        KillAfterUnlock refused; // must precede `lock` (see KillAfterUnlock)
        // The replaced Session -- declared before `lock`, so it
        // (and the AgentProcess ref it may be the last owner of: ~AgentHostClient's
        // up-to-2-s DETACH wait, a plain process's ~1 s reader teardown) dies only
        // after mutex_ is released. Its delivery worker is still stopped under
        // mutex_ below, before the new Session is visible (they share a queue name).
        std::shared_ptr<Session> replaced;
        auto lock = lock_sessions_mutex();
        if (deliveries_stopped_)
        {
            refused.process = std::move(*process); // any existing entry stays untouched
            return std::unexpected(deliveries_stopped_error("restart"));
        }
        // Drain whatever the OLD entry under this
        // id still had buffered before it's destroyed — see this method's
        // own header comment for why (every current caller already
        // erase()s, and per erase()'s own comment drains, the old entry
        // itself first, so `leftover` is normally empty here; this is
        // defense-in-depth so restart() itself can never be the place a
        // buffered chunk goes missing, regardless of caller discipline).
        std::string leftover;
        if (auto it = sessions_.find(session_id); it != sessions_.end())
        {
            leftover = it->second->process->read_output();
        }
        // erase() then try_emplace(), not insert_or_assign: Session holds
        // a unique_ptr and a FollowUpQueue (which owns a std::mutex), so
        // it has neither a copy nor a move assignment operator —
        // insert_or_assign needs one, try_emplace only needs
        // constructibility (same reasoning start()'s own comment gives
        // for why it uses try_emplace over operator[]). A leftover entry
        // under this id (the caller was supposed to erase() first, but
        // this doesn't trust that) is destroyed by the erase() below, not
        // silently kept.
        if (auto it = sessions_.find(session_id); it != sessions_.end())
        {
            replaced = std::move(it->second);
            sessions_.erase(it);
            replaced->delivery.stop(); // what ~Session did here before (idempotent; normally erase() already ran it)
        }
        // The replaced Session's tool-wait registrations die
        // with its SessionDelivery -- drop their board records with it.
        tool_wait_windows_.erase(session_id);
        // A wait window still open here belongs to
        // a process that is gone (normally erase() already dropped it): the
        // new process cannot be inside a tool call yet. Stashed like erase().
        // No log line here -- mutex_ is held until return; take_orphaned_
        // wait_messages() is what the respawn routes report through.
        (void)drop_wait_window_locked(session_id);
        // Same overload-selection shape as start() above — a
        // resumed session's own FollowUpQueue uses the SAME queue name
        // (session_id, unchanged across a resume) as whatever durable rows
        // a prior instance may have left behind under that name, so
        // anything not yet drained survives the respawn too (peek_queue()/
        // requeue_pending()'s own carry-over dance, ApiRoutes.cpp, is what
        // actually moves already-queued lines across an erase()+restart()
        // pair — this just means the FRESH FollowUpQueue this creates is
        // itself durable going forward).
        if (write_queue_ != nullptr)
        {
            sessions_.try_emplace(
                session_id, std::make_shared<Session>(std::move(*process), std::move(harness), *write_queue_, session_id, memory_context_provider_));
        }
        else
        {
            sessions_.try_emplace(session_id, std::make_shared<Session>(std::move(*process), std::move(harness)));
        }
        return leftover;
    }

    std::expected<std::string, Error> AgentSessionRegistry::adopt_host(
        const std::string& session_id, std::shared_ptr<AgentHostClient> client, std::shared_ptr<SessionHarness> session_harness)
    {
        // See the header. Same two-point refusal as restart(), but a refused adopt
        // never kills: dropping the client only DETACHes, the host keeps the child for the next daemon.
        {
            auto lock = lock_sessions_mutex();
            if (deliveries_stopped_)
            {
                return std::unexpected(deliveries_stopped_error("adopt"));
            }
        }
        if (client == nullptr)
        {
            return std::unexpected(Error{.code = 0, .message = "adopt_host: no attached agent host client"});
        }
        auto harness = session_harness ? std::move(session_harness) : make_claude_session_harness();
        const bool pumps = harness->pumps_protocol();
        if (auto refused_in_memory = refuse_pumping_harness_without_queue(pumps, write_queue_, "adopt"); !refused_in_memory)
        {
            return std::unexpected(refused_in_memory.error());
        }
        std::unique_ptr<AgentProcess> process;
        {
            // The Adopt scope makes AgentProcess::spawn wrap `client` (AgentHostClient::launch hands it back; nothing
            // is started, the command line is never run). The Session's own adapter goes along
            // as the client's control_harness (installed there), as start()/restart() hand an injected one to a
            // launch -- a claude_code row's Claude adapter (its launch set the flag) or a Codex row's pumping one --
            // so an adopted session's interrupt is a control_request first, the host's console helper only after.
            const AgentHostLaunchScope host_scope(host_row_writer(write_queue_), client, host_token_writer(write_queue_));
            auto wrapped = AgentProcess::spawn("kaarne-agent-host-adopt", {}, {}, session_id, /*supports_control_request_interrupt*/ false,
                /*env_removals*/ {}, /*separate_stderr*/ pumps, harness);
            if (!wrapped)
            {
                return std::unexpected(wrapped.error());
            }
            process = std::move(*wrapped);
        }
        if (process->pid() != std::optional<long long>(client->child_pid()))
        {
            return std::unexpected(Error{.code = 0, .message = "adopt_host: the wrapped process is not the adopted host's child"});
        }
        log_protocol_session_spawn(*harness, session_id, "adopt");

        std::unique_ptr<AgentProcess> refused; // destroyed after `lock` is released: DETACH, never a kill
        std::string leftover;
        std::shared_ptr<Session> adopted;
        // The old entry, destroyed after `lock` is released like `refused` (its process may be
        // host-backed: ~AgentHostClient's DETACH wait, up to 2 s). Its delivery worker stops under the lock, as
        // ~Session did here before, so it is gone before the adopted Session (same queue name) is visible.
        std::shared_ptr<Session> replaced;
        {
            auto lock = lock_sessions_mutex();
            if (deliveries_stopped_)
            {
                refused = std::move(process);
                return std::unexpected(deliveries_stopped_error("adopt"));
            }
            if (auto it = sessions_.find(session_id); it != sessions_.end())
            {
                leftover = it->second->process->read_output();
                replaced = std::move(it->second);
                sessions_.erase(it);
                replaced->delivery.stop();
            }
            tool_wait_windows_.erase(session_id);
            (void)drop_wait_window_locked(session_id);
            if (write_queue_ != nullptr)
            {
                adopted = std::make_shared<Session>(std::move(process), std::move(harness), *write_queue_, session_id, memory_context_provider_);
            }
            else
            {
                adopted = std::make_shared<Session>(std::move(process), std::move(harness));
            }
            // The fresh queue
            // reads as mid-turn BEFORE the Session is visible, so no message
            // can be written ahead of a row the previous daemon buffered
            // (memory only, FollowUpQueue's leaf lock -- no I/O here).
            adopted->follow_ups.hold_for_adopt();
            sessions_.try_emplace(session_id, adopted);
        }
        // ...then the buffered rows go out, oldest first, before anything
        // newer can (a newer message buffers behind them meanwhile). Always,
        // whether or not the previous turn ended: a row written early is
        // still in order (stdin is FIFO), while holding rows for a `result`
        // that may never come (the turn already ended, its `result` acked
        // before the old daemon's flush ran) would strand them and every
        // later message. No lock held: WriteQueue .get()s and stdin writes.
        (void)flush_due_backlog(session_id, adopted, "adopt");
        return leftover;
    }

    std::shared_ptr<AgentProcess> AgentSessionRegistry::find(const std::string& session_id)
    {
        auto lock = lock_sessions_mutex();
        auto it = sessions_.find(session_id);
        // See this method's own header comment
        // (AgentSessionRegistry.hpp): copying the map entry's own
        // shared_ptr here (not `.get()`) is what pins the object alive for
        // the caller, independent of anything erase() does to the map
        // entry afterward.
        return it != sessions_.end() ? it->second->process : nullptr;
    }

    std::shared_ptr<SessionHarness> AgentSessionRegistry::session_harness(const std::string& session_id)
    {
        auto lock = lock_sessions_mutex();
        auto it = sessions_.find(session_id);
        return it != sessions_.end() ? it->second->harness : nullptr;
    }

    void AgentSessionRegistry::note_stop_requested(const std::string& session_id)
    {
        // Same pin-then-release shape as interrupt(): the adapter's leaf call
        // runs after mutex_ is released.
        std::shared_ptr<Session> session;
        {
            auto lock = lock_sessions_mutex();
            if (auto it = sessions_.find(session_id); it != sessions_.end())
            {
                session = it->second;
                session->stop_requested = true; // Before the kill every caller makes next
            }
        }
        // A child whose stdout already closed died BEFORE this request: that
        // death is not the requested stop, so its error stays recorded.
        if (session == nullptr || session->harness == nullptr || session->process->output_closed())
        {
            return;
        }
        session->harness->note_stop_requested();
    }

    bool AgentSessionRegistry::stop_was_requested(const std::string& session_id)
    {
        auto lock = lock_sessions_mutex();
        auto it = sessions_.find(session_id);
        return it != sessions_.end() && it->second->stop_requested;
    }

    std::optional<long long> AgentSessionRegistry::pid_for(const std::string& session_id)
    {
        auto lock = lock_sessions_mutex();
        auto it = sessions_.find(session_id);
        if (it == sessions_.end())
        {
            return std::nullopt;
        }
        return it->second->process->pid();
    }

    std::vector<std::string> AgentSessionRegistry::list_session_ids()
    {
        auto lock = lock_sessions_mutex();
        std::vector<std::string> ids;
        ids.reserve(sessions_.size());
        for (const auto& [id, session] : sessions_)
        {
            ids.push_back(id);
        }
        return ids;
    }

    std::string AgentSessionRegistry::erase(const std::string& session_id)
    {
        std::string leftover;
        bool found = false;
        // A host-backed session's input
        // is abandoned, and its in-flight INPUT writer waited out (bounded,
        // the client's own lock only), BEFORE mutex_ is taken -- so the
        // delivery.stop() below (abandon_input() again: a no-op, it never
        // waits; then the worker join, whose writer has already left) holds
        // mutex_ across neither. The client is looked up under mutex_ (its
        // own leaf mutex, as stop() already does there) only while this
        // session is registered, so a client of a session this registry
        // does not hold (a start() still spawning) is never abandoned.
        // Every erase() caller is tearing this process down (killed, exited
        // or force-deleted), so refusing its later writes early loses
        // nothing: the discard_queue() sweep below drops what was queued.
        std::shared_ptr<AgentHostClient> host;
        {
            auto lock = lock_sessions_mutex();
            if (!sessions_.contains(session_id))
            {
                return {};
            }
            host = find_agent_host_client(session_id);
        }
        if (host != nullptr)
        {
            host->abandon_input();
            (void)host->wait_input_writers_gone(std::chrono::milliseconds(1000));
            host.reset();
        }
        {
            auto lock = lock_sessions_mutex();
            auto it = sessions_.find(session_id);
            if (it == sessions_.end())
            {
                return {}; // a concurrent erase() took it meanwhile (and its leftover)
            }
            found = true;
            // See recently_exited_codes_'s own
            // header comment (AgentSessionRegistry.hpp): stash the real
            // exit code BEFORE this session is destroyed below, but only
            // when it was already confirmed Exited — a still-Running
            // session a force-delete site erases directly has no real
            // exit code to stash, and must keep reading as "gone, no
            // idea" to anyone polling it, unchanged. wait(0) here is the
            // same safe, fast idiom wait_for_exit's own Exited branch
            // already uses (still under mutex_, so nothing can be
            // destroying this AgentProcess concurrently): status() ==
            // Exited means the reader thread has already stored exit_code
            // and is at (or immediately past) the last line of its own
            // lambda, so this does not block.
            if (it->second->process->status() == ProcessStatus::Exited)
            {
                remember_exit_code(session_id, it->second->process->wait(0).value_or(0));
            }
            // See this method's own header
            // comment — the last chance to see whatever this
            // AgentProcess's reader thread had already buffered but
            // nobody had drained yet, before its destructor (and
            // output_buffer with it) runs.
            leftover = it->second->process->read_output();
            // stop this session's SessionDelivery worker (if any)
            // BEFORE the discard_queue() sweep below runs, still under
            // mutex_: see SessionDelivery::stop()'s own header comment
            // (AgentSessionRegistry.hpp) for the race this closes (a
            // still-live worker mid-claim/mid-write on exactly the row
            // discard_queue is about to sweep). A bounded wait, not
            // indefinite — the same order of magnitude already tolerated
            // under this exact mutex_ elsewhere in this class (FollowUpQueue::
            // enqueue()'s own mid-turn durable branch, called from
            // queue_message() under this same lock). No-op in in-memory
            // mode or for a session that never went idle (stop() on a
            // never-started worker is a clean no-op).
            it->second->delivery.stop();
            // A protocol-pumping (Codex) adapter
            // projects transcript lines of its own, and the stop() above is
            // what makes its worker call transport_failed() -- which appends
            // the approval_invalidated lines for every request still pending
            // AFTER the read above. Read once more so they reach the caller's
            // persist (until now only server.log had them). Same locks as the
            // read above (output_mutex, then the adapter's leaf mutex); the
            // worker is joined, so nothing else holds either. A Claude adapter
            // projects nothing: its path is unchanged.
            if (it->second->harness && it->second->harness->pumps_protocol())
            {
                leftover += it->second->process->read_output();
            }
        }

        // See FollowUpQueue::discard_queue's own header
        // comment (FollowUpQueue.hpp) for the bug this closes
        // (api_routes_test.cpp's resume-
        // carryover test goes red without this). Deliberately called with
        // NO lock held: a durable discard is now a real, possibly-
        // blocking mailbox round trip, and holding mutex_ across it would
        // stall every OTHER registry operation (find/list/pid_for/
        // enqueue for unrelated sessions) behind one session's own erase
        // — the same "don't hold a lock across slow I/O" principle,
        // applied here since this class has no
        // dispatch_mutex_/UnlockForSlowIo of its own to release (this
        // header's own file comment on what this registry deliberately
        // does not own). write_queue_ is read without the lock — safe:
        // it's set once, at construction, never reassigned (this class's
        // own header comment on that member). Skipped when write_queue_
        // is nullptr (in-memory mode) — the sessions_.erase() below
        // already destroys that Session's plain std::deque-backed
        // FollowUpQueue outright, same as always.
        if (write_queue_ != nullptr && found)
        {
            FollowUpQueue::discard_queue(*write_queue_, session_id);
        }

        std::optional<std::size_t> dropped_wait;
        // The map's Session (often the last AgentProcess ref)
        // is moved out under mutex_ and dies only after it is released --
        // a host-backed process's ~AgentHostClient waits up to
        // kAgentHostDetachCloseWait (2 s) for the host to close after
        // DETACH, and every find()/list/queue_message would wait with it.
        // Its delivery worker is already stopped (above), so nothing else
        // in its destruction depends on mutex_.
        std::shared_ptr<Session> removed;
        {
            auto lock = lock_sessions_mutex();
            if (auto it = sessions_.find(session_id); it != sessions_.end())
            {
                removed = std::move(it->second);
                sessions_.erase(it);
            }
            // The board's Codex receipt-wait
            // record goes with the session, in the SAME locked section (see
            // tool_wait_windows_'s header comment for the invariant): a nested
            // waiter that died mid-wait never sends the close that would
            // otherwise drop it. Plain map op; nothing else runs under mutex_.
            tool_wait_windows_.erase(session_id);
            // The ordinary wait window as well (header).
            dropped_wait = drop_wait_window_locked(session_id);
        }
        removed.reset(); // no registry lock held (see `removed`)
        if (dropped_wait)
        {
            write_registry_log("wait-window-dropped session=" + session_id + " reason=erase stashedMessages=" + std::to_string(*dropped_wait));
        }
        return leftover;
    }

    std::optional<std::size_t> AgentSessionRegistry::drop_wait_window_locked(const std::string& session_id)
    {
        auto it = waiting_.find(session_id);
        if (it == waiting_.end())
        {
            return std::nullopt;
        }
        std::size_t moved = 0;
        if (!it->second.pending_messages.empty())
        {
            if (!orphaned_wait_messages_.contains(session_id))
            {
                // Oldest id out first; the new id goes in at the back, so the
                // eviction never removes the entry filled below.
                if (orphaned_wait_order_.size() >= kRecentExitCacheCap)
                {
                    orphaned_wait_messages_.erase(orphaned_wait_order_.front());
                    orphaned_wait_order_.pop_front();
                }
                orphaned_wait_order_.push_back(session_id);
            }
            auto& kept = orphaned_wait_messages_[session_id];
            for (auto& message : it->second.pending_messages)
            {
                if (kept.size() < kMaxOrphanedWaitMessages)
                {
                    kept.push_back(std::move(message.text));
                    ++moved;
                }
            }
        }
        waiting_.erase(it);
        return moved;
    }

    std::vector<std::string> AgentSessionRegistry::take_orphaned_wait_messages(const std::string& session_id)
    {
        std::shared_ptr<Session> session;
        std::vector<std::string> texts;
        {
            auto lock = lock_sessions_mutex();
            auto stash = orphaned_wait_messages_.find(session_id);
            auto live = sessions_.find(session_id);
            if (stash == orphaned_wait_messages_.end() || live == sessions_.end())
            {
                return {};
            }
            session = live->second;
            texts = std::move(stash->second);
            orphaned_wait_messages_.erase(stash);
            orphaned_wait_order_.erase(std::remove(orphaned_wait_order_.begin(), orphaned_wait_order_.end(), session_id),
                orphaned_wait_order_.end());
        }
        // Encoded with no lock held, through the session's own adapter --
        // the same lossless round trip enter_wait()'s requeue uses.
        std::vector<std::string> encoded;
        encoded.reserve(texts.size());
        for (auto& text : texts)
        {
            encoded.push_back(session->harness->store_message(text, {}));
        }
        return encoded;
    }

    void AgentSessionRegistry::note_natural_exit(const std::string& session_id)
    {
        auto lock = lock_sessions_mutex();
        if (std::find(natural_exits_.begin(), natural_exits_.end(), session_id) != natural_exits_.end())
        {
            return;
        }
        if (natural_exits_.size() >= kRecentExitCacheCap)
        {
            natural_exits_.erase(natural_exits_.begin()); // oldest first; its row stays as it is (startup reconcile)
        }
        natural_exits_.push_back(session_id);
    }

    std::vector<AgentSessionRegistry::NaturalExit> AgentSessionRegistry::take_natural_exits()
    {
        auto lock = lock_sessions_mutex();
        std::vector<NaturalExit> out;
        out.reserve(natural_exits_.size());
        for (auto& id : natural_exits_)
        {
            std::optional<int> code;
            if (auto it = recently_exited_codes_.find(id); it != recently_exited_codes_.end())
            {
                code = it->second;
            }
            out.push_back(NaturalExit{.session_id = std::move(id), .exit_code = code});
        }
        natural_exits_.clear();
        return out;
    }

    void AgentSessionRegistry::stop_deliveries()
    {
        // See the header comment. Pin-then-unlock: the
        // joins below wait on worker threads that make WriteQueue `.get()`
        // calls, so none of them runs under mutex_.
        std::vector<std::shared_ptr<Session>> pinned;
        {
            auto lock = lock_sessions_mutex();
            // Set in the SAME locked section that
            // pins -- every Session inserted before this is pinned and
            // stopped below; every insert after it is refused.
            deliveries_stopped_ = true;
            pinned.reserve(sessions_.size());
            for (const auto& entry : sessions_)
            {
                pinned.push_back(entry.second);
            }
        }
        for (const auto& session : pinned)
        {
            session->delivery.stop();
        }
    }

    void AgentSessionRegistry::remember_exit_code(const std::string& session_id, int exit_code)
    {
        // Caller already holds mutex_ (erase()'s own contract, this
        // method's header comment).
        if (recently_exited_codes_.find(session_id) == recently_exited_codes_.end())
        {
            recently_exited_order_.push_back(session_id);
            if (recently_exited_order_.size() > kRecentExitCacheCap)
            {
                recently_exited_codes_.erase(recently_exited_order_.front());
                recently_exited_order_.pop_front();
            }
        }
        recently_exited_codes_[session_id] = exit_code;
    }

    std::string AgentSessionRegistry::thread_reply_header(const std::string& thread_id)
    {
        return "[Reply from the user in message thread " + thread_id +
            " -- answer with session(action=\"message\", to=\"user\", thread=\"" + thread_id + "\", text=...)]\n";
    }

    std::expected<void, Error> AgentSessionRegistry::queue_message(
        const std::string& session_id, std::string text, std::vector<UserImageAttachment> images, MessageOrigin origin)
    {
        // The body moved verbatim into queue_message_outcome().
        auto queued = queue_message_outcome(session_id, std::move(text), std::move(images), std::move(origin));
        if (!queued)
        {
            return std::unexpected(queued.error());
        }
        return {};
    }

    std::string_view AgentSessionRegistry::queue_outcome_name(QueueOutcome outcome)
    {
        switch (outcome)
        {
        case QueueOutcome::WaitWindow:
            return "wait-window";
        case QueueOutcome::Delivered:
            return "delivered";
        case QueueOutcome::Buffered:
            return "buffered";
        case QueueOutcome::ToolWait:
            return "tool-wait";
        }
        return "unknown";
    }

    std::chrono::milliseconds AgentSessionRegistry::tracked_delivery_wait_bound() const
    {
        return std::chrono::milliseconds(tracked_delivery_wait_bound_ms_.load(std::memory_order_relaxed));
    }

    void AgentSessionRegistry::set_tracked_delivery_wait_bound_for_test(std::chrono::milliseconds bound)
    {
        tracked_delivery_wait_bound_ms_.store(bound.count(), std::memory_order_relaxed);
    }

    std::expected<AgentSessionRegistry::QueueOutcome, Error> AgentSessionRegistry::queue_message_outcome(
        const std::string& session_id, std::string text, std::vector<UserImageAttachment> images, MessageOrigin origin)
    {
        // A thread reply's agent-bound text carries
        // its thread id on EVERY path below (this method's own header
        // comment on MessageOrigin), so it is prefixed ONCE, here, before
        // either branch copies `text` anywhere.
        if (!origin.thread_id.empty())
        {
            text = thread_reply_header(origin.thread_id) + text;
        }
        // What this call saw of the
        // session's wait window, captured under mutex_ and logged in ONE
        // write_registry_log line once every lock is released (no I/O
        // under mutex_). A window is DEAD (header: kWaitWindowDeadlineGrace,
        // kWaitWindowUnpolledLimit) when no wait loop can still pick a
        // message up from it -- the guard's one best-effort DELETE was lost
        // (ToolsOrchestrator.cpp's WaitRegistrationGuard), or the wait call
        // was abandoned. A dead window is erased in the SAME locked section
        // that found it, its stash moved out to `dead_stash`; both are
        // re-delivered below through the ordinary path, never stashed again.
        struct WindowSeen
        {
            bool present = false;
            long long age_sec = 0;
            long long deadline_in_sec = 0;
            const char* dead_reason = nullptr;
        } window;
        std::deque<WaitMessage> dead_stash;
        const auto system_now = std::chrono::system_clock::now();
        // Caller holds mutex_. Returns the LIVE window, or waiting_.end().
        const auto live_window_locked = [&]() {
            auto it = waiting_.find(session_id);
            if (it == waiting_.end())
            {
                return it;
            }
            window.present = true;
            window.age_sec = std::chrono::duration_cast<std::chrono::seconds>(system_now - it->second.started_at).count();
            window.deadline_in_sec = std::chrono::duration_cast<std::chrono::seconds>(it->second.deadline - system_now).count();
            if (system_now > it->second.deadline + kWaitWindowDeadlineGrace)
            {
                window.dead_reason = "deadline";
            }
            else if (wait_clock_now_locked() - it->second.last_poll_at > kWaitWindowUnpolledLimit)
            {
                window.dead_reason = "unpolled";
            }
            else
            {
                return it;
            }
            dead_stash = std::move(it->second.pending_messages);
            waiting_.erase(it);
            return waiting_.end();
        };
        std::size_t requeued = 0;
        std::size_t requeue_failed = 0;
        // What the image branch did with a live window
        // ("2" files delivered, "save-failed", "window-closed"); empty = no
        // image branch ran against a live window.
        std::string window_attachments;
        const auto log_decision = [&](std::string_view branch) {
            // A message with no sender and no thread/question/channel
            // (a launch prompt, the daemon's own wake digest, a build job's status
            // line) is the daemon talking, not news for the session.
            const bool from_someone = !origin.from.empty() || !origin.thread_id.empty() || !origin.question_id.empty() || !origin.channel_id.empty();
            if (branch != "failed" && write_queue_ != nullptr && from_someone)
            {
                // A message addressed to this session is a wake
                // event FOR this session (the addressee is the node to wake; a
                // sleeping lead is woken for its mail). Subject = the thread /
                // question / channel / sender it is about, else the session.
                // Best-effort: a failure is logged by the store and never fails
                // the delivery. No registry lock is held at any log_decision call.
                const std::string& subject = !origin.thread_id.empty()    ? origin.thread_id
                    : !origin.question_id.empty()                         ? origin.question_id
                    : !origin.channel_id.empty()                          ? origin.channel_id
                    : !origin.from.empty()                                ? origin.from
                                                                          : session_id;
                (void)write_queue_
                    ->submit([&](Storage::Database& db) {
                        Storage::wake_session(db, session_id, "message", subject,
                            "message for " + session_id + " from " + (origin.from.empty() ? std::string("-") : origin.from));
                        return std::expected<void, Error>{};
                    })
                    .get();
            }
            std::string line = "queue-message session=" + session_id + " branch=" + std::string(branch) + " thread="
                + (origin.thread_id.empty() ? std::string("-") : origin.thread_id)
                + " windowAgeSec=" + (window.present ? std::to_string(window.age_sec) : std::string("-"))
                + " windowDeadlineInSec=" + (window.present ? std::to_string(window.deadline_in_sec) : std::string("-"));
            if (!window_attachments.empty())
            {
                line += " windowAttachments=" + window_attachments;
            }
            if (window.dead_reason != nullptr)
            {
                line += " deadWindow=" + std::string(window.dead_reason) + " requeued=" + std::to_string(requeued)
                    + " requeueFailed=" + std::to_string(requeue_failed);
            }
            write_registry_log(line);
        };

        // interrupt-and-send: checked FIRST, before any
        // encoding/FollowUpQueue work below, and text-only messages take
        // the fast path in full (this method's own header comment,
        // AgentSessionRegistry.hpp, on the image case below it). A session
        // with an open wait window never sees a text-only message queued
        // for "the next turn boundary" at all — that boundary could be up
        // to kWaitMaxTimeoutSec away (ToolsOrchestrator.cpp) — it goes
        // straight into that window's own pending_messages for the SAME
        // wait loop's take_wait_messages() poll to pick up and return
        // immediately instead. Only a LIVE window.
        if (images.empty())
        {
            bool stashed = false;
            {
                auto lock = lock_sessions_mutex();
                if (auto it = live_window_locked(); it != waiting_.end())
                {
                    it->second.pending_messages.push_back(WaitMessage{.text = std::move(text),
                        .attachments = {},
                        .from = origin.from,
                        .thread_id = origin.thread_id,
                        .question_id = origin.question_id,
                        .channel_id = origin.channel_id,
                        .post_id = origin.post_id});
                    stashed = true;
                }
            }
            if (stashed)
            {
                log_decision("wait-window");
                return QueueOutcome::WaitWindow;
            }
        }
        else
        {
            // An image-bearing
            // message into a LIVE window is delivered there, ONCE, like a
            // text-only one: its images are written to files (no lock held:
            // file I/O), then the window is re-checked under mutex_ and the
            // one entry (text + "[attachment saved for you: ...]" lines,
            // attachments with paths) is pushed and this returns -- the
            // ordinary path below never sees it. The window can close or die
            // between the peek and the push (the wait returned, timed out or
            // was abandoned), and a file can fail to be written: either way
            // nothing was pushed, and the message falls through to the
            // ordinary path below with its real images, exactly as a message
            // to a session that is not waiting. A file already written then
            // is unused (removed with the session's directory).
            bool live = false;
            std::filesystem::path attachments_root;
            {
                auto lock = lock_sessions_mutex();
                live = live_window_locked() != waiting_.end();
                attachments_root = wait_attachments_root_locked();
            }
            if (live)
            {
                auto saved = save_wait_attachments(attachments_root, session_id, images);
                if (!saved)
                {
                    window_attachments = "save-failed";
                    write_registry_log("wait-attachments-save-failed session=" + session_id + " message=" + saved.error().message);
                }
                else
                {
                    auto message = make_attachment_wait_message(text, *saved, origin);
                    bool stashed = false;
                    {
                        auto lock = lock_sessions_mutex();
                        if (auto it = live_window_locked(); it != waiting_.end())
                        {
                            it->second.pending_messages.push_back(std::move(message));
                            stashed = true;
                        }
                    }
                    if (stashed)
                    {
                        window_attachments = std::to_string(saved->size());
                        log_decision("wait-window");
                        return QueueOutcome::WaitWindow;
                    }
                    window_attachments = "window-closed";
                }
            }
        }

        // A dead window's stash first, oldest first, through
        // the same ordinary path (no lock held): on an idle session the
        // first one is written now and starts the turn, FollowUpQueue keeps
        // the rest -- and the new message after them -- in FIFO order for
        // the next turn boundary (the same mechanism exit_wait()'s leftover
        // re-queue relies on). Each entry's text already carries its thread
        // header -- and, an image entry's text already names
        // its saved files, so it is re-delivered as that text (its images
        // are files now, never sent a second time as image blocks).
        // Best-effort per entry, like WaitRegistrationGuard's own leftover
        // re-queue; a failure is counted in the log line, and the new
        // message is still attempted.
        for (const auto& stashed : dead_stash)
        {
            const MessageOrigin stashed_origin{.from = stashed.from,
                .thread_id = stashed.thread_id,
                .question_id = stashed.question_id,
                .channel_id = stashed.channel_id,
                .post_id = stashed.post_id};
            if (deliver_ordinary(session_id, stashed.text, {}, stashed_origin))
            {
                ++requeued;
            }
            else
            {
                ++requeue_failed;
            }
        }

        auto delivered = deliver_ordinary(session_id, text, images, origin);
        if (!delivered)
        {
            log_decision("failed");
            return std::unexpected(delivered.error());
        }
        switch (*delivered)
        {
        case OrdinaryDelivery::WriteNow:
            log_decision("write-now");
            return QueueOutcome::Delivered;
        case OrdinaryDelivery::WriteNowPending:
            // Recorded, not yet accepted -- see deliver_ordinary.
            log_decision("write-now-pending");
            return QueueOutcome::Buffered;
        case OrdinaryDelivery::Buffered:
            log_decision("buffered");
            return QueueOutcome::Buffered;
        case OrdinaryDelivery::ToolWait:
            log_decision("tool-wait");
            return QueueOutcome::ToolWait;
        }
        return QueueOutcome::Buffered;
    }

    std::expected<AgentSessionRegistry::OrdinaryDelivery, Error> AgentSessionRegistry::deliver_ordinary(
        const std::string& session_id, const std::string& text, const std::vector<UserImageAttachment>& images, const MessageOrigin& origin)
    {
        // Pin the
        // whole Session (shared_ptr, class-top comment) under mutex_, then
        // release mutex_ BEFORE calling follow_ups.enqueue(): in durable
        // mode, whenever this session is already mid-turn, enqueue() is a
        // write_queue.submit(...).get() (FollowUpQueue::enqueue's own
        // comment) — running that under mutex_ is exactly the AB-BA shape
        // to avoid. Subsumes the old `process`-only pin (still
        // reachable via `session->process` below).
        std::shared_ptr<Session> session;
        {
            auto lock = lock_sessions_mutex();
            auto it = sessions_.find(session_id);
            if (it == sessions_.end())
            {
                return std::unexpected(
                    Error{.code = 0, .message = "AgentSessionRegistry::queue_message: no such session `" + session_id + "`"});
            }
            session = it->second;
        }
        // A message this adapter can never take (a Codex
        // message with images) is refused HERE, to its sender, before it is
        // queued anywhere. The worker's refusal (refuse_claimed_message) only
        // settles a sender that is still waiting on send_and_wake(), i.e. an
        // idle FollowUpQueue; when the queue was mid-turn -- a real turn, or
        // a fresh Codex queue that has not yet observed readiness -- the
        // message used to be Buffered (success) and dropped later with only a
        // transcript note. The worker refusal stays for rows already stored.
        // No lock held (pinned session; write-queue jobs only).
        if (!images.empty())
        {
            if (auto refused = session->harness->refuses_message(images))
            {
                // The note reads only the text: stored without the image bytes.
                session->delivery.note_unqueued_refusal(session->harness->store_message(text, {}), *refused);
                return std::unexpected(std::move(*refused));
            }
        }
        // Stored ONCE, here, through this session's own adapter
        // (Claude's stream-json line byte for byte; a non-Claude
        // adapter stores the neutral UserMessage envelope) — the
        // FollowUpQueue buffers that stored body, not raw text (a message's
        // images have to survive a
        // mid-turn buffering wait too, and the queue staying a dumb string
        // buffer is simpler than teaching it about attachments). The
        // thread-reply header is already part of `text`.
        // The sender goes on the body, wherever it travels from here (an open
        // wait, the FollowUpQueue and its prefix transfer, a new generation).
        // No lock held.
        const std::string encoded_line = with_stored_origin(session->harness->store_message(text, images), stored_origin(origin));
        bool write_now = false;
        if (write_queue_ != nullptr && session->delivery.publishes_tool_results())
        {
            // A receipt-publishing (Codex)
            // session decides under its protocol_dispatch_mutex_ whether this
            // text joins an open tool-wait registration's receipt mailbox
            // (durable row, returned from here; the receipt settles it) or
            // takes the ordinary FollowUpQueue path below. No registry lock
            // is held. Every other session (Claude included) keeps the
            // unchanged enqueue in the else branch.
            auto routed = session->delivery.route_message(session->follow_ups, session_id, encoded_line, images.empty());
            if (!routed)
            {
                return std::unexpected(routed.error());
            }
            if (routed->routed)
            {
                return OrdinaryDelivery::ToolWait;
            }
            write_now = routed->write_now;
        }
        else
        {
            write_now = session->follow_ups.enqueue(encoded_line);
        }

        if (write_now && write_queue_ != nullptr)
        {
            // The session is idle,
            // so this is about to become the message that starts the
            // next turn. In durable mode this no longer writes to the
            // child's stdin directly and unrecorded: SessionDelivery::
            // send_and_wake() durably mailbox_send()s it first, then wakes
            // this session's own background worker (a CV, never a poll) to
            // promptly claim + write it. The
            // returned future is `.get()`'d below, OUTSIDE
            // mutex_ — this call still blocks until write_input itself
            // resolves, preserving every existing caller's synchronous
            // contract; only the DURABILITY (crash-safety between the send
            // and the write) is new, not the timing.
            //
            // send_and_wake() is called
            // here WHILE holding mutex_. Moving it
            // out from under mutex_ (relying on
            // SessionDelivery's own `m_`, held for send_and_wake()'s whole
            // call, for the FIFO completion-matching serialization
            // instead) opens a permanent-hang race: a
            // concurrent erase() -> SessionDelivery::stop() (request_stop()
            // + join(), needs no `m_` at all) can interleave freely
            // with an in-flight send_and_wake() on this pinned Session,
            // and SessionDelivery::run() bails out on stop_requested()
            // right after cv_.wait() even when a completion was JUST
            // pushed -- abandoning it. This caller then blocks forever on
            // `delivery_future.get()` below, and its own pinned
            // shared_ptr<Session> keeps that same Session (and its
            // abandoned promise) alive indefinitely: a self-referential
            // hang, reachable live (POST /internal/agent-processes/:id/
            // messages releases dispatch_mutex_ around queue_message()
            // while the interrupt-respawn route calls erase() for the
            // SAME session under dispatch_mutex_, ApiRoutes.cpp).
            //
            // Holding mutex_ here is safe DESPITE this class's own general
            // "never hold mutex_ across a mailbox-backed
            // write_queue.submit(...).get() call" rule, for a reason that
            // rule's own top-of-file comment predates: the
            // lock_sessions_mutex() guard (this class's own mechanical
            // check) makes it impossible for ANY write_queue job to ever
            // acquire mutex_ from the writer thread — the
            // writer-thread-vs-mutex_ AB-BA simply
            // cannot exist, regardless of what runs under mutex_
            // here. What mutex_ DOES still buy, and what moving the call
            // out from under it would break, is serializing THIS call
            // against erase()/stop() for the SAME session — erase() must
            // take mutex_ before it can ever reach delivery.stop(), so
            // holding mutex_ across send_and_wake() (not across the
            // `.get()` below, which stays outside it, same as always)
            // guarantees stop() can never run mid-send. SessionDelivery's
            // own `m_` discipline (holding it for send_and_wake()'s whole
            // call) is kept regardless — harmless, and
            // still correctly guards against two send_and_wake() calls
            // racing each other if that ever became possible independent
            // of mutex_.
            //
            // DO NOT move this call back out from under mutex_ without
            // ALSO making SessionDelivery::stop() fulfil any pending
            // completions (with an Error) before it tears the worker down,
            // and send_and_wake() check stop_requested() under `m_` before
            // trusting a freshly pushed slot will ever be claimed — that
            // is the actual robust fix for the erase()-vs-send_and_wake
            // race, deliberately NOT attempted here.
            std::future<std::expected<void, Error>> delivery_future;
            {
                auto lock = lock_sessions_mutex();
                delivery_future = session->delivery.send_and_wake(encoded_line);
            }
            // Never an untimed
            // wait for a delivery-tracking (Codex) session: its worker settles
            // this slot only when the harness accepts the row, which for a
            // session that is mid-turn means its next wait's receipt or its
            // turn boundary -- possibly an hour away. Past the bound the row
            // is still durable in the delivery queue and is delivered exactly
            // once by whichever comes first; the sender hears "buffered". The
            // future is dropped here, unsatisfied: a late fulfilment sets a
            // promise whose future is gone (harmless, no exception) and the
            // slot leaves pending_completions_ then. No lock is held here.
            // Claude (write_input resolves) keeps the
            // synchronous get() below.
            if (session->harness->tracks_delivery_outcomes()
                && delivery_future.wait_for(tracked_delivery_wait_bound()) != std::future_status::ready)
            {
                write_registry_log("queue-message-write-now-pending session=" + session_id
                    + " boundMs=" + std::to_string(tracked_delivery_wait_bound().count())
                    + " reason=not-accepted-within-bound (row durable; delivered by the session's next wait or turn)");
                return OrdinaryDelivery::WriteNowPending;
            }
            try
            {
                if (auto written = delivery_future.get(); !written)
                {
                    return std::unexpected(written.error());
                }
                return OrdinaryDelivery::WriteNow;
            }
            catch (const std::future_error&)
            {
                // A concurrent erase() tore down this session's
                // SessionDelivery worker before it ever reached this
                // specific send (stop() fired while the worker was still on
                // cv_.wait(), so the promise pushed by send_and_wake() was
                // destroyed unfulfilled) — std::future_error's own
                // "broken_promise" signal, not a real write_input error.
                // Translated to an ordinary Error rather than letting an
                // exception escape a method whose contract everywhere else
                // is std::expected, never throw.
                return std::unexpected(Error{
                    .code = 0,
                    .message = "AgentSessionRegistry::queue_message: session `" + session_id
                        + "` was torn down before its message could be delivered"});
            }
        }
        if (write_now)
        {
            // In-memory mode only (write_queue_ == nullptr); the stored body goes
            // through the adapter's encode_message().
            if (auto written = write_queued_message(*session->process, *session->harness, encoded_line); !written)
            {
                return std::unexpected(written.error());
            }
            return OrdinaryDelivery::WriteNow;
        }
        // An idle queue that still held older rows
        // appended this one behind them (FollowUpQueue::enqueue) -- deliver
        // the whole backlog now, oldest first. No I/O when nothing is due.
        (void)flush_due_backlog(session_id, session, "enqueue");
        return OrdinaryDelivery::Buffered;
    }

    std::size_t AgentSessionRegistry::drain_follow_ups(const std::string& session_id, std::string_view output_chunk)
    {
        // Pin the whole Session under mutex_,
        // release mutex_, THEN call note_output(): in durable mode,
        // whenever a turn-end marker is found, note_output() is a
        // write_queue.submit(...).get() (mailbox_drain_all,
        // FollowUpQueue.cpp) — this exact call, previously made while
        // still holding mutex_, is what let the background transcript
        // drain (this method's one real caller) wedge the single writer
        // thread against the board-list route's own registry.wait_status()
        // call (see this class's own top-of-file comment for the full AB-
        // BA cycle).
        std::shared_ptr<Session> session;
        {
            auto lock = lock_sessions_mutex();
            auto it = sessions_.find(session_id);
            if (it == sessions_.end())
            {
                return 0;
            }
            session = it->second;
        }
        return write_follow_up_flush(session_id, session, session->follow_ups.note_output(output_chunk));
    }

    std::size_t AgentSessionRegistry::flush_due_backlog(
        const std::string& session_id, const std::shared_ptr<Session>& session, std::string_view reason)
    {
        std::vector<std::string> due = session->follow_ups.take_due_backlog();
        if (due.empty())
        {
            return 0;
        }
        const std::size_t rows = due.size();
        const std::size_t written = write_follow_up_flush(session_id, session, std::move(due));
        write_registry_log("follow-up-backlog-flush session=" + session_id + " reason=" + std::string(reason) + " rows=" + std::to_string(rows)
            + " written=" + std::to_string(written));
        return written;
    }

    std::size_t AgentSessionRegistry::write_follow_up_flush(
        const std::string& session_id, const std::shared_ptr<Session>& session, std::vector<std::string> to_flush)
    {
        // A delivery-tracking adapter (Codex) is
        // never written raw -- each flushed body is handed, in order, to the
        // session's own SessionDelivery worker, which commits the attempt,
        // dispatches one turn at a time and settles acceptance. mutex_ is
        // NOT held (hand_off is a write_queue .get()). A body the worker did
        // not record goes back to the front of the FollowUpQueue, exactly
        // like a failed write below.
        if (session->harness->tracks_delivery_outcomes() && write_queue_ != nullptr)
        {
            std::size_t handed = 0;
            for (std::size_t i = 0; i < to_flush.size(); ++i)
            {
                if (auto recorded = session->delivery.hand_off(to_flush[i]); !recorded)
                {
                    std::vector<std::string> remaining(std::make_move_iterator(to_flush.begin() + static_cast<std::ptrdiff_t>(i)),
                        std::make_move_iterator(to_flush.end()));
                    const std::size_t remaining_count = remaining.size();
                    session->follow_ups.requeue_front(std::move(remaining));
                    write_registry_log("follow-up-handoff-failed session=" + session_id + " requeued=" + std::to_string(remaining_count)
                        + " message=" + recorded.error().message);
                    break;
                }
                ++handed;
            }
            return handed;
        }

        std::size_t flushed = 0;
        for (std::size_t i = 0; i < to_flush.size(); ++i)
        {
            // A stored body (queue_message stores at enqueue time, its own
            // comment on why) — encoded by the session's adapter only now
            // (Claude: the same bytes). An encode failure takes
            // the failed-write path below, so the STORED body (never a
            // frame) goes back to the front of the queue.
            auto written = write_queued_message(*session->process, *session->harness, to_flush[i]);
            if (!written)
            {
                // Used to `break` here
                // and silently drop every remaining message in this flush
                // — a write_input failure here means the child's stdin
                // pipe is gone (already-exited process, or close_input()
                // raced this flush), not a sqlite BUSY, so there's nothing
                // to usefully retry immediately. What must not happen is
                // losing the message with no trace: to_flush[i] itself
                // (the one that just failed) and everything after it are
                // pushed back onto the FRONT of this session's own
                // FollowUpQueue (requeue_front — see its own header
                // comment for why mid_turn_ is deliberately left alone),
                // preserving their original order, so the NEXT detected
                // turn boundary tries them again instead of them having
                // simply vanished.
                std::vector<std::string> remaining(
                    std::make_move_iterator(to_flush.begin() + static_cast<std::ptrdiff_t>(i)), std::make_move_iterator(to_flush.end()));
                const std::size_t remaining_count = remaining.size();
                // Re-find (not just re-use the earlier pin) so a session
                // erase()d out from under this flush is still honestly
                // treated as "nothing to requeue into" — resolved
                // via a fresh pin so the
                // requeue_front() call below (also mailbox-backed) runs
                // unlocked too.
                std::shared_ptr<Session> session_for_requeue;
                {
                    auto lock = lock_sessions_mutex();
                    auto it = sessions_.find(session_id);
                    if (it != sessions_.end())
                    {
                        session_for_requeue = it->second;
                    }
                    // else: this session was erase()d out from under this
                    // flush, between the lock at the top of this method
                    // and here -- there is no FollowUpQueue left to
                    // requeue INTO, and whoever erased it already has
                    // bigger problems than one queued chat message.
                }
                if (session_for_requeue)
                {
                    session_for_requeue->follow_ups.requeue_front(std::move(remaining));
                }
                write_registry_log(
                    "follow-up-write-failed session=" + session_id + " requeued=" + std::to_string(remaining_count)
                    + " message=" + written.error().message);
                break;
            }
            ++flushed;
        }
        return flushed;
    }

    std::expected<void, Error> AgentSessionRegistry::stop(const std::string& session_id)
    {
        // `process` is now a pinned shared_ptr
        // (find()'s own header comment): close_input()+kill() below can no
        // longer race a concurrent erase() (the background reap tick)
        // destroying this same AgentProcess out from under this call, which
        // is what makes a nonzero settle budget inside kill() (used
        // below) safe.
        std::shared_ptr<AgentProcess> process = find(session_id);
        if (process == nullptr)
        {
            return std::unexpected(Error{.code = 0, .message = "AgentSessionRegistry::stop: no such session `" + session_id + "`"});
        }
        // See this method's own header comment: close_input()
        // alone is not a termination guarantee, so it's followed
        // immediately by a hard kill() -- idempotent, so this is a no-op
        // if close_input() already let the child exit on its own in the
        // (essentially zero) time between the two calls.
        // The adapter learns the stop was requested
        // BEFORE close_input()/kill() can produce the EOF its worker reacts to.
        note_stop_requested(session_id);
        (void)process->close_input();
        process->kill();

        // test-only knob, OFF (no-op) unless
        // KAARNE_TEST_STOP_EXTRA_WAIT_MS is set, which no production
        // process ever does. On a fast/idle machine, real teardown
        // (TerminateProcess + the descendant walk + wait_for_exit noticing
        // EOF) can finish in well under 100ms -- too fast for a regression
        // test to non-flakily tell "the caller held dispatch_mutex_/
        // ToolDeps' equivalent across this ENTIRE call" apart from "it
        // didn't" by a concurrent request's own latency alone (both cases
        // read as "fast" at that timescale). This lets such a test force
        // this call's own real wall-clock duration to a controlled,
        // reliably-outlasts-the-assertion size instead — see ApiRoutes.cpp's
        // own "does not hold dispatch_mutex_ across the wait" test for the
        // concurrent caller this exists for. A malformed or non-positive
        // value is silently ignored, same tolerance every other env-var-
        // gated test override in this codebase already has for a bad
        // value never crashing production logic.
        if (const auto extra_wait_ms = brand_env("TEST_STOP_EXTRA_WAIT_MS");
            extra_wait_ms && !extra_wait_ms->empty())
        {
            try
            {
                if (const int ms = std::stoi(*extra_wait_ms); ms > 0)
                {
                    std::this_thread::sleep_for(std::chrono::milliseconds(ms));
                }
            }
            catch (const std::exception&)
            {
                // Malformed value -- ignore, per this block's own comment above.
            }
        }

        // See this method's own header
        // comment: TerminateProcess returning is a request, not a
        // guarantee, so a bound wait confirms it before this call reports
        // success. wait_for_exit re-finds the session by id under mutex_
        // on each poll rather than touching `process`
        // again, so this stays safe even if something else erases the
        // session mid-wait.
        constexpr int kStopWaitTimeoutMs = 5000;
        if (!wait_for_exit(session_id, kStopWaitTimeoutMs))
        {
            // Covers both "still Running after the bound" and "erased out
            // from under this wait by a concurrent stop/kill/delete" --
            // either way this call can't honestly say ITS kill() is what
            // ended the process, so it reports the ambiguity instead of a
            // guessed success.
            return std::unexpected(Error{
                .code = 0,
                .message = "AgentSessionRegistry::stop: session `" + session_id + "` did not leave Running within "
                    + std::to_string(kStopWaitTimeoutMs) + "ms of kill()"});
        }
        return {};
    }

    std::expected<AgentSessionRegistry::QueueFirstOutcome, Error> AgentSessionRegistry::queue_message_first(
        const std::string& session_id, std::string text, MessageOrigin origin)
    {
        // Case 1 — an open wait window: front of that window's own queue
        // (see this method's header comment). Same quick deque op under
        // mutex_ queue_message()'s own wait branch already does.
        {
            auto lock = lock_sessions_mutex();
            if (auto it = waiting_.find(session_id); it != waiting_.end())
            {
                it->second.pending_messages.push_front(WaitMessage{.text = std::move(text),
                    .attachments = {},
                    .from = origin.from,
                    .thread_id = origin.thread_id,
                    .question_id = origin.question_id,
                    .channel_id = origin.channel_id,
                    .post_id = origin.post_id});
                return QueueFirstOutcome::WaitWindow;
            }
        }

        // Pin, then unlock — the rule in this class's top-of-file
        // comment: requeue_front/peek/remove_at are mailbox-backed.
        std::shared_ptr<Session> session;
        {
            auto lock = lock_sessions_mutex();
            auto it = sessions_.find(session_id);
            if (it == sessions_.end())
            {
                return std::unexpected(
                    Error{.code = 0, .message = "AgentSessionRegistry::queue_message_first: no such session `" + session_id + "`"});
            }
            session = it->second;
        }

        // case 1b: a receipt-
        // publishing (Codex) session inside its orchestrator wait has no
        // waiting_ entry (its wait is a receipt registration), and its turn
        // is the wait's own tool call: a requeue_front + turn/interrupt
        // (cases 2/3 + the caller) would cancel the very wait the message is
        // for. Into the open registration's receipt mailbox at priority 1
        // instead -- the wait's next reserve returns it, ahead of every row
        // not yet reserved. No registry lock held (protocol_dispatch_mutex_
        // -> m_ -> WriteQueue `.get()` inside, as route_message). Claude and
        // receipt-less Codex never enter (a const member read, no lock).
        if (write_queue_ != nullptr && session->delivery.publishes_tool_results())
        {
            if (session->delivery.route_message_first(with_stored_origin(session->harness->store_message(text, {}), stored_origin(origin))))
            {
                return QueueFirstOutcome::WaitWindow;
            }
        }

        // The ordinary immediate path (idle, or the rescue below).
        auto deliver_now = [&]() -> std::expected<QueueFirstOutcome, Error> {
            if (auto written = queue_message(session_id, std::move(text), {}, origin); !written)
            {
                return std::unexpected(written.error());
            }
            return QueueFirstOutcome::WrittenNow;
        };

        // Case 2 — idle: the ordinary path writes it right now, which
        // already makes it the next turn's first content.
        if (session->follow_ups.idle())
        {
            return deliver_now();
        }

        // Case 3 — mid-turn: front of the follow-up queue. Stored through
        // the session's own adapter, like queue_message().
        const std::string encoded_line = with_stored_origin(session->harness->store_message(text, {}), stored_origin(origin));
        session->follow_ups.requeue_front({encoded_line});

        // Close the check-then-act window (header comment): a turn
        // boundary that landed between idle() above and requeue_front()
        // flushed an EMPTY queue and left the session idle — nothing would
        // ever flush this message. Pull it back and deliver it now.
        if (session->follow_ups.idle())
        {
            const std::vector<std::string> pending = session->follow_ups.peek();
            const auto found = std::find(pending.begin(), pending.end(), encoded_line);
            if (found != pending.end()
                && session->follow_ups.remove_at(static_cast<std::size_t>(std::distance(pending.begin(), found))))
            {
                write_registry_log("queue-message-first-rescued session=" + session_id);
                return deliver_now();
            }
            // Not found: a concurrent flush already took (and wrote) it —
            // it starts that next turn, so nothing is left to cancel.
            return QueueFirstOutcome::WrittenNow;
        }
        return QueueFirstOutcome::QueuedFront;
    }

    void AgentSessionRegistry::record_interrupt(const std::string& session_id, InterruptRecord record)
    {
        auto lock = lock_sessions_mutex();
        last_interrupts_[session_id] = std::move(record);
    }

    std::optional<AgentSessionRegistry::InterruptRecord> AgentSessionRegistry::last_interrupt(const std::string& session_id)
    {
        auto lock = lock_sessions_mutex();
        if (auto it = last_interrupts_.find(session_id); it != last_interrupts_.end())
        {
            return it->second;
        }
        return std::nullopt;
    }

    std::expected<InterruptOutcome, Error> AgentSessionRegistry::interrupt(const std::string& session_id, InterruptFallback fallback)
    {
        // pinned handle, same reasoning as stop()'s
        // own comment just above.
        // Pin the whole Session (process + adapter) the same
        // way, then release mutex_ before the bounded interrupt wait.
        std::shared_ptr<Session> session;
        {
            auto lock = lock_sessions_mutex();
            if (auto it = sessions_.find(session_id); it != sessions_.end())
            {
                session = it->second;
            }
        }
        if (session == nullptr)
        {
            return std::unexpected(Error{
                .code = static_cast<int>(InterruptErrorKind::UnknownSession),
                .message = "AgentSessionRegistry::interrupt: no such session `" + session_id + "`"});
        }
        // A protocol-pumping adapter (Codex) is interrupted
        // through its protocol only -- never the console helper (header).
        if (session->harness->pumps_protocol())
        {
            fallback = InterruptFallback::None;
        }
        const std::shared_ptr<AgentProcess> process = session->process;
        auto delivered = process->interrupt(fallback);
        if (!delivered)
        {
            return std::unexpected(
                Error{.code = static_cast<int>(InterruptErrorKind::DeliveryFailed), .message = delivered.error().message});
        }
        return *delivered;
    }

    std::optional<int> AgentSessionRegistry::wait_for_exit(const std::string& session_id, int timeout_ms)
    {
        // Poll interval, not a single blocking wait — see this method's
        // own header comment for why: a raw pointer is
        // never held past the lock that produced it, so each iteration
        // re-finds the session and does its presence+status check as one
        // atomic step under mutex_.
        constexpr auto kPollInterval = std::chrono::milliseconds(50);
        const auto deadline = Clock::now() + std::chrono::milliseconds(timeout_ms);
        while (true)
        {
            {
                auto lock = lock_sessions_mutex();
                auto it = sessions_.find(session_id);
                if (it == sessions_.end())
                {
                    // Erased by someone else (a concurrent /kill, /stop,
                    // /resume, /delete on the same id) while this was
                    // polling -- nothing left to wait on, and nothing
                    // dishonest about returning nullopt here: this is the
                    // SAME "no code available" answer a timeout gives,
                    // and the caller's own subsequent erase()/find() calls
                    // are all by-id and already tolerate an already-gone
                    // session.
                    //
                    // EXCEPT when the eraser was
                    // THIS registry's own background reap pass, which
                    // stashes the real exit code (recently_exited_codes_'s
                    // own header comment) the instant it erases a
                    // confirmed-Exited session -- recover that instead of
                    // guessing "no idea" purely because it won the race to
                    // notice Exited before this poll iteration did.
                    if (auto remembered = recently_exited_codes_.find(session_id); remembered != recently_exited_codes_.end())
                    {
                        return remembered->second;
                    }
                    return std::nullopt;
                }
                if (it->second->process->status() == ProcessStatus::Exited)
                {
                    // wait(0) here (not a raw exit-code read) — still
                    // under mutex_, so no concurrent erase() can be
                    // destroying this AgentProcess right now — is what
                    // joins the reader thread and hands back the real
                    // exit code (see AgentProcess::wait's own comment on
                    // why WaitForSingleObject alone isn't enough).
                    return it->second->process->wait(0);
                }
            }
            if (Clock::now() >= deadline)
            {
                return std::nullopt;
            }
            Clock::sleep(kPollInterval);
        }
    }

    bool AgentSessionRegistry::needs_input(const std::string& session_id)
    {
        auto lock = lock_sessions_mutex();
        auto it = sessions_.find(session_id);
        if (it == sessions_.end())
        {
            return false;
        }
        // idle() is a cheap in-memory read (FollowUpQueue's own internal
        // mutex_, never the mailbox) -- safe to call under
        // AgentSessionRegistry::mutex_ directly, no pin needed; this
        // method's own top-of-file rule is about the mailbox-backed
        // methods only.
        return it->second->process->status() == ProcessStatus::Running && it->second->follow_ups.idle();
    }

    std::unordered_map<std::string, bool> AgentSessionRegistry::snapshot_live_sessions()
    {
        g_snapshot_live_sessions_call_count_for_test.fetch_add(1, std::memory_order_relaxed);
        auto lock = lock_sessions_mutex();
        std::unordered_map<std::string, bool> out;
        out.reserve(sessions_.size());
        for (auto& [id, session] : sessions_)
        {
            // Same condition needs_input() itself evaluates per-id above —
            // duplicated rather than shared so this stays a single pass
            // under one lock acquisition instead of calling back into
            // needs_input() (which would re-lock mutex_ per entry). idle()
            // is cheap/in-memory (see needs_input()'s own comment) — safe
            // under mutex_ directly.
            out.emplace(id, session->process->status() == ProcessStatus::Running && session->follow_ups.idle());
        }
        return out;
    }

    std::expected<std::vector<std::string>, Error> AgentSessionRegistry::peek_queue(const std::string& session_id)
    {
        // Pin,
        // unlock, THEN call: peek() is a write_queue.submit(...).get() in
        // durable mode (FollowUpQueue::peek's own comment) — see this
        // class's own top-of-file rule.
        std::shared_ptr<Session> session;
        {
            auto lock = lock_sessions_mutex();
            auto it = sessions_.find(session_id);
            if (it == sessions_.end())
            {
                return std::unexpected(Error{.code = 0, .message = "AgentSessionRegistry::peek_queue: no such session `" + session_id + "`"});
            }
            session = it->second;
        }
        return session->follow_ups.peek();
    }

    std::expected<bool, Error> AgentSessionRegistry::remove_queued(const std::string& session_id, std::size_t index)
    {
        // Same pin-then-unlock shape as peek_queue() above — remove_at()
        // is mailbox-backed too.
        std::shared_ptr<Session> session;
        {
            auto lock = lock_sessions_mutex();
            auto it = sessions_.find(session_id);
            if (it == sessions_.end())
            {
                return std::unexpected(
                    Error{.code = 0, .message = "AgentSessionRegistry::remove_queued: no such session `" + session_id + "`"});
            }
            session = it->second;
        }
        return session->follow_ups.remove_at(index);
    }

    std::expected<void, Error> AgentSessionRegistry::requeue_pending(
        const std::string& session_id, const std::vector<std::string>& encoded_lines)
    {
        // See this method's own header comment — one line
        // at a time through enqueue()'s existing idle/mid-turn split, same
        // as queue_message()'s own loop shape, just against lines that are
        // ALREADY encoded (peek_queue()'s own contract) rather than raw
        // text needing encode_stream_json_user_message first.
        for (const auto& line : encoded_lines)
        {
            // Pin
            // the whole Session (subsumes the old `process`-only pin),
            // release mutex_, THEN call follow_ups.enqueue() — same
            // reasoning as queue_message()'s own comment above.
            std::shared_ptr<Session> session;
            {
                auto lock = lock_sessions_mutex();
                auto it = sessions_.find(session_id);
                if (it == sessions_.end())
                {
                    return std::unexpected(
                        Error{.code = 0, .message = "AgentSessionRegistry::requeue_pending: no such session `" + session_id + "`"});
                }
                session = it->second;
            }
            const bool write_now = session->follow_ups.enqueue(line);

            if (write_now && write_queue_ != nullptr)
            {
                // Same durable immediate-delivery branch as
                // queue_message() above, for the identical reason: this
                // loop's `write_now` case is the SAME "session idle,
                // about to become the turn-starting message" situation,
                // just fed by a caller carrying already-encoded lines
                // forward across a respawn instead of a fresh raw
                // message. It still
                // blocks on the returned future below, outside mutex_,
                // same synchronous contract as queue_message()'s own
                // updated comment explains. send_and_wake() is called
                // here WHILE holding mutex_ — see queue_message()'s own
                // copy of this comment (above) for the full reasoning:
                // moving it out from under mutex_ opens an
                // erase()-vs-send_and_wake
                // hang race, and holding mutex_ here
                // is safe regardless of the writer-thread AB-BA (impossible now,
                // lock_sessions_mutex()'s own guard) because it serializes
                // THIS call against erase()/stop() for the same session,
                // which is what actually closes that race.
                std::future<std::expected<void, Error>> delivery_future;
                {
                    auto lock = lock_sessions_mutex();
                    delivery_future = session->delivery.send_and_wake(line);
                }
                try
                {
                    if (auto written = delivery_future.get(); !written)
                    {
                        return std::unexpected(written.error());
                    }
                }
                catch (const std::future_error&)
                {
                    // Same "session torn down mid-flight" translation as
                    // queue_message()'s own catch block above.
                    return std::unexpected(Error{
                        .code = 0,
                        .message = "AgentSessionRegistry::requeue_pending: session `" + session_id
                            + "` was torn down before its message could be delivered"});
                }
                continue;
            }
            if (write_now)
            {
                // In-memory mode only, with the adapter's encode_message()
                // applied.
                if (auto written = write_queued_message(*session->process, *session->harness, line); !written)
                {
                    return std::unexpected(written.error());
                }
                continue;
            }
            // Same never-overtake backlog flush as
            // deliver_ordinary(); no I/O when nothing is due.
            (void)flush_due_backlog(session_id, session, "requeue");
        }
        return {};
    }

    void AgentSessionRegistry::enter_wait(const std::string& session_id, std::chrono::system_clock::time_point deadline)
    {
        // Pin the
        // Session (same shape every other method in this
        // class uses), release mutex_ BEFORE reaching FollowUpQueue below:
        // drain_text_only() is a write_queue.submit(...).get() in durable
        // mode, and this class's own top-of-file rule is unconditional —
        // never call it while holding mutex_.
        std::shared_ptr<Session> session;
        {
            auto lock = lock_sessions_mutex();
            // Idempotent (this method's own header comment):
            // insert_or_assign, not try_emplace — a retried/duplicate
            // registration for the same id overwrites started_at/deadline
            // but keeps whatever was already pending_messages (a
            // WaitState default-constructs an empty deque, and
            // insert_or_assign only replaces the mapped value as a whole
            // — constructing a FRESH WaitState here would silently drop
            // anything already stashed between an earlier enter_wait and
            // this one, which never happens in the one real call site
            // today but costs nothing to get right).
            auto it = waiting_.find(session_id);
            if (it != waiting_.end())
            {
                it->second.started_at = std::chrono::system_clock::now();
                it->second.deadline = deadline;
                it->second.last_poll_at = wait_clock_now_locked();
            }
            else
            {
                waiting_.emplace(session_id,
                    WaitState{.started_at = std::chrono::system_clock::now(), .deadline = deadline, .last_poll_at = wait_clock_now_locked()});
            }
            auto session_it = sessions_.find(session_id);
            if (session_it != sessions_.end())
            {
                session = session_it->second;
            }
        }
        if (!session)
        {
            // Unknown to THIS registry's own sessions_ (e.g. the
            // proxy-side of a nested session, whose real Session/
            // FollowUpQueue live in the daemon's own registry instead —
            // see AgentSessionRegistry.hpp's own file comment on
            // waiting_ being a separate map from sessions_ for exactly
            // this reason) — nothing local to drain, wait_status/
            // take_wait_messages already work fine for a proxied window
            // registered purely through this map.
            return;
        }

        // A message already sitting in
        // FollowUpQueue when this wait window opens — queued mid-turn,
        // before this call even started — would otherwise wait for an
        // ordinary note_output() turn-boundary flush that may be up to
        // kWaitMaxTimeoutSec (ToolsOrchestrator.cpp) away, since the
        // harness is blocked inside this very tool call, still the SAME
        // ongoing turn note_output() is watching for the end of. Drain
        // it now instead, so the wait loop's very first poll tick
        // already sees it via take_wait_messages(). FollowUpQueue::
        // drain_for_wait() itself removes what it returns from the
        // mailbox in the SAME job it reads from — calling this twice for
        // the same session (enter_wait() is idempotent, and the one real
        // caller, WaitRegistrationGuard, only ever calls it once per
        // wait() invocation, but a caller that pre-stages a wait window
        // and then lets the real `wait` handler call this again is
        // exactly what several existing tests do) is naturally safe:
        // the second call simply finds nothing left.
        //
        // image-bearing messages
        // are drained too (they used to stay queued for the turn boundary a
        // lead looping on wait never reaches) -- their images are written to
        // files (no lock held) and the window entry names them, exactly as
        // queue_message() does for a message that arrives during the wait.
        // One whose files cannot be written goes back, stored body byte for
        // byte, to the front of the FollowUpQueue (next turn, real images).
        auto drained = session->follow_ups.drain_for_wait();
        if (drained.empty())
        {
            return;
        }

        std::filesystem::path attachments_root;
        {
            auto lock = lock_sessions_mutex();
            attachments_root = wait_attachments_root_locked();
        }
        std::deque<WaitMessage> wrapped;
        std::vector<std::string> undeliverable;
        for (auto& entry : drained)
        {
            if (entry.message.images.empty())
            {
                wrapped.push_back(WaitMessage{.text = std::move(entry.message.text), .attachments = {}});
                continue;
            }
            auto saved = save_wait_attachments(attachments_root, session_id, entry.message.images);
            if (!saved)
            {
                write_registry_log("wait-attachments-save-failed session=" + session_id + " site=enter-wait message=" + saved.error().message);
                undeliverable.push_back(entry.stored);
                continue;
            }
            wrapped.push_back(make_attachment_wait_message(std::move(entry.message.text), *saved, MessageOrigin{}));
        }

        bool stashed = false;
        {
            auto lock = lock_sessions_mutex();
            auto it = waiting_.find(session_id);
            if (it != waiting_.end())
            {
                // Queued-before-wait messages come FIRST: inserted at the
                // FRONT, in their own original (oldest-first) order, ahead
                // of anything a concurrent queue_message() interrupt-and-
                // send call might already have pushed onto the BACK of
                // pending_messages in the narrow gap between this
                // method's own two locked sections above (that message
                // was, by definition, sent AFTER this wait window already
                // existed).
                it->second.pending_messages.insert(
                    it->second.pending_messages.begin(), std::make_move_iterator(wrapped.begin()),
                    std::make_move_iterator(wrapped.end()));
                stashed = true;
            }
        }
        if (!stashed)
        {
            // The wait window closed (exit_wait()) in the gap between
            // draining these out of FollowUpQueue and stashing them here
            // — only reachable via two concurrent wait() calls racing on
            // the SAME session_id, one exiting mid-drain of the other.
            // Put them ALL back rather than silently losing them (same
            // "requeue rather than drop" precedent drain_follow_ups()'s
            // own partial-flush case already sets below) — each one's own
            // stored body, byte for byte, in the original order (images
            // included: a file written above is simply unused).
            std::vector<std::string> stored;
            stored.reserve(drained.size());
            for (auto& entry : drained)
            {
                stored.push_back(std::move(entry.stored));
            }
            session->follow_ups.requeue_front(std::move(stored));
            return;
        }
        if (!undeliverable.empty())
        {
            session->follow_ups.requeue_front(std::move(undeliverable));
        }
    }

    void AgentSessionRegistry::set_wait_clock_for_test(WaitClock clock)
    {
        auto lock = lock_sessions_mutex();
        wait_clock_ = std::move(clock);
    }

    std::chrono::steady_clock::time_point AgentSessionRegistry::wait_clock_now_locked() const
    {
        return wait_clock_ ? wait_clock_() : std::chrono::steady_clock::now();
    }

    void AgentSessionRegistry::set_wait_attachments_root(std::filesystem::path root)
    {
        auto lock = lock_sessions_mutex();
        wait_attachments_root_ = std::move(root);
    }

    std::filesystem::path AgentSessionRegistry::wait_attachments_root_locked() const
    {
        // Resolving the default reads two environment variables, no file
        // I/O -- fine under mutex_.
        return wait_attachments_root_.empty() ? wait_attachments_root() : wait_attachments_root_;
    }

    std::vector<std::string> AgentSessionRegistry::exit_wait(const std::string& session_id)
    {
        auto lock = lock_sessions_mutex();
        auto it = waiting_.find(session_id);
        if (it == waiting_.end())
        {
            return {};
        }
        // Text only, same as take_wait_messages() below — see this
        // class's own AttachmentSummary/WaitMessage comment (header) for
        // why: this is the rare "wait window closed with something still
        // unclaimed" leftover-redelivery path (the caller re-sends
        // through the ordinary queue_message() path, this method's own
        // header comment), not the wait tool's own JSON result, so there
        // is no consumer here that would use a richer shape.
        std::vector<std::string> leftover;
        leftover.reserve(it->second.pending_messages.size());
        for (auto& message : it->second.pending_messages)
        {
            leftover.push_back(std::move(message.text));
        }
        waiting_.erase(it);
        return leftover;
    }

    std::optional<AgentSessionRegistry::WaitStatus> AgentSessionRegistry::wait_status(const std::string& session_id)
    {
        auto lock = lock_sessions_mutex();
        if (auto it = waiting_.find(session_id); it != waiting_.end())
        {
            return WaitStatus{.started_at = it->second.started_at, .deadline = it->second.deadline};
        }
        // A receipt-publishing (Codex) wait
        // never opens the window above -- show its open registrations
        // instead (earliest start, latest deadline), so the board, the stuck
        // hint and every other "inside orchestrator wait" reader see it the
        // way they saw a Codex wait before tool-wait windows existed.
        auto codex = tool_wait_windows_.find(session_id);
        if (codex == tool_wait_windows_.end() || codex->second.empty())
        {
            return std::nullopt;
        }
        std::optional<WaitStatus> merged;
        for (const auto& entry : codex->second)
        {
            if (!merged)
            {
                merged = entry.second;
                continue;
            }
            merged->started_at = std::min(merged->started_at, entry.second.started_at);
            merged->deadline = std::max(merged->deadline, entry.second.deadline);
        }
        return merged;
    }

    void AgentSessionRegistry::forget_tool_wait_window(const std::string& session_id, std::string_view handle)
    {
        auto lock = lock_sessions_mutex();
        auto it = tool_wait_windows_.find(session_id);
        if (it == tool_wait_windows_.end())
        {
            return;
        }
        it->second.erase(std::string(handle));
        if (it->second.empty())
        {
            tool_wait_windows_.erase(it);
        }
    }

    std::vector<std::string> AgentSessionRegistry::take_wait_messages(const std::string& session_id)
    {
        auto lock = lock_sessions_mutex();
        auto it = waiting_.find(session_id);
        if (it == waiting_.end())
        {
            return {};
        }
        // A poll, empty or not, keeps the window alive.
        it->second.last_poll_at = wait_clock_now_locked();
        if (it->second.pending_messages.empty())
        {
            return {};
        }
        // Text only — see AttachmentSummary/WaitMessage's own header
        // comment (AgentSessionRegistry.hpp) for why this public method
        // keeps its original shape rather than widening: ToolsBuild.cpp's
        // own build-wait interruption path, the cross-daemon proxy wire
        // format, and old already-persisted transcript rows all depend on
        // `messages[]` staying plain strings. take_wait_messages_detailed()
        // below is the additive, richer sibling.
        std::vector<std::string> taken;
        taken.reserve(it->second.pending_messages.size());
        for (auto& message : it->second.pending_messages)
        {
            taken.push_back(std::move(message.text));
        }
        it->second.pending_messages.clear();
        return taken;
    }

    std::vector<AgentSessionRegistry::WaitMessage> AgentSessionRegistry::take_wait_messages_detailed(const std::string& session_id)
    {
        auto lock = lock_sessions_mutex();
        auto it = waiting_.find(session_id);
        if (it == waiting_.end())
        {
            return {};
        }
        // A poll, empty or not, keeps the window alive.
        it->second.last_poll_at = wait_clock_now_locked();
        if (it->second.pending_messages.empty())
        {
            return {};
        }
        std::vector<WaitMessage> taken(
            std::make_move_iterator(it->second.pending_messages.begin()), std::make_move_iterator(it->second.pending_messages.end()));
        it->second.pending_messages.clear();
        return taken;
    }

    // The owner entry points. Pin-then-unlock: mutex_ only for the map
    // lookup + shared_ptr copy; SessionDelivery's work (protocol_dispatch_
    // mutex_, WriteQueue `.get()` calls) runs with mutex_ released.
    namespace
    {
        [[nodiscard]] Error tool_wait_unknown_session(const std::string& session_id)
        {
            return Error{.code = static_cast<int>(AgentSessionRegistry::ToolWaitErrorKind::UnknownSession),
                .message = "Tool-result handoff session `" + session_id + "` is not owned by this registry"};
        }
    } // namespace

    std::expected<std::string, Error> AgentSessionRegistry::open_tool_wait(const std::string& session_id, std::chrono::milliseconds timeout)
    {
        std::shared_ptr<Session> session;
        {
            auto lock = lock_sessions_mutex();
            if (auto it = sessions_.find(session_id); it != sessions_.end())
            {
                session = it->second;
            }
        }
        if (!session)
        {
            return std::unexpected(tool_wait_unknown_session(session_id));
        }
        // The FollowUpQueue's durable mailbox is named by the session id.
        auto opened = session->delivery.open_tool_wait(timeout, session_id);
        if (opened)
        {
            // The board's view (wait_status()), recorded only
            // for a registration that actually exists. mutex_ is taken AFTER
            // SessionDelivery returned -- never around it.
            const auto started_at = std::chrono::system_clock::now();
            auto lock = lock_sessions_mutex();
            // Only while THIS pinned Session is still the one
            // mapped under the id. An erase()/restart() that ran while the
            // SessionDelivery call above was in flight already cleared the
            // id's records; recording now would leave one nothing clears.
            if (auto it = sessions_.find(session_id); it != sessions_.end() && it->second == session)
            {
                tool_wait_windows_[session_id][*opened] = WaitStatus{
                    .started_at = started_at,
                    .deadline = started_at + std::chrono::duration_cast<std::chrono::system_clock::duration>(timeout)};
            }
        }
        return opened;
    }

    std::expected<std::vector<AgentSessionRegistry::ToolWaitReserved>, Error> AgentSessionRegistry::reserve_tool_wait(
        const std::string& session_id, std::string_view handle)
    {
        std::shared_ptr<Session> session;
        {
            auto lock = lock_sessions_mutex();
            if (auto it = sessions_.find(session_id); it != sessions_.end())
            {
                session = it->second;
            }
        }
        if (!session)
        {
            return std::unexpected(tool_wait_unknown_session(session_id));
        }
        return session->delivery.reserve_tool_wait(handle);
    }

    std::expected<std::string, Error> AgentSessionRegistry::prepare_tool_result(
        const std::string& session_id, std::string_view handle, std::string_view result)
    {
        std::shared_ptr<Session> session;
        {
            auto lock = lock_sessions_mutex();
            if (auto it = sessions_.find(session_id); it != sessions_.end())
            {
                session = it->second;
            }
        }
        if (!session)
        {
            return std::unexpected(tool_wait_unknown_session(session_id));
        }
        auto prepared = session->delivery.prepare_tool_result(handle, result);
        if (prepared)
        {
            forget_tool_wait_window(session_id, handle); // The registration was consumed
        }
        return prepared;
    }

    std::expected<void, Error> AgentSessionRegistry::close_tool_wait(const std::string& session_id, std::string_view handle)
    {
        // off the board on every close, whatever the owner
        // answers below -- the waiting call is ending either way.
        forget_tool_wait_window(session_id, handle);
        std::shared_ptr<Session> session;
        {
            auto lock = lock_sessions_mutex();
            if (auto it = sessions_.find(session_id); it != sessions_.end())
            {
                session = it->second;
            }
        }
        if (!session)
        {
            // Nothing of this registration can exist here any more (the
            // session was erased: its worker already released and recovered
            // everything). Closing is idempotent.
            return {};
        }
        return session->delivery.close_tool_wait(handle);
    }

    bool AgentSessionRegistry::has_open_tool_wait(const std::string& session_id)
    {
        std::shared_ptr<Session> session;
        {
            auto lock = lock_sessions_mutex();
            if (auto it = sessions_.find(session_id); it != sessions_.end())
            {
                session = it->second;
            }
        }
        return session && session->delivery.has_open_tool_wait();
    }

    std::expected<std::shared_ptr<SessionHarness>, Error> make_session_harness(
        std::string_view harness_key, std::optional<CodexThreadOptions> codex_options, bool codex_tool_receipts)
    {
        // See the header comment. An empty key is a legacy
        // Claude row (resolve_resume_harness reads it the same way).
        const auto normalized = harness_key.empty() ? std::optional<std::string_view>("claude_code") : normalize_harness_key(harness_key);
        if (!normalized)
        {
            return std::unexpected(Error{.code = 0, .message = "make_session_harness: unknown harness `" + std::string(harness_key) + "`"});
        }
        if (*normalized == "claude_code")
        {
            return std::shared_ptr<SessionHarness>{}; // start()/restart()'s default Claude path, unchanged
        }
        if (*normalized == "codex")
        {
            if (!codex_options || codex_options->cwd.empty() || codex_options->client_version.empty())
            {
                return std::unexpected(
                    Error{.code = 0, .message = "make_session_harness: a codex session needs its working directory and client version"});
            }
            // The receipt server is the managed MCP server's
            // config key, never a per-call value (see the header).
            return std::shared_ptr<SessionHarness>(std::make_shared<CodexSessionHarness>(std::move(*codex_options),
                std::chrono::seconds(30), codex_tool_receipts ? std::string(kKaarneMcpServerName) : std::string()));
        }
        return std::unexpected(
            Error{.code = 0, .message = "make_session_harness: harness `" + std::string(*normalized) + "` has no session adapter"});
    }

    void reset_snapshot_live_sessions_call_count_for_test()
    {
        g_snapshot_live_sessions_call_count_for_test.store(0, std::memory_order_relaxed);
    }

    int snapshot_live_sessions_call_count_for_test()
    {
        return g_snapshot_live_sessions_call_count_for_test.load(std::memory_order_relaxed);
    }
} // namespace kaarne::Orchestrator

namespace kaarne::Orchestrator
{
    // See the header.
    StartupResumeDecision classify_startup_resume(bool enabled, std::string_view harness, std::string_view external_session_id)
    {
        if (!enabled)
        {
            return StartupResumeDecision::Disabled;
        }
        if (external_session_id.empty())
        {
            return StartupResumeDecision::NoExternalSessionId;
        }
        // Empty = a legacy row, which the resume route reopens as Claude.
        if (!harness_has_capability(harness.empty() ? std::string_view("claude_code") : harness, kCapResume))
        {
            return StartupResumeDecision::HarnessHasNoResume;
        }
        return StartupResumeDecision::Resume;
    }

    std::string_view startup_resume_decision_name(StartupResumeDecision decision)
    {
        switch (decision)
        {
        case StartupResumeDecision::Resume:
            return "resume";
        case StartupResumeDecision::Disabled:
            return "disabled";
        case StartupResumeDecision::NoExternalSessionId:
            return "no-external-session-id";
        case StartupResumeDecision::HarnessHasNoResume:
            return "harness-has-no-resume";
        }
        return "unknown";
    }

    std::string startup_resume_note(std::optional<std::int64_t> old_pid)
    {
        return "resumed at startup-reconcile after daemon restart (old pid " + (old_pid ? std::to_string(*old_pid) : std::string("unknown")) +
            " gone)";
    }

    int run_paced_startup_resumes(const std::vector<StartupResumeCandidate>& candidates, int per_second,
        const StartupResumeSleep& sleep_for, const std::function<void(const StartupResumeCandidate&)>& resume_one,
        const std::function<StartupResumeTimePoint()>& now)
    {
        const auto interval = std::chrono::milliseconds(1000 / std::max(1, per_second));
        // Rounded UP and re-checked: a truncated or early-woken wait never
        // lets a resume start before its deadline.
        const auto wait_until = [&](StartupResumeTimePoint deadline) {
            for (auto current = now(); current < deadline; current = now())
            {
                if (!sleep_for(std::chrono::ceil<std::chrono::milliseconds>(deadline - current)))
                {
                    return false;
                }
            }
            return true;
        };
        int resumed = 0;
        auto next = now() + interval;
        for (const auto& candidate : candidates)
        {
            if (!wait_until(next))
            {
                break;
            }
            resume_one(candidate);
            ++resumed;
            next = now() + interval;
        }
        return resumed;
    }

    // See the header.
    StartupAdoptDecision classify_startup_adopt(bool host_identity_matches, AgentHostHello hello, bool attached_pid_alive, bool retried)
    {
        if (!host_identity_matches)
        {
            return StartupAdoptDecision::HostDead;
        }
        switch (hello)
        {
        case AgentHostHello::Welcome: return StartupAdoptDecision::Adopt;
        case AgentHostHello::RefusedAttached:
            return !attached_pid_alive && !retried ? StartupAdoptDecision::RetryAttached : StartupAdoptDecision::AttachedElsewhere;
        case AgentHostHello::RefusedToken:
        case AgentHostHello::RefusedOther:
        case AgentHostHello::Unreachable: return StartupAdoptDecision::ForeignHost;
        }
        return StartupAdoptDecision::ForeignHost;
    }

    std::string_view startup_adopt_decision_name(StartupAdoptDecision decision)
    {
        switch (decision)
        {
        case StartupAdoptDecision::Adopt: return "adopt";
        case StartupAdoptDecision::HostDead: return "host-dead";
        case StartupAdoptDecision::ForeignHost: return "foreign-host";
        case StartupAdoptDecision::RetryAttached: return "retry-attached";
        case StartupAdoptDecision::AttachedElsewhere: return "attached-elsewhere";
        }
        return "unknown";
    }

    std::string startup_adopt_note(long long host_pid, long long child_pid, std::uint64_t replay_bytes)
    {
        return "adopted agent host at startup-reconcile after daemon restart (host pid " + std::to_string(host_pid) + ", child pid " +
            std::to_string(child_pid) + ", replaying " + std::to_string(replay_bytes) + " bytes)";
    }
} // namespace kaarne::Orchestrator
