// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Storage/InstanceHarnessSettings.hpp"

#include "kaarne/Orchestrator/HarnessRegistry.hpp"
#include "kaarne/Storage/Statement.hpp"
#include "kaarne/Utf8Path.hpp"

#include <charconv>
#include <system_error>

namespace kaarne::Storage
{
    namespace
    {
        constexpr std::string_view kDefaultHarnessKey = "instance.default_harness";
        constexpr std::string_view kCodexEnabledKey = "instance.codex_enabled";
        constexpr std::string_view kCodexToolReceiptsKey = "instance.codex_tool_receipts";
        constexpr std::string_view kMaxRunningSessionsKey = "instance.max_running_sessions";
        constexpr std::string_view kMaxChildrenPerParentKey = "instance.max_children_per_parent";
        constexpr std::string_view kTestPgRootKey = "instance.test_pg_root";
        constexpr std::string_view kHeartbeatCacheTtlKey = "instance.heartbeat_cache_ttl_seconds";
        constexpr std::string_view kFlowEngineEnabledKey = "instance.flow_engine_enabled";

        // A stored cap: a plain decimal integer in range, else the default.
        [[nodiscard]] int parse_cap_or(const std::optional<std::string>& stored, int fallback)
        {
            if (!stored || stored->empty())
            {
                return fallback;
            }
            int value = 0;
            const auto* first = stored->data();
            const auto* last = first + stored->size();
            const auto parsed = std::from_chars(first, last, value);
            if (parsed.ec != std::errc{} || parsed.ptr != last || value < kMinSessionCap || value > kMaxSessionCap)
            {
                return fallback;
            }
            return value;
        }

        [[nodiscard]] std::expected<std::optional<std::string>, Error> read_meta(Database& db, std::string_view key)
        {
            auto stmt = Statement::create(db, "SELECT value FROM kaarne_meta WHERE key = ?");
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            if (auto r = stmt->bind(1, key); !r)
            {
                return std::unexpected(r.error());
            }
            auto row = stmt->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            if (!*row)
            {
                return std::optional<std::string>{};
            }
            return std::optional<std::string>{stmt->column_text(0)};
        }

        [[nodiscard]] std::expected<void, Error> write_meta(Database& db, std::string_view key, std::string_view value)
        {
            auto stmt = Statement::create(
                db,
                "INSERT INTO kaarne_meta (key, value) VALUES (?, ?) ON CONFLICT(key) DO UPDATE SET value = excluded.value");
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            if (auto r = stmt->bind(1, key); !r)
            {
                return r;
            }
            if (auto r = stmt->bind(2, value); !r)
            {
                return r;
            }
            auto stepped = stmt->step();
            if (!stepped)
            {
                return std::unexpected(stepped.error());
            }
            return {};
        }
    } // namespace

    std::expected<InstanceHarnessSettings, Error> get_instance_harness_settings(Database& db)
    {
        InstanceHarnessSettings settings;
        auto default_harness = read_meta(db, kDefaultHarnessKey);
        if (!default_harness)
        {
            return std::unexpected(default_harness.error());
        }
        if (default_harness->has_value())
        {
            // A hand-edited or future value that no longer normalizes reads
            // as the shipped default rather than failing every launch.
            if (const auto normalized = Orchestrator::normalize_harness_key(**default_harness))
            {
                settings.default_harness = std::string(*normalized);
            }
        }
        auto codex_enabled = read_meta(db, kCodexEnabledKey);
        if (!codex_enabled)
        {
            return std::unexpected(codex_enabled.error());
        }
        settings.codex_enabled = codex_enabled->has_value() && **codex_enabled == "1";
        auto codex_tool_receipts = read_meta(db, kCodexToolReceiptsKey);
        if (!codex_tool_receipts)
        {
            return std::unexpected(codex_tool_receipts.error());
        }
        settings.codex_tool_receipts = codex_tool_receipts->has_value() && **codex_tool_receipts == "1";
        return settings;
    }

    std::expected<InstanceHarnessSettings, Error> set_instance_harness_settings(Database& db,
        const std::optional<std::string>& default_harness, const std::optional<bool>& codex_enabled,
        const std::optional<bool>& codex_tool_receipts)
    {
        auto current = get_instance_harness_settings(db);
        if (!current)
        {
            return std::unexpected(current.error());
        }
        InstanceHarnessSettings next = *current;
        if (default_harness)
        {
            const auto normalized = Orchestrator::normalize_harness_key(*default_harness);
            if (!normalized)
            {
                return std::unexpected(Error{.code = 0, .message = "instance default_harness must be claude_code or codex"});
            }
            next.default_harness = std::string(*normalized);
        }
        if (codex_enabled)
        {
            next.codex_enabled = *codex_enabled;
        }
        if (codex_tool_receipts)
        {
            next.codex_tool_receipts = *codex_tool_receipts;
        }
        if (next.default_harness == "codex" && !next.codex_enabled)
        {
            return std::unexpected(Error{.code = 0, .message = "codex is not enabled on this instance"});
        }
        if (default_harness)
        {
            if (auto r = write_meta(db, kDefaultHarnessKey, next.default_harness); !r)
            {
                return std::unexpected(r.error());
            }
        }
        if (codex_enabled)
        {
            if (auto r = write_meta(db, kCodexEnabledKey, next.codex_enabled ? "1" : "0"); !r)
            {
                return std::unexpected(r.error());
            }
        }
        if (codex_tool_receipts)
        {
            if (auto r = write_meta(db, kCodexToolReceiptsKey, next.codex_tool_receipts ? "1" : "0"); !r)
            {
                return std::unexpected(r.error());
            }
        }
        return next;
    }

    std::expected<InstanceSessionCaps, Error> get_instance_session_caps(Database& db)
    {
        InstanceSessionCaps caps;
        auto running = read_meta(db, kMaxRunningSessionsKey);
        if (!running)
        {
            return std::unexpected(running.error());
        }
        caps.max_running_sessions = parse_cap_or(*running, kDefaultMaxRunningSessions);
        auto children = read_meta(db, kMaxChildrenPerParentKey);
        if (!children)
        {
            return std::unexpected(children.error());
        }
        caps.max_children_per_parent = parse_cap_or(*children, kDefaultMaxChildrenPerParent);
        return caps;
    }

    std::expected<InstanceSessionCaps, Error> set_instance_session_caps(
        Database& db, const std::optional<int>& max_running_sessions, const std::optional<int>& max_children_per_parent)
    {
        const auto in_range = [](int value) { return value >= kMinSessionCap && value <= kMaxSessionCap; };
        const std::string range = std::to_string(kMinSessionCap) + "-" + std::to_string(kMaxSessionCap);
        if (max_running_sessions && !in_range(*max_running_sessions))
        {
            return std::unexpected(Error{.code = 0, .message = "max_running_sessions must be a whole number " + range});
        }
        if (max_children_per_parent && !in_range(*max_children_per_parent))
        {
            return std::unexpected(Error{.code = 0, .message = "max_children_per_parent must be a whole number " + range});
        }
        if (max_running_sessions)
        {
            if (auto r = write_meta(db, kMaxRunningSessionsKey, std::to_string(*max_running_sessions)); !r)
            {
                return std::unexpected(r.error());
            }
        }
        if (max_children_per_parent)
        {
            if (auto r = write_meta(db, kMaxChildrenPerParentKey, std::to_string(*max_children_per_parent)); !r)
            {
                return std::unexpected(r.error());
            }
        }
        return get_instance_session_caps(db);
    }

    std::expected<int, Error> get_instance_heartbeat_cache_ttl_seconds(Database& db)
    {
        auto stored = read_meta(db, kHeartbeatCacheTtlKey);
        if (!stored)
        {
            return std::unexpected(stored.error());
        }
        if (!stored->has_value() || (*stored)->empty())
        {
            return kDefaultHeartbeatCacheTtlSeconds;
        }
        int value = 0;
        const auto* first = (*stored)->data();
        const auto* last = first + (*stored)->size();
        const auto [end, ec] = std::from_chars(first, last, value);
        if (ec != std::errc{} || end != last || value < 0 || value > kMaxHeartbeatCacheTtlSeconds)
        {
            return kDefaultHeartbeatCacheTtlSeconds;
        }
        return value;
    }

    std::expected<int, Error> set_instance_heartbeat_cache_ttl_seconds(Database& db, int seconds)
    {
        if (seconds < 0 || seconds > kMaxHeartbeatCacheTtlSeconds)
        {
            return std::unexpected(Error{
                .code = 0, .message = "heartbeat_cache_ttl_seconds must be a whole number 0-" + std::to_string(kMaxHeartbeatCacheTtlSeconds)});
        }
        if (auto r = write_meta(db, kHeartbeatCacheTtlKey, std::to_string(seconds)); !r)
        {
            return std::unexpected(r.error());
        }
        return get_instance_heartbeat_cache_ttl_seconds(db);
    }

    std::expected<bool, Error> get_instance_flow_engine_enabled(Database& db)
    {
        auto stored = read_meta(db, kFlowEngineEnabledKey);
        if (!stored)
        {
            return std::unexpected(stored.error());
        }
        return stored->has_value() && **stored == "1";
    }

    std::expected<bool, Error> set_instance_flow_engine_enabled(Database& db, bool enabled)
    {
        if (auto r = write_meta(db, kFlowEngineEnabledKey, enabled ? "1" : "0"); !r)
        {
            return std::unexpected(r.error());
        }
        return get_instance_flow_engine_enabled(db);
    }

    std::expected<std::string, Error> get_instance_test_pg_root(Database& db)
    {
        auto stored = read_meta(db, kTestPgRootKey);
        if (!stored)
        {
            return std::unexpected(stored.error());
        }
        return stored->value_or(std::string{});
    }

    std::expected<std::string, Error> set_instance_test_pg_root(Database& db, const std::string& root)
    {
        if (root.size() > kMaxTestPgRootLength)
        {
            return std::unexpected(
                Error{.code = 0, .message = "test_pg_root must be at most " + std::to_string(kMaxTestPgRootLength) + " characters"});
        }
        for (const char c : root)
        {
            if (static_cast<unsigned char>(c) < 0x20 || c == 0x7f)
            {
                return std::unexpected(Error{.code = 0, .message = "test_pg_root must not contain control characters or line breaks"});
            }
        }
        if (!root.empty() && !kaarne::path_from_utf8(root).is_absolute())
        {
            return std::unexpected(Error{.code = 0,
                .message = "test_pg_root must be an absolute path (the Postgres installation root holding bin/ and include/), got \"" + root + "\""});
        }
        if (auto r = write_meta(db, kTestPgRootKey, root); !r)
        {
            return std::unexpected(r.error());
        }
        return get_instance_test_pg_root(db);
    }
} // namespace kaarne::Storage
