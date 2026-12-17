// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Storage/AgentProfileStore.hpp"

#include "kaarne/Orchestrator/HarnessRegistry.hpp"
#include "kaarne/Storage/RolePolicyStore.hpp"
#include "kaarne/Storage/Statement.hpp"

namespace kaarne::Storage
{
    namespace
    {
        // A profile write and its role-policy mirror
        // (RolePolicyStore.hpp's sync_*) land together or not at all. A
        // SAVEPOINT nests inside a caller's own transaction or stands alone.
        class ProfileWriteScope
        {
        public:
            static std::expected<ProfileWriteScope, Error> begin(Database& db)
            {
                if (auto r = db.execute("SAVEPOINT agent_profile_write;"); !r)
                {
                    return std::unexpected(r.error());
                }
                return ProfileWriteScope(db);
            }
            ProfileWriteScope(ProfileWriteScope&& other) noexcept : db_(other.db_) { other.db_ = nullptr; }
            ProfileWriteScope(const ProfileWriteScope&) = delete;
            ProfileWriteScope& operator=(const ProfileWriteScope&) = delete;
            ProfileWriteScope& operator=(ProfileWriteScope&&) = delete;
            ~ProfileWriteScope()
            {
                if (db_ != nullptr)
                {
                    (void)db_->execute("ROLLBACK TO agent_profile_write; RELEASE agent_profile_write;");
                }
            }
            [[nodiscard]] std::expected<void, Error> commit()
            {
                auto r = db_->execute("RELEASE agent_profile_write;");
                db_ = nullptr;
                return r;
            }

        private:
            explicit ProfileWriteScope(Database& db) : db_(&db) {}
            Database* db_ = nullptr;
        };

        // Same small per-file helpers every other store in this
        // directory duplicates rather than shares (EndpointStore.cpp's
        // own row_exists/bind_text_or_null/generate_endpoint_id) — five
        // lines apiece isn't worth a shared header.
        [[nodiscard]] std::expected<bool, Error> row_exists(Database& db, const char* sql, std::string_view id)
        {
            auto stmt = Statement::create(db, sql);
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            if (auto r = stmt->bind(1, id); !r)
            {
                return std::unexpected(r.error());
            }
            auto row = stmt->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            return *row;
        }

        [[nodiscard]] std::expected<void, Error> bind_text_or_null(Statement& stmt, int index, std::string_view value)
        {
            if (value.empty())
            {
                return stmt.bind_null(index);
            }
            return stmt.bind(index, value);
        }

        [[nodiscard]] std::expected<void, Error> bind_int_or_null(Statement& stmt, int index, const std::optional<std::int64_t>& value)
        {
            if (!value)
            {
                return stmt.bind_null(index);
            }
            return stmt.bind(index, *value);
        }

        [[nodiscard]] std::expected<std::string, Error> generate_agent_profile_id(Database& db)
        {
            auto stmt = Statement::create(db, "SELECT {NEWID()}");
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            auto row = stmt->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            return stmt->column_text(0);
        }

        [[nodiscard]] AgentProfileRow row_from_statement(Statement& stmt)
        {
            AgentProfileRow row;
            row.profile_id = stmt.column_text(0);
            row.workspace_id = stmt.column_int64(1);
            row.name = stmt.column_text(2);
            row.role = stmt.column_text(3);
            if (!stmt.column_is_null(4))
            {
                row.endpoint_id = stmt.column_text(4);
            }
            if (!stmt.column_is_null(5))
            {
                row.model = stmt.column_text(5);
            }
            if (!stmt.column_is_null(6))
            {
                row.effort = stmt.column_text(6);
            }
            if (!stmt.column_is_null(7))
            {
                row.permission_mode = stmt.column_text(7);
            }
            if (!stmt.column_is_null(8))
            {
                row.system_prompt_append = stmt.column_text(8);
            }
            if (!stmt.column_is_null(9))
            {
                row.allowed_tools_json = stmt.column_text(9);
            }
            row.can_delegate = stmt.column_int64(10) != 0;
            row.can_notify_users = stmt.column_int64(11) != 0;
            row.max_delegation_depth = stmt.column_int64(12);
            if (!stmt.column_is_null(13))
            {
                row.author_id = stmt.column_int64(13);
            }
            row.created_at = stmt.column_text(14);
            row.updated_at = stmt.column_text(15);
            // Appended as the LAST select
            // column rather than interleaved with the pre-existing 0-15
            // indices above, so every prior column index in this function
            // (and every other reader of kAgentProfileSelect) stays
            // untouched by this addition.
            row.enable_permission_prompts = stmt.column_int64(16) != 0;
            // Same "appended as the LAST select column" discipline v63's
            // own comment just above documents, so every prior column
            // index in this function stays untouched by this addition.
            row.can_build_primary_checkout = stmt.column_int64(17) != 0;
            // Same
            // "appended as the LAST select column" discipline v63/v69's
            // own comments above document, so every prior column index in
            // this function stays untouched by this addition.
            row.capability_flags = stmt.column_int64(18);
            // Same "appended as the
            // LAST select columns" discipline as v63/v69/v73 above.
            row.context_mode = stmt.column_text(19);
            row.context_threshold_tokens = stmt.column_int64(20);
            // Appended LAST, same discipline.
            row.default_brief_ref = stmt.column_text(21);
            // Appended LAST, same discipline.
            row.instruction_mode = stmt.column_text(22);
            // Appended LAST,
            // same discipline. NULL = inherit the instance default harness.
            if (!stmt.column_is_null(23))
            {
                row.harness = stmt.column_text(23);
            }
            // Appended LAST, same discipline.
            row.run_max_turns = stmt.column_int64(24);
            row.run_max_minutes = stmt.column_int64(25);
            row.run_max_tokens_w = stmt.column_int64(26);
            row.idle_sleep_minutes = stmt.column_int64(27);
            return row;
        }

        constexpr std::string_view kAgentProfileSelect =
            "SELECT profile_id, workspace_id, name, role, endpoint_id, model, effort, permission_mode, "
            "system_prompt_append, allowed_tools, can_delegate, can_notify_users, max_delegation_depth, author_id, "
            "created_at, updated_at, enable_permission_prompts, can_build_primary_checkout, capability_flags, "
            "context_mode, context_threshold_tokens, default_brief_ref, instruction_mode, harness, "
            "run_max_turns, run_max_minutes, run_max_tokens_w, idle_sleep_minutes "
            "FROM agent_profile ";

        // v58: the roster UI's own select box
        // is 0-5 -- reject anything outside that range at the store
        // boundary rather than trusting every caller (ApiRoutes.cpp,
        // AdminCli.cpp, tests) to have already clamped it, same "no bad
        // data at write time" discipline validate_endpoint_id enforces
        // for endpoint_id just above.
        [[nodiscard]] std::expected<void, Error> validate_max_delegation_depth(std::int64_t depth)
        {
            if (depth < 0 || depth > 5)
            {
                return std::unexpected(
                    Error{.code = 0, .message = "agent_profile.max_delegation_depth must be between 0 and 5"});
            }
            return {};
        }

        [[nodiscard]] std::expected<void, Error> validate_instruction_mode(std::string_view mode)
        {
            if (mode != "replace" && mode != "append")
            {
                return std::unexpected(
                    Error{.code = 0, .message = "agent_profile.instruction_mode must be replace or append"});
            }
            return {};
        }

        // v92: empty = inherit the instance default; otherwise a key the
        // harness registry recognises. The caller (store) persists the
        // NORMALIZED key so a legacy "claude-code" spelling never lands.
        [[nodiscard]] std::expected<std::string, Error> normalize_profile_harness(std::string_view harness)
        {
            if (harness.empty())
            {
                return std::string();
            }
            const auto normalized = Orchestrator::normalize_harness_key(harness);
            if (!normalized)
            {
                return std::unexpected(Error{
                    .code = 0, .message = "agent_profile.harness must be empty (instance default), claude_code or codex"});
            }
            return std::string(*normalized);
        }

        // The schema's own CHECK
        // names the same three modes; refusing here gives a caller-facing
        // message instead of a raw constraint failure. The threshold range
        // is a sanity bound (a threshold under 20K tokens would rotate a
        // session on its first turn; over 2M exceeds every context window).
        [[nodiscard]] std::expected<void, Error> validate_context_settings(
            std::string_view mode, std::int64_t threshold_tokens)
        {
            if (!is_valid_context_mode(mode))
            {
                return std::unexpected(Error{
                    .code = 0, .message = "agent_profile.context_mode must be \"off\", \"rotate\" or \"compact\""});
            }
            if (threshold_tokens < kMinContextThresholdTokens || threshold_tokens > kMaxContextThresholdTokens)
            {
                return std::unexpected(Error{
                    .code = 0,
                    .message = "agent_profile.context_threshold_tokens must be between " + std::to_string(kMinContextThresholdTokens) +
                        " and " + std::to_string(kMaxContextThresholdTokens)});
            }
            return {};
        }

        // 0 = off, never negative, a ceiling against a typo.
        [[nodiscard]] std::expected<void, Error> validate_run_caps(
            std::int64_t turns, std::int64_t minutes, std::int64_t tokens_w, std::int64_t idle_minutes)
        {
            const auto check = [](std::string_view column, std::int64_t value, std::int64_t max) -> std::expected<void, Error> {
                if (value < 0 || value > max)
                {
                    return std::unexpected(Error{
                        .code = 0, .message = "agent_profile." + std::string(column) + " must be between 0 and " + std::to_string(max)});
                }
                return {};
            };
            if (auto r = check("run_max_turns", turns, kMaxRunMaxTurns); !r)
            {
                return r;
            }
            if (auto r = check("run_max_minutes", minutes, kMaxRunMaxMinutes); !r)
            {
                return r;
            }
            if (auto r = check("run_max_tokens_w", tokens_w, kMaxRunMaxTokensW); !r)
            {
                return r;
            }
            return check("idle_sleep_minutes", idle_minutes, kMaxRunMaxMinutes);
        }

        // Shared by create/update: non-empty `endpoint_id` must resolve to
        // a real endpoint row — same "no dangling reference at write
        // time" discipline create_endpoint_preset/set_role_default both
        // already enforce for their own endpoint_id fields.
        [[nodiscard]] std::expected<void, Error> validate_endpoint_id(Database& db, std::string_view endpoint_id)
        {
            if (endpoint_id.empty())
            {
                return {};
            }
            auto exists = row_exists(db, "SELECT 1 FROM endpoint WHERE endpoint_id = ?", endpoint_id);
            if (!exists)
            {
                return std::unexpected(exists.error());
            }
            if (!*exists)
            {
                return std::unexpected(
                    Error{.code = 0, .message = "agent_profile: no endpoint \"" + std::string(endpoint_id) + "\""});
            }
            return {};
        }
    } // namespace

    std::expected<std::vector<AgentProfileRow>, Error> list_agent_profiles(Database& db, std::int64_t workspace_id)
    {
        auto stmt = Statement::create(db, std::string(kAgentProfileSelect) + "WHERE workspace_id = ? ORDER BY name");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, workspace_id); !r)
        {
            return std::unexpected(r.error());
        }
        std::vector<AgentProfileRow> out;
        for (;;)
        {
            auto row = stmt->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            if (!*row)
            {
                break;
            }
            out.push_back(row_from_statement(*stmt));
        }
        return out;
    }

    std::expected<std::optional<AgentProfileRow>, Error> get_agent_profile(
        Database& db, std::string_view profile_id, std::int64_t workspace_id)
    {
        auto stmt = Statement::create(db, std::string(kAgentProfileSelect) + "WHERE profile_id = ? AND workspace_id = ?");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, profile_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->bind(2, workspace_id); !r)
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
            return std::optional<AgentProfileRow>{};
        }
        return std::optional<AgentProfileRow>{row_from_statement(*stmt)};
    }

    std::expected<std::optional<AgentProfileRow>, Error> find_agent_profile_by_name(
        Database& db, std::int64_t workspace_id, std::string_view name)
    {
        auto stmt = Statement::create(db, std::string(kAgentProfileSelect) + "WHERE workspace_id = ? AND name = ?");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, workspace_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->bind(2, name); !r)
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
            return std::optional<AgentProfileRow>{};
        }
        return std::optional<AgentProfileRow>{row_from_statement(*stmt)};
    }

    std::expected<std::string, Error> create_agent_profile(
        Database& db, std::int64_t workspace_id, const AgentProfileDraft& draft, const AgentProfileProvenance& provenance)
    {
        if (draft.name.empty())
        {
            return std::unexpected(Error{.code = 0, .message = "an agent profile needs a name"});
        }
        if (draft.role.empty())
        {
            return std::unexpected(Error{.code = 0, .message = "an agent profile needs a role"});
        }
        if (auto validated = validate_endpoint_id(db, draft.endpoint_id); !validated)
        {
            return std::unexpected(validated.error());
        }
        if (auto validated = validate_max_delegation_depth(draft.max_delegation_depth); !validated)
        {
            return std::unexpected(validated.error());
        }
        if (auto validated = validate_context_settings(draft.context_mode, draft.context_threshold_tokens); !validated)
        {
            return std::unexpected(validated.error());
        }
        if (auto validated = validate_run_caps(draft.run_max_turns, draft.run_max_minutes, draft.run_max_tokens_w, draft.idle_sleep_minutes); !validated)
        {
            return std::unexpected(validated.error());
        }
        if (auto validated = validate_instruction_mode(draft.instruction_mode); !validated)
        {
            return std::unexpected(validated.error());
        }
        auto harness = normalize_profile_harness(draft.harness);
        if (!harness)
        {
            return std::unexpected(harness.error());
        }

        auto existing = find_agent_profile_by_name(db, workspace_id, draft.name);
        if (!existing)
        {
            return std::unexpected(existing.error());
        }
        if (existing->has_value())
        {
            return std::unexpected(
                Error{.code = 0, .message = "create_agent_profile: \"" + draft.name + "\" already exists in this workspace"});
        }

        auto profile_id = generate_agent_profile_id(db);
        if (!profile_id)
        {
            return std::unexpected(profile_id.error());
        }

        auto scope = ProfileWriteScope::begin(db);
        if (!scope)
        {
            return std::unexpected(scope.error());
        }
        auto insert = Statement::create(
            db,
            "INSERT INTO agent_profile (profile_id, workspace_id, name, role, endpoint_id, model, effort, "
            "permission_mode, system_prompt_append, allowed_tools, can_delegate, can_notify_users, "
            "max_delegation_depth, author_id, enable_permission_prompts, can_build_primary_checkout, "
            "capability_flags, context_mode, context_threshold_tokens, default_brief_ref, instruction_mode, "
            "harness, run_max_turns, run_max_minutes, run_max_tokens_w, idle_sleep_minutes, created_at, updated_at) "
            "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, {NOW}, {NOW})");
        if (!insert)
        {
            return std::unexpected(insert.error());
        }
        if (auto r = insert->bind(1, *profile_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->bind(2, workspace_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->bind(3, draft.name); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->bind(4, draft.role); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_text_or_null(*insert, 5, draft.endpoint_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_text_or_null(*insert, 6, draft.model); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_text_or_null(*insert, 7, draft.effort); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_text_or_null(*insert, 8, draft.permission_mode); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_text_or_null(*insert, 9, draft.system_prompt_append); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_text_or_null(*insert, 10, draft.allowed_tools_json); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->bind(11, static_cast<std::int64_t>(draft.can_delegate ? 1 : 0)); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->bind(12, static_cast<std::int64_t>(draft.can_notify_users ? 1 : 0)); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->bind(13, draft.max_delegation_depth); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_int_or_null(*insert, 14, provenance.author_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->bind(15, static_cast<std::int64_t>(draft.enable_permission_prompts ? 1 : 0)); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->bind(16, static_cast<std::int64_t>(draft.can_build_primary_checkout ? 1 : 0)); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->bind(17, draft.capability_flags); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->bind(18, draft.context_mode); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->bind(19, draft.context_threshold_tokens); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_text_or_null(*insert, 20, draft.default_brief_ref); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->bind(21, draft.instruction_mode); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_text_or_null(*insert, 22, *harness); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->bind(23, draft.run_max_turns); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->bind(24, draft.run_max_minutes); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->bind(25, draft.run_max_tokens_w); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->bind(26, draft.idle_sleep_minutes); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->step(); !r)
        {
            return std::unexpected(r.error());
        }
        // v98: mirror the new profile as its own policy + default variant.
        auto created = get_agent_profile(db, *profile_id, workspace_id);
        if (!created)
        {
            return std::unexpected(created.error());
        }
        if (created->has_value())
        {
            (*created)->author_id = provenance.author_id;
            if (auto synced = sync_policy_for_created_profile(db, **created); !synced)
            {
                return std::unexpected(synced.error());
            }
        }
        if (auto r = scope->commit(); !r)
        {
            return std::unexpected(r.error());
        }
        return *profile_id;
    }

    std::expected<bool, Error> update_agent_profile(
        Database& db, std::string_view profile_id, std::int64_t workspace_id, const AgentProfileUpdate& update)
    {
        auto existing = get_agent_profile(db, profile_id, workspace_id);
        if (!existing)
        {
            return std::unexpected(existing.error());
        }
        if (!existing->has_value())
        {
            return false;
        }

        if (update.name && update.name->empty())
        {
            return std::unexpected(Error{.code = 0, .message = "an agent profile needs a name"});
        }
        if (update.role && update.role->empty())
        {
            return std::unexpected(Error{.code = 0, .message = "an agent profile needs a role"});
        }
        if (update.endpoint_id)
        {
            if (auto validated = validate_endpoint_id(db, *update.endpoint_id); !validated)
            {
                return std::unexpected(validated.error());
            }
        }
        if (update.max_delegation_depth)
        {
            if (auto validated = validate_max_delegation_depth(*update.max_delegation_depth); !validated)
            {
                return std::unexpected(validated.error());
            }
        }
        if (update.name && *update.name != (*existing)->name)
        {
            auto dup = find_agent_profile_by_name(db, workspace_id, *update.name);
            if (!dup)
            {
                return std::unexpected(dup.error());
            }
            if (dup->has_value())
            {
                return std::unexpected(Error{
                    .code = 0, .message = "update_agent_profile: \"" + *update.name + "\" already exists in this workspace"});
            }
        }

        const AgentProfileRow& current = **existing;
        auto pick = [](const std::optional<std::string>& next, const std::string& prior) { return next.value_or(prior); };
        const bool can_delegate = update.can_delegate.value_or(current.can_delegate);
        const bool can_notify_users = update.can_notify_users.value_or(current.can_notify_users);
        const std::int64_t max_delegation_depth = update.max_delegation_depth.value_or(current.max_delegation_depth);
        const bool enable_permission_prompts = update.enable_permission_prompts.value_or(current.enable_permission_prompts);
        const bool can_build_primary_checkout = update.can_build_primary_checkout.value_or(current.can_build_primary_checkout);
        const std::int64_t capability_flags = update.capability_flags.value_or(current.capability_flags);
        const std::string instruction_mode = update.instruction_mode.value_or(current.instruction_mode);
        if (auto validated = validate_instruction_mode(instruction_mode); !validated)
        {
            return std::unexpected(validated.error());
        }
        auto harness = normalize_profile_harness(update.harness.value_or(current.harness));
        if (!harness)
        {
            return std::unexpected(harness.error());
        }
        const std::string context_mode = update.context_mode.value_or(current.context_mode);
        const std::int64_t context_threshold_tokens = update.context_threshold_tokens.value_or(current.context_threshold_tokens);
        if (auto validated = validate_context_settings(context_mode, context_threshold_tokens); !validated)
        {
            return std::unexpected(validated.error());
        }
        const std::int64_t run_max_turns = update.run_max_turns.value_or(current.run_max_turns);
        const std::int64_t run_max_minutes = update.run_max_minutes.value_or(current.run_max_minutes);
        const std::int64_t run_max_tokens_w = update.run_max_tokens_w.value_or(current.run_max_tokens_w);
        const std::int64_t idle_sleep_minutes = update.idle_sleep_minutes.value_or(current.idle_sleep_minutes);
        if (auto validated = validate_run_caps(run_max_turns, run_max_minutes, run_max_tokens_w, idle_sleep_minutes); !validated)
        {
            return std::unexpected(validated.error());
        }

        auto scope = ProfileWriteScope::begin(db);
        if (!scope)
        {
            return std::unexpected(scope.error());
        }
        auto stmt = Statement::create(
            db,
            "UPDATE agent_profile SET name = ?, role = ?, endpoint_id = ?, model = ?, effort = ?, permission_mode = ?, "
            "system_prompt_append = ?, allowed_tools = ?, can_delegate = ?, can_notify_users = ?, "
            "max_delegation_depth = ?, enable_permission_prompts = ?, can_build_primary_checkout = ?, "
            "capability_flags = ?, context_mode = ?, context_threshold_tokens = ?, default_brief_ref = ?, "
            "instruction_mode = ?, harness = ?, run_max_turns = ?, run_max_minutes = ?, run_max_tokens_w = ?, "
            "idle_sleep_minutes = ?, updated_at = {NOW} "
            "WHERE profile_id = ? AND workspace_id = ?");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, pick(update.name, current.name)); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->bind(2, pick(update.role, current.role)); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_text_or_null(*stmt, 3, pick(update.endpoint_id, current.endpoint_id)); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_text_or_null(*stmt, 4, pick(update.model, current.model)); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_text_or_null(*stmt, 5, pick(update.effort, current.effort)); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_text_or_null(*stmt, 6, pick(update.permission_mode, current.permission_mode)); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_text_or_null(*stmt, 7, pick(update.system_prompt_append, current.system_prompt_append)); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_text_or_null(*stmt, 8, pick(update.allowed_tools_json, current.allowed_tools_json)); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->bind(9, static_cast<std::int64_t>(can_delegate ? 1 : 0)); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->bind(10, static_cast<std::int64_t>(can_notify_users ? 1 : 0)); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->bind(11, max_delegation_depth); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->bind(12, static_cast<std::int64_t>(enable_permission_prompts ? 1 : 0)); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->bind(13, static_cast<std::int64_t>(can_build_primary_checkout ? 1 : 0)); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->bind(14, capability_flags); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->bind(15, context_mode); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->bind(16, context_threshold_tokens); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_text_or_null(*stmt, 17, pick(update.default_brief_ref, current.default_brief_ref)); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->bind(18, instruction_mode); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_text_or_null(*stmt, 19, *harness); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->bind(20, run_max_turns); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->bind(21, run_max_minutes); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->bind(22, run_max_tokens_w); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->bind(23, idle_sleep_minutes); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->bind(24, profile_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->bind(25, workspace_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->step(); !r)
        {
            return std::unexpected(r.error());
        }
        // v98: a P-field change is a new policy revision, a V-field change a
        // new variant revision; running sessions keep the revisions they were
        // bound to.
        auto after = get_agent_profile(db, profile_id, workspace_id);
        if (!after)
        {
            return std::unexpected(after.error());
        }
        if (after->has_value())
        {
            if (auto synced = sync_policy_for_updated_profile(db, current, **after, update.author_id); !synced)
            {
                return std::unexpected(synced.error());
            }
        }
        if (auto r = scope->commit(); !r)
        {
            return std::unexpected(r.error());
        }
        return true;
    }

    std::expected<bool, Error> delete_agent_profile(Database& db, std::string_view profile_id, std::int64_t workspace_id)
    {
        auto exists = get_agent_profile(db, profile_id, workspace_id);
        if (!exists)
        {
            return std::unexpected(exists.error());
        }
        if (!exists->has_value())
        {
            return false;
        }

        auto scope = ProfileWriteScope::begin(db);
        if (!scope)
        {
            return std::unexpected(scope.error());
        }
        // v98: retire the mirrored variant (label freed); its revisions stay
        // for every session bound to them.
        if (auto retired = retire_variant_for_deleted_profile(db, profile_id); !retired)
        {
            return std::unexpected(retired.error());
        }
        auto del = Statement::create(db, "DELETE FROM agent_profile WHERE profile_id = ? AND workspace_id = ?");
        if (!del)
        {
            return std::unexpected(del.error());
        }
        if (auto r = del->bind(1, profile_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = del->bind(2, workspace_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = del->step(); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = scope->commit(); !r)
        {
            return std::unexpected(r.error());
        }
        return true;
    }

    std::expected<std::vector<BoundedRunCandidate>, Error> list_bounded_run_candidates(Database& db)
    {
        auto stmt = Statement::create(
            db,
            "SELECT s.session_id, s.report_seq, s.turn_count, s.usage_turns, s.usage_input_tokens, s.usage_cache_creation_tokens, "
            "s.usage_cache_read_tokens, s.usage_output_tokens, p.run_max_turns, p.run_max_minutes, p.run_max_tokens_w, p.idle_sleep_minutes, "
            "s.org_chart_id, s.org_node "
            "FROM agent_session s "
            "LEFT JOIN legacy_role_alias a ON s.policy_id IS NULL AND a.workspace_id = s.workspace_id AND a.label = s.role "
            "JOIN execution_variant ev ON ev.variant_id = COALESCE(s.variant_id, a.variant_id) "
            "JOIN agent_profile p ON p.profile_id = ev.profile_id "
            "JOIN role_policy_revision pr ON pr.policy_id = COALESCE(s.policy_id, a.policy_id) "
            "AND pr.revision = COALESCE(s.policy_revision, a.policy_revision) "
            "WHERE s.status = 'running' AND s.sleep_requested_at IS NULL AND (pr.capability_bits & ?1) <> 0 "
            "AND s.external_session_id IS NOT NULL AND s.external_session_id <> '' "
            "AND (s.runner IS NULL OR s.runner = '' OR s.runner = 'local') "
            "AND (p.run_max_turns > 0 OR p.run_max_minutes > 0 OR p.run_max_tokens_w > 0 OR p.idle_sleep_minutes > 0 "
            "OR (s.org_chart_id IS NOT NULL AND s.org_node IS NOT NULL AND s.org_node <> 'unassigned')) "
            "ORDER BY s.session_id");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, static_cast<std::int64_t>(kCapabilityContextObserver)); !r)
        {
            return std::unexpected(r.error());
        }
        std::vector<BoundedRunCandidate> out;
        for (;;)
        {
            auto row = stmt->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            if (!*row)
            {
                break;
            }
            out.push_back(BoundedRunCandidate{
                .session_id = stmt->column_text(0),
                .report_seq = stmt->column_int64(1),
                .turn_count = stmt->column_int64(2),
                .usage_turns = stmt->column_int64(3),
                .input_tokens = stmt->column_int64(4),
                .cache_creation_tokens = stmt->column_int64(5),
                .cache_read_tokens = stmt->column_int64(6),
                .output_tokens = stmt->column_int64(7),
                .run_max_turns = stmt->column_int64(8),
                .run_max_minutes = stmt->column_int64(9),
                .run_max_tokens_w = stmt->column_int64(10),
                .idle_sleep_minutes = stmt->column_int64(11),
                .org_chart_id = stmt->column_is_null(12) ? std::nullopt : std::optional<std::int64_t>(stmt->column_int64(12)),
                .org_node = stmt->column_is_null(13) ? std::string() : stmt->column_text(13),
            });
        }
        return out;
    }
} // namespace kaarne::Storage
