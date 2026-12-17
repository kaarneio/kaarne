// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// The
// `debug` tool. It exists ONLY in a build configured with
// KAARNE_ENABLE_DEBUG_TOOLS=ON (dev and CI builds; OFF for a release, see
// CMakeLists.txt). With the option OFF, ToolsDebug.cpp is not compiled, the
// Debug tool group is not registered (so `debug` is not in tools/list), and
// every reader of the override (ToolsBuild.cpp) is compiled out behind
// `#if KAARNE_ENABLE_DEBUG_TOOLS`. No other MCP tool schema mentions anything
// set here.
//
//   * ONE public action, `debug action=set key=<k> value=<v>`, checked
//     against a GENERIC allowlist registry: debug_keys() lists every key and
//     the exact values each accepts. Any other key or value is invalid
//     params. To add a test hook later, add a new key here; no other tool
//     changes.
//   * PER SESSION, PER RUN: an OverrideStore holds key -> value per agent
//     session id. It is owned by the Server (one per process) and is the
//     in-process cache. A caller without an agent session (the bare
//     operator) is refused.
//   * PERSISTED FOR THE RUN: `set` also writes
//     the kaarne_meta row `debug.override.<sessionId>.<key>` =
//     {"v":<value>,"os_pid":<the row's os_pid or null>} through the write
//     queue (no schema change). live_override() falls back to that row on a
//     cache miss, so the session's next Kaarne server in the SAME run (same
//     os_pid) reads it back and hydrates its cache. A row counts only while
//     the session is `running` with the same os_pid, and only with a value
//     the allowlist still accepts.
//   * CLEARED WHEN THE SESSION ENDS OR IS RESUMED, on every path:
//       - Server::~Server clears the process's own session's CACHE only. A
//         spawned session's tool calls are all served by its own nested
//         kaarne.exe (KAARNE_AGENT_SESSION_ID, Server::create); the persisted
//         row is deliberately kept, so a restart of that server within the
//         run finds it.
//       - Every read goes through live_override(), and so does every set.
//         It reads the session's agent_session row and erases ALL of that
//         session's cached overrides, and ignores its persisted rows, when
//         the row is gone or no longer `running`, or when the row's os_pid
//         differs from the one recorded when the override was set (a resumed
//         session reuses its id with a new process). The one exception:
//         the daemon's own
//         startup resume after a daemon restart re-keys the session's
//         persisted rows from the dead run's os_pid to the respawned one
//         (Server::run_startup_resumes -> Storage::rekey_debug_override_pid),
//         so the override survives a daemon restart. A user resume or
//         restart never re-keys, so it is not carried over.
//       - Persisted rows are deleted, not only ignored, by `set`: a refused
//         set of a session that is not running deletes that session's rows,
//         and every successful set purges each row whose session is not
//         running or is in another run (purge_stale_persisted_overrides).
//         Until the next set (by any session) a dead session's rows stay
//         behind, unread.
//   * A job reads the override ONCE, when it is created (the build
//     dispatcher). Its snapshot travels with the job: every step, every gate
//     rerun, and a restart reconcile through the row's targets. A later
//     `debug set` never changes a job already created.
//
// LOCK DISCIPLINE: OverrideStore::mutex_ is a leaf lock. Nothing done under
// it calls the database, the write queue, the session registry or any other
// lock. live_override() reads the rows (agent_session and kaarne_meta)
// through the caller's own Database handle with the store unlocked and never
// writes; set's database work (purge + upsert) is one write-queue job,
// waited on under UnlockForSlowIo, touching neither the store nor the
// session registry.

#if KAARNE_ENABLE_DEBUG_TOOLS

#include "kaarne/Error.hpp"
#include "kaarne/Mcp/Server.hpp"

#include <cstdint>
#include <expected>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace kaarne::Storage
{
    class Database;
} // namespace kaarne::Storage

namespace kaarne::Mcp::Tools::Debug
{
    // The one v1 key: the test storage backend of a session's build jobs
    // (ToolsBuildStorage.hpp).
    inline constexpr std::string_view kTestStorageKey = "test_storage";

    struct KeySpec
    {
        std::string_view key;
        std::string_view description;
        std::vector<std::string_view> values; // the exact accepted values
    };

    // The allowlist.
    [[nodiscard]] const std::vector<KeySpec>& debug_keys();
    [[nodiscard]] const KeySpec* find_key(std::string_view key);

    // Which run of a session an override belongs to: the session row's os_pid
    // when it was set (nullopt = the row records none).
    struct Incarnation
    {
        std::optional<std::int64_t> os_pid;
        [[nodiscard]] bool operator==(const Incarnation&) const = default;
    };

    class OverrideStore
    {
    public:
        // Sets `key` for `session_id` in `incarnation`. Overrides recorded for
        // another incarnation of the same id are dropped first. Returns the
        // previous value of `key` in this incarnation (nullopt when none).
        // The caller validates key and value first (find_key).
        std::optional<std::string> set(const std::string& session_id, const Incarnation& incarnation, const std::string& key, const std::string& value);
        // `key` for `session_id`, if it was set in `incarnation`. A
        // different incarnation's overrides are erased and nullopt returned.
        [[nodiscard]] std::optional<std::string> get_live(const std::string& session_id, const Incarnation& incarnation, std::string_view key);
        // Raw reads, for tests and diagnostics (no incarnation check).
        [[nodiscard]] std::optional<std::string> get(const std::string& session_id, std::string_view key) const;
        [[nodiscard]] std::map<std::string, std::string> all_for(const std::string& session_id) const;
        // The session-end cleanup: drops every key of `session_id`, and no
        // other session's. Returns how many keys it removed.
        std::size_t clear_session(const std::string& session_id);
        // The number of sessions that have at least one key set.
        [[nodiscard]] std::size_t session_count() const;

    private:
        struct Entry
        {
            Incarnation incarnation;
            std::map<std::string, std::string, std::less<>> values;
        };
        mutable std::mutex mutex_;
        std::map<std::string, Entry, std::less<>> by_session_;
    };

    // The session's live value of `key`. It reads `session_id`'s
    // agent_session row through `db`. When the row is gone or not `running`,
    // every cached override of the session is erased and nullopt returned;
    // the same happens when the os_pid differs from the one recorded at set.
    // On a cache miss it reads the persisted row (below) and returns and
    // caches its value only when its os_pid matches the running row's and
    // the allowlist accepts the value. Read only. An error is only a failed
    // row read.
    [[nodiscard]] std::expected<std::optional<std::string>, Error> live_override(
        Storage::Database& db, OverrideStore& store, const std::string& session_id, std::string_view key);

    // ---- The persisted copy ----
    // kaarne_meta key "debug.override.<sessionId>.<key>"; value
    // {"v":"<value>","os_pid":<int or null>}.
    inline constexpr std::string_view kPersistedOverridePrefix = "debug.override.";
    [[nodiscard]] std::string persisted_session_prefix(std::string_view session_id); // "debug.override.<sessionId>."
    [[nodiscard]] std::string persisted_override_key(std::string_view session_id, std::string_view key);
    [[nodiscard]] std::string persisted_override_value(std::string_view value, const Incarnation& incarnation);
    struct PersistedOverride
    {
        std::string value;
        Incarnation incarnation;
    };
    // nullopt for anything that is not exactly that shape (bad JSON, `v` not a
    // string, `os_pid` missing or neither an integer nor null).
    [[nodiscard]] std::optional<PersistedOverride> parse_persisted_override(std::string_view text);
    // Deletes every persisted override whose session row is gone or not
    // `running`, whose os_pid differs from the running row's, whose value the
    // allowlist rejects, or whose key or value is malformed. Runs on a
    // writer connection (the write queue). Returns the rows deleted.
    [[nodiscard]] std::expected<int, Error> purge_stale_persisted_overrides(Storage::Database& db);
} // namespace kaarne::Mcp::Tools::Debug

namespace kaarne::Mcp::Tools
{
    // Registered via KAARNE_TOOL_GROUPS ("Debug", appended only when
    // KAARNE_ENABLE_DEBUG_TOOLS is ON).
    void register_debug_tools(std::vector<Server::Tool>& tools);
} // namespace kaarne::Mcp::Tools

#endif // KAARNE_ENABLE_DEBUG_TOOLS
