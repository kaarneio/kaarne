// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// The daemon's hang
// watchdog used to speak only through server.log lines and a minidump. This
// is the in-memory health registry it now ALSO feeds, so GET /api/version
// (public, DB-free) can tell the dashboard "a periodic thread has stalled"
// without anyone reading a log.
//
// Shape (no schema, no DB): the watchdog REPLACES the whole snapshot on every
// tick (Mcp::Server::run_hang_watchdog), so a thread that recovers clears
// within one tick and a healthy daemon reports empty lists. One mutex, held
// only for a copy -- the watchdog must never block on anything the daemon's
// real work holds, and neither must a reader.
//
//   stalls: periodic threads whose last tick is older than their limit, and
//           slow-io spans past budget + escalation (the 10x threshold the
//           watchdog already dumps at). severity "warn" until a stall is
//           past max(limit, escalation), then "critical".
//   leads:  lead sessions over their context threshold with no successor for
//           longer than the rule's threshold (Mcp/LeadStallWarning.hpp).

#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

namespace kaarne::Storage
{
    struct HangStall
    {
        std::string kind;       // "periodic" | "slow-io"
        std::string name;       // periodic: the slot name; slow-io: the span label
        std::string site;       // slow-io: file:line of the unlock window; periodic: ""
        long long age_ms = 0;   // as of the tick that wrote it
        long long limit_ms = 0; // the age beyond which this counts as stalled
        std::string severity;   // "warn" | "critical"
        std::string dump_path;  // the minidump the watchdog wrote for this episode; "" until written
    };

    struct LeadStall
    {
        std::string session_id;
        std::string role;
        std::int64_t context_tokens = 0;
        long long age_ms = 0;  // how long it has been over threshold with no successor
        bool warned = false;   // the operator notification has been raised
    };

    struct HangHealthSnapshot
    {
        std::vector<HangStall> stalls;
        std::vector<LeadStall> leads;
        long long sampled_at_unix_ms = 0; // 0 = the watchdog has not ticked yet
    };

    class HangHealth
    {
    public:
        // Replace the stall list (called by the watchdog every tick).
        void set_stalls(std::vector<HangStall> stalls);
        // Replace the lead list (called by the watchdog's lead check).
        void set_leads(std::vector<LeadStall> leads);
        [[nodiscard]] HangHealthSnapshot snapshot() const;
        // Test hook: back to the pristine, healthy state.
        void clear_for_test();

    private:
        mutable std::mutex mutex_;
        HangHealthSnapshot state_;
    };

    [[nodiscard]] HangHealth& hang_health();
} // namespace kaarne::Storage
