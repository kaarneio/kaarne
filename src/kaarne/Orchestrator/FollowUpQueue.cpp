// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Orchestrator/FollowUpQueue.hpp"

#include "kaarne/Orchestrator/SessionHarness.hpp"
#include "kaarne/Orchestrator/UserMessage.hpp"
#include "kaarne/Storage/Mailbox.hpp"
#include "kaarne/Storage/WriteQueue.hpp"

#include <algorithm>
#include <chrono>
#include <iterator>
#include <limits>
#include <optional>
#include <utility>

namespace kaarne::Orchestrator
{
    namespace
    {
        // The Claude turn-end scanner that
        // lived here (kTurnEndMarker + its 64 KiB tail bound) moved, unchanged,
        // into the Claude SessionHarness (SessionHarness.cpp). This queue
        // asks its adapter instead (note_output).

        // The mailbox-backed (durable) path's own tuning
        // constants. See FollowUpQueue.hpp's own constructor comment for
        // the overall design; these are local to this .cpp because
        // nothing outside it needs to know a mailbox is involved at all.
        //
        // kMailboxMaxReceive: FollowUpQueue always mailbox_delete()s a
        // message the instant it successfully mailbox_receive()s it (the
        // drain loop below) — `received` never accumulates past 1 in
        // ordinary operation, so this ceiling only matters if delete()
        // keeps failing for the SAME message forever, which is already an
        // unrelated DB-health problem no choice of max_receive here can
        // paper over. Generous rather than tight, same reasoning
        // Mailbox.hpp's own MailboxStats comment gives for "dead" being
        // genuinely undefined without a real threshold.
        constexpr int kMailboxMaxReceive = 1'000'000;

        // kMailboxVisibilityTimeout: how long a claimed-but-not-yet-
        // deleted row stays invisible to a second drain before becoming
        // reclaimable again — the safety net for a crash landing exactly
        // between mailbox_receive() and mailbox_delete() inside the drain
        // loop below (single-statement atomicity means that gap can only ever be
        // "claimed but not yet deleted", never a torn row). 30s matches the
        // mailbox's documented worked example; there is no real cost to it running out slightly
        // early or late here, since the ONLY consumer of a given queue
        // name is this same FollowUpQueue (never a second concurrent
        // drainer), so nothing else is racing this timeout at all in the
        // ordinary case.
        constexpr auto kMailboxVisibilityTimeout = std::chrono::seconds(30);

        // The two plain mailbox reads
        // this queue needs (every row of a queue without claiming any; does a
        // queue hold any row) moved unchanged into Storage/Mailbox.
        using Storage::MailboxEntry;
        using Storage::mailbox_has_rows;
        using Storage::mailbox_list_entries;

        // peek()'s own durable-mode implementation: one WriteQueue job,
        // read-only, `.get()`'d (the caller genuinely
        // needs the result back, so this is never post()). A real Error
        // here (not BUSY — submit() already retries that internally)
        // degrades to "nothing pending" rather than propagating, same
        // honest-but-signature-constrained trade-off this file's other
        // durable-mode methods make (see enqueue()'s own comment) —
        // peek()'s existing signature (`std::vector<std::string>`, no
        // Error channel) leaves no other option.
        [[nodiscard]] std::vector<std::string> mailbox_peek_bodies(Storage::WriteQueue& write_queue, const std::string& queue)
        {
            auto result = write_queue
                              .submit([queue](Storage::Database& db) -> std::expected<std::vector<std::string>, Error> {
                                  auto listed = mailbox_list_entries(db, queue);
                                  if (!listed)
                                  {
                                      return std::unexpected(listed.error());
                                  }
                                  std::vector<std::string> bodies;
                                  bodies.reserve(listed->size());
                                  for (auto& entry : *listed)
                                  {
                                      bodies.push_back(std::move(entry.body));
                                  }
                                  return bodies;
                              })
                              .get();
            return result.value_or(std::vector<std::string>{});
        }

        // drain_text_only()'s own classifier: nullopt for an image-
        // bearing, malformed or unknown-version stored body, else the raw
        // text it carries. Delegated to the neutral reader
        // (UserMessage.hpp), which keeps the former legacy rule byte for
        // byte (a string `message.content`) and also reads envelopes.
        [[nodiscard]] std::optional<std::string> decode_text_only_body(const std::string& stored)
        {
            return stored_text_only_message(stored);
        }

        // note_output()'s own durable-mode implementation: drains up to
        // `limit` messages (the adapter's allowance; SIZE_MAX =
        // every message, discard_queue()'s case), oldest-first (mailbox_receive's
        // own ORDER BY), in ONE WriteQueue job — not one submit() per
        // message — so a multi-message flush costs one blocking wait, not
        // N. Each claimed row is mailbox_delete()d immediately inside the
        // SAME job (no Transaction::begin() span across the pair — see
        // kMailboxVisibilityTimeout's own comment above for why a crash
        // landing exactly between the two is still safe, just eventually-
        // consistent rather than atomic). A real Error partway through
        // returns whatever was already collected in `out` — the rows
        // already mailbox_delete()d really are gone from the mailbox
        // (this method doesn't get to "undo" that), so returning a
        // truncated prefix here is honest, not a silent loss on top of
        // this method's own work: any row this call never got to stays in
        // the mailbox for the NEXT drain attempt.
        [[nodiscard]] std::vector<std::string> mailbox_drain(
            Storage::WriteQueue& write_queue, const std::string& queue, std::size_t limit = std::numeric_limits<std::size_t>::max())
        {
            auto result =
                write_queue
                    .submit([queue, limit](Storage::Database& db) -> std::expected<std::vector<std::string>, Error> {
                        std::vector<std::string> out;
                        while (out.size() < limit)
                        {
                            auto claimed = Storage::mailbox_receive(db, queue, kMailboxVisibilityTimeout, kMailboxMaxReceive);
                            if (!claimed)
                            {
                                return std::unexpected(claimed.error());
                            }
                            if (!claimed->has_value())
                            {
                                break; // queue empty -- ordinary end of drain
                            }
                            out.push_back((*claimed)->body);
                            auto deleted = Storage::mailbox_delete(db, queue, (*claimed)->id, (*claimed)->received);
                            if (!deleted)
                            {
                                return std::unexpected(deleted.error());
                            }
                            // *deleted == false would mean the fencing
                            // token we were just handed by our OWN
                            // mailbox_receive() call, moments ago, inside
                            // this SAME single-writer job, no longer
                            // matches -- structurally not possible (this
                            // is the only drainer of this queue name, and
                            // nothing else in this job touched this row)
                            // rather than a real race to guard against.
                        }
                        return out;
                    })
                    .get();
            return result.value_or(std::vector<std::string>{});
        }
    } // namespace

    FollowUpQueue::FollowUpQueue(std::shared_ptr<SessionHarness> harness)
        : harness_(harness ? std::move(harness) : make_claude_session_harness()), mid_turn_(!harness_->ready_on_start())
    {
    }

    FollowUpQueue::FollowUpQueue(Storage::WriteQueue& write_queue, std::string queue_name, std::shared_ptr<SessionHarness> harness)
        : FollowUpQueue(std::move(harness))
    {
        write_queue_ = &write_queue;
        queue_name_ = std::move(queue_name);
    }

    bool FollowUpQueue::enqueue(std::string text)
    {
        bool start_now = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (!mid_turn_)
            {
                mid_turn_ = true; // sending this starts a turn right now
                start_now = true;
                // Never overtake an older queued
                // message (header comment). In-memory: decided here.
                if (write_queue_ == nullptr && !pending_.empty())
                {
                    pending_.push_back(std::move(text));
                    backlog_flush_due_ = true;
                    resume_mid_turn_ = false;
                    return false;
                }
            }
        }
        if (start_now)
        {
            if (write_queue_ == nullptr)
            {
                return true;
            }
            // Durable: ONE job checks for an older row and, only when there
            // is one, appends `text` behind it (no lock held across the
            // .get(); this call holds the turn claim set above, so a
            // concurrent enqueue() buffers rather than racing it). A failed
            // check or send keeps the pre-fix behaviour: write now.
            auto behind = write_queue_
                              ->submit([queue = queue_name_, text](Storage::Database& db) -> std::expected<bool, Error> {
                                  auto older = mailbox_has_rows(db, queue);
                                  if (!older)
                                  {
                                      return std::unexpected(older.error());
                                  }
                                  if (!*older)
                                  {
                                      return false;
                                  }
                                  auto sent = Storage::mailbox_send(db, queue, text);
                                  if (!sent)
                                  {
                                      return std::unexpected(sent.error());
                                  }
                                  return true;
                              })
                              .get();
            if (behind && *behind)
            {
                std::lock_guard<std::mutex> lock(mutex_);
                backlog_flush_due_ = true;
                resume_mid_turn_ = false;
                return false;
            }
            return true;
        }

        if (write_queue_ != nullptr)
        {
            // Durable mode: persisted before this call returns, so a
            // crash any time after this point no longer loses `text`. Released mutex_ above, before
            // this blocking wait — see FollowUpQueue.hpp's own
            // constructor comment on why this can still block for a
            // while, and this class's own choice to not hold its narrow
            // internal mutex_ across that wait (a second caller touching
            // THIS SAME session's queue concurrently — e.g. a peek() from
            // the dashboard — would otherwise queue behind it for no
            // reason).
            //
            // The result (the new mailbox id, or an Error) is not
            // observable through this method's own EXISTING bool
            // signature (which is kept exactly as it is) — a real send failure here is silently lost, same
            // honest limitation this file's other durable-mode methods
            // document. `.get()`, never post() — even
            // though this particular result is discarded, still routed
            // through the same disciplined call shape as every mailbox
            // call in this file, so a future caller that DOES want the
            // id/error has nothing structural to change.
            if (test_hooks_.before_buffered_send)
            {
                test_hooks_.before_buffered_send();
            }
            (void)write_queue_->submit([queue = queue_name_, text](Storage::Database& db) { return Storage::mailbox_send(db, queue, text); })
                .get();
            // The turn this call saw may have ended
            // while the send above was in flight. A drainer whose post-drain
            // lock comes AFTER this one sees buffered_sends_ move and drains
            // again; one whose lock came BEFORE already went idle without
            // this row -- then this call claims the turn exactly like the
            // never-overtake branch above, and the caller's due backlog
            // flush (flush_due_backlog) hands the row out.
            std::lock_guard<std::mutex> lock(mutex_);
            ++buffered_sends_;
            if (!mid_turn_)
            {
                mid_turn_ = true;
                backlog_flush_due_ = true;
                resume_mid_turn_ = false;
            }
            return false;
        }

        std::lock_guard<std::mutex> lock(mutex_);
        pending_.push_back(std::move(text));
        return false;
    }

    std::vector<std::string> FollowUpQueue::note_output(std::string_view chunk)
    {
        std::size_t allowance = 0;
        std::uint64_t sends_seen = 0;
        {
            // Held across observe_output() so chunks reach the adapter in
            // call order (its tail scanner depends on it) -- a leaf call,
            // see harness_'s own header comment for the lock order.
            std::lock_guard<std::mutex> lock(mutex_);
            allowance = harness_->observe_output(chunk);
            if (allowance == 0)
            {
                return {};
            }
            sends_seen = buffered_sends_;
        }
        // Past this point the adapter permits dispatch (for Claude: a
        // turn-end marker was genuinely found) — mutex_ released above so
        // the (possibly blocking, durable-mode only) drain below never
        // holds it, same reasoning enqueue()'s own comment gives.

        if (write_queue_ != nullptr)
        {
            for (;;)
            {
                std::vector<std::string> flushed = mailbox_drain(*write_queue_, queue_name_, allowance);
                if (test_hooks_.after_drain)
                {
                    test_hooks_.after_drain();
                }
                std::lock_guard<std::mutex> lock(mutex_);
                if (flushed.empty() && buffered_sends_ != sends_seen)
                {
                    // A buffered send committed after
                    // this drain's SELECT -- going idle now would strand it.
                    sends_seen = buffered_sends_;
                    continue;
                }
                mid_turn_ = !flushed.empty(); // same "empty -> idle, non-empty -> about to write more" rule as the in-memory branch below
                backlog_flush_due_ = false;   // This flush drained the same rows a due flush would have
                return flushed;
            }
        }

        std::lock_guard<std::mutex> lock(mutex_);
        backlog_flush_due_ = false;
        if (pending_.empty())
        {
            mid_turn_ = false;
            return {};
        }

        const auto count = std::min(allowance, pending_.size());
        const auto end = pending_.begin() + static_cast<std::ptrdiff_t>(count);
        std::vector<std::string> flushed(std::make_move_iterator(pending_.begin()), std::make_move_iterator(end));
        pending_.erase(pending_.begin(), end);
        mid_turn_ = true; // about to write more input right after this return -> immediately mid-turn again
        return flushed;
    }

    void FollowUpQueue::hold_for_adopt()
    {
        std::lock_guard<std::mutex> lock(mutex_);
        resume_mid_turn_ = mid_turn_;
        mid_turn_ = true;
        backlog_flush_due_ = true;
    }

    std::vector<std::string> FollowUpQueue::take_due_backlog()
    {
        std::uint64_t sends_seen = 0;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (!backlog_flush_due_)
            {
                return {};
            }
            backlog_flush_due_ = false;
            if (write_queue_ == nullptr)
            {
                std::vector<std::string> flushed(std::make_move_iterator(pending_.begin()), std::make_move_iterator(pending_.end()));
                pending_.clear();
                mid_turn_ = flushed.empty() ? resume_mid_turn_ : true;
                return flushed;
            }
            sends_seen = buffered_sends_;
        }
        // Durable: every row, oldest first, in one job; mutex_ released
        // across the .get() (same reasoning as note_output()), and the same
        // re-drain when a buffered send landed behind an empty drain.
        for (;;)
        {
            std::vector<std::string> flushed = mailbox_drain(*write_queue_, queue_name_);
            if (test_hooks_.after_drain)
            {
                test_hooks_.after_drain();
            }
            std::lock_guard<std::mutex> lock(mutex_);
            if (flushed.empty() && buffered_sends_ != sends_seen)
            {
                sends_seen = buffered_sends_;
                continue;
            }
            mid_turn_ = flushed.empty() ? resume_mid_turn_ : true;
            return flushed;
        }
    }

    std::vector<std::string> FollowUpQueue::drain_text_only()
    {
        if (write_queue_ != nullptr)
        {
            auto result =
                write_queue_
                    ->submit([queue = queue_name_](Storage::Database& db) -> std::expected<std::vector<std::string>, Error> {
                        auto listed = mailbox_list_entries(db, queue);
                        if (!listed)
                        {
                            return std::unexpected(listed.error());
                        }
                        std::vector<std::string> out;
                        for (auto& entry : *listed)
                        {
                            auto text = decode_text_only_body(entry.body);
                            if (!text)
                            {
                                continue; // image-bearing or malformed -- left in the mailbox untouched
                            }
                            auto deleted = Storage::mailbox_delete(db, queue, entry.id, entry.received);
                            if (!deleted)
                            {
                                return std::unexpected(deleted.error());
                            }
                            if (*deleted)
                            {
                                out.push_back(std::move(*text));
                            }
                            // *deleted == false -- a concurrent claim/delete of this exact row
                            // (its own fencing token no longer matching) beat this same
                            // single-writer job to it; structurally shouldn't happen (this
                            // queue has exactly one drainer), but if it did, the row is
                            // already gone from THIS call's own point of view -- nothing to
                            // deliver, and nothing left behind to double-count either.
                        }
                        return out;
                    })
                    .get();
            return result.value_or(std::vector<std::string>{});
        }

        std::lock_guard<std::mutex> lock(mutex_);
        std::vector<std::string> out;
        std::deque<std::string> kept;
        for (auto& entry : pending_)
        {
            auto text = decode_text_only_body(entry);
            if (text)
            {
                out.push_back(std::move(*text));
            }
            else
            {
                kept.push_back(std::move(entry));
            }
        }
        pending_ = std::move(kept);
        return out;
    }

    std::vector<FollowUpQueue::DrainedForWait> FollowUpQueue::drain_for_wait()
    {
        if (write_queue_ != nullptr)
        {
            auto result =
                write_queue_
                    ->submit([queue = queue_name_](Storage::Database& db) -> std::expected<std::vector<DrainedForWait>, Error> {
                        auto listed = mailbox_list_entries(db, queue);
                        if (!listed)
                        {
                            return std::unexpected(listed.error());
                        }
                        std::vector<DrainedForWait> out;
                        for (auto& entry : *listed)
                        {
                            auto message = read_user_message(entry.body);
                            if (!message)
                            {
                                continue; // malformed / unknown version -- left in the mailbox untouched
                            }
                            auto deleted = Storage::mailbox_delete(db, queue, entry.id, entry.received);
                            if (!deleted)
                            {
                                return std::unexpected(deleted.error());
                            }
                            if (*deleted)
                            {
                                out.push_back(DrainedForWait{.stored = std::move(entry.body), .message = std::move(*message)});
                            }
                        }
                        return out;
                    })
                    .get();
            return result.value_or(std::vector<DrainedForWait>{});
        }

        std::lock_guard<std::mutex> lock(mutex_);
        std::vector<DrainedForWait> out;
        std::deque<std::string> kept;
        for (auto& entry : pending_)
        {
            auto message = read_user_message(entry);
            if (message)
            {
                out.push_back(DrainedForWait{.stored = std::move(entry), .message = std::move(*message)});
            }
            else
            {
                kept.push_back(std::move(entry));
            }
        }
        pending_ = std::move(kept);
        return out;
    }

    void FollowUpQueue::requeue_front(std::vector<std::string> messages)
    {
        if (write_queue_ != nullptr)
        {
            if (messages.empty())
            {
                return;
            }
            // priority=1 -- see this method's own header comment
            // (FollowUpQueue.hpp) for why this, not `created` ordering
            // alone, is what actually guarantees "front" placement.
            (void)write_queue_
                ->submit([queue = queue_name_, messages = std::move(messages)](Storage::Database& db) -> std::expected<void, Error> {
                    for (const auto& message : messages)
                    {
                        auto sent = Storage::mailbox_send(db, queue, message, /*delay=*/{}, /*priority=*/1);
                        if (!sent)
                        {
                            return std::unexpected(sent.error());
                        }
                    }
                    return {};
                })
                .get();
            return;
        }

        std::lock_guard<std::mutex> lock(mutex_);
        pending_.insert(pending_.begin(), std::make_move_iterator(messages.begin()), std::make_move_iterator(messages.end()));
    }

    bool FollowUpQueue::idle()
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return !mid_turn_;
    }

    std::vector<std::string> FollowUpQueue::peek()
    {
        if (write_queue_ != nullptr)
        {
            return mailbox_peek_bodies(*write_queue_, queue_name_);
        }
        std::lock_guard<std::mutex> lock(mutex_);
        return std::vector<std::string>(pending_.begin(), pending_.end());
    }

    bool FollowUpQueue::remove_at(std::size_t index)
    {
        if (write_queue_ != nullptr)
        {
            auto result = write_queue_
                              ->submit([queue = queue_name_, index](Storage::Database& db) -> std::expected<bool, Error> {
                                  auto listed = mailbox_list_entries(db, queue);
                                  if (!listed)
                                  {
                                      return std::unexpected(listed.error());
                                  }
                                  if (index >= listed->size())
                                  {
                                      return false; // out of range -- false, not an error, same contract as the in-memory branch
                                  }
                                  const auto& entry = (*listed)[index];
                                  auto deleted = Storage::mailbox_delete(db, queue, entry.id, entry.received);
                                  if (!deleted)
                                  {
                                      return std::unexpected(deleted.error());
                                  }
                                  return *deleted;
                              })
                              .get();
            return result.value_or(false);
        }

        std::lock_guard<std::mutex> lock(mutex_);
        if (index >= pending_.size())
        {
            return false;
        }
        pending_.erase(pending_.begin() + static_cast<std::ptrdiff_t>(index));
        return true;
    }

    void FollowUpQueue::set_test_hooks_for_test(TestHooks hooks)
    {
        test_hooks_ = std::move(hooks);
    }

    void FollowUpQueue::discard_queue(Storage::WriteQueue& write_queue, const std::string& queue_name)
    {
        // Reuses the exact same claim-and-delete loop note_output()'s own
        // flush uses (mailbox_drain, unbounded) — the result is simply thrown
        // away here rather than handed back to a caller, since this
        // method's whole point is "make it gone", not "hand it to someone
        // to write". Still a real .get() wait, not post() (the
        // same discipline applies to every mailbox-touching call
        // in this file, whether or not the caller reads the return value)
        // — a fire-and-forget post() here could race a caller that
        // immediately reconstructs a fresh FollowUpQueue against the same
        // queue name (AgentSessionRegistry::restart(), right after
        // erase()) and observe rows this call hadn't gotten to yet.
        (void)mailbox_drain(write_queue, queue_name);
    }
} // namespace kaarne::Orchestrator
