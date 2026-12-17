// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// The durable half of per-session process tracking. The live half is each
// AgentProcess's own Job Object (Orchestrator/ProcessSupervisor.hpp,
// AgentProcess::job_members); the drain tick (Tools::drain_and_reap_sessions)
// copies every NEW member it sees into this table, so the record survives
// what the job handle cannot: a respawn (interrupt/resume replaces the
// AgentProcess and its job) and a daemon restart (an unnamed job can never
// be reopened). `stop`/reap then terminate recorded rows that are STILL
// alive with the EXACT recorded start_time (Orchestrator::
// terminate_recorded_processes), and orchestrator(action="processes"/"get")
// read them back.
//
// Identity is (pid, start_time): `start_time` is an OPAQUE per-platform
// identity token stored as INTEGER, never a formatted string, so an
// equality check against a live process's own freshly read token is exact.
// Windows: the raw creation FILETIME (100ns ticks since 1601 UTC), from
// GetProcessTimes. Linux: /proc/PID/stat starttime combined with the boot
// id. A token is never compared across platforms
// (documented, no migration). Rows are insert-once (ON CONFLICT DO NOTHING on the
// (session_id, pid, start_time) key) — a process is recorded the first
// tick it's seen and never rewritten. Deliberately NO foreign key to
// agent_session: a deleted session's orphans must stay attributable (the
// processes view reports them against the gone session id), not vanish
// with the row. Storage stays free of any Orchestrator dependency — this
// row type mirrors Orchestrator::TrackedProcess field-for-field instead of
// including it.

#include "kaarne/Error.hpp"
#include "kaarne/Storage/Database.hpp"

#include <cstdint>
#include <expected>
#include <string>
#include <string_view>
#include <vector>

namespace kaarne::Storage
{
    struct SessionProcessRow
    {
        std::string session_id;
        std::int64_t pid = 0;
        std::int64_t start_time = 0; // opaque per-platform identity token — see this header's own comment
        std::int64_t parent_pid = 0;
        std::string image;           // empty = unknown
        std::string command_line;    // empty = unknown (best-effort)
        std::string first_seen_at;   // datetime('now') at insert
    };

    // Inserts every row not already recorded for (session_id, pid,
    // start_time) — one transaction, idempotent. Rows with pid <= 0 or
    // start_time == 0 (no provable identity) are skipped, never stored:
    // a row without a start time could never pass a kill-time identity
    // check anyway. Returns how many rows were newly inserted.
    [[nodiscard]] std::expected<int, Error> record_session_processes(
        Database& db, std::string_view session_id, const std::vector<SessionProcessRow>& rows);

    // Every row recorded for one session, oldest first.
    [[nodiscard]] std::expected<std::vector<SessionProcessRow>, Error> list_session_processes(
        Database& db, std::string_view session_id);

    // Every row (any session) whose (pid, start_time) matches one of
    // `identities` — how a machine-wide view attributes live processes back
    // to the session that spawned them. Indexed lookups, one per identity.
    struct ProcessIdentityKey
    {
        std::int64_t pid = 0;
        std::int64_t start_time = 0;
    };
    [[nodiscard]] std::expected<std::vector<SessionProcessRow>, Error> find_session_processes_by_identity(
        Database& db, const std::vector<ProcessIdentityKey>& identities);
} // namespace kaarne::Storage
