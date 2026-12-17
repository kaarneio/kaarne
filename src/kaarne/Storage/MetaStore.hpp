// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// A small public accessor for kaarne_meta (key TEXT PRIMARY KEY, value TEXT),
// the instance-wide key/value table that already carries schema_version, the
// instance settings (InstanceHarnessSettings.cpp, whose own helpers are
// file-local) and the launch-slot reservations (AgentSessionStore.cpp). No
// schema change: the table exists on every backend.
//
// Prefix matching uses substr() rather than LIKE, the same as the launch-slot
// rows: a key containing '_' or '%' never acts as a wildcard.
//
// Writes go through the caller's write path (the WriteQueue in a server);
// these functions only run the statement on the handle they are given.

#include "kaarne/Error.hpp"
#include "kaarne/Storage/Database.hpp"

#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace kaarne::Storage
{
    // The value of `key`, or nullopt when there is no row.
    [[nodiscard]] std::expected<std::optional<std::string>, Error> get_meta(Database& db, std::string_view key);
    // Inserts or replaces the row of `key`.
    [[nodiscard]] std::expected<void, Error> set_meta(Database& db, std::string_view key, std::string_view value);
    // Deletes the row of `key` (none is not an error). Returns the rows deleted (0 or 1).
    [[nodiscard]] std::expected<int, Error> delete_meta(Database& db, std::string_view key);
    // Every (key, value) whose key starts with `prefix`, ordered by key.
    [[nodiscard]] std::expected<std::vector<std::pair<std::string, std::string>>, Error> list_meta_prefix(Database& db, std::string_view prefix);
    // Deletes every row whose key starts with `prefix`. An empty prefix is
    // refused (it would match the whole table, schema_version included).
    // Returns the rows deleted.
    [[nodiscard]] std::expected<int, Error> delete_meta_prefix(Database& db, std::string_view prefix);

    // The debug tool's
    // persisted overrides (Mcp/Tools/ToolsDebug.hpp, debug builds only) are
    // the rows "debug.override.<sessionId>.<key>" = {"v":<value>,"os_pid":<int
    // or null>}, read only for the run whose os_pid they carry. The daemon's
    // startup resume of the SAME session row (Server::run_startup_resumes)
    // moves them to the respawned process: this rewrites "os_pid" from
    // `old_pid` to `new_pid` on every row of `session_id` whose stored os_pid
    // is exactly `old_pid`, keeping every other field. Rows of another
    // session, of another pid, with a null os_pid, a key holding a further
    // '.', or a value that is not such an object are left untouched. Nothing
    // happens when either pid is unknown (nullopt) or both are equal, or for
    // an empty session id. Returns the rows rewritten. A user resume never
    // calls this (its override does not carry over).
    inline constexpr std::string_view kDebugOverrideMetaPrefix = "debug.override."; // == Debug::kPersistedOverridePrefix
    [[nodiscard]] std::expected<int, Error> rekey_debug_override_pid(
        Database& db, std::string_view session_id, std::optional<std::int64_t> old_pid, std::optional<std::int64_t> new_pid);
} // namespace kaarne::Storage
