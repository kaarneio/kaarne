// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Mcp/Tools/ToolsDebug.hpp"

// See the
// header. This whole file is compiled only when KAARNE_ENABLE_DEBUG_TOOLS is
// ON: CMakeLists.txt drops it from kaarne_mcp's sources otherwise, and the
// guard below keeps a stray compile of it empty.

#if KAARNE_ENABLE_DEBUG_TOOLS

#include "kaarne/Mcp/Error.hpp"
#include "kaarne/Mcp/ToolDeps.hpp"
#include "kaarne/Mcp/Tools/ToolHelpers.hpp"
#include "kaarne/Storage/AgentSessionStore.hpp"
#include "kaarne/Storage/MetaStore.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <string>
#include <utility>

namespace kaarne::Mcp::Tools::Debug
{
    const std::vector<KeySpec>& debug_keys()
    {
        static const std::vector<KeySpec> keys{
            KeySpec{
                .key = kTestStorageKey,
                .description = "the test storage backend of this session's build jobs",
                .values = {"sqlite", "postgres"},
            },
        };
        return keys;
    }

    const KeySpec* find_key(std::string_view key)
    {
        const auto& keys = debug_keys();
        const auto it = std::find_if(keys.begin(), keys.end(), [&](const KeySpec& spec) { return spec.key == key; });
        return it == keys.end() ? nullptr : &*it;
    }

    std::optional<std::string> OverrideStore::set(
        const std::string& session_id, const Incarnation& incarnation, const std::string& key, const std::string& value)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        Entry& entry = by_session_[session_id];
        if (!(entry.incarnation == incarnation))
        {
            entry.values.clear(); // a different run of this id: its overrides ended with it
            entry.incarnation = incarnation;
        }
        std::optional<std::string> previous;
        if (const auto it = entry.values.find(key); it != entry.values.end())
        {
            previous = it->second;
        }
        entry.values[key] = value;
        return previous;
    }

    std::optional<std::string> OverrideStore::get_live(const std::string& session_id, const Incarnation& incarnation, std::string_view key)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto session = by_session_.find(session_id);
        if (session == by_session_.end())
        {
            return std::nullopt;
        }
        if (!(session->second.incarnation == incarnation))
        {
            by_session_.erase(session);
            return std::nullopt;
        }
        const auto it = session->second.values.find(key);
        if (it == session->second.values.end())
        {
            return std::nullopt;
        }
        return it->second;
    }

    std::optional<std::string> OverrideStore::get(const std::string& session_id, std::string_view key) const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto session = by_session_.find(session_id);
        if (session == by_session_.end())
        {
            return std::nullopt;
        }
        const auto it = session->second.values.find(key);
        if (it == session->second.values.end())
        {
            return std::nullopt;
        }
        return it->second;
    }

    std::map<std::string, std::string> OverrideStore::all_for(const std::string& session_id) const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto session = by_session_.find(session_id);
        if (session == by_session_.end())
        {
            return {};
        }
        return {session->second.values.begin(), session->second.values.end()};
    }

    std::size_t OverrideStore::clear_session(const std::string& session_id)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto session = by_session_.find(session_id);
        if (session == by_session_.end())
        {
            return 0;
        }
        const std::size_t removed = session->second.values.size();
        by_session_.erase(session);
        return removed;
    }

    std::size_t OverrideStore::session_count() const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return by_session_.size();
    }

    std::string persisted_session_prefix(std::string_view session_id)
    {
        return std::string(kPersistedOverridePrefix) + std::string(session_id) + ".";
    }

    std::string persisted_override_key(std::string_view session_id, std::string_view key)
    {
        return persisted_session_prefix(session_id) + std::string(key);
    }

    std::string persisted_override_value(std::string_view value, const Incarnation& incarnation)
    {
        return nlohmann::json{
            {"v", value},
            {"os_pid", incarnation.os_pid ? nlohmann::json(*incarnation.os_pid) : nlohmann::json(nullptr)},
        }
            .dump();
    }

    std::optional<PersistedOverride> parse_persisted_override(std::string_view text)
    {
        const auto parsed = nlohmann::json::parse(text, nullptr, /*allow_exceptions=*/false);
        if (parsed.is_discarded() || !parsed.is_object() || !parsed.contains("v") || !parsed.at("v").is_string() || !parsed.contains("os_pid"))
        {
            return std::nullopt;
        }
        const auto& pid = parsed.at("os_pid");
        PersistedOverride out{.value = parsed.at("v").get<std::string>()};
        if (pid.is_number_integer())
        {
            out.incarnation.os_pid = pid.get<std::int64_t>();
        }
        else if (!pid.is_null())
        {
            return std::nullopt;
        }
        return out;
    }

    namespace
    {
        // `value` is one the allowlist accepts for `key`.
        [[nodiscard]] bool value_allowed(std::string_view key, std::string_view value)
        {
            const KeySpec* spec = find_key(key);
            return spec != nullptr && std::find(spec->values.begin(), spec->values.end(), value) != spec->values.end();
        }

        // The session's current run, or nullopt when it has none (no row, or
        // the row is not `running`): the session has ended.
        [[nodiscard]] std::expected<std::optional<Incarnation>, Error> running_incarnation(Storage::Database& db, const std::string& session_id)
        {
            auto row = Storage::get_agent_session(db, session_id);
            if (!row)
            {
                return std::unexpected(row.error());
            }
            if (!row->has_value() || (*row)->status != "running")
            {
                return std::optional<Incarnation>{};
            }
            return std::optional<Incarnation>{Incarnation{.os_pid = (*row)->os_pid}};
        }
    } // namespace

    std::expected<std::optional<std::string>, Error> live_override(
        Storage::Database& db, OverrideStore& store, const std::string& session_id, std::string_view key)
    {
        auto incarnation = running_incarnation(db, session_id); // the row read happens with the store unlocked
        if (!incarnation)
        {
            return std::unexpected(incarnation.error());
        }
        if (!incarnation->has_value())
        {
            (void)store.clear_session(session_id); // the session ended: its overrides end with it
            return std::optional<std::string>{};
        }
        if (auto cached = store.get_live(session_id, **incarnation, key))
        {
            return cached;
        }
        // Cache miss: an earlier process
        // of this same run (the session's previous Kaarne server) may have
        // persisted it. It counts only for the run it was set in, and only
        // with a value the allowlist still accepts; anything else is ignored
        // here (read only -- the next `debug set` purges it).
        auto stored = Storage::get_meta(db, persisted_override_key(session_id, key));
        if (!stored)
        {
            return std::unexpected(stored.error());
        }
        if (!stored->has_value())
        {
            return std::optional<std::string>{};
        }
        const auto persisted = parse_persisted_override(**stored);
        if (!persisted || !(persisted->incarnation == **incarnation) || !value_allowed(key, persisted->value))
        {
            return std::optional<std::string>{};
        }
        (void)store.set(session_id, **incarnation, std::string(key), persisted->value); // hydrate the cache
        return std::optional<std::string>{persisted->value};
    }

    std::expected<int, Error> purge_stale_persisted_overrides(Storage::Database& db)
    {
        auto rows = Storage::list_meta_prefix(db, kPersistedOverridePrefix);
        if (!rows)
        {
            return std::unexpected(rows.error());
        }
        std::map<std::string, std::optional<Incarnation>, std::less<>> runs; // session id -> its running incarnation
        int purged = 0;
        for (const auto& [row_key, row_value] : *rows)
        {
            // "debug.override.<sessionId>.<key>": allowlisted keys hold no '.', so the last '.' ends the id.
            const std::string_view rest = std::string_view(row_key).substr(kPersistedOverridePrefix.size());
            const auto dot = rest.rfind('.');
            bool stale = dot == std::string_view::npos || dot == 0;
            if (!stale)
            {
                const std::string session_id(rest.substr(0, dot));
                auto run = runs.find(session_id);
                if (run == runs.end())
                {
                    auto incarnation = running_incarnation(db, session_id);
                    if (!incarnation)
                    {
                        return std::unexpected(incarnation.error());
                    }
                    run = runs.emplace(session_id, *incarnation).first;
                }
                const auto persisted = parse_persisted_override(row_value);
                stale = !run->second.has_value() || !persisted || !(persisted->incarnation == *run->second) ||
                    !value_allowed(rest.substr(dot + 1), persisted->value);
            }
            if (stale)
            {
                auto deleted = Storage::delete_meta(db, row_key);
                if (!deleted)
                {
                    return std::unexpected(deleted.error());
                }
                purged += *deleted;
            }
        }
        return purged;
    }
} // namespace kaarne::Mcp::Tools::Debug

namespace kaarne::Mcp::Tools
{
    namespace
    {
        [[nodiscard]] std::string allowed_keys_text()
        {
            std::string out;
            for (const auto& spec : Debug::debug_keys())
            {
                out += (out.empty() ? "" : ", ") + std::string(spec.key);
            }
            return out;
        }

        [[nodiscard]] std::string allowed_values_text(const Debug::KeySpec& spec)
        {
            std::string out;
            for (const auto value : spec.values)
            {
                out += (out.empty() ? "\"" : ", \"") + std::string(value) + "\"";
            }
            return out;
        }

        std::expected<nlohmann::json, Error> handle_debug_set(ToolDeps& deps, const nlohmann::json& arguments, const CallContext&)
        {
            // The override is keyed by the calling agent session and read by
            // that session's own build jobs: a caller without one is refused.
            if (!deps.own_agent_session_id || deps.own_agent_session_id->empty())
            {
                return std::unexpected(make_invalid_params(
                    "debug action=\"set\": overrides are per agent session, and this caller has none (KAARNE_AGENT_SESSION_ID is unset)"));
            }
            if (deps.debug_overrides == nullptr)
            {
                return std::unexpected(make_internal_error("debug: no override store is wired into this server"));
            }
            const std::string session_id = *deps.own_agent_session_id;

            if (!arguments.contains("key") || !arguments.at("key").is_string())
            {
                return std::unexpected(make_invalid_params("debug action=\"set\": `key` (a string) is required -- one of: " + allowed_keys_text()));
            }
            const std::string key_name = arguments.at("key").get<std::string>();
            const Debug::KeySpec* key = Debug::find_key(key_name);
            if (key == nullptr)
            {
                return std::unexpected(make_invalid_params("debug: unknown key \"" + key_name + "\" -- allowed keys: " + allowed_keys_text()));
            }
            const bool is_string = arguments.contains("value") && arguments.at("value").is_string();
            const std::string value = is_string ? arguments.at("value").get<std::string>() : std::string{};
            if (!is_string || std::find(key->values.begin(), key->values.end(), value) == key->values.end())
            {
                return std::unexpected(make_invalid_params("debug: key \"" + std::string(key->key) + "\" takes `value` " + allowed_values_text(*key) +
                    (is_string ? " -- not \"" + value + "\"" : std::string(" (a string)"))));
            }

            // Only a RUNNING session may set one, and it is recorded against
            // the session's current run (its row's os_pid).
            auto row = Storage::get_agent_session(deps.db, session_id);
            if (!row)
            {
                return std::unexpected(make_internal_error("debug: could not read the calling session's row: " + row.error().message));
            }
            if (!row->has_value() || (*row)->status != "running")
            {
                (void)deps.debug_overrides->clear_session(session_id);
                {
                    // ...and its persisted copy (best-effort: the refusal stands either way, and a row left
                    // behind is never read while the session is not running).
                    UnlockForSlowIo unlocked(deps.dispatch_mutex_held_by_caller, deps.note_dispatch_unlocked_ms);
                    (void)deps.write_queue
                        .submit([&session_id](Storage::Database& db) {
                            return Storage::delete_meta_prefix(db, Debug::persisted_session_prefix(session_id));
                        })
                        .get();
                }
                return std::unexpected(make_invalid_params("debug action=\"set\": session " + session_id + " is not running (" +
                    (row->has_value() ? "status " + (*row)->status : std::string("no agent_session row yet -- retry once the launch has recorded it")) +
                    ")"));
            }
            // Persisted first, so the
            // session's next Kaarne server in this same run reads it back:
            // kaarne_meta row debug.override.<sessionId>.<key>, tagged with
            // the run's os_pid. The same write job purges every persisted
            // override whose session is not running or is in another run
            // (this session's earlier run included). A failed write stores
            // nothing, in the database or in memory.
            const Debug::Incarnation incarnation{.os_pid = (*row)->os_pid};
            std::expected<std::optional<std::string>, Error> persisted_previous;
            {
                UnlockForSlowIo unlocked(deps.dispatch_mutex_held_by_caller, deps.note_dispatch_unlocked_ms);
                persisted_previous =
                    deps.write_queue
                        .submit([&session_id, key, &value, &incarnation](Storage::Database& db) -> std::expected<std::optional<std::string>, Error> {
                            if (auto purged = Debug::purge_stale_persisted_overrides(db); !purged)
                            {
                                return std::unexpected(purged.error());
                            }
                            const std::string meta_key = Debug::persisted_override_key(session_id, key->key);
                            auto old = Storage::get_meta(db, meta_key); // after the purge: this run's, allowlisted, or none
                            if (!old)
                            {
                                return std::unexpected(old.error());
                            }
                            if (auto written = Storage::set_meta(db, meta_key, Debug::persisted_override_value(value, incarnation)); !written)
                            {
                                return std::unexpected(written.error());
                            }
                            if (old->has_value())
                            {
                                if (const auto parsed = Debug::parse_persisted_override(**old))
                                {
                                    return std::optional<std::string>{parsed->value};
                                }
                            }
                            return std::optional<std::string>{};
                        })
                        .get();
            }
            if (!persisted_previous)
            {
                return std::unexpected(make_internal_error("debug: could not persist the override: " + persisted_previous.error().message));
            }
            auto previous = deps.debug_overrides->set(session_id, incarnation, std::string(key->key), value);
            if (!previous)
            {
                previous = *persisted_previous; // set by an earlier Kaarne server of this run
            }
            nlohmann::json structured{
                {"sessionId", session_id},
                {"key", key->key},
                {"value", value},
                {"previous", previous ? nlohmann::json(*previous) : nlohmann::json(nullptr)},
            };
            return tool_result("debug: " + std::string(key->key) + "=" + value + " for session " + session_id +
                    " (persisted for this run of the session; cleared when it ends or is resumed)",
                std::move(structured));
        }
    } // namespace

    void register_debug_tools(std::vector<Server::Tool>& tools)
    {
        // Contributor, the same floor as `build` test/all: an override only
        // ever changes the calling session's own jobs.
        std::vector<Server::ToolAction> debug_actions{
            Server::ToolAction{.name = "set", .min_role = Storage::Role::Contributor, .handler = handle_debug_set},
        };

        // Deliberately generic: tools/list names no key or value (an unknown
        // key's refusal lists the allowlist), so even a debug build's tool
        // schemas mention no storage backend.
        static constexpr std::string_view description =
            "DEBUG BUILDS ONLY (KAARNE_ENABLE_DEBUG_TOOLS; absent from a release build). Per-session test hooks for the "
            "calling agent session only: persisted for the session's current run (its process), so a restarted Kaarne "
            "server of that run reads them back; cleared when the session ends or is resumed; invisible to every other "
            "session. A job reads them once, when it is created. action=\"set\" (`key`, `value`): sets one "
            "allowlisted key; any other key or value is invalid params (the refusal names what is allowed). A caller "
            "without a running agent session is refused. Roles: Contributor.";

        tools.push_back(Server::Tool{
            .name = "debug",
            .description = description,
            .input_schema = nlohmann::json{
                {"type", "object"},
                {"properties", nlohmann::json{
                    {"action", nlohmann::json{{"type", "string"}, {"enum", nlohmann::json::array({"set"})}}},
                    {"key", nlohmann::json{{"type", "string"}}},
                    {"value", nlohmann::json{{"type", "string"}}},
                }},
                {"required", nlohmann::json::array({"action", "key", "value"})},
            },
            .handler = Server::make_action_dispatcher("debug", debug_actions),
            .min_role = Storage::Role::Contributor,
            .actions = std::move(debug_actions),
        });
    }
} // namespace kaarne::Mcp::Tools

#endif // KAARNE_ENABLE_DEBUG_TOOLS
