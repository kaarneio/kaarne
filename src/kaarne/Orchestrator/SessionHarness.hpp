// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// The per-session
// protocol adapter: the interface, interrupt correlation and opt-in
// capability defaults.
//
// The process layer (AgentProcess, ProcessSupervisor.hpp) stays a
// harness-agnostic byte pipe: it writes the frame an adapter hands it,
// forwards every stdout chunk to observe_control_output() on its reader
// thread, and maps the adapter's acknowledgement onto the tip's existing
// InterruptOutcome. Everything protocol-specific -- request ids, frame
// encoding, reply parsing -- lives behind this interface.
//
// Registry wiring: AgentSessionRegistry builds
// ONE adapter per session (start()/restart(), fresh on every restart) and
// shares it between the process reader (observe_control_output, interrupt
// correlation), FollowUpQueue (ready_on_start/observe_output readiness) and
// SessionDelivery (encode_message, delivery_ready/pump_protocol). See
// AgentSessionRegistry.hpp's Session comment for the lock/thread map.

#include "kaarne/DeliveryReceipt.hpp"
#include "kaarne/Error.hpp"
#include "kaarne/Orchestrator/ProcessSupervisor.hpp"
#include "kaarne/Orchestrator/UserMessage.hpp"

#include <chrono>
#include <cstddef>
#include <expected>
#include <future>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace kaarne::Orchestrator
{
    // Error::code of a prepare_delivery
    // refusal that is about THIS message only (e.g. images to an adapter that
    // cannot send them) -- the session is unharmed. The delivery worker drops
    // that one row with a visible transcript line and settles its sender;
    // it never treats the refusal as a transport failure. Negative: disjoint
    // from AgentProcess/Win32 codes and the registry's -9001/-9002.
    inline constexpr int kDeliveryRefusedErrorCode = -9101;

    struct PreparedDelivery
    {
        std::string wire;
        std::string request_id;
        std::string external_session_id;
    };

    struct DeliveryReply
    {
        std::string request_id;
        bool accepted = false;
        std::string turn_id;
    };

    // What the harness said about one protocol interrupt. Tri-state on
    // purpose (never a bool): the process layer treats each differently.
    //   Acknowledged -> InterruptOutcome{ControlRequest};
    //   Rejected     -> an Error, and NEVER the console-helper fallback (the
    //                   harness demonstrably received and understood it);
    //   Unknown      -> transport-uncertain, same as no reply within the
    //                   bound: the caller's InterruptFallback decides.
    enum class InterruptAcknowledgement
    {
        Acknowledged,
        Rejected,
        Unknown,
    };

    struct HarnessInterrupt
    {
        std::string id;
        std::string wire;
        // Becomes ready when observe_control_output() sees the matching
        // reply. The process layer owns the wait bound and calls
        // abandon_interrupt(id) afterwards in every case. A broken promise
        // (an adapter that dropped the request) reads as Unknown.
        std::future<InterruptAcknowledgement> acknowledgement;
    };

    // Maps a finished acknowledgement onto the process-level result:
    // a value for Acknowledged/Rejected, std::nullopt for Unknown (the
    // caller then applies its own fallback policy exactly as for a
    // timeout). Shared by AgentProcess and test ProcessBackends so both
    // sides of the seam map identically.
    [[nodiscard]] std::optional<std::expected<InterruptOutcome, Error>> interrupt_outcome_for(InterruptAcknowledgement acknowledgement);

    // Waits at most `bound` for `request.acknowledgement`; Unknown on
    // timeout or a broken promise. Real time (std::future::wait_for).
    [[nodiscard]] InterruptAcknowledgement await_interrupt_acknowledgement(HarnessInterrupt& request, std::chrono::milliseconds bound);

    // Per-session protocol policy. Implementations synchronize their own
    // mutable state: output observation and message encoding may be called
    // by different threads (the process reader thread calls
    // observe_control_output). These methods must not perform process or
    // storage I/O, must not block, and must not call back into the queue,
    // the registry or the process -- they are leaf calls, safe to make from
    // the reader thread with no other lock held.
    //
    // Startup/control pumping and delivery tracking are opt-in (defaults
    // false). Harness selection, persistent thread binding and transcript
    // projection remain the owner's responsibilities.
    // What a harness session actually runs with,
    // for the session JSON -- the sandbox/approval policy it was started with and
    // the installed CLI version its handshake reported (empty until known).
    struct HarnessLaunchFacts
    {
        std::string approval_policy;
        std::string sandbox;
        std::string cli_version;
    };

    class SessionHarness
    {
    public:
        virtual ~SessionHarness() = default;

        // nullopt = this harness has no such facts (Claude). A leaf call: no I/O,
        // no registry/queue lock, only the adapter's own leaf mutex.
        [[nodiscard]] virtual std::optional<HarnessLaunchFacts> launch_facts() const { return std::nullopt; }

        // True when the queue may send immediately after spawn.
        [[nodiscard]] virtual bool ready_on_start() const = 0;

        // Turns one user message into the opaque body the registry stores
        // (FollowUpQueue / SessionDelivery mailbox rows, peek_queue). Every
        // registry line builder goes through this -- queue_message (thread
        // reply header included in `text`), queue_message_first, the
        // wait-window requeue. Default: the harness-neutral UserMessage
        // envelope (what a Codex adapter stores). The Claude adapter
        // overrides it with today's stream-json line, byte for byte, until
        // a later step flips it behind the downgrade guard. Leaf call: no
        // I/O, no locks beyond the adapter's own.
        [[nodiscard]] virtual std::string store_message(std::string_view text, const std::vector<UserImageAttachment>& images)
        {
            return store_user_message(text, images);
        }

        // Turns one stored queue body into the exact bytes written to stdin.
        // An Error fails that delivery (the stored body is retained, never
        // written raw): an adapter must fail closed on a body it cannot
        // read, e.g. an unknown envelope version.
        [[nodiscard]] virtual std::expected<std::string, Error> encode_message(std::string_view stored) = 0;

        // Opt-in request/response delivery. Claude keeps its write-complete
        // contract. Preparation must not perform I/O: the
        // owner commits the durable attempt before writing and persists the
        // reply before success.
        [[nodiscard]] virtual bool tracks_delivery_outcomes() const { return false; }
        // A message this adapter can never take, judged from
        // the message alone -- the same kDeliveryRefusedErrorCode Error its
        // prepare_delivery would answer, so the registry refuses it to its
        // sender before queueing it anywhere, whatever the turn state. Leaf
        // call: no I/O, no protocol state. Default: nothing refused.
        [[nodiscard]] virtual std::optional<Error> refuses_message(const std::vector<UserImageAttachment>& /*images*/) const
        {
            return std::nullopt;
        }
        [[nodiscard]] virtual std::expected<PreparedDelivery, Error> prepare_delivery(std::string_view)
        {
            return std::unexpected(Error{.code = 0, .message = "This harness does not support delivery acknowledgements"});
        }
        [[nodiscard]] virtual std::vector<DeliveryReply> take_delivery_replies() { return {}; }
        // prepare_delivery plus the
        // daemon's memory context for this turn, which the adapter sends as
        // its own input next to (never inside) the stored text. Default:
        // the context is dropped (a harness Kaarne does not inject for).
        [[nodiscard]] virtual std::expected<PreparedDelivery, Error> prepare_delivery_with_memory(
            std::string_view stored, std::string_view /*memory_context*/)
        {
            return prepare_delivery(stored);
        }

        // The session's own primary
        // thread when Kaarne supplies this harness's memory layer at the
        // delivery boundary (MemoryContextInjection.hpp) -- the key digest's
        // once-per-sitting guard and recall's served ledger use. Empty = Kaarne
        // never injects (Claude: its .claude/settings.json hooks do it; or not
        // ready yet). Leaf call.
        [[nodiscard]] virtual std::string memory_context_thread() const { return {}; }
        // Records the context added to the turn being prepared on the
        // transcript (one note line), so the injection is visible where the
        // turn is read. Leaf call, no I/O. Default: nothing.
        virtual void note_memory_context(std::string_view) {}

        [[nodiscard]] virtual bool tracks_tool_result_receipts() const { return false; }
        [[nodiscard]] virtual std::vector<ToolResultReceiptEvent> take_tool_result_receipts() { return {}; }
        // Snapshot from the owned protocol state, never MCP arguments. Empty
        // outside an active turn or when receipt tracking is unavailable.
        [[nodiscard]] virtual std::optional<ToolResultContext> tool_result_context() const { return std::nullopt; }

        // Zero: no readiness transition. Positive: ready for up to this many
        // queued messages; SIZE_MAX permits the legacy Claude batch. A
        // positive result with no queued input leaves the queue ready for
        // the next send.
        [[nodiscard]] virtual std::size_t observe_output(std::string_view chunk) = 0;

        // Control output, observed directly by the process reader thread,
        // independent of (and never consuming from) destructive
        // read_output() drains. Each chunk arrives exactly once, in order.
        virtual void observe_control_output(std::string_view) {}

        // The bytes the process reader is about to append to
        // the buffer read_output() hands to transcript persistence. Called on
        // the reader thread only, once per stdout chunk in order (no lock
        // held), then once with `final` = true at end of stream. The adapter
        // returns what to persist now: a line-framing adapter may withhold a
        // partial line until its newline arrives (then flushes it at `final`)
        // and may redact secrets. Default: the chunk, unchanged (Claude).
        [[nodiscard]] virtual std::string filter_persisted_output(std::string_view chunk, bool /*final*/)
        {
            return std::string(chunk);
        }

        // newline-terminated stream-json
        // lines (the Claude shapes the transcript, usage ingest and turn
        // counters read: assistant{message.content|usage}, result) the
        // adapter synthesized from protocol output it observed, for a
        // harness whose raw stdout is not itself stream-json. Drained
        // exactly once, in order, by AgentProcess::read_output() after the
        // raw bytes it returns. Leaf call under the adapter's own lock, like
        // every method here. Default: none (Claude's stdout already is
        // stream-json).
        [[nodiscard]] virtual std::string take_transcript_output() { return {}; }

        [[nodiscard]] virtual std::expected<HarnessInterrupt, Error> begin_interrupt()
        {
            return std::unexpected(Error{.code = 0, .message = "This harness does not support protocol interruption"});
        }
        // Idempotent cleanup; late or unsolicited replies must not create state.
        virtual void abandon_interrupt(std::string_view) {}

        // Opt-in delivery-worker pump. Runs off the process reader thread,
        // which only observes incoming bytes. Returned control frames must be
        // written in order before claiming any user input. Time is explicit
        // so deadline behaviour can be tested without sleeping.
        [[nodiscard]] virtual bool pumps_protocol() const { return false; }
        [[nodiscard]] virtual bool delivery_ready() const { return true; }
        [[nodiscard]] virtual std::expected<std::vector<std::string>, Error> pump_protocol(std::chrono::steady_clock::time_point)
        {
            return std::vector<std::string>{};
        }
        virtual void transport_failed(std::string_view) {}
        // Kaarne is about to end this process on
        // purpose (stop, hard kill, a resume's respawn). Called BEFORE the
        // process is closed, so the transport failure it causes is known to
        // be requested. Leaf call; default: nothing to remember.
        virtual void note_stop_requested() {}
    };

    // Always a fresh instance. Never share protocol state across sessions
    // or processes.
    [[nodiscard]] std::shared_ptr<SessionHarness> make_claude_session_harness();
} // namespace kaarne::Orchestrator
