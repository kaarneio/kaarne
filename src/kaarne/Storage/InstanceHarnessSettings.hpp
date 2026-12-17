// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// The INSTANCE-level harness choice - which harness a launch uses when
// neither the launch request nor the launching profile names one, and the
// `codex_enabled` gate that keeps codex launches refused until an admin
// turns it on. Two rows in kaarne_meta (the instance-wide key/value table
// that already carries schema_version), written only on demand: an absent
// row reads as the shipped default (claude_code / codex disabled), so
// "nothing user-visible changes for Claude users" holds with no seed step
// and no new table.

#include "kaarne/Error.hpp"
#include "kaarne/Storage/Database.hpp"

#include <cstddef>
#include <expected>
#include <optional>
#include <string>

namespace kaarne::Storage
{
    struct InstanceHarnessSettings
    {
        std::string default_harness = "claude_code";
        bool codex_enabled = false;
        // Bind the
        // Codex tool-result receipt observer to the managed MCP server
        // (Orchestrator::kKaarneMcpServerName) for NEWLY built Codex harnesses.
        // A third kaarne_meta row, default OFF until the live `_meta`
        // verification; off = receipt-less Codex, the
        // ordinary wait window. Flipping it never touches a running session;
        // the next launch/resume/respawn re-reads it.
        bool codex_tool_receipts = false;
    };

    [[nodiscard]] std::expected<InstanceHarnessSettings, Error> get_instance_harness_settings(Database& db);

    // Sparse update (nullopt = leave untouched). Refuses an unknown harness
    // key, and the combination default_harness=codex with codex disabled
    // ("codex is not enabled on this instance") - evaluated on the state the
    // update would produce, so enabling and defaulting in one call works and
    // disabling codex while it is the default is refused until the default
    // moves. Stores the normalized key (never the legacy "claude-code").
    // `codex_tool_receipts` is independent of both.
    [[nodiscard]] std::expected<InstanceHarnessSettings, Error> set_instance_harness_settings(Database& db,
        const std::optional<std::string>& default_harness, const std::optional<bool>& codex_enabled,
        const std::optional<bool>& codex_tool_receipts = std::nullopt);

    // The two
    // INSTANCE-level launch caps orchestrator launch/fanout enforce, stored
    // as two more kaarne_meta rows (no schema change) and read at every
    // launch, so a Settings edit applies to the next launch without a
    // restart. An absent row reads as the default; a hand-edited value that
    // is not an integer in range reads as the default too.
    //  - max_running_sessions: agent_session rows with status 'running',
    //    instance-wide, across every workspace (default 16).
    //  - max_children_per_parent: running spawned_by children of ONE lead
    //    (default 8) - fairness inside the instance budget.
    inline constexpr int kDefaultMaxRunningSessions = 16;
    inline constexpr int kDefaultMaxChildrenPerParent = 8;
    inline constexpr int kMinSessionCap = 1;
    inline constexpr int kMaxSessionCap = 128;

    struct InstanceSessionCaps
    {
        int max_running_sessions = kDefaultMaxRunningSessions;
        int max_children_per_parent = kDefaultMaxChildrenPerParent;
    };

    [[nodiscard]] std::expected<InstanceSessionCaps, Error> get_instance_session_caps(Database& db);

    // Sparse update (nullopt = leave untouched). Refuses a value outside
    // [kMinSessionCap, kMaxSessionCap], naming the field and the range;
    // nothing is written when either value is refused.
    [[nodiscard]] std::expected<InstanceSessionCaps, Error> set_instance_session_caps(
        Database& db, const std::optional<int>& max_running_sessions, const std::optional<int>& max_children_per_parent);

    // heartbeat_cache_ttl_seconds: how long the
    // provider's prompt cache outlives a session's last turn on this instance. A
    // wake inside it resumes (the context replays at cache-read prices); outside
    // it the wake is a successor, never a cold replay. One more
    // kaarne_meta row, read at every wake. An absent row, or a stored value that is
    // not a whole number in range, reads as the default. 0 = never resume.
    inline constexpr int kDefaultHeartbeatCacheTtlSeconds = 3600;
    inline constexpr int kMaxHeartbeatCacheTtlSeconds = 86400;

    [[nodiscard]] std::expected<int, Error> get_instance_heartbeat_cache_ttl_seconds(Database& db);

    // Refuses (nothing written) a value outside [0, kMaxHeartbeatCacheTtlSeconds].
    [[nodiscard]] std::expected<int, Error> set_instance_heartbeat_cache_ttl_seconds(Database& db, int seconds);

    // flow_engine_enabled: the daemon's flow engine
    // (Mcp/FlowEngine) advances change rows, sends "OK to merge" and raises flow
    // wakes only while this is on. One more kaarne_meta row, read at every tick;
    // an absent row, or any stored value other than "1", reads as OFF (the engine
    // ships dark: nothing on an instance changes until an admin turns it on).
    [[nodiscard]] std::expected<bool, Error> get_instance_flow_engine_enabled(Database& db);
    [[nodiscard]] std::expected<bool, Error> set_instance_flow_engine_enabled(Database& db, bool enabled);

    // `test_pg_root`: the Postgres installation root a `build action=
    // configure|test|all storage="postgres"` job runs against (<root>/bin/
    // initdb, <root>/bin/postgres, <root>/include/libpq-fe.h). Set in
    // Settings -> Instance, never a tool argument and never in the tree. One
    // more kaarne_meta row (no schema change), read by the build tool for
    // every job, so an edit applies to the next job without a restart. An
    // absent row or an empty value = unset (postgres jobs are refused).
    inline constexpr std::size_t kMaxTestPgRootLength = 1024;

    [[nodiscard]] std::expected<std::string, Error> get_instance_test_pg_root(Database& db);

    // An EMPTY value clears the setting. Refuses (nothing written) a value
    // longer than kMaxTestPgRootLength, one carrying a control character, or
    // one that is not an absolute path. Whether the binaries are actually
    // there is checked per job by the build tool, not here: a root that is
    // briefly unmounted is still a valid setting.
    [[nodiscard]] std::expected<std::string, Error> set_instance_test_pg_root(Database& db, const std::string& root);
} // namespace kaarne::Storage
