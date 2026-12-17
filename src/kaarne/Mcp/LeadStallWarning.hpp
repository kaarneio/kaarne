// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// "a lead over its
// context threshold with no successor" -- the symptom of a drain-thread hang,
// where a lead sits far over its context threshold for hours and nothing
// tells the operator its rotation has not happened.
//
// The rule READS EXISTING ROW FIELDS ONLY (Storage::list_context_rotation_
// candidates: a RUNNING session over its own profile's threshold; a session
// that rotated is stopped, so "running and over" is exactly "no successor
// took over"). It is raised from the hang watchdog's tick, never from the
// rotation code, because the rotation code is the thing that may be hung.
//
//   - LeadStallTracker is the pure half: first-seen time per lead, the 30 min
//     threshold, and the once-per-episode dedup (an episode ends the moment
//     the session leaves the candidate set -- rotated, exited, or back under
//     its threshold -- so a later episode warns again).
//   - run_lead_stall_check is the DB half: ONE write-queue job (post, never
//     waited on, never stacked) that lists the candidates, evaluates the
//     tracker, raises a kind="lead_no_successor" notification (the operator
//     rail) for each new alert and publishes the lead list to
//     Storage::hang_health(). The dashboard daemon only (every
//     stdio sidecar running its own tracker would raise a notification each
//     for one episode), and at most one active row per session.

#include "kaarne/Storage/HangHealth.hpp"
#include "kaarne/Storage/WriteQueue.hpp"

#include <atomic>
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace kaarne::Mcp
{
    // KAARNE_LEAD_NO_SUCCESSOR_MS; default 30 minutes.
    [[nodiscard]] long long lead_no_successor_threshold_ms();
    // KAARNE_LEAD_STALL_CHECK_MS; default 60 s. How often the watchdog runs the check.
    [[nodiscard]] long long lead_stall_check_interval_ms();

    struct LeadStallCandidate
    {
        std::string session_id;
        std::int64_t workspace_id = 0;
        std::string role;
        std::int64_t context_tokens = 0;
        std::int64_t threshold_tokens = 0;
        bool observer = false; // the profile's lead/observer capability: only leads are warned about
    };

    struct LeadStallEvaluation
    {
        std::vector<Storage::LeadStall> leads; // every lead past the threshold (warned or not)
        std::vector<std::string> to_warn;      // session ids whose warning fires NOW (once per episode)
    };

    class LeadStallTracker
    {
    public:
        // `candidates` = every running session currently over its threshold.
        [[nodiscard]] LeadStallEvaluation evaluate(
            const std::vector<LeadStallCandidate>& candidates, long long now_ms, long long threshold_ms);
        // The warning could not be raised (a failed write): let the next evaluation retry it.
        void unmark_warned(const std::string& session_id);
        [[nodiscard]] std::size_t tracked_for_test() const { return entries_.size(); }

    private:
        struct Entry
        {
            long long first_seen_ms = 0;
            bool warned = false;
        };
        std::map<std::string, Entry> entries_;
    };

    // Shared between the watchdog (which only checks/sets `in_flight` and
    // posts) and the writer-thread job (which owns `tracker`).
    struct LeadStallCheckState
    {
        std::atomic<bool> in_flight{false};
        std::atomic<bool> stopped{false}; // the watchdog exited: a check still queued must not publish stale leads
        LeadStallTracker tracker; // touched only by the posted job (one at a time, guarded by in_flight)
    };

    // Posts ONE check to the writer queue and returns at once; a no-op while
    // the previous one is still outstanding.
    void post_lead_stall_check(Storage::WriteQueue& write_queue, const std::shared_ptr<LeadStallCheckState>& state, long long threshold_ms);

    // The body of the posted job, split out so a test can run it against a
    // real Database directly. Returns the session ids a notification was raised for.
    [[nodiscard]] std::vector<std::string> run_lead_stall_check_on(
        Storage::Database& db, LeadStallTracker& tracker, long long now_ms, long long threshold_ms);
} // namespace kaarne::Mcp
