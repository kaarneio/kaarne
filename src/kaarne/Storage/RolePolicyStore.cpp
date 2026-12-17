// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Brand.hpp"
#include "kaarne/Storage/RolePolicyStore.hpp"

#include "kaarne/Orchestrator/HarnessRegistry.hpp"
#include "kaarne/Orchestrator/PolicyGates.hpp"
#include "kaarne/Platform/PlatformName.hpp"
#include "kaarne/Storage/EndpointStore.hpp"
#include "kaarne/Storage/InstanceHarnessSettings.hpp"
#include "kaarne/Storage/Statement.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <initializer_list>
#include <type_traits>
#include <utility>

namespace kaarne::Storage
{
    namespace
    {
        // One bound SQL argument: NULL, text, or integer. TextOrNull binds an
        // empty string as NULL (the convention every optional text column in
        // these tables follows).
        struct Arg
        {
            enum class Kind
            {
                Null,
                Text,
                Int
            } kind = Kind::Null;
            std::string text;
            std::int64_t number = 0;
        };
        [[nodiscard]] Arg text(std::string_view v)
        {
            return Arg{.kind = Arg::Kind::Text, .text = std::string(v)};
        }
        [[nodiscard]] Arg text_or_null(std::string_view v)
        {
            return v.empty() ? Arg{} : text(v);
        }
        [[nodiscard]] Arg integer(std::int64_t v)
        {
            return Arg{.kind = Arg::Kind::Int, .number = v};
        }
        [[nodiscard]] Arg integer_or_null(const std::optional<std::int64_t>& v)
        {
            return v ? integer(*v) : Arg{};
        }

        [[nodiscard]] std::expected<Statement, Error> prepare(Database& db, std::string_view sql, std::initializer_list<Arg> args)
        {
            auto stmt = Statement::create(db, sql);
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            int index = 1;
            for (const auto& arg : args)
            {
                std::expected<void, Error> bound;
                switch (arg.kind)
                {
                case Arg::Kind::Null:
                    bound = stmt->bind_null(index);
                    break;
                case Arg::Kind::Text:
                    bound = stmt->bind(index, std::string_view(arg.text));
                    break;
                case Arg::Kind::Int:
                    bound = stmt->bind(index, arg.number);
                    break;
                }
                if (!bound)
                {
                    return std::unexpected(bound.error());
                }
                ++index;
            }
            return stmt;
        }

        [[nodiscard]] std::expected<void, Error> exec(Database& db, std::string_view sql, std::initializer_list<Arg> args)
        {
            auto stmt = prepare(db, sql, args);
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            if (auto r = stmt->step(); !r)
            {
                return std::unexpected(r.error());
            }
            return {};
        }

        [[nodiscard]] std::expected<std::int64_t, Error> changes(Database& db)
        {
            return static_cast<std::int64_t>(db.changes());
        }

        [[nodiscard]] std::expected<std::string, Error> new_id(Database& db)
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

        // SAVEPOINT-scoped atomicity that nests inside a caller's own
        // Transaction (BEGIN IMMEDIATE) or stands alone. Rolls back unless
        // release() ran.
        class Savepoint
        {
        public:
            static std::expected<Savepoint, Error> begin(Database& db)
            {
                if (auto r = db.execute("SAVEPOINT role_policy_sync;"); !r)
                {
                    return std::unexpected(r.error());
                }
                return Savepoint(db);
            }
            Savepoint(Savepoint&& other) noexcept : db_(other.db_) { other.db_ = nullptr; }
            Savepoint(const Savepoint&) = delete;
            Savepoint& operator=(const Savepoint&) = delete;
            Savepoint& operator=(Savepoint&&) = delete;
            ~Savepoint()
            {
                if (db_ != nullptr)
                {
                    (void)db_->execute("ROLLBACK TO role_policy_sync; RELEASE role_policy_sync;");
                }
            }
            [[nodiscard]] std::expected<void, Error> release()
            {
                auto r = db_->execute("RELEASE role_policy_sync;");
                db_ = nullptr;
                return r;
            }

        private:
            explicit Savepoint(Database& db) : db_(&db) {}
            Database* db_ = nullptr;
        };

        constexpr std::string_view kPolicySelect =
            "SELECT policy_id, workspace_id, policy_key, display_name, current_revision, created_at, updated_at FROM role_policy ";
        constexpr std::string_view kPolicyRevisionSelect =
            "SELECT policy_id, revision, category, capability_bits, max_delegation_depth, allowed_tools, system_prompt_append, "
            "default_brief_ref, permission_ceiling, author_id, created_at FROM role_policy_revision ";
        constexpr std::string_view kVariantSelect =
            "SELECT variant_id, workspace_id, policy_id, variant_key, label, profile_id, enabled, approved_by, approved_at, "
            "is_default, current_revision, retired_at, created_at, updated_at FROM execution_variant ";
        constexpr std::string_view kVariantRevisionSelect =
            "SELECT variant_id, revision, harness, endpoint_id, model, effort, permission_mode, instruction_mode, "
            "enable_permission_prompts, context_mode, context_threshold_tokens, author_id, created_at FROM execution_variant_revision ";

        [[nodiscard]] std::string text_col(const Statement& s, int i)
        {
            return s.column_is_null(i) ? std::string() : s.column_text(i);
        }
        [[nodiscard]] std::optional<std::int64_t> int_col(const Statement& s, int i)
        {
            return s.column_is_null(i) ? std::nullopt : std::optional<std::int64_t>(s.column_int64(i));
        }

        [[nodiscard]] RolePolicyRow policy_from(const Statement& s)
        {
            return RolePolicyRow{
                .policy_id = s.column_text(0),
                .workspace_id = s.column_int64(1),
                .policy_key = s.column_text(2),
                .display_name = s.column_text(3),
                .current_revision = s.column_int64(4),
                .created_at = s.column_text(5),
                .updated_at = s.column_text(6),
            };
        }
        [[nodiscard]] RolePolicyRevisionRow policy_revision_from(const Statement& s)
        {
            return RolePolicyRevisionRow{
                .policy_id = s.column_text(0),
                .revision = s.column_int64(1),
                .category = text_col(s, 2),
                // Masked on READ too — a hand-edited row cannot grant.
                .capability_bits = s.column_int64(3) & kPolicyDataCapabilityMask,
                .max_delegation_depth = s.column_int64(4),
                .allowed_tools_json = text_col(s, 5),
                .system_prompt_append = text_col(s, 6),
                .default_brief_ref = text_col(s, 7),
                .permission_ceiling = text_col(s, 8),
                .author_id = int_col(s, 9),
                .created_at = s.column_text(10),
            };
        }
        [[nodiscard]] ExecutionVariantRow variant_from(const Statement& s)
        {
            return ExecutionVariantRow{
                .variant_id = s.column_text(0),
                .workspace_id = s.column_int64(1),
                .policy_id = s.column_text(2),
                .variant_key = s.column_text(3),
                .label = s.column_text(4),
                .profile_id = text_col(s, 5),
                .enabled = s.column_int64(6) != 0,
                .approved_by = int_col(s, 7),
                .approved_at = text_col(s, 8),
                .is_default = s.column_int64(9) != 0,
                .current_revision = s.column_int64(10),
                .retired_at = text_col(s, 11),
                .created_at = s.column_text(12),
                .updated_at = s.column_text(13),
            };
        }
        [[nodiscard]] ExecutionVariantRevisionRow variant_revision_from(const Statement& s)
        {
            return ExecutionVariantRevisionRow{
                .variant_id = s.column_text(0),
                .revision = s.column_int64(1),
                .harness = text_col(s, 2),
                .endpoint_id = text_col(s, 3),
                .model = text_col(s, 4),
                .effort = text_col(s, 5),
                .permission_mode = text_col(s, 6),
                .instruction_mode = text_col(s, 7),
                .enable_permission_prompts = s.column_int64(8) != 0,
                .context_mode = text_col(s, 9),
                .context_threshold_tokens = s.column_int64(10),
                .author_id = int_col(s, 11),
                .created_at = s.column_text(12),
            };
        }

        template <typename Row, typename Fn>
        [[nodiscard]] std::expected<std::optional<Row>, Error> one(Database& db, std::string sql, std::initializer_list<Arg> args, Fn from)
        {
            auto stmt = prepare(db, sql, args);
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            auto row = stmt->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            if (!*row)
            {
                return std::optional<Row>{};
            }
            return std::optional<Row>{from(*stmt)};
        }

        template <typename Row, typename Fn>
        [[nodiscard]] std::expected<std::vector<Row>, Error> many(Database& db, std::string sql, std::initializer_list<Arg> args, Fn from)
        {
            auto stmt = prepare(db, sql, args);
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            std::vector<Row> out;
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
                out.push_back(from(*stmt));
            }
            return out;
        }

        // The "why" every policy revision written on this thread carries while a
        // ScopedPolicyChangeSource is alive (RolePolicyStore.hpp). Empty source = the two columns are not named
        // in the INSERT at all, so a pre-v121 migration step that seeds revisions never touches them.
        // Pointers into the live ScopedPolicyChangeSource, never owned
        // strings. MSVC builds a namespace-scope thread_local that needs a dynamic initializer on EVERY thread of
        // the process at thread start (foreign ones too: Winsock's SockAsyncThread) and runs its destructor when
        // that thread exits; one exiting after main() returned -- after exit() deleted the STL's locks -- crashed
        // the `--detach` launcher in the debug runtime's std::string destructor (std::_Lockit, 0xC0000005). Two
        // null pointers are constant-initialized and trivially destructible: nothing to build, nothing to destroy.
        struct PolicyChangeSourceState
        {
            const std::string* source = nullptr; // non-null = a non-empty source is active on this thread
            const std::string* note = nullptr;
        };
        static_assert(std::is_trivially_destructible_v<PolicyChangeSourceState>);
        thread_local PolicyChangeSourceState t_policy_change_source;

        [[nodiscard]] std::expected<void, Error> insert_policy_revision(Database& db, const RolePolicyRevisionRow& r)
        {
            if (t_policy_change_source.source != nullptr)
            {
                return exec(db,
                    "INSERT INTO role_policy_revision (policy_id, revision, category, capability_bits, max_delegation_depth, "
                    "allowed_tools, system_prompt_append, default_brief_ref, permission_ceiling, author_id, created_at, "
                    "change_source, change_note) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, {NOW}, ?, ?)",
                    {text(r.policy_id), integer(r.revision), text(r.category), integer(r.capability_bits & kPolicyDataCapabilityMask),
                        integer(r.max_delegation_depth), text_or_null(r.allowed_tools_json), text_or_null(r.system_prompt_append),
                        text_or_null(r.default_brief_ref), text(r.permission_ceiling), integer_or_null(r.author_id),
                        text(*t_policy_change_source.source), text_or_null(*t_policy_change_source.note)});
            }
            return exec(db,
                "INSERT INTO role_policy_revision (policy_id, revision, category, capability_bits, max_delegation_depth, "
                "allowed_tools, system_prompt_append, default_brief_ref, permission_ceiling, author_id, created_at) "
                "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, {NOW})",
                {text(r.policy_id), integer(r.revision), text(r.category), integer(r.capability_bits & kPolicyDataCapabilityMask),
                    integer(r.max_delegation_depth), text_or_null(r.allowed_tools_json), text_or_null(r.system_prompt_append),
                    text_or_null(r.default_brief_ref), text(r.permission_ceiling), integer_or_null(r.author_id)});
        }

        [[nodiscard]] std::expected<void, Error> insert_variant_revision(Database& db, const ExecutionVariantRevisionRow& r)
        {
            return exec(db,
                "INSERT INTO execution_variant_revision (variant_id, revision, harness, endpoint_id, model, effort, "
                "permission_mode, instruction_mode, enable_permission_prompts, context_mode, context_threshold_tokens, "
                "author_id, created_at) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, {NOW})",
                {text(r.variant_id), integer(r.revision), text_or_null(r.harness), text_or_null(r.endpoint_id), text_or_null(r.model),
                    text_or_null(r.effort), text_or_null(r.permission_mode), text(r.instruction_mode),
                    integer(r.enable_permission_prompts ? 1 : 0), text(r.context_mode), integer(r.context_threshold_tokens),
                    integer_or_null(r.author_id)});
        }

        // ---- One save = one policy revision ----
        // A V-only content save (a variant revision written, no P field moved)
        // still owes the policy one revision. Single-step saves pay it where
        // the variant revision is written (sync_policy_for_updated_profile,
        // create_variant_in_policy). A multi-step save (import_role_policy,
        // create_role_policy) opens a PolicyBumpBatch first: inside it those
        // two only RECORD that a variant changed, and the batch owner bumps at
        // most once at its end (or never: a new role stays at revision 1).
        // thread_local because the store runs on whichever thread owns the
        // connection (the daemon's single writer thread; a test's own thread);
        // a batch never spans two threads.
        struct PolicyBumpBatchState
        {
            int depth = 0;
            bool variant_changed = false;
        };
        thread_local PolicyBumpBatchState t_policy_bump_batch;

        class PolicyBumpBatch
        {
        public:
            PolicyBumpBatch()
            {
                if (t_policy_bump_batch.depth++ == 0)
                {
                    t_policy_bump_batch.variant_changed = false;
                }
            }
            ~PolicyBumpBatch() { --t_policy_bump_batch.depth; }
            PolicyBumpBatch(const PolicyBumpBatch&) = delete;
            PolicyBumpBatch& operator=(const PolicyBumpBatch&) = delete;
            [[nodiscard]] static bool variant_changed() { return t_policy_bump_batch.variant_changed; }
        };

        // ONE new policy revision copying the current P fields (no mirror refresh, no share-group reach: no P
        // field moved). Returns the new revision.
        [[nodiscard]] std::expected<std::int64_t, Error> bump_policy_revision_copy(
            Database& db, std::string_view policy_id, std::optional<std::int64_t> author_id);

        // A V-only change was just written for `policy_id`: bump now, or record it for the open batch.
        [[nodiscard]] std::expected<void, Error> owe_policy_revision(
            Database& db, std::string_view policy_id, std::optional<std::int64_t> author_id)
        {
            if (t_policy_bump_batch.depth > 0)
            {
                t_policy_bump_batch.variant_changed = true;
                return {};
            }
            auto bumped = bump_policy_revision_copy(db, policy_id, author_id);
            if (!bumped)
            {
                return std::unexpected(bumped.error());
            }
            return {};
        }

        // The policy key a NEW policy for `name` gets in `workspace_id`: the
        // reserved code-table key only for its exact legacy name, else the
        // slug, suffixed -2, -3 ... past any reserved key or existing policy.
        [[nodiscard]] std::expected<std::string, Error> allocate_policy_key(Database& db, std::int64_t workspace_id, std::string_view name)
        {
            const auto reserved = Orchestrator::reserved_policy_key_for_profile_name(name);
            const std::string base = reserved ? std::string(*reserved) : policy_slug(name);
            for (int n = 1; n < 10000; ++n)
            {
                const std::string candidate = n == 1 ? base : base + "-" + std::to_string(n);
                if (!reserved && Orchestrator::policy_key_is_reserved(candidate))
                {
                    continue; // never hand a code-table key to any other name
                }
                auto existing = find_role_policy_by_key(db, workspace_id, candidate);
                if (!existing)
                {
                    return std::unexpected(existing.error());
                }
                if (!existing->has_value())
                {
                    return candidate;
                }
            }
            return std::unexpected(Error{.code = 0, .message = "role policy: no free policy key for \"" + std::string(name) + "\""});
        }

        [[nodiscard]] std::string variant_key_for_harness(std::string_view harness)
        {
            return harness == "codex" ? std::string("codex") : std::string("claude");
        }

        [[nodiscard]] std::expected<std::string, Error> create_policy_and_variant(
            Database& db, const AgentProfileRow& profile, bool write_legacy_alias)
        {
            auto key = allocate_policy_key(db, profile.workspace_id, profile.name);
            if (!key)
            {
                return std::unexpected(key.error());
            }
            auto policy_id = new_id(db);
            if (!policy_id)
            {
                return std::unexpected(policy_id.error());
            }
            auto variant_id = new_id(db);
            if (!variant_id)
            {
                return std::unexpected(variant_id.error());
            }
            if (auto r = exec(db,
                    "INSERT INTO role_policy (policy_id, workspace_id, policy_key, display_name, current_revision, created_at, updated_at) "
                    "VALUES (?, ?, ?, ?, 1, {NOW}, {NOW})",
                    {text(*policy_id), integer(profile.workspace_id), text(*key), text(profile.name)});
                !r)
            {
                return std::unexpected(r.error());
            }
            RolePolicyRevisionRow revision = policy_fields_from_profile(profile);
            revision.policy_id = *policy_id;
            revision.revision = 1;
            revision.permission_ceiling = std::string(
                Orchestrator::permission_class_key(Orchestrator::default_permission_ceiling_for_key(*key)));
            revision.author_id = profile.author_id;
            if (auto r = insert_policy_revision(db, revision); !r)
            {
                return std::unexpected(r.error());
            }
            // The creator (an admin on the roster editor / the operator's CLI,
            // or the migration) is the approval; a gate-bearing variant on a
            // harness without protection parity starts DISABLED.
            std::string harness = profile.harness;
            if (harness.empty())
            {
                auto instance = get_instance_harness_settings(db);
                if (!instance)
                {
                    return std::unexpected(instance.error());
                }
                harness = instance->default_harness.empty() ? std::string("claude_code") : instance->default_harness;
            }
            const bool enabled = !variant_enablement_refusal(*key, harness, Platform::platform_name()).has_value();
            if (auto r = exec(db,
                    "INSERT INTO execution_variant (variant_id, workspace_id, policy_id, variant_key, label, profile_id, enabled, "
                    "approved_by, approved_at, is_default, current_revision, created_at, updated_at) "
                    "VALUES (?, ?, ?, ?, ?, ?, ?, ?, {NOW}, 1, 1, {NOW}, {NOW})",
                    {text(*variant_id), integer(profile.workspace_id), text(*policy_id), text(variant_key_for_harness(profile.harness)),
                        text(profile.name), text(profile.profile_id), integer(enabled ? 1 : 0), integer_or_null(profile.author_id)});
                !r)
            {
                return std::unexpected(r.error());
            }
            ExecutionVariantRevisionRow vrev = variant_fields_from_profile(profile);
            vrev.variant_id = *variant_id;
            vrev.revision = 1;
            vrev.author_id = profile.author_id;
            if (auto r = insert_variant_revision(db, vrev); !r)
            {
                return std::unexpected(r.error());
            }
            if (write_legacy_alias)
            {
                if (auto r = exec(db,
                        "INSERT INTO legacy_role_alias (workspace_id, label, policy_id, policy_revision, variant_id, "
                        "variant_revision, created_at) VALUES (?, ?, ?, 1, ?, 1, {NOW}) "
                        "ON CONFLICT (workspace_id, label) DO NOTHING",
                        {integer(profile.workspace_id), text(profile.name), text(*policy_id), text(*variant_id)});
                    !r)
                {
                    return std::unexpected(r.error());
                }
            }
            return *variant_id;
        }

        [[nodiscard]] std::expected<std::optional<ExecutionVariantRow>, Error> variant_in_workspace(
            Database& db, std::int64_t workspace_id, std::string_view variant_id)
        {
            auto variant = get_execution_variant(db, variant_id);
            if (!variant)
            {
                return std::unexpected(variant.error());
            }
            if (!variant->has_value() || (*variant)->workspace_id != workspace_id || !(*variant)->live())
            {
                return std::optional<ExecutionVariantRow>{};
            }
            return *variant;
        }

        // ---- The role -> policy reference ----------------

        // The root `policy_id` references; empty = none (its own policy).
        [[nodiscard]] std::expected<std::string, Error> policy_ref_target(Database& db, std::string_view policy_id)
        {
            auto found = one<std::string>(db, "SELECT ref_policy_id FROM role_policy_ref WHERE policy_id = ?", {text(policy_id)},
                [](const Statement& s) { return s.column_text(0); });
            if (!found)
            {
                return std::unexpected(found.error());
            }
            return found->value_or(std::string());
        }

        [[nodiscard]] std::expected<std::int64_t, Error> live_variant_count(Database& db, std::string_view policy_id)
        {
            auto n = one<std::int64_t>(db, "SELECT COUNT(*) FROM execution_variant WHERE policy_id = ? AND retired_at IS NULL",
                {text(policy_id)}, [](const Statement& s) { return s.column_int64(0); });
            if (!n)
            {
                return std::unexpected(n.error());
            }
            return n->value_or(0);
        }

        // `member` takes `source`'s P fields except category (its own role
        // identity) as ONE new revision, and its live profiles show the same
        // fields (the sibling-copy convention of sync_policy_for_updated_profile,
        // so a later roster edit of that profile cannot revert the share).
        // Nothing is written when no field differs.
        [[nodiscard]] std::expected<void, Error> adopt_shared_policy_fields(
            Database& db, std::string_view member_policy_id, const RolePolicyRevisionRow& source, std::optional<std::int64_t> author_id)
        {
            auto member = get_role_policy(db, member_policy_id);
            if (!member)
            {
                return std::unexpected(member.error());
            }
            if (!member->has_value())
            {
                return std::unexpected(Error{.code = 0, .message = "role policy: no policy " + std::string(member_policy_id)});
            }
            auto current = get_policy_revision(db, member_policy_id, (*member)->current_revision);
            if (!current)
            {
                return std::unexpected(current.error());
            }
            if (!current->has_value())
            {
                return std::unexpected(Error{.code = 0, .message = "role policy: policy \"" + (*member)->policy_key + "\" has no current revision"});
            }
            RolePolicyRevisionRow next = source;
            next.policy_id = (*member)->policy_id;
            next.revision = (*member)->current_revision + 1;
            next.category = (*current)->category;
            next.author_id = author_id;
            if (policy_field_differences(next, **current).empty())
            {
                return {};
            }
            if (auto r = insert_policy_revision(db, next); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = exec(db, "UPDATE role_policy SET current_revision = ?, updated_at = {NOW} WHERE policy_id = ?",
                    {integer(next.revision), text(next.policy_id)});
                !r)
            {
                return std::unexpected(r.error());
            }
            const std::int64_t flag_bits = kPolicyProfileFlagBits;
            return exec(db,
                "UPDATE agent_profile SET allowed_tools = ?, can_delegate = ?, can_notify_users = ?, can_build_primary_checkout = ?, "
                "capability_flags = (capability_flags & ?) | ?, max_delegation_depth = ?, system_prompt_append = ?, default_brief_ref = ?, "
                "updated_at = {NOW} WHERE profile_id IN (SELECT profile_id FROM execution_variant WHERE policy_id = ? "
                "AND retired_at IS NULL AND profile_id IS NOT NULL)",
                {text_or_null(next.allowed_tools_json), integer(next.has(kPolicyCapDelegate) ? 1 : 0),
                    integer(next.has(kPolicyCapNotifyUsers) ? 1 : 0), integer(next.has(kPolicyCapBuildPrimaryCheckout) ? 1 : 0),
                    integer(~flag_bits), integer(next.capability_bits & flag_bits), integer(next.max_delegation_depth),
                    text_or_null(next.system_prompt_append), text_or_null(next.default_brief_ref), text(next.policy_id)});
        }

        // An edit of `origin_policy_id` (its new revision = `source`) reaches
        // every other role of its share group. Unshared: the group is the
        // policy alone and nothing is written.
        [[nodiscard]] std::expected<void, Error> propagate_to_share_group(
            Database& db, std::string_view origin_policy_id, const RolePolicyRevisionRow& source, std::optional<std::int64_t> author_id)
        {
            auto group = policy_share_group(db, origin_policy_id);
            if (!group)
            {
                return std::unexpected(group.error());
            }
            for (const auto& member : group->members)
            {
                if (member.policy_id == origin_policy_id)
                {
                    continue;
                }
                if (auto r = adopt_shared_policy_fields(db, member.policy_id, source, author_id); !r)
                {
                    return r;
                }
            }
            return {};
        }

        // A role named by its policy key, else by an exact display name
        // (the names the roster shows). `refusal` set = none or ambiguous.
        struct NamedRole
        {
            std::optional<RolePolicyRow> row;
            std::string refusal;
        };
        [[nodiscard]] std::expected<NamedRole, Error> find_named_role(Database& db, std::int64_t workspace_id, std::string_view role)
        {
            if (role.empty())
            {
                return NamedRole{.refusal = "`role` is required (a policy key or a role's display name)"};
            }
            auto by_key = find_role_policy_by_key(db, workspace_id, role);
            if (!by_key)
            {
                return std::unexpected(by_key.error());
            }
            if (by_key->has_value())
            {
                return NamedRole{.row = **by_key};
            }
            auto by_name = many<RolePolicyRow>(db, std::string(kPolicySelect) + "WHERE workspace_id = ? AND display_name = ? ORDER BY policy_key",
                {integer(workspace_id), text(role)}, policy_from);
            if (!by_name)
            {
                return std::unexpected(by_name.error());
            }
            if (by_name->size() == 1)
            {
                return NamedRole{.row = by_name->front()};
            }
            if (by_name->empty())
            {
                return NamedRole{.refusal = "no role \"" + std::string(role) + "\" in this workspace (a policy key or a display name)"};
            }
            return NamedRole{.refusal = "role \"" + std::string(role) + "\" names " + std::to_string(by_name->size()) +
                    " policies -- pass its policy key"};
        }
    } // namespace

    // ---- pure helpers ---------------------------------------------------------

    std::string policy_slug(std::string_view name)
    {
        std::string out;
        bool dash = false;
        for (char c : name)
        {
            if (c >= 'A' && c <= 'Z')
            {
                c = static_cast<char>(c - 'A' + 'a');
            }
            const bool keep = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
            if (keep)
            {
                if (dash && !out.empty())
                {
                    out += '-';
                }
                dash = false;
                out += c;
            }
            else
            {
                dash = true;
            }
        }
        return out.empty() ? std::string("policy") : out;
    }

    RolePolicyRevisionRow policy_fields_from_profile(const AgentProfileRow& profile)
    {
        RolePolicyRevisionRow r;
        r.category = profile.role;
        std::int64_t bits = profile.capability_flags & kPolicyProfileFlagBits;
        if (profile.can_delegate)
        {
            bits |= kPolicyCapDelegate;
        }
        if (profile.can_notify_users)
        {
            bits |= kPolicyCapNotifyUsers;
        }
        if (profile.can_build_primary_checkout)
        {
            bits |= kPolicyCapBuildPrimaryCheckout;
        }
        r.capability_bits = bits;
        r.max_delegation_depth = profile.max_delegation_depth;
        r.allowed_tools_json = profile.allowed_tools_json;
        r.system_prompt_append = profile.system_prompt_append;
        r.default_brief_ref = profile.default_brief_ref;
        return r;
    }

    ExecutionVariantRevisionRow variant_fields_from_profile(const AgentProfileRow& profile)
    {
        ExecutionVariantRevisionRow r;
        r.harness = profile.harness;
        r.endpoint_id = profile.endpoint_id;
        r.model = profile.model;
        r.effort = profile.effort;
        r.permission_mode = profile.permission_mode;
        r.instruction_mode = profile.instruction_mode.empty() ? std::string("replace") : profile.instruction_mode;
        r.enable_permission_prompts = profile.enable_permission_prompts;
        r.context_mode = profile.context_mode;
        r.context_threshold_tokens = profile.context_threshold_tokens;
        return r;
    }

    std::vector<std::string> policy_field_differences(const RolePolicyRevisionRow& a, const RolePolicyRevisionRow& b)
    {
        std::vector<std::string> diff;
        if (a.category != b.category)
        {
            diff.emplace_back("role (category)");
        }
        const std::int64_t bits_a = a.capability_bits & kPolicyDataCapabilityMask;
        const std::int64_t bits_b = b.capability_bits & kPolicyDataCapabilityMask;
        if ((bits_a & kPolicyCapDelegate) != (bits_b & kPolicyCapDelegate))
        {
            diff.emplace_back("canDelegate");
        }
        if ((bits_a & kPolicyCapNotifyUsers) != (bits_b & kPolicyCapNotifyUsers))
        {
            diff.emplace_back("canNotifyUsers");
        }
        if ((bits_a & kPolicyCapBuildPrimaryCheckout) != (bits_b & kPolicyCapBuildPrimaryCheckout))
        {
            diff.emplace_back("canBuildPrimaryCheckout");
        }
        if ((bits_a & kPolicyCapLaunchMetered) != (bits_b & kPolicyCapLaunchMetered))
        {
            diff.emplace_back("canLaunchMetered");
        }
        const std::int64_t flags = kPolicyCapReadAllTranscripts | kPolicyCapViewProcesses | kPolicyCapContextObserver;
        if ((bits_a & flags) != (bits_b & flags))
        {
            diff.emplace_back("capabilityFlags");
        }
        if (a.max_delegation_depth != b.max_delegation_depth)
        {
            diff.emplace_back("maxDelegationDepth");
        }
        if (a.allowed_tools_json != b.allowed_tools_json)
        {
            diff.emplace_back("allowedTools");
        }
        if (a.system_prompt_append != b.system_prompt_append)
        {
            diff.emplace_back("systemPromptAppend");
        }
        if (a.default_brief_ref != b.default_brief_ref)
        {
            diff.emplace_back("defaultBriefRef");
        }
        if (a.permission_ceiling != b.permission_ceiling)
        {
            diff.emplace_back("permissionCeiling");
        }
        return diff;
    }

    bool variant_fields_equal(const ExecutionVariantRevisionRow& a, const ExecutionVariantRevisionRow& b)
    {
        return a.harness == b.harness && a.endpoint_id == b.endpoint_id && a.model == b.model && a.effort == b.effort &&
            a.permission_mode == b.permission_mode && a.instruction_mode == b.instruction_mode &&
            a.enable_permission_prompts == b.enable_permission_prompts && a.context_mode == b.context_mode &&
            a.context_threshold_tokens == b.context_threshold_tokens;
    }

    std::optional<std::string> variant_enablement_refusal(std::string_view policy_key, std::string_view harness, std::string_view platform)
    {
        // Every variant of a policy carries the same
        // bits, so a Codex Overseer is "gate-bearing" by bits alone. The parity (the
        // PreToolUse guard hooks) protects the primary checkout, and a non-Claude family
        // never exercises those bits (harness_enforced_capabilities) -- so only
        // the bits it does exercise count, and a Codex variant stays enable-able. Claude
        // behaviour is unchanged.
        const std::uint32_t policy_bits = Orchestrator::policy_gate_capabilities(policy_key, harness);
        const bool claude_family = Orchestrator::harness_family(harness) == Orchestrator::kHarnessFamilyClaude;
        const std::uint32_t gate_bits = (claude_family ? policy_bits
                                                       : Orchestrator::harness_enforced_capabilities(policy_bits, harness) &
                                                           Orchestrator::kProtectionParityCapabilities) &
            Orchestrator::kGateBearingCapabilities;
        if (gate_bits == 0)
        {
            return std::nullopt; // not gate-bearing: user approval alone suffices
        }
        if (Orchestrator::harness_has_protection_parity(harness, platform))
        {
            return std::nullopt;
        }
        return "policy \"" + std::string(policy_key) + "\" is gate-bearing on harness \"" + std::string(harness) +
            "\" (close/merge/primary-write/interrupt rights), and that harness has no recorded protection_parity:" +
            std::string(platform) + " (C8 evidence) in the harness registry -- it cannot be enabled until that evidence is "
            "recorded";
    }

    // ---- reads ------------------------------------------------------------------

    std::expected<std::optional<RolePolicyRow>, Error> get_role_policy(Database& db, std::string_view policy_id)
    {
        return one<RolePolicyRow>(db, std::string(kPolicySelect) + "WHERE policy_id = ?", {text(policy_id)}, policy_from);
    }

    std::expected<std::optional<RolePolicyRow>, Error> find_role_policy_by_key(Database& db, std::int64_t workspace_id, std::string_view policy_key)
    {
        return one<RolePolicyRow>(
            db, std::string(kPolicySelect) + "WHERE workspace_id = ? AND policy_key = ?", {integer(workspace_id), text(policy_key)}, policy_from);
    }

    std::expected<std::vector<RolePolicyRow>, Error> list_role_policies(Database& db, std::int64_t workspace_id)
    {
        return many<RolePolicyRow>(
            db, std::string(kPolicySelect) + "WHERE workspace_id = ? ORDER BY policy_key", {integer(workspace_id)}, policy_from);
    }

    std::expected<std::optional<RolePolicyRevisionRow>, Error> get_policy_revision(Database& db, std::string_view policy_id, std::int64_t revision)
    {
        return one<RolePolicyRevisionRow>(
            db, std::string(kPolicyRevisionSelect) + "WHERE policy_id = ? AND revision = ?", {text(policy_id), integer(revision)},
            policy_revision_from);
    }

    ScopedPolicyChangeSource::ScopedPolicyChangeSource(std::string_view source, std::string_view note)
    {
        if (t_policy_change_source.source == nullptr && !source.empty())
        {
            source_ = std::string(source);
            note_ = std::string(note);
            t_policy_change_source = PolicyChangeSourceState{&source_, &note_};
            owner_ = true;
        }
    }

    ScopedPolicyChangeSource::~ScopedPolicyChangeSource()
    {
        if (owner_)
        {
            t_policy_change_source = PolicyChangeSourceState{};
        }
    }

    std::expected<std::vector<PolicyRevisionListing>, Error> list_policy_revisions(Database& db, std::string_view policy_id)
    {
        auto rows = many<RolePolicyRevisionRow>(
            db, std::string(kPolicyRevisionSelect) + "WHERE policy_id = ? ORDER BY revision", {text(policy_id)}, policy_revision_from);
        if (!rows)
        {
            return std::unexpected(rows.error());
        }
        std::vector<PolicyRevisionListing> out;
        out.reserve(rows->size());
        for (auto& row : *rows)
        {
            auto in_use = prepare(db,
                "SELECT 1 FROM agent_session WHERE status = 'running' AND policy_id = ? AND policy_revision = ? LIMIT 1",
                {text(policy_id), integer(row.revision)});
            if (!in_use)
            {
                return std::unexpected(in_use.error());
            }
            auto found = in_use->step();
            if (!found)
            {
                return std::unexpected(found.error());
            }
            PolicyRevisionListing listing{.revision = std::move(row), .in_use = *found, .change_source = {}, .change_note = {}};
            // The history row's "why" (NULL on older rows).
            auto why = prepare(db, "SELECT change_source, change_note FROM role_policy_revision WHERE policy_id = ? AND revision = ?",
                {text(policy_id), integer(listing.revision.revision)});
            if (!why)
            {
                return std::unexpected(why.error());
            }
            auto why_row = why->step();
            if (!why_row)
            {
                return std::unexpected(why_row.error());
            }
            if (*why_row)
            {
                listing.change_source = text_col(*why, 0);
                listing.change_note = text_col(*why, 1);
            }
            out.push_back(std::move(listing));
        }
        return out;
    }

    std::expected<std::vector<VariantRevisionListing>, Error> list_variant_revisions(Database& db, std::string_view variant_id)
    {
        auto rows = many<ExecutionVariantRevisionRow>(
            db, std::string(kVariantRevisionSelect) + "WHERE variant_id = ? ORDER BY revision", {text(variant_id)}, variant_revision_from);
        if (!rows)
        {
            return std::unexpected(rows.error());
        }
        std::vector<VariantRevisionListing> out;
        out.reserve(rows->size());
        for (auto& row : *rows)
        {
            auto in_use = prepare(db,
                "SELECT 1 FROM agent_session WHERE status = 'running' AND variant_id = ? AND variant_revision = ? LIMIT 1",
                {text(variant_id), integer(row.revision)});
            if (!in_use)
            {
                return std::unexpected(in_use.error());
            }
            auto found = in_use->step();
            if (!found)
            {
                return std::unexpected(found.error());
            }
            out.push_back(VariantRevisionListing{.revision = std::move(row), .in_use = *found});
        }
        return out;
    }

    std::expected<std::optional<ExecutionVariantRow>, Error> get_execution_variant(Database& db, std::string_view variant_id)
    {
        return one<ExecutionVariantRow>(db, std::string(kVariantSelect) + "WHERE variant_id = ?", {text(variant_id)}, variant_from);
    }

    std::expected<std::optional<ExecutionVariantRow>, Error> find_live_variant_by_label(Database& db, std::int64_t workspace_id, std::string_view label)
    {
        return one<ExecutionVariantRow>(db, std::string(kVariantSelect) + "WHERE workspace_id = ? AND label = ? AND retired_at IS NULL",
            {integer(workspace_id), text(label)}, variant_from);
    }

    std::expected<std::optional<ExecutionVariantRow>, Error> find_live_variant_by_key(Database& db, std::string_view policy_id, std::string_view variant_key)
    {
        return one<ExecutionVariantRow>(db, std::string(kVariantSelect) + "WHERE policy_id = ? AND variant_key = ? AND retired_at IS NULL",
            {text(policy_id), text(variant_key)}, variant_from);
    }

    std::expected<std::optional<ExecutionVariantRow>, Error> find_variant_by_profile(Database& db, std::string_view profile_id)
    {
        return one<ExecutionVariantRow>(db, std::string(kVariantSelect) + "WHERE profile_id = ?", {text(profile_id)}, variant_from);
    }

    std::expected<std::vector<ExecutionVariantRow>, Error> list_live_variants(Database& db, std::string_view policy_id)
    {
        return many<ExecutionVariantRow>(db,
            std::string(kVariantSelect) + "WHERE policy_id = ? AND retired_at IS NULL ORDER BY is_default DESC, variant_key",
            {text(policy_id)}, variant_from);
    }

    std::expected<std::optional<ExecutionVariantRevisionRow>, Error> get_variant_revision(
        Database& db, std::string_view variant_id, std::int64_t revision)
    {
        return one<ExecutionVariantRevisionRow>(db, std::string(kVariantRevisionSelect) + "WHERE variant_id = ? AND revision = ?",
            {text(variant_id), integer(revision)}, variant_revision_from);
    }

    std::expected<std::optional<ResolvedPolicyBinding>, Error> load_policy_binding(Database& db, const PolicyBindingIds& ids)
    {
        auto policy = get_role_policy(db, ids.policy_id);
        if (!policy)
        {
            return std::unexpected(policy.error());
        }
        auto policy_revision = get_policy_revision(db, ids.policy_id, ids.policy_revision);
        if (!policy_revision)
        {
            return std::unexpected(policy_revision.error());
        }
        auto variant = get_execution_variant(db, ids.variant_id);
        if (!variant)
        {
            return std::unexpected(variant.error());
        }
        auto variant_revision = get_variant_revision(db, ids.variant_id, ids.variant_revision);
        if (!variant_revision)
        {
            return std::unexpected(variant_revision.error());
        }
        if (!policy->has_value() || !policy_revision->has_value() || !variant->has_value() || !variant_revision->has_value())
        {
            return std::optional<ResolvedPolicyBinding>{};
        }
        return std::optional<ResolvedPolicyBinding>{ResolvedPolicyBinding{
            .policy = std::move(**policy),
            .policy_revision = std::move(**policy_revision),
            .variant = std::move(**variant),
            .variant_revision = std::move(**variant_revision),
        }};
    }

    std::expected<std::optional<ResolvedPolicyBinding>, Error> load_current_binding(Database& db, std::string_view variant_id)
    {
        auto variant = get_execution_variant(db, variant_id);
        if (!variant)
        {
            return std::unexpected(variant.error());
        }
        if (!variant->has_value())
        {
            return std::optional<ResolvedPolicyBinding>{};
        }
        auto policy = get_role_policy(db, (*variant)->policy_id);
        if (!policy)
        {
            return std::unexpected(policy.error());
        }
        if (!policy->has_value())
        {
            return std::optional<ResolvedPolicyBinding>{};
        }
        return load_policy_binding(db, PolicyBindingIds{
                                           .policy_id = (*policy)->policy_id,
                                           .policy_revision = (*policy)->current_revision,
                                           .variant_id = (*variant)->variant_id,
                                           .variant_revision = (*variant)->current_revision,
                                       });
    }

    std::expected<std::optional<PolicyBindingIds>, Error> find_legacy_role_alias(Database& db, std::int64_t workspace_id, std::string_view label)
    {
        return one<PolicyBindingIds>(db,
            "SELECT policy_id, policy_revision, variant_id, variant_revision FROM legacy_role_alias WHERE workspace_id = ? AND label = ?",
            {integer(workspace_id), text(label)}, [](const Statement& s) {
                return PolicyBindingIds{
                    .policy_id = s.column_text(0),
                    .policy_revision = s.column_int64(1),
                    .variant_id = s.column_text(2),
                    .variant_revision = s.column_int64(3),
                };
            });
    }

    namespace
    {
        std::expected<std::int64_t, Error> bump_policy_revision_copy(
            Database& db, std::string_view policy_id, std::optional<std::int64_t> author_id)
        {
            auto policy = get_role_policy(db, policy_id);
            if (!policy)
            {
                return std::unexpected(policy.error());
            }
            if (!policy->has_value())
            {
                return std::unexpected(Error{.code = 0, .message = "role policy: no policy " + std::string(policy_id)});
            }
            auto current = get_policy_revision(db, policy_id, (*policy)->current_revision);
            if (!current)
            {
                return std::unexpected(current.error());
            }
            if (!current->has_value())
            {
                return std::unexpected(
                    Error{.code = 0, .message = "role policy: policy \"" + (*policy)->policy_key + "\" has no current revision"});
            }
            RolePolicyRevisionRow next = **current;
            next.revision = (*policy)->current_revision + 1;
            next.author_id = author_id;
            if (auto r = insert_policy_revision(db, next); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = exec(db, "UPDATE role_policy SET current_revision = ?, updated_at = {NOW} WHERE policy_id = ?",
                    {integer(next.revision), text(next.policy_id)});
                !r)
            {
                return std::unexpected(r.error());
            }
            return next.revision;
        }
    } // namespace

    // ---- profile sync -------------------------------------------------------------

    std::expected<void, Error> sync_policy_for_created_profile(Database& db, const AgentProfileRow& profile)
    {
        auto sp = Savepoint::begin(db);
        if (!sp)
        {
            return std::unexpected(sp.error());
        }
        if (auto created = create_policy_and_variant(db, profile, /*write_legacy_alias=*/false); !created)
        {
            return std::unexpected(created.error());
        }
        return sp->release();
    }

    std::expected<void, Error> sync_policy_for_updated_profile(
        Database& db, const AgentProfileRow& before, const AgentProfileRow& after, std::optional<std::int64_t> author_id)
    {
        auto sp = Savepoint::begin(db);
        if (!sp)
        {
            return std::unexpected(sp.error());
        }
        auto variant = find_variant_by_profile(db, after.profile_id);
        if (!variant)
        {
            return std::unexpected(variant.error());
        }
        if (!variant->has_value())
        {
            // A profile with no mirror (should not happen past v98): create one.
            if (auto created = create_policy_and_variant(db, after, false); !created)
            {
                return std::unexpected(created.error());
            }
            return sp->release();
        }
        auto current = load_current_binding(db, (*variant)->variant_id);
        if (!current)
        {
            return std::unexpected(current.error());
        }
        if (!current->has_value())
        {
            return std::unexpected(Error{.code = 0, .message = "role policy: variant " + (*variant)->variant_id + " has no current revision"});
        }
        const ResolvedPolicyBinding& binding = **current;

        if (before.name != after.name)
        {
            if (auto r = exec(db, "UPDATE execution_variant SET label = ?, updated_at = {NOW} WHERE variant_id = ?",
                    {text(after.name), text(binding.variant.variant_id)});
                !r)
            {
                return std::unexpected(r.error());
            }
            // The policy's display name follows its only variant's label.
            auto siblings = list_live_variants(db, binding.policy.policy_id);
            if (!siblings)
            {
                return std::unexpected(siblings.error());
            }
            if (siblings->size() == 1)
            {
                if (auto r = exec(db, "UPDATE role_policy SET display_name = ?, updated_at = {NOW} WHERE policy_id = ?",
                        {text(after.name), text(binding.policy.policy_id)});
                    !r)
                {
                    return std::unexpected(r.error());
                }
            }
        }

        RolePolicyRevisionRow next_policy = policy_fields_from_profile(after);
        next_policy.permission_ceiling = binding.policy_revision.permission_ceiling; // policy-only field, carried forward
        const bool policy_changed = !policy_field_differences(next_policy, binding.policy_revision).empty();
        if (policy_changed)
        {
            next_policy.policy_id = binding.policy.policy_id;
            next_policy.revision = binding.policy.current_revision + 1;
            next_policy.author_id = author_id;
            if (auto r = insert_policy_revision(db, next_policy); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = exec(db, "UPDATE role_policy SET current_revision = ?, updated_at = {NOW} WHERE policy_id = ?",
                    {integer(next_policy.revision), text(binding.policy.policy_id)});
                !r)
            {
                return std::unexpected(r.error());
            }
            // Shared policy: every sibling profile shows the same P fields.
            if (auto r = exec(db,
                    "UPDATE agent_profile SET role = ?, allowed_tools = ?, can_delegate = ?, can_notify_users = ?, "
                    "can_build_primary_checkout = ?, capability_flags = ?, max_delegation_depth = ?, system_prompt_append = ?, "
                    "default_brief_ref = ?, updated_at = {NOW} WHERE profile_id IN (SELECT profile_id FROM execution_variant "
                    "WHERE policy_id = ? AND retired_at IS NULL AND profile_id IS NOT NULL AND profile_id <> ?)",
                    {text(after.role), text_or_null(after.allowed_tools_json), integer(after.can_delegate ? 1 : 0),
                        integer(after.can_notify_users ? 1 : 0), integer(after.can_build_primary_checkout ? 1 : 0),
                        integer(after.capability_flags), integer(after.max_delegation_depth), text_or_null(after.system_prompt_append),
                        text_or_null(after.default_brief_ref), text(binding.policy.policy_id), text(after.profile_id)});
                !r)
            {
                return std::unexpected(r.error());
            }
            // A shared policy -- every other role of
            // its group takes the same fields (category stays each role's).
            if (auto r = propagate_to_share_group(db, binding.policy.policy_id, next_policy, author_id); !r)
            {
                return std::unexpected(r.error());
            }
        }

        ExecutionVariantRevisionRow next_variant = variant_fields_from_profile(after);
        if (!variant_fields_equal(next_variant, binding.variant_revision))
        {
            next_variant.variant_id = binding.variant.variant_id;
            next_variant.revision = binding.variant.current_revision + 1;
            next_variant.author_id = author_id;
            if (auto r = insert_variant_revision(db, next_variant); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = exec(db, "UPDATE execution_variant SET current_revision = ?, updated_at = {NOW} WHERE variant_id = ?",
                    {integer(next_variant.revision), text(binding.variant.variant_id)});
                !r)
            {
                return std::unexpected(r.error());
            }
            // A V-only save still bumps the policy revision (one save = one).
            if (!policy_changed)
            {
                if (auto r = owe_policy_revision(db, binding.policy.policy_id, author_id); !r)
                {
                    return std::unexpected(r.error());
                }
            }
        }
        return sp->release();
    }

    std::expected<void, Error> retire_variant_for_deleted_profile(Database& db, std::string_view profile_id)
    {
        return exec(db,
            "UPDATE execution_variant SET retired_at = {NOW}, enabled = 0, is_default = 0, profile_id = NULL, "
            "updated_at = {NOW} WHERE profile_id = ?",
            {text(profile_id)});
    }

    // ---- owner actions ------------------------------------------------------------

    std::expected<VariantActionResult, Error> set_variant_enabled(Database& db, std::int64_t workspace_id, std::string_view variant_id,
        bool enabled, std::optional<std::int64_t> approver, std::string_view platform)
    {
        auto variant = variant_in_workspace(db, workspace_id, variant_id);
        if (!variant)
        {
            return std::unexpected(variant.error());
        }
        if (!variant->has_value())
        {
            return VariantActionResult{};
        }
        if (!enabled)
        {
            if (auto r = exec(db, "UPDATE execution_variant SET enabled = 0, updated_at = {NOW} WHERE variant_id = ?", {text(variant_id)}); !r)
            {
                return std::unexpected(r.error());
            }
            return VariantActionResult{.found = true};
        }
        auto binding = load_current_binding(db, variant_id);
        if (!binding)
        {
            return std::unexpected(binding.error());
        }
        if (!binding->has_value())
        {
            return VariantActionResult{.found = true, .refusal = "the variant's current revision cannot be resolved"};
        }
        std::string harness = (*binding)->variant_revision.harness;
        if (harness.empty())
        {
            auto instance = get_instance_harness_settings(db);
            if (!instance)
            {
                return std::unexpected(instance.error());
            }
            harness = instance->default_harness.empty() ? std::string("claude_code") : instance->default_harness;
        }
        if (auto refusal = variant_enablement_refusal((*binding)->policy.policy_key, harness, platform))
        {
            return VariantActionResult{.found = true, .refusal = *refusal};
        }
        if (auto r = exec(db,
                "UPDATE execution_variant SET enabled = 1, approved_by = ?, approved_at = {NOW}, updated_at = {NOW} "
                "WHERE variant_id = ?",
                {integer_or_null(approver), text(variant_id)});
            !r)
        {
            return std::unexpected(r.error());
        }
        return VariantActionResult{.found = true};
    }

    namespace
    {
        // The label of `endpoint_id` when that endpoint is METERED
        // (Storage::endpoint_is_metered -- the one classifier the resolver, the endpoint row and the badge read);
        // nullopt for an empty id, a vanished row or an unmetered endpoint.
        [[nodiscard]] std::expected<std::optional<std::string>, Error> metered_endpoint_label(Database& db, std::string_view endpoint_id)
        {
            if (endpoint_id.empty())
            {
                return std::optional<std::string>{};
            }
            auto endpoint = find_endpoint(db, endpoint_id);
            if (!endpoint)
            {
                return std::unexpected(endpoint.error());
            }
            if (!endpoint->has_value() || !endpoint_is_metered((*endpoint)->server_kind, (*endpoint)->protocols, (*endpoint)->base_url))
            {
                return std::optional<std::string>{};
            }
            return std::optional<std::string>{(*endpoint)->label};
        }
    } // namespace

    std::expected<VariantActionResult, Error> set_default_variant(Database& db, std::int64_t workspace_id, std::string_view variant_id)
    {
        auto variant = variant_in_workspace(db, workspace_id, variant_id);
        if (!variant)
        {
            return std::unexpected(variant.error());
        }
        if (!variant->has_value())
        {
            return VariantActionResult{};
        }
        // A metered (API-billed) variant is never a workspace default -- a
        // default is what a launch gets without anyone naming it. Its current revision's endpoint decides.
        {
            auto binding = load_current_binding(db, variant_id);
            if (!binding)
            {
                return std::unexpected(binding.error());
            }
            if (binding->has_value())
            {
                auto metered = metered_endpoint_label(db, (*binding)->variant_revision.endpoint_id);
                if (!metered)
                {
                    return std::unexpected(metered.error());
                }
                if (metered->has_value())
                {
                    return VariantActionResult{.found = true,
                        .refusal = "variant \"" + (*variant)->label + "\" runs on metered endpoint \"" + **metered +
                            "\" (API-billed) and cannot be the workspace default \xE2\x80\x94 pick it explicitly per launch"};
                }
            }
        }
        auto sp = Savepoint::begin(db);
        if (!sp)
        {
            return std::unexpected(sp.error());
        }
        if (auto r = exec(db, "UPDATE execution_variant SET is_default = 0 WHERE policy_id = ? AND is_default = 1", {text((*variant)->policy_id)}); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = exec(db, "UPDATE execution_variant SET is_default = 1, updated_at = {NOW} WHERE variant_id = ?", {text(variant_id)}); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = sp->release(); !r)
        {
            return std::unexpected(r.error());
        }
        return VariantActionResult{.found = true};
    }

    std::expected<VariantActionResult, Error> attach_variant_to_policy(Database& db, std::int64_t workspace_id, std::string_view variant_id,
        std::string_view target_policy_key, std::string_view variant_key)
    {
        auto variant = variant_in_workspace(db, workspace_id, variant_id);
        if (!variant)
        {
            return std::unexpected(variant.error());
        }
        if (!variant->has_value())
        {
            return VariantActionResult{};
        }
        if (variant_key.empty() || policy_slug(variant_key) != variant_key)
        {
            return VariantActionResult{.found = true, .refusal = "variantKey must be a lowercase slug ([a-z0-9-])"};
        }
        auto target = find_role_policy_by_key(db, workspace_id, target_policy_key);
        if (!target)
        {
            return std::unexpected(target.error());
        }
        if (!target->has_value())
        {
            return VariantActionResult{.found = true, .refusal = "no role policy \"" + std::string(target_policy_key) + "\" in this workspace"};
        }
        if ((*target)->policy_id == (*variant)->policy_id)
        {
            return VariantActionResult{.found = true, .refusal = "the variant already belongs to policy \"" + std::string(target_policy_key) + "\""};
        }
        auto own = load_current_binding(db, variant_id);
        if (!own)
        {
            return std::unexpected(own.error());
        }
        auto target_revision = get_policy_revision(db, (*target)->policy_id, (*target)->current_revision);
        if (!target_revision)
        {
            return std::unexpected(target_revision.error());
        }
        if (!own->has_value() || !target_revision->has_value())
        {
            return VariantActionResult{.found = true, .refusal = "a current revision cannot be resolved"};
        }
        // The variant's own policy revision carries the default ceiling of
        // its own key; compare the ceiling separately below (a variant
        // attaching into a stricter policy is checked against the ceiling at
        // launch, not refused here).
        RolePolicyRevisionRow mine = (*own)->policy_revision;
        mine.permission_ceiling = (*target_revision)->permission_ceiling;
        const auto diff = policy_field_differences(mine, **target_revision);
        if (!diff.empty())
        {
            std::string fields;
            for (const auto& f : diff)
            {
                fields += (fields.empty() ? "" : ", ") + f;
            }
            return VariantActionResult{.found = true,
                .refusal = "profile parity check failed against policy \"" + std::string(target_policy_key) + "\": " + fields +
                    " differ -- make them equal first (" + Brand::brand_command("--check-profile-parity)")};
        }
        auto clash = find_live_variant_by_key(db, (*target)->policy_id, variant_key);
        if (!clash)
        {
            return std::unexpected(clash.error());
        }
        if (clash->has_value())
        {
            return VariantActionResult{.found = true,
                .refusal = "policy \"" + std::string(target_policy_key) + "\" already has a live variant \"" + std::string(variant_key) + "\""};
        }
        if (auto r = exec(db,
                "UPDATE execution_variant SET policy_id = ?, variant_key = ?, is_default = 0, enabled = 0, updated_at = {NOW} "
                "WHERE variant_id = ?",
                {text((*target)->policy_id), text(variant_key), text(variant_id)});
            !r)
        {
            return std::unexpected(r.error());
        }
        return VariantActionResult{.found = true};
    }


    namespace
    {
        // The run caps of a variant's mirror profile; nullopt = no (readable) profile.
        [[nodiscard]] std::expected<std::optional<VariantRunCaps>, Error> read_run_caps(Database& db, std::string_view profile_id)
        {
            if (profile_id.empty())
            {
                return std::optional<VariantRunCaps>{};
            }
            return one<VariantRunCaps>(db,
                "SELECT run_max_turns, run_max_minutes, run_max_tokens_w, idle_sleep_minutes FROM agent_profile WHERE profile_id = ?",
                {text(profile_id)}, [](const Statement& s) {
                    return VariantRunCaps{.run_max_turns = s.column_int64(0),
                        .run_max_minutes = s.column_int64(1),
                        .run_max_tokens_w = s.column_int64(2),
                        .idle_sleep_minutes = s.column_int64(3)};
                });
        }

        // The caps a new variant of `policy_id` inherits: those of the policy's default variant (live variants sort
        // default first; a policy with no default, e.g. only metered variants, falls to the first live one). No live
        // variant (the first variant of a new role) = the store defaults.
        [[nodiscard]] std::expected<VariantRunCaps, Error> inherited_run_caps(Database& db, std::string_view policy_id)
        {
            auto live = list_live_variants(db, policy_id);
            if (!live)
            {
                return std::unexpected(live.error());
            }
            for (const auto& v : *live)
            {
                auto caps = read_run_caps(db, v.profile_id);
                if (!caps)
                {
                    return std::unexpected(caps.error());
                }
                if (caps->has_value())
                {
                    return **caps;
                }
            }
            return VariantRunCaps{.run_max_turns = kDefaultRunMaxTurns,
                .run_max_minutes = kDefaultRunMaxMinutes,
                .run_max_tokens_w = kDefaultRunMaxTokensW,
                .idle_sleep_minutes = kDefaultIdleSleepMinutes};
        }

        // The registry key a variant revision's harness resolves to: the
        // explicit value, else the instance default, else claude_code.
        [[nodiscard]] std::expected<std::string, Error> effective_harness_key(Database& db, std::string_view harness)
        {
            std::string h(harness);
            if (h.empty())
            {
                auto instance = get_instance_harness_settings(db);
                if (!instance)
                {
                    return std::unexpected(instance.error());
                }
                h = instance->default_harness.empty() ? std::string("claude_code") : instance->default_harness;
            }
            const auto normalized = Orchestrator::normalize_harness_key(h);
            return normalized ? std::string(*normalized) : h;
        }

        // The permission-prompt bridge exists only for the Claude family
        // (Mcp/RoleBinding.cpp harness_has_approval_bridge, same rule).
        [[nodiscard]] bool harness_takes_prompts(std::string_view harness)
        {
            return Orchestrator::harness_family(harness) == Orchestrator::kHarnessFamilyClaude;
        }

        [[nodiscard]] bool harness_takes_context_mode(std::string_view harness, std::string_view mode)
        {
            for (const auto capability : Orchestrator::capabilities_required_by_context_mode(mode))
            {
                if (!Orchestrator::harness_has_capability(harness, capability))
                {
                    return false;
                }
            }
            return true;
        }

        [[nodiscard]] std::expected<bool, Error> endpoint_exists(Database& db, std::string_view endpoint_id)
        {
            auto found = one<std::int64_t>(db, "SELECT 1 FROM endpoint WHERE endpoint_id = ?", {text(endpoint_id)},
                [](const Statement& s) { return s.column_int64(0); });
            if (!found)
            {
                return std::unexpected(found.error());
            }
            return found->has_value();
        }

        // "<Role display> · <key>"; when another profile / live variant of the
        // workspace already carries it (two policies sharing a display name),
        // "... (<policy key>)", then "... (2)", "... (3)".
        [[nodiscard]] std::expected<std::string, Error> derive_variant_label(
            Database& db, std::int64_t workspace_id, const RolePolicyRow& policy, std::string_view variant_key)
        {
            const std::string base = policy.display_name + " \xC2\xB7 " + std::string(variant_key);
            for (int n = 0; n < 1000; ++n)
            {
                const std::string candidate =
                    n == 0 ? base : n == 1 ? base + " (" + policy.policy_key + ")" : base + " (" + std::to_string(n) + ")";
                auto profile = find_agent_profile_by_name(db, workspace_id, candidate);
                if (!profile)
                {
                    return std::unexpected(profile.error());
                }
                auto variant = find_live_variant_by_label(db, workspace_id, candidate);
                if (!variant)
                {
                    return std::unexpected(variant.error());
                }
                if (!profile->has_value() && !variant->has_value())
                {
                    return candidate;
                }
            }
            return std::unexpected(Error{.code = 0, .message = "role policy: no free variant label for \"" + base + "\""});
        }
    } // namespace

    std::expected<VariantCreateResult, Error> create_variant_in_policy(Database& db, std::int64_t workspace_id,
        std::string_view policy_key, const VariantCreateRequest& request, const VariantRevisionCheck& check)
    {
        VariantCreateResult out;
        auto policy = find_role_policy_by_key(db, workspace_id, policy_key);
        if (!policy)
        {
            return std::unexpected(policy.error());
        }
        if (!policy->has_value())
        {
            return out; // found = false
        }
        out.found = true;
        const auto refuse = [&out](std::string message) {
            out.refusal = std::move(message);
            return out;
        };
        if (request.variant_key.empty() || policy_slug(request.variant_key) != request.variant_key)
        {
            return refuse("variantKey must be a lowercase slug ([a-z0-9-])");
        }
        const auto harness_key = Orchestrator::normalize_harness_key(request.harness);
        if (request.harness.empty() || !harness_key)
        {
            return refuse("harness is required for a new variant: claude_code or codex (a variant never inherits the instance default)");
        }
        const std::string harness(*harness_key);
        if (request.instruction_mode && *request.instruction_mode != "replace" && *request.instruction_mode != "append")
        {
            return refuse("instructionMode must be replace or append");
        }
        auto clash = find_live_variant_by_key(db, (*policy)->policy_id, request.variant_key);
        if (!clash)
        {
            return std::unexpected(clash.error());
        }
        if (clash->has_value())
        {
            return refuse("policy \"" + std::string(policy_key) + "\" already has a live variant \"" + request.variant_key + "\"");
        }
        if (!request.endpoint_id.empty())
        {
            auto exists = endpoint_exists(db, request.endpoint_id);
            if (!exists)
            {
                return std::unexpected(exists.error());
            }
            if (!*exists)
            {
                return refuse("no endpoint \"" + request.endpoint_id + "\"");
            }
        }
        auto policy_revision = get_policy_revision(db, (*policy)->policy_id, (*policy)->current_revision);
        if (!policy_revision)
        {
            return std::unexpected(policy_revision.error());
        }
        if (!policy_revision->has_value())
        {
            return refuse("the policy's current revision cannot be resolved");
        }

        ExecutionVariantRevisionRow revision;
        revision.harness = harness;
        revision.instruction_mode = request.instruction_mode.value_or("replace");
        if (!request.copy_from.empty())
        {
            auto source = variant_in_workspace(db, workspace_id, request.copy_from);
            if (source && !source->has_value())
            {
                auto by_key = find_live_variant_by_key(db, (*policy)->policy_id, request.copy_from);
                if (!by_key)
                {
                    return std::unexpected(by_key.error());
                }
                source = std::move(*by_key);
            }
            if (!source)
            {
                return std::unexpected(source.error());
            }
            if (!source->has_value())
            {
                return refuse("copyFrom \"" + request.copy_from + "\" is neither a live variant id of this workspace nor a variant key of policy \"" +
                    std::string(policy_key) + "\"");
            }
            auto source_revision = get_variant_revision(db, (*source)->variant_id, (*source)->current_revision);
            if (!source_revision)
            {
                return std::unexpected(source_revision.error());
            }
            if (source_revision->has_value())
            {
                const ExecutionVariantRevisionRow& src = **source_revision;
                if (!request.instruction_mode)
                {
                    revision.instruction_mode = src.instruction_mode;
                    out.carried.emplace_back("instructionMode");
                }
                auto source_harness = effective_harness_key(db, src.harness);
                if (!source_harness)
                {
                    return std::unexpected(source_harness.error());
                }
                // Across harness families nothing but the instruction mode
                // carries: a model, effort level, permission mode or endpoint
                // of one family means something else (or nothing) on the other.
                if (Orchestrator::harness_family(*source_harness) == Orchestrator::harness_family(harness))
                {
                    revision.model = src.model;
                    revision.effort = src.effort;
                    revision.permission_mode = src.permission_mode;
                    revision.endpoint_id = src.endpoint_id;
                    for (const char* field : {"model", "effort", "permissionMode", "endpointId"})
                    {
                        out.carried.emplace_back(field);
                    }
                    if (src.enable_permission_prompts && harness_takes_prompts(harness))
                    {
                        revision.enable_permission_prompts = true;
                        out.carried.emplace_back("enablePermissionPrompts");
                    }
                    if (src.context_mode != kContextModeOff && harness_takes_context_mode(harness, src.context_mode))
                    {
                        revision.context_mode = src.context_mode;
                        revision.context_threshold_tokens = src.context_threshold_tokens;
                        out.carried.emplace_back("contextMode");
                    }
                }
            }
        }
        if (!request.model.empty())
        {
            revision.model = request.model;
        }
        if (!request.effort.empty())
        {
            revision.effort = request.effort;
        }
        if (!request.permission_mode.empty())
        {
            revision.permission_mode = request.permission_mode;
        }
        if (!request.endpoint_id.empty())
        {
            revision.endpoint_id = request.endpoint_id;
        }
        // explicit V extras win over copyFrom; the check below refuses one the harness cannot honour.
        if (request.enable_permission_prompts)
        {
            revision.enable_permission_prompts = *request.enable_permission_prompts;
        }
        if (request.context_mode)
        {
            if (!is_valid_context_mode(*request.context_mode))
            {
                return refuse("contextMode must be \"off\", \"rotate\" or \"compact\"");
            }
            revision.context_mode = *request.context_mode;
        }
        if (request.context_threshold_tokens)
        {
            if (*request.context_threshold_tokens < kMinContextThresholdTokens || *request.context_threshold_tokens > kMaxContextThresholdTokens)
            {
                return refuse("contextThresholdTokens must be between " + std::to_string(kMinContextThresholdTokens) + " and " +
                    std::to_string(kMaxContextThresholdTokens));
            }
            revision.context_threshold_tokens = *request.context_threshold_tokens;
        }
        revision.revision = 1;
        revision.author_id = request.author_id;

        // explicit caps win (range-checked like the PATCH); the rest come from the policy's default
        // variant, so a new variant of an uncapped role (Chief) is not silently capped by the store defaults.
        const auto cap_refusal = [](const std::optional<std::int64_t>& value, std::int64_t max, const char* name,
                                     const char* zero) -> std::optional<std::string> {
            if (value && (*value < 0 || *value > max))
            {
                return std::string(name) + " must be between 0 and " + std::to_string(max) + " (0 = " + zero + ")";
            }
            return std::nullopt;
        };
        for (const auto& bad : {cap_refusal(request.run_max_turns, kMaxRunMaxTurns, "runMaxTurns", "off"),
                 cap_refusal(request.run_max_minutes, kMaxRunMaxMinutes, "runMaxMinutes", "off"),
                 cap_refusal(request.run_max_tokens_w, kMaxRunMaxTokensW, "runMaxTokensW", "off"),
                 cap_refusal(request.idle_sleep_minutes, kMaxRunMaxMinutes, "idleSleepMinutes", "never")})
        {
            if (bad)
            {
                return refuse(*bad);
            }
        }
        auto caps = inherited_run_caps(db, (*policy)->policy_id);
        if (!caps)
        {
            return std::unexpected(caps.error());
        }
        caps->run_max_turns = request.run_max_turns.value_or(caps->run_max_turns);
        caps->run_max_minutes = request.run_max_minutes.value_or(caps->run_max_minutes);
        caps->run_max_tokens_w = request.run_max_tokens_w.value_or(caps->run_max_tokens_w);
        caps->idle_sleep_minutes = request.idle_sleep_minutes.value_or(caps->idle_sleep_minutes);

        auto label = derive_variant_label(db, workspace_id, **policy, request.variant_key);
        if (!label)
        {
            return std::unexpected(label.error());
        }
        if (check)
        {
            if (auto refusal = check(revision, policy_key, *label))
            {
                return refuse(std::move(*refusal));
            }
        }

        auto sp = Savepoint::begin(db);
        if (!sp)
        {
            return std::unexpected(sp.error());
        }
        auto profile_id = new_id(db);
        if (!profile_id)
        {
            return std::unexpected(profile_id.error());
        }
        auto variant_id = new_id(db);
        if (!variant_id)
        {
            return std::unexpected(variant_id.error());
        }
        const RolePolicyRevisionRow& p = **policy_revision;
        const std::int64_t bits = p.capability_bits & kPolicyDataCapabilityMask;
        const std::int64_t flags = bits & kPolicyProfileFlagBits;
        if (auto r = exec(db,
                "INSERT INTO agent_profile (profile_id, workspace_id, name, role, endpoint_id, model, effort, permission_mode, "
                "system_prompt_append, allowed_tools, can_delegate, can_notify_users, max_delegation_depth, author_id, "
                "enable_permission_prompts, can_build_primary_checkout, capability_flags, context_mode, context_threshold_tokens, "
                "default_brief_ref, instruction_mode, harness, run_max_turns, run_max_minutes, run_max_tokens_w, idle_sleep_minutes, "
                "created_at, updated_at) "
                "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, {NOW}, {NOW})",
                {text(*profile_id), integer(workspace_id), text(*label), text(p.category), text_or_null(revision.endpoint_id),
                    text_or_null(revision.model), text_or_null(revision.effort), text_or_null(revision.permission_mode),
                    text_or_null(p.system_prompt_append), text_or_null(p.allowed_tools_json), integer((bits & kPolicyCapDelegate) ? 1 : 0),
                    integer((bits & kPolicyCapNotifyUsers) ? 1 : 0), integer(p.max_delegation_depth), integer_or_null(request.author_id),
                    integer(revision.enable_permission_prompts ? 1 : 0), integer((bits & kPolicyCapBuildPrimaryCheckout) ? 1 : 0),
                    integer(flags), text(revision.context_mode), integer(revision.context_threshold_tokens),
                    text_or_null(p.default_brief_ref), text(revision.instruction_mode), text(harness), integer(caps->run_max_turns),
                    integer(caps->run_max_minutes), integer(caps->run_max_tokens_w), integer(caps->idle_sleep_minutes)});
            !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = exec(db,
                "INSERT INTO execution_variant (variant_id, workspace_id, policy_id, variant_key, label, profile_id, enabled, "
                "approved_by, approved_at, is_default, current_revision, created_at, updated_at) "
                "VALUES (?, ?, ?, ?, ?, ?, 0, NULL, NULL, 0, 1, {NOW}, {NOW})",
                {text(*variant_id), integer(workspace_id), text((*policy)->policy_id), text(request.variant_key), text(*label),
                    text(*profile_id)});
            !r)
        {
            return std::unexpected(r.error());
        }
        revision.variant_id = *variant_id;
        if (auto r = insert_variant_revision(db, revision); !r)
        {
            return std::unexpected(r.error());
        }
        // A variant added to an existing role is a saved edit -- one policy revision
        // (create_role_policy / import_role_policy hold a batch: a new role stays at revision 1).
        if (auto r = owe_policy_revision(db, (*policy)->policy_id, request.author_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = sp->release(); !r)
        {
            return std::unexpected(r.error());
        }
        out.variant_id = *variant_id;
        out.profile_id = *profile_id;
        out.label = *label;
        return out;
    }

    std::expected<VariantPatchResult, Error> update_variant_in_policy(Database& db, std::int64_t workspace_id,
        std::string_view policy_key, std::string_view variant_key, const VariantPatch& patch, const VariantRevisionCheck& check)
    {
        VariantPatchResult out;
        auto policy = find_role_policy_by_key(db, workspace_id, policy_key);
        if (!policy)
        {
            return std::unexpected(policy.error());
        }
        if (!policy->has_value())
        {
            return out;
        }
        auto variant = find_live_variant_by_key(db, (*policy)->policy_id, variant_key);
        if (!variant)
        {
            return std::unexpected(variant.error());
        }
        if (!variant->has_value())
        {
            return out;
        }
        out.found = true;
        const auto refuse = [&out](std::string message) {
            out.refusal = std::move(message);
            return out;
        };
        if ((*variant)->profile_id.empty())
        {
            return refuse("variant \"" + std::string(variant_key) + "\" has no profile mirror to edit");
        }
        auto profile = get_agent_profile(db, (*variant)->profile_id, workspace_id);
        if (!profile)
        {
            return std::unexpected(profile.error());
        }
        if (!profile->has_value())
        {
            return refuse("variant \"" + std::string(variant_key) + "\"'s profile mirror cannot be resolved");
        }
        AgentProfileRow after = **profile;
        AgentProfileUpdate update;
        if (patch.harness)
        {
            const auto harness_key = Orchestrator::normalize_harness_key(*patch.harness);
            if (patch.harness->empty() || !harness_key)
            {
                return refuse("harness must be claude_code or codex (a variant never inherits the instance default)");
            }
            after.harness = std::string(*harness_key);
            update.harness = after.harness;
        }
        if (patch.model)
        {
            after.model = *patch.model;
            update.model = *patch.model;
        }
        if (patch.effort)
        {
            after.effort = *patch.effort;
            update.effort = *patch.effort;
        }
        if (patch.permission_mode)
        {
            after.permission_mode = *patch.permission_mode;
            update.permission_mode = *patch.permission_mode;
        }
        if (patch.endpoint_id)
        {
            if (!patch.endpoint_id->empty())
            {
                auto exists = endpoint_exists(db, *patch.endpoint_id);
                if (!exists)
                {
                    return std::unexpected(exists.error());
                }
                if (!*exists)
                {
                    return refuse("no endpoint \"" + *patch.endpoint_id + "\"");
                }
            }
            after.endpoint_id = *patch.endpoint_id;
            update.endpoint_id = *patch.endpoint_id;
        }
        // The V extras. Mode and threshold are validated by the profile write below
        // too; refused here first so the reply is a 409 with the field's wire name, nothing written.
        if (patch.instruction_mode)
        {
            if (*patch.instruction_mode != "replace" && *patch.instruction_mode != "append")
            {
                return refuse("instructionMode must be replace or append");
            }
            after.instruction_mode = *patch.instruction_mode;
            update.instruction_mode = *patch.instruction_mode;
        }
        if (patch.enable_permission_prompts)
        {
            after.enable_permission_prompts = *patch.enable_permission_prompts;
            update.enable_permission_prompts = *patch.enable_permission_prompts;
        }
        if (patch.context_mode)
        {
            if (!is_valid_context_mode(*patch.context_mode))
            {
                return refuse("contextMode must be \"off\", \"rotate\" or \"compact\"");
            }
            after.context_mode = *patch.context_mode;
            update.context_mode = *patch.context_mode;
        }
        if (patch.context_threshold_tokens)
        {
            if (*patch.context_threshold_tokens < kMinContextThresholdTokens || *patch.context_threshold_tokens > kMaxContextThresholdTokens)
            {
                return refuse("contextThresholdTokens must be between " + std::to_string(kMinContextThresholdTokens) + " and " +
                    std::to_string(kMaxContextThresholdTokens));
            }
            after.context_threshold_tokens = *patch.context_threshold_tokens;
            update.context_threshold_tokens = *patch.context_threshold_tokens;
        }
        // The profile write validates these too; refused here first, like the threshold above.
        const auto cap_out_of_range = [](const std::optional<std::int64_t>& value, std::int64_t max) { return value && (*value < 0 || *value > max); };
        if (cap_out_of_range(patch.run_max_turns, kMaxRunMaxTurns))
        {
            return refuse("runMaxTurns must be between 0 and " + std::to_string(kMaxRunMaxTurns) + " (0 = off)");
        }
        if (cap_out_of_range(patch.run_max_minutes, kMaxRunMaxMinutes))
        {
            return refuse("runMaxMinutes must be between 0 and " + std::to_string(kMaxRunMaxMinutes) + " (0 = off)");
        }
        if (cap_out_of_range(patch.run_max_tokens_w, kMaxRunMaxTokensW))
        {
            return refuse("runMaxTokensW must be between 0 and " + std::to_string(kMaxRunMaxTokensW) + " (0 = off)");
        }
        if (cap_out_of_range(patch.idle_sleep_minutes, kMaxRunMaxMinutes))
        {
            return refuse("idleSleepMinutes must be between 0 and " + std::to_string(kMaxRunMaxMinutes) + " (0 = never)");
        }
        update.run_max_turns = patch.run_max_turns;
        update.run_max_minutes = patch.run_max_minutes;
        update.run_max_tokens_w = patch.run_max_tokens_w;
        update.idle_sleep_minutes = patch.idle_sleep_minutes;
        if (patch.harness || patch.enable_permission_prompts || patch.context_mode)
        {
            // A harness switch never leaves behind a switch the new harness cannot honour (nor does
            // setting one on a harness without the capability -- it is cleared and named, as the resolver would).
            auto effective = effective_harness_key(db, after.harness);
            if (!effective)
            {
                return std::unexpected(effective.error());
            }
            if (after.enable_permission_prompts && !harness_takes_prompts(*effective))
            {
                after.enable_permission_prompts = false;
                update.enable_permission_prompts = false;
                out.cleared.emplace_back("enablePermissionPrompts");
            }
            if (after.context_mode != kContextModeOff && !harness_takes_context_mode(*effective, after.context_mode))
            {
                after.context_mode = std::string(kContextModeOff);
                update.context_mode = after.context_mode;
                out.cleared.emplace_back("contextMode");
            }
        }
        if (check)
        {
            ExecutionVariantRevisionRow next = variant_fields_from_profile(after);
            next.variant_id = (*variant)->variant_id;
            if (auto refusal = check(next, policy_key, (*variant)->label))
            {
                return refuse(std::move(*refusal));
            }
        }
        auto updated = update_agent_profile(db, (*variant)->profile_id, workspace_id, update);
        if (!updated)
        {
            return std::unexpected(updated.error());
        }
        if (!*updated)
        {
            out.found = false;
        }
        return out;
    }

    // ---- The role owns P, the profile is a derived mirror ----------

    std::expected<RolePolicyPatchResult, Error> update_role_policy(
        Database& db, std::int64_t workspace_id, std::string_view policy_key, const RolePolicyPatch& patch)
    {
        RolePolicyPatchResult out;
        auto policy = find_role_policy_by_key(db, workspace_id, policy_key);
        if (!policy)
        {
            return std::unexpected(policy.error());
        }
        if (!policy->has_value())
        {
            return out;
        }
        out.found = true;
        out.policy_revision = (*policy)->current_revision;
        const auto refuse = [&out](std::string message) {
            out.refusal = std::move(message);
            return out;
        };
        if (patch.category && patch.category->empty())
        {
            return refuse("category cannot be empty");
        }
        if (patch.max_delegation_depth && (*patch.max_delegation_depth < 0 || *patch.max_delegation_depth > 5))
        {
            return refuse("maxDelegationDepth must be between 0 and 5");
        }
        auto current = get_policy_revision(db, (*policy)->policy_id, (*policy)->current_revision);
        if (!current)
        {
            return std::unexpected(current.error());
        }
        if (!current->has_value())
        {
            return refuse("the policy's current revision cannot be resolved");
        }
        RolePolicyRevisionRow next = **current;
        next.category = patch.category.value_or(next.category);
        next.system_prompt_append = patch.system_prompt_append.value_or(next.system_prompt_append);
        next.allowed_tools_json = patch.allowed_tools_json.value_or(next.allowed_tools_json);
        next.max_delegation_depth = patch.max_delegation_depth.value_or(next.max_delegation_depth);
        next.default_brief_ref = patch.default_brief_ref.value_or(next.default_brief_ref);
        next.capability_bits =
            ((next.capability_bits | patch.set_bits) & ~patch.clear_bits) & kPolicyDataCapabilityMask; // gate bits never representable
        if (policy_field_differences(next, **current).empty())
        {
            return out; // nothing changed: no revision
        }
        auto sp = Savepoint::begin(db);
        if (!sp)
        {
            return std::unexpected(sp.error());
        }
        next.revision = (*policy)->current_revision + 1;
        next.author_id = patch.author_id;
        if (auto r = insert_policy_revision(db, next); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = exec(db, "UPDATE role_policy SET current_revision = ?, updated_at = {NOW} WHERE policy_id = ?",
                {integer(next.revision), text(next.policy_id)});
            !r)
        {
            return std::unexpected(r.error());
        }
        // The mirror, refreshed FROM the revision: every live profile of this policy shows exactly its P fields
        // (capability_flags keeps any bit that is not a policy bit).
        const std::int64_t flag_bits = kPolicyProfileFlagBits;
        if (auto r = exec(db,
                "UPDATE agent_profile SET role = ?, allowed_tools = ?, can_delegate = ?, can_notify_users = ?, can_build_primary_checkout = ?, "
                "capability_flags = (capability_flags & ?) | ?, max_delegation_depth = ?, system_prompt_append = ?, default_brief_ref = ?, "
                "updated_at = {NOW} WHERE profile_id IN (SELECT profile_id FROM execution_variant WHERE policy_id = ? "
                "AND retired_at IS NULL AND profile_id IS NOT NULL)",
                {text(next.category), text_or_null(next.allowed_tools_json), integer(next.has(kPolicyCapDelegate) ? 1 : 0),
                    integer(next.has(kPolicyCapNotifyUsers) ? 1 : 0), integer(next.has(kPolicyCapBuildPrimaryCheckout) ? 1 : 0),
                    integer(~flag_bits), integer(next.capability_bits & flag_bits), integer(next.max_delegation_depth),
                    text_or_null(next.system_prompt_append), text_or_null(next.default_brief_ref), text(next.policy_id)});
            !r)
        {
            return std::unexpected(r.error());
        }
        // A shared policy: every other role of its group takes the same fields (category stays each role's).
        if (auto r = propagate_to_share_group(db, next.policy_id, next, patch.author_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = sp->release(); !r)
        {
            return std::unexpected(r.error());
        }
        out.changed = true;
        out.policy_revision = next.revision;
        return out;
    }

    std::expected<RoleCreateResult, Error> create_role_policy(
        Database& db, std::int64_t workspace_id, const RoleCreateRequest& request, const VariantRevisionCheck& check)
    {
        RoleCreateResult out;
        const auto refuse = [&out](std::string message) {
            out.refusal = std::move(message);
            return out;
        };
        if (request.display_name.empty())
        {
            return refuse("displayName is required");
        }
        const auto harness_key = Orchestrator::normalize_harness_key(request.variant.harness);
        if (request.variant.harness.empty() || !harness_key)
        {
            return refuse("harness is required for a new role's first variant: claude_code or codex");
        }
        VariantCreateRequest first = request.variant;
        first.harness = std::string(*harness_key);
        first.copy_from.clear(); // a new role has no sibling to copy from
        if (first.variant_key.empty())
        {
            first.variant_key = variant_key_for_harness(first.harness);
        }

        // ONE outer SAVEPOINT: a refusal or an error anywhere below rolls the policy back with it.
        auto sp = Savepoint::begin(db);
        if (!sp)
        {
            return std::unexpected(sp.error());
        }
        const PolicyBumpBatch batch; // The first variant of a NEW role does not bump it past revision 1
        auto key = allocate_policy_key(db, workspace_id, request.display_name);
        if (!key)
        {
            return std::unexpected(key.error());
        }
        auto policy_id = new_id(db);
        if (!policy_id)
        {
            return std::unexpected(policy_id.error());
        }
        if (auto r = exec(db,
                "INSERT INTO role_policy (policy_id, workspace_id, policy_key, display_name, current_revision, created_at, updated_at) "
                "VALUES (?, ?, ?, ?, 1, {NOW}, {NOW})",
                {text(*policy_id), integer(workspace_id), text(*key), text(request.display_name)});
            !r)
        {
            return std::unexpected(r.error());
        }
        RolePolicyRevisionRow revision;
        revision.policy_id = *policy_id;
        revision.revision = 1;
        revision.category = request.category.empty() ? *key : request.category;
        revision.permission_ceiling =
            std::string(Orchestrator::permission_class_key(Orchestrator::default_permission_ceiling_for_key(*key)));
        revision.author_id = first.author_id;
        if (auto r = insert_policy_revision(db, revision); !r)
        {
            return std::unexpected(r.error());
        }
        auto created = create_variant_in_policy(db, workspace_id, *key, first, check);
        if (!created)
        {
            return std::unexpected(created.error());
        }
        if (!created->found)
        {
            return std::unexpected(Error{.code = 0, .message = "role policy: the new policy \"" + *key + "\" could not be read back"});
        }
        if (!created->refusal.empty())
        {
            return refuse(created->refusal); // `sp` rolls the policy back
        }
        // The only variant is the role's default (role=<key> launches it) -- unless it is metered
        // (a metered variant is never a default; it is picked explicitly per launch).
        auto metered = metered_endpoint_label(db, first.endpoint_id);
        if (!metered)
        {
            return std::unexpected(metered.error());
        }
        if (!metered->has_value())
        {
            if (auto r = exec(db, "UPDATE execution_variant SET is_default = 1 WHERE variant_id = ?", {text(created->variant_id)}); !r)
            {
                return std::unexpected(r.error());
            }
        }
        if (auto r = sp->release(); !r)
        {
            return std::unexpected(r.error());
        }
        out.policy_id = *policy_id;
        out.policy_key = *key;
        out.variant_key = first.variant_key;
        out.variant = std::move(*created);
        return out;
    }

    std::expected<VariantActionResult, Error> retire_variant_in_policy(
        Database& db, std::int64_t workspace_id, std::string_view policy_key, std::string_view variant_key)
    {
        auto policy = find_role_policy_by_key(db, workspace_id, policy_key);
        if (!policy)
        {
            return std::unexpected(policy.error());
        }
        if (!policy->has_value())
        {
            return VariantActionResult{};
        }
        auto variant = find_live_variant_by_key(db, (*policy)->policy_id, variant_key);
        if (!variant)
        {
            return std::unexpected(variant.error());
        }
        if (!variant->has_value())
        {
            return VariantActionResult{};
        }
        const ExecutionVariantRow& v = **variant;
        auto live = live_variant_count(db, v.policy_id);
        if (!live)
        {
            return std::unexpected(live.error());
        }
        if (*live <= 1)
        {
            return VariantActionResult{.found = true,
                .refusal = "variant \"" + v.label + "\" is the last live variant of role \"" + std::string(policy_key) +
                    "\" -- a role keeps at least one; add another variant before retiring this one"};
        }
        // Bound sessions (and pre-v98 rows the frozen alias maps onto this variant) that are still running.
        auto running = many<std::string>(db,
            "SELECT session_id || CASE WHEN COALESCE(title, '') = '' THEN '' ELSE ' (' || title || ')' END FROM agent_session "
            "WHERE status IN ('running', 'sleeping') AND (variant_id = ? OR (policy_id IS NULL AND workspace_id = ? AND role = ?)) ORDER BY session_id",
            {text(v.variant_id), integer(workspace_id), text(v.label)}, [](const Statement& s) { return s.column_text(0); });
        if (!running)
        {
            return std::unexpected(running.error());
        }
        if (!running->empty())
        {
            std::string names;
            for (const auto& name : *running)
            {
                names += (names.empty() ? "" : ", ") + name;
            }
            return VariantActionResult{.found = true,
                .refusal = "variant \"" + v.label + "\" has " + std::to_string(running->size()) + " running or sleeping session(s): " + names +
                    " -- it can be retired once they have exited"};
        }
        // The mirror goes the way a profile delete takes it: the variant retired (label freed), the profile row gone.
        if (!v.profile_id.empty())
        {
            auto deleted = delete_agent_profile(db, v.profile_id, workspace_id);
            if (!deleted)
            {
                return std::unexpected(deleted.error());
            }
            if (*deleted)
            {
                return VariantActionResult{.found = true};
            }
        }
        // No (readable) mirror: retire the variant row alone.
        if (auto r = exec(db,
                "UPDATE execution_variant SET retired_at = {NOW}, enabled = 0, is_default = 0, profile_id = NULL, "
                "updated_at = {NOW} WHERE variant_id = ?",
                {text(v.variant_id)});
            !r)
        {
            return std::unexpected(r.error());
        }
        return VariantActionResult{.found = true};
    }

    std::expected<VariantActionResult, Error> set_policy_permission_ceiling(Database& db, std::int64_t workspace_id,
        std::string_view policy_key, std::string_view ceiling, std::optional<std::int64_t> author_id)
    {
        if (!Orchestrator::permission_class_from_key(ceiling))
        {
            return VariantActionResult{.found = true, .refusal = "permissionCeiling must be read_only, ask, accept_edits or unrestricted"};
        }
        auto policy = find_role_policy_by_key(db, workspace_id, policy_key);
        if (!policy)
        {
            return std::unexpected(policy.error());
        }
        if (!policy->has_value())
        {
            return VariantActionResult{};
        }
        auto current = get_policy_revision(db, (*policy)->policy_id, (*policy)->current_revision);
        if (!current)
        {
            return std::unexpected(current.error());
        }
        if (!current->has_value())
        {
            return VariantActionResult{.found = true, .refusal = "the policy's current revision cannot be resolved"};
        }
        if ((*current)->permission_ceiling == ceiling)
        {
            return VariantActionResult{.found = true};
        }
        auto sp = Savepoint::begin(db);
        if (!sp)
        {
            return std::unexpected(sp.error());
        }
        RolePolicyRevisionRow next = **current;
        next.revision = (*policy)->current_revision + 1;
        next.permission_ceiling = std::string(ceiling);
        next.author_id = author_id;
        if (auto r = insert_policy_revision(db, next); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = exec(db, "UPDATE role_policy SET current_revision = ?, updated_at = {NOW} WHERE policy_id = ?",
                {integer(next.revision), text((*policy)->policy_id)});
            !r)
        {
            return std::unexpected(r.error());
        }
        // Editing a shared policy reaches every role of its group.
        if (auto r = propagate_to_share_group(db, (*policy)->policy_id, next, author_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = sp->release(); !r)
        {
            return std::unexpected(r.error());
        }
        return VariantActionResult{.found = true};
    }

    std::expected<PolicyShareGroup, Error> policy_share_group(Database& db, std::string_view policy_id)
    {
        auto target = policy_ref_target(db, policy_id);
        if (!target)
        {
            return std::unexpected(target.error());
        }
        PolicyShareGroup group;
        group.root_policy_id = target->empty() ? std::string(policy_id) : *target;
        auto members = many<RolePolicyRow>(db,
            std::string(kPolicySelect) +
                "WHERE policy_id = ? OR policy_id IN (SELECT policy_id FROM role_policy_ref WHERE ref_policy_id = ?) ORDER BY policy_key",
            {text(group.root_policy_id), text(group.root_policy_id)}, policy_from);
        if (!members)
        {
            return std::unexpected(members.error());
        }
        group.members = std::move(*members);
        return group;
    }

    std::expected<VariantActionResult, Error> share_policy_with_role(Database& db, std::int64_t workspace_id, std::string_view policy_key,
        std::string_view role, std::optional<std::int64_t> author_id)
    {
        auto source = find_role_policy_by_key(db, workspace_id, policy_key);
        if (!source)
        {
            return std::unexpected(source.error());
        }
        if (!source->has_value())
        {
            return VariantActionResult{};
        }
        auto named = find_named_role(db, workspace_id, role);
        if (!named)
        {
            return std::unexpected(named.error());
        }
        if (!named->refusal.empty())
        {
            return VariantActionResult{.found = true, .refusal = named->refusal};
        }
        const RolePolicyRow& target = *named->row;
        // The group root: a share of a referencing role's key means its root (one level, never a chain).
        auto source_target = policy_ref_target(db, (*source)->policy_id);
        if (!source_target)
        {
            return std::unexpected(source_target.error());
        }
        auto root = source_target->empty() ? std::optional<RolePolicyRow>(**source) : std::optional<RolePolicyRow>{};
        if (!root)
        {
            auto loaded = get_role_policy(db, *source_target);
            if (!loaded)
            {
                return std::unexpected(loaded.error());
            }
            if (!loaded->has_value())
            {
                return VariantActionResult{.found = true, .refusal = "policy \"" + std::string(policy_key) + "\" references a missing policy"};
            }
            root = **loaded;
        }
        if (target.policy_id == root->policy_id)
        {
            return VariantActionResult{.found = true,
                .refusal = "role \"" + target.display_name + "\" already uses policy \"" + root->policy_key + "\" (it is that policy)"};
        }
        auto current_target = policy_ref_target(db, target.policy_id);
        if (!current_target)
        {
            return std::unexpected(current_target.error());
        }
        if (*current_target == root->policy_id)
        {
            return VariantActionResult{.found = true}; // already shared: a no-op
        }
        auto target_group = policy_share_group(db, target.policy_id);
        if (!target_group)
        {
            return std::unexpected(target_group.error());
        }
        if (current_target->empty() && target_group->members.size() > 1)
        {
            std::string names;
            for (const auto& m : target_group->members)
            {
                if (m.policy_id != target.policy_id)
                {
                    names += (names.empty() ? "" : ", ") + m.display_name;
                }
            }
            return VariantActionResult{.found = true,
                .refusal = "role \"" + target.display_name + "\"'s policy is itself shared by " + names +
                    " -- unshare those roles first (a shared policy never chains)"};
        }
        for (const RolePolicyRow* row : std::initializer_list<const RolePolicyRow*>{&*root, &target})
        {
            auto live = live_variant_count(db, row->policy_id);
            if (!live)
            {
                return std::unexpected(live.error());
            }
            if (*live == 0)
            {
                return VariantActionResult{.found = true,
                    .refusal = "policy \"" + row->policy_key + "\" has no live variant (no roster entry launches it)"};
            }
        }
        auto root_revision = get_policy_revision(db, root->policy_id, root->current_revision);
        if (!root_revision)
        {
            return std::unexpected(root_revision.error());
        }
        if (!root_revision->has_value())
        {
            return VariantActionResult{.found = true, .refusal = "the shared policy's current revision cannot be resolved"};
        }
        auto sp = Savepoint::begin(db);
        if (!sp)
        {
            return std::unexpected(sp.error());
        }
        // ON CONFLICT ... DO UPDATE: a role already sharing another group moves to this one.
        // (Every column of role_policy_ref is in the SET, so this equals the old
        // replace-style delete+reinsert; nothing references the table.)
        if (auto r = exec(db,
                "INSERT INTO role_policy_ref (policy_id, ref_policy_id, created_by, created_at) VALUES (?, ?, ?, {NOW}) "
                "ON CONFLICT (policy_id) DO UPDATE SET ref_policy_id = excluded.ref_policy_id, created_by = excluded.created_by, "
                "created_at = excluded.created_at",
                {text(target.policy_id), text(root->policy_id), integer_or_null(author_id)});
            !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = adopt_shared_policy_fields(db, target.policy_id, **root_revision, author_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = sp->release(); !r)
        {
            return std::unexpected(r.error());
        }
        return VariantActionResult{.found = true};
    }

    std::expected<VariantActionResult, Error> unshare_policy(
        Database& db, std::int64_t workspace_id, std::string_view policy_key, std::string_view role)
    {
        auto policy = find_role_policy_by_key(db, workspace_id, policy_key);
        if (!policy)
        {
            return std::unexpected(policy.error());
        }
        if (!policy->has_value())
        {
            return VariantActionResult{};
        }
        auto group = policy_share_group(db, (*policy)->policy_id);
        if (!group)
        {
            return std::unexpected(group.error());
        }
        std::string target_id;
        if (!role.empty())
        {
            auto named = find_named_role(db, workspace_id, role);
            if (!named)
            {
                return std::unexpected(named.error());
            }
            if (!named->refusal.empty())
            {
                return VariantActionResult{.found = true, .refusal = named->refusal};
            }
            auto named_target = policy_ref_target(db, named->row->policy_id);
            if (!named_target)
            {
                return std::unexpected(named_target.error());
            }
            if (*named_target != group->root_policy_id)
            {
                return VariantActionResult{.found = true,
                    .refusal = "role \"" + named->row->display_name + "\" does not share policy \"" + std::string(policy_key) + "\""};
            }
            target_id = named->row->policy_id;
        }
        else if (group->root_policy_id != (*policy)->policy_id)
        {
            target_id = (*policy)->policy_id;
        }
        else if (group->members.size() > 1)
        {
            std::string names;
            for (const auto& m : group->members)
            {
                if (m.policy_id != (*policy)->policy_id)
                {
                    names += (names.empty() ? "" : ", ") + m.display_name;
                }
            }
            return VariantActionResult{.found = true,
                .refusal = "policy \"" + std::string(policy_key) + "\" is the shared policy of " + names +
                    " -- pass `role` to give one of them its own copy again"};
        }
        else
        {
            return VariantActionResult{.found = true, .refusal = "policy \"" + std::string(policy_key) + "\" is not shared"};
        }
        // The role already holds the shared content as its own current
        // revision (materialised at share and at every edit), so dropping the
        // reference IS "its own copy again at the current revision".
        if (auto r = exec(db, "DELETE FROM role_policy_ref WHERE policy_id = ?", {text(target_id)}); !r)
        {
            return std::unexpected(r.error());
        }
        return VariantActionResult{.found = true};
    }

    std::expected<std::optional<std::int64_t>, Error> apply_policy_to_running_sessions(
        Database& db, std::int64_t workspace_id, std::string_view policy_key)
    {
        auto policy = find_role_policy_by_key(db, workspace_id, policy_key);
        if (!policy)
        {
            return std::unexpected(policy.error());
        }
        if (!policy->has_value())
        {
            return std::optional<std::int64_t>{};
        }
        auto sp = Savepoint::begin(db);
        if (!sp)
        {
            return std::unexpected(sp.error());
        }
        // Bound sessions: the policy's current revision, and each session's
        // own variant's current revision (the daemon-read context mode and
        // threshold follow). What the live PROCESS was spawned with (model,
        // effort, harness, endpoint) cannot change mid-process: the row's own
        // model/effort/harness/endpoint columns keep recording it, and a
        // resume reuses those, never the variant revision.
        if (auto r = exec(db,
                "UPDATE agent_session SET policy_revision = ?, "
                "variant_revision = COALESCE((SELECT v.current_revision FROM execution_variant v WHERE v.variant_id = agent_session.variant_id), variant_revision) "
                "WHERE workspace_id = ? AND status = 'running' AND policy_id = ? AND (policy_revision <> ? OR variant_revision <> "
                "COALESCE((SELECT v.current_revision FROM execution_variant v WHERE v.variant_id = agent_session.variant_id), variant_revision))",
                {integer((*policy)->current_revision), integer(workspace_id), text((*policy)->policy_id), integer((*policy)->current_revision)});
            !r)
        {
            return std::unexpected(r.error());
        }
        auto moved = changes(db);
        if (!moved)
        {
            return std::unexpected(moved.error());
        }
        // Legacy (pre-v98) running rows aliased onto this policy: give them
        // an explicit binding at the current policy revision.
        if (auto r = exec(db,
                "UPDATE agent_session SET policy_id = (SELECT a.policy_id FROM legacy_role_alias a WHERE a.workspace_id = agent_session.workspace_id AND a.label = agent_session.role), "
                "policy_revision = ?, "
                "variant_id = (SELECT a.variant_id FROM legacy_role_alias a WHERE a.workspace_id = agent_session.workspace_id AND a.label = agent_session.role), "
                "variant_revision = (SELECT v.current_revision FROM execution_variant v JOIN legacy_role_alias a ON a.variant_id = v.variant_id "
                "WHERE a.workspace_id = agent_session.workspace_id AND a.label = agent_session.role), "
                "selected_by = 'legacy_name' "
                "WHERE workspace_id = ? AND status = 'running' AND policy_id IS NULL AND role IS NOT NULL AND role <> '' "
                "AND EXISTS (SELECT 1 FROM legacy_role_alias a WHERE a.workspace_id = agent_session.workspace_id AND a.label = agent_session.role AND a.policy_id = ?)",
                {integer((*policy)->current_revision), integer(workspace_id), text((*policy)->policy_id)});
            !r)
        {
            return std::unexpected(r.error());
        }
        auto legacy = changes(db);
        if (!legacy)
        {
            return std::unexpected(legacy.error());
        }
        if (auto r = sp->release(); !r)
        {
            return std::unexpected(r.error());
        }
        return std::optional<std::int64_t>{*moved + *legacy};
    }

    std::expected<ProfileParityReport, Error> check_profile_parity(
        Database& db, std::int64_t workspace_id, std::string_view label_a, std::string_view label_b)
    {
        ProfileParityReport report;
        std::optional<ResolvedPolicyBinding> bindings[2];
        const std::string_view labels[2] = {label_a, label_b};
        auto instance = get_instance_harness_settings(db);
        if (!instance)
        {
            return std::unexpected(instance.error());
        }
        for (int i = 0; i < 2; ++i)
        {
            auto variant = find_live_variant_by_label(db, workspace_id, labels[i]);
            if (!variant)
            {
                return std::unexpected(variant.error());
            }
            if (!variant->has_value())
            {
                continue;
            }
            auto loaded = load_current_binding(db, (*variant)->variant_id);
            if (!loaded)
            {
                return std::unexpected(loaded.error());
            }
            bindings[i] = std::move(*loaded);
        }
        report.a_found = bindings[0].has_value();
        report.b_found = bindings[1].has_value();
        if (!report.a_found || !report.b_found)
        {
            return report;
        }
        for (const auto& field : policy_field_differences(bindings[0]->policy_revision, bindings[1]->policy_revision))
        {
            report.differences.push_back(field + " differs");
        }
        for (int i = 0; i < 2; ++i)
        {
            const auto& b = *bindings[i];
            std::string harness = b.variant_revision.harness;
            if (harness.empty())
            {
                harness = instance->default_harness.empty() ? std::string("claude_code") : instance->default_harness;
            }
            const std::uint32_t bits = Orchestrator::policy_gate_capabilities(b.policy.policy_key, harness);
            report.notes.push_back(std::string(labels[i]) + ": policy \"" + b.policy.policy_key + "\" rev " +
                std::to_string(b.policy_revision.revision) + ", variant \"" + b.variant.variant_key + "\" on " + harness +
                ", code-table gate bits " + std::to_string(bits) + (b.variant.enabled ? "" : " (disabled)"));
            if (Orchestrator::harness_family(harness) == Orchestrator::kHarnessFamilyClaude)
            {
                const auto cls = Orchestrator::claude_permission_class(b.variant_revision.permission_mode);
                const auto ceiling =
                    Orchestrator::permission_class_from_key(b.policy_revision.permission_ceiling).value_or(Orchestrator::PermissionClass::ReadOnly);
                if (static_cast<int>(cls) > static_cast<int>(ceiling))
                {
                    report.differences.push_back(std::string(labels[i]) + ": permission mode \"" + b.variant_revision.permission_mode +
                        "\" is above its policy's ceiling " + b.policy_revision.permission_ceiling);
                }
            }
        }
        return report;
    }

    std::expected<std::string, Error> get_task_preferred_variant(Database& db, std::string_view task_id)
    {
        auto found = one<std::string>(db, "SELECT COALESCE(preferred_variant, '') FROM task WHERE task_id = ?", {text(task_id)},
            [](const Statement& s) { return s.column_text(0); });
        if (!found)
        {
            return std::unexpected(found.error());
        }
        return found->value_or(std::string());
    }

    std::expected<bool, Error> check_task_preferred_variant(Database& db, std::string_view task_id, std::string_view variant_key)
    {
        if (!variant_key.empty() && policy_slug(variant_key) != variant_key)
        {
            return std::unexpected(Error{.code = 0, .message = "preferredVariant must be a variant key slug ([a-z0-9-]), e.g. \"codex\""});
        }
        auto workspace = one<std::int64_t>(db, "SELECT workspace_id FROM task WHERE task_id = ?", {text(task_id)},
            [](const Statement& s) { return s.column_int64(0); });
        if (!workspace)
        {
            return std::unexpected(workspace.error());
        }
        if (!workspace->has_value())
        {
            return false;
        }
        if (variant_key.empty())
        {
            return true;
        }
        // A task preference never selects a METERED (API-billed) variant. Fail
        // closed: ANY live variant of that key in the workspace (enabled or not, under any policy) whose current
        // revision runs on a metered endpoint refuses the key -- it names them all.
        auto keyed = many<std::pair<std::string, std::string>>(db,
            "SELECT v.label, COALESCE(r.endpoint_id, '') FROM execution_variant v "
            "JOIN execution_variant_revision r ON r.variant_id = v.variant_id AND r.revision = v.current_revision "
            "WHERE v.workspace_id = ? AND v.variant_key = ? AND v.retired_at IS NULL ORDER BY v.label",
            {integer(**workspace), text(variant_key)},
            [](const Statement& s) { return std::pair<std::string, std::string>{s.column_text(0), s.column_text(1)}; });
        if (!keyed)
        {
            return std::unexpected(keyed.error());
        }
        std::string metered_listed;
        for (const auto& [label, endpoint_id] : *keyed)
        {
            auto metered = metered_endpoint_label(db, endpoint_id);
            if (!metered)
            {
                return std::unexpected(metered.error());
            }
            if (metered->has_value())
            {
                metered_listed += (metered_listed.empty() ? "" : ", ") + ("\"" + label + "\" on \"" + **metered + "\"");
            }
        }
        if (!metered_listed.empty())
        {
            return std::unexpected(Error{.code = kPreferredVariantMeteredRefusal,
                .message = "preferredVariant \"" + std::string(variant_key) + "\" names a metered (API-billed) execution variant (" +
                    metered_listed + ") \xE2\x80\x94 a task preference never selects a metered variant; launch it explicitly"});
        }
        // Known = a live variant row of that key in the task's workspace;
        // usable = enabled. One refusal text covers unknown, retired and
        // disabled alike, listing what WOULD be accepted.
        auto enabled_keys = many<std::string>(db,
            "SELECT DISTINCT variant_key FROM execution_variant WHERE workspace_id = ? AND retired_at IS NULL AND enabled = 1 "
            "ORDER BY variant_key",
            {integer(**workspace)}, [](const Statement& s) { return s.column_text(0); });
        if (!enabled_keys)
        {
            return std::unexpected(enabled_keys.error());
        }
        std::string listed;
        for (const auto& key : *enabled_keys)
        {
            if (key == variant_key)
            {
                return true;
            }
            listed += (listed.empty() ? "" : ", ") + key;
        }
        return std::unexpected(Error{.code = 0,
            .message = "preferredVariant \"" + std::string(variant_key) +
                "\" is not a known, enabled execution variant key in this task's workspace (enabled: " +
                (listed.empty() ? std::string("none") : listed) + ")"});
    }

    std::expected<bool, Error> set_task_preferred_variant(
        Database& db, std::string_view task_id, std::string_view variant_key, std::optional<std::int64_t> edited_by)
    {
        auto checked = check_task_preferred_variant(db, task_id, variant_key);
        if (!checked)
        {
            return std::unexpected(checked.error());
        }
        if (!*checked)
        {
            return false;
        }
        auto savepoint = Savepoint::begin(db);
        if (!savepoint)
        {
            return std::unexpected(savepoint.error());
        }
        auto old_value = get_task_preferred_variant(db, task_id);
        if (!old_value)
        {
            return std::unexpected(old_value.error());
        }
        // The work_edit_history convention: old_value is the value before the
        // edit (NULL = was unset). The new value rides in `reason`, since
        // this table has no new_value column (and no schema change here).
        const std::string transition = "\"" + *old_value + "\" -> \"" + std::string(variant_key) + "\"";
        auto history_id = new_id(db);
        if (!history_id)
        {
            return std::unexpected(history_id.error());
        }
        if (auto r = exec(db,
                "INSERT INTO work_edit_history (history_id, entity_kind, entity_id, field_name, old_value, edited_by, edited_at, reason) "
                "VALUES (?, 'task', ?, 'preferred_variant', ?, ?, {NOW}, ?)",
                {text(*history_id), text(task_id), text_or_null(*old_value), integer_or_null(edited_by), text(transition)});
            !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = exec(db, "UPDATE task SET preferred_variant = ? WHERE task_id = ?", {text_or_null(variant_key), text(task_id)}); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = savepoint->release(); !r)
        {
            return std::unexpected(r.error());
        }
        return true;
    }

    // ---- policy import ----------------

    namespace
    {
        // The capability wire names (the PATCH route's `capabilities` object, Mcp/RoleBinding add_policy_fields).
        constexpr std::pair<std::string_view, std::int64_t> kCapabilityWireNames[] = {
            {"delegate", kPolicyCapDelegate},
            {"notifyUsers", kPolicyCapNotifyUsers},
            {"buildPrimaryCheckout", kPolicyCapBuildPrimaryCheckout},
            {"readAllTranscripts", kPolicyCapReadAllTranscripts},
            {"viewProcesses", kPolicyCapViewProcesses},
            {"contextObserver", kPolicyCapContextObserver},
            {"launchMetered", kPolicyCapLaunchMetered},
        };

        [[nodiscard]] std::string bool_text(bool v)
        {
            return v ? "true" : "false";
        }

        [[nodiscard]] std::string bytes_text(const std::string& s)
        {
            return std::to_string(s.size()) + " bytes";
        }

        // allowed_tools as compact JSON (a stored value written by an older path may carry spaces); "" = unrestricted.
        [[nodiscard]] std::string canonical_tools(const std::string& json_text)
        {
            if (json_text.empty())
            {
                return {};
            }
            try
            {
                return nlohmann::json::parse(json_text).dump();
            }
            catch (const nlohmann::json::exception&)
            {
                return json_text;
            }
        }

        [[nodiscard]] std::string tools_text(const std::string& canonical)
        {
            return canonical.empty() ? std::string("null") : canonical;
        }

        [[nodiscard]] std::string stale_refusal(std::string_view key, std::int64_t current, std::int64_t base)
        {
            return "Role \"" + std::string(key) + "\" is at revision " + std::to_string(current) + ", not " + std::to_string(base) +
                ": re-export (or re-diff against " + std::string(key) + "@" + std::to_string(current) + ".prompt) and preview again.";
        }

        // The P-field changes of `doc` against `current` (a new role: against the defaults); `patch` gets every
        // changed field.
        void diff_policy_fields(const RolePolicyDocument& doc, const RolePolicyRevisionRow& current, std::vector<PolicyFieldChange>& changes,
            RolePolicyPatch& patch)
        {
            if (doc.prompt && *doc.prompt != current.system_prompt_append)
            {
                changes.push_back({"prompt", bytes_text(current.system_prompt_append), bytes_text(*doc.prompt)});
                patch.system_prompt_append = *doc.prompt;
            }
            if (doc.category && *doc.category != current.category)
            {
                changes.push_back({"category", current.category, *doc.category});
                patch.category = *doc.category;
            }
            if (doc.max_delegation_depth && *doc.max_delegation_depth != current.max_delegation_depth)
            {
                changes.push_back({"maxDelegationDepth", std::to_string(current.max_delegation_depth), std::to_string(*doc.max_delegation_depth)});
                patch.max_delegation_depth = *doc.max_delegation_depth;
            }
            if (doc.allowed_tools_json)
            {
                const std::string before = canonical_tools(current.allowed_tools_json);
                const std::string after = canonical_tools(*doc.allowed_tools_json);
                if (before != after)
                {
                    changes.push_back({"allowedTools", tools_text(before), tools_text(after)});
                    patch.allowed_tools_json = after;
                }
            }
            if (doc.default_brief_ref && *doc.default_brief_ref != current.default_brief_ref)
            {
                changes.push_back({"defaultBriefRef", current.default_brief_ref, *doc.default_brief_ref});
                patch.default_brief_ref = *doc.default_brief_ref;
            }
            for (const auto& [name, bit] : kCapabilityWireNames)
            {
                const bool had = (current.capability_bits & bit) != 0;
                if ((doc.set_bits & bit) != 0 && !had)
                {
                    changes.push_back({"capabilities." + std::string(name), "false", "true"});
                    patch.set_bits |= bit;
                }
                else if ((doc.clear_bits & bit) != 0 && had)
                {
                    changes.push_back({"capabilities." + std::string(name), "true", "false"});
                    patch.clear_bits |= bit;
                }
            }
        }

        // The V-field changes of `doc` against `current`; `patch` gets every changed field.
        void diff_variant_fields(const RolePolicyDocumentVariant& doc, const ExecutionVariantRevisionRow& current,
            const std::optional<VariantRunCaps>& caps, std::vector<PolicyFieldChange>& changes, VariantPatch& patch)
        {
            const auto text_field = [&](const char* name, const std::optional<std::string>& value, const std::string& stored,
                                        std::optional<std::string>& out_value) {
                if (value && *value != stored)
                {
                    changes.push_back({name, stored, *value});
                    out_value = *value;
                }
            };
            text_field("harness", doc.harness, current.harness, patch.harness);
            text_field("model", doc.model, current.model, patch.model);
            text_field("effort", doc.effort, current.effort, patch.effort);
            text_field("permissionMode", doc.permission_mode, current.permission_mode, patch.permission_mode);
            text_field("endpointId", doc.endpoint_id, current.endpoint_id, patch.endpoint_id);
            text_field("instructionMode", doc.instruction_mode, current.instruction_mode, patch.instruction_mode);
            text_field("contextMode", doc.context_mode, current.context_mode, patch.context_mode);
            if (doc.enable_permission_prompts && *doc.enable_permission_prompts != current.enable_permission_prompts)
            {
                changes.push_back({"enablePermissionPrompts", bool_text(current.enable_permission_prompts), bool_text(*doc.enable_permission_prompts)});
                patch.enable_permission_prompts = *doc.enable_permission_prompts;
            }
            if (doc.context_threshold_tokens && *doc.context_threshold_tokens != current.context_threshold_tokens)
            {
                changes.push_back({"contextThresholdTokens", std::to_string(current.context_threshold_tokens),
                    std::to_string(*doc.context_threshold_tokens)});
                patch.context_threshold_tokens = *doc.context_threshold_tokens;
            }
            // The run caps live on the mirror profile; a variant with no readable profile compares as unset.
            const auto cap_field = [&](const char* name, const std::optional<std::int64_t>& value, std::int64_t stored,
                                       std::optional<std::int64_t>& out_value) {
                if (value && (!caps || *value != stored))
                {
                    changes.push_back({name, caps ? std::to_string(stored) : std::string(), std::to_string(*value)});
                    out_value = *value;
                }
            };
            cap_field("runMaxTurns", doc.run_max_turns, caps ? caps->run_max_turns : 0, patch.run_max_turns);
            cap_field("runMaxMinutes", doc.run_max_minutes, caps ? caps->run_max_minutes : 0, patch.run_max_minutes);
            cap_field("runMaxTokensW", doc.run_max_tokens_w, caps ? caps->run_max_tokens_w : 0, patch.run_max_tokens_w);
            cap_field("idleSleepMinutes", doc.idle_sleep_minutes, caps ? caps->idle_sleep_minutes : 0, patch.idle_sleep_minutes);
        }

        // A document variant as a create request (the store's own create path validates every field).
        [[nodiscard]] VariantCreateRequest create_request_of(const RolePolicyDocumentVariant& doc, std::optional<std::int64_t> author_id)
        {
            VariantCreateRequest request;
            request.variant_key = doc.variant_key;
            request.harness = doc.harness.value_or(std::string());
            request.model = doc.model.value_or(std::string());
            request.effort = doc.effort.value_or(std::string());
            request.permission_mode = doc.permission_mode.value_or(std::string());
            request.endpoint_id = doc.endpoint_id.value_or(std::string());
            request.instruction_mode = doc.instruction_mode;
            request.enable_permission_prompts = doc.enable_permission_prompts;
            request.context_mode = doc.context_mode;
            request.context_threshold_tokens = doc.context_threshold_tokens;
            request.run_max_turns = doc.run_max_turns;
            request.run_max_minutes = doc.run_max_minutes;
            request.run_max_tokens_w = doc.run_max_tokens_w;
            request.idle_sleep_minutes = doc.idle_sleep_minutes;
            request.author_id = author_id;
            return request;
        }

        [[nodiscard]] std::vector<PolicyFieldChange> create_changes_of(const RolePolicyDocumentVariant& doc)
        {
            std::vector<PolicyFieldChange> changes;
            const auto add = [&changes](const char* name, const std::optional<std::string>& value) {
                if (value)
                {
                    changes.push_back({name, "", *value});
                }
            };
            add("harness", doc.harness);
            add("model", doc.model);
            add("effort", doc.effort);
            add("permissionMode", doc.permission_mode);
            add("endpointId", doc.endpoint_id);
            add("instructionMode", doc.instruction_mode);
            add("contextMode", doc.context_mode);
            if (doc.enable_permission_prompts)
            {
                changes.push_back({"enablePermissionPrompts", "", bool_text(*doc.enable_permission_prompts)});
            }
            if (doc.context_threshold_tokens)
            {
                changes.push_back({"contextThresholdTokens", "", std::to_string(*doc.context_threshold_tokens)});
            }
            const auto add_cap = [&changes](const char* name, const std::optional<std::int64_t>& value) {
                if (value)
                {
                    changes.push_back({name, "", std::to_string(*value)});
                }
            };
            add_cap("runMaxTurns", doc.run_max_turns);
            add_cap("runMaxMinutes", doc.run_max_minutes);
            add_cap("runMaxTokensW", doc.run_max_tokens_w);
            add_cap("idleSleepMinutes", doc.idle_sleep_minutes);
            return changes;
        }

        // The current revision of every variant the document names, after an apply.
        [[nodiscard]] std::expected<void, Error> collect_variant_revisions(
            Database& db, std::string_view policy_id, const RolePolicyDocument& doc, RolePolicyImportResult& out)
        {
            for (const auto& v : doc.variants)
            {
                auto row = find_live_variant_by_key(db, policy_id, v.variant_key);
                if (!row)
                {
                    return std::unexpected(row.error());
                }
                if (row->has_value())
                {
                    out.variant_revisions.emplace_back(v.variant_key, (*row)->current_revision);
                }
            }
            return {};
        }

        // Import of an unknown key with create=true: exactly that key, revision 1 holding the document's P fields,
        // every variant created disabled + unapproved, the first one default unless metered. ONE SAVEPOINT, no bump.
        [[nodiscard]] std::expected<RolePolicyImportResult, Error> import_new_role(
            Database& db, std::int64_t workspace_id, const RolePolicyDocument& doc, const RolePolicyImportOptions& options)
        {
            RolePolicyImportResult out;
            const auto refuse = [&out](std::string message) {
                out.refusal_kind = PolicyEditRefusal::Conflict;
                out.refusal = std::move(message);
                return out;
            };
            if (policy_slug(doc.key) != doc.key)
            {
                return refuse("\"" + doc.key + "\" is not a valid policy key (lowercase a-z, 0-9 and '-')");
            }
            if (Orchestrator::policy_key_is_reserved(doc.key))
            {
                const auto reserved = Orchestrator::reserved_policy_key_for_profile_name(doc.display_name);
                if (!reserved || *reserved != doc.key)
                {
                    return refuse("\"" + doc.key + "\" is reserved for a built-in role");
                }
            }
            if (doc.display_name.empty())
            {
                return refuse("displayName is required to create a role");
            }
            if (doc.variants.empty())
            {
                return refuse("A new role needs at least one variant (harness required).");
            }
            for (const auto& v : doc.variants)
            {
                if (!v.harness || v.harness->empty())
                {
                    return refuse("variant \"" + v.variant_key + "\" is new: harness is required (claude_code or codex)");
                }
            }
            RolePolicyRevisionRow defaults;
            defaults.category = doc.key;
            defaults.permission_ceiling =
                std::string(Orchestrator::permission_class_key(Orchestrator::default_permission_ceiling_for_key(doc.key)));
            if (doc.permission_ceiling && *doc.permission_ceiling != defaults.permission_ceiling)
            {
                return refuse("permissionCeiling changes only through the set-ceiling action (default \"" + defaults.permission_ceiling +
                    "\", document \"" + *doc.permission_ceiling + "\").");
            }
            RolePolicyPatch unused;
            diff_policy_fields(doc, defaults, out.policy_changes, unused);
            out.prompt_after = doc.prompt.value_or(std::string());
            for (const auto& v : doc.variants)
            {
                out.variant_changes.push_back(VariantImportChange{.variant_key = v.variant_key, .create = true, .changes = create_changes_of(v)});
            }
            out.changed = true;
            if (!options.apply)
            {
                return out;
            }

            auto sp = Savepoint::begin(db);
            if (!sp)
            {
                return std::unexpected(sp.error());
            }
            const PolicyBumpBatch batch; // a new role stays at revision 1
            const ScopedPolicyChangeSource source("import", "created by import");
            auto policy_id = new_id(db);
            if (!policy_id)
            {
                return std::unexpected(policy_id.error());
            }
            if (auto r = exec(db,
                    "INSERT INTO role_policy (policy_id, workspace_id, policy_key, display_name, current_revision, created_at, updated_at) "
                    "VALUES (?, ?, ?, ?, 1, {NOW}, {NOW})",
                    {text(*policy_id), integer(workspace_id), text(doc.key), text(doc.display_name)});
                !r)
            {
                return std::unexpected(r.error());
            }
            RolePolicyRevisionRow revision = defaults;
            revision.policy_id = *policy_id;
            revision.revision = 1;
            revision.category = doc.category.value_or(defaults.category);
            revision.capability_bits = doc.set_bits & kPolicyDataCapabilityMask;
            revision.max_delegation_depth = doc.max_delegation_depth.value_or(0);
            revision.allowed_tools_json = canonical_tools(doc.allowed_tools_json.value_or(std::string()));
            revision.system_prompt_append = doc.prompt.value_or(std::string());
            revision.default_brief_ref = doc.default_brief_ref.value_or(std::string());
            revision.author_id = options.author_id;
            if (auto r = insert_policy_revision(db, revision); !r)
            {
                return std::unexpected(r.error());
            }
            for (const auto& v : doc.variants)
            {
                auto created = create_variant_in_policy(db, workspace_id, doc.key, create_request_of(v, options.author_id), options.check);
                if (!created)
                {
                    return std::unexpected(created.error());
                }
                if (!created->found)
                {
                    return std::unexpected(Error{.code = 0, .message = "role policy: the new policy \"" + doc.key + "\" could not be read back"});
                }
                if (!created->refusal.empty())
                {
                    return refuse("variant \"" + v.variant_key + "\": " + created->refusal); // `sp` rolls everything back
                }
                if (out.created.empty())
                {
                    auto metered = metered_endpoint_label(db, v.endpoint_id.value_or(std::string()));
                    if (!metered)
                    {
                        return std::unexpected(metered.error());
                    }
                    if (!metered->has_value())
                    {
                        if (auto r = exec(db, "UPDATE execution_variant SET is_default = 1 WHERE variant_id = ?", {text(created->variant_id)}); !r)
                        {
                            return std::unexpected(r.error());
                        }
                    }
                }
                out.created.push_back(v.variant_key);
            }
            if (auto r = collect_variant_revisions(db, *policy_id, doc, out); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = sp->release(); !r)
            {
                return std::unexpected(r.error());
            }
            out.applied = true;
            out.policy_revision = 1;
            return out;
        }

        // Lines of `text` split at '\n' (a line keeps any '\r'); `final_newline` = the text ends with '\n'.
        [[nodiscard]] std::vector<std::string_view> split_text_lines(std::string_view text, bool& final_newline)
        {
            std::vector<std::string_view> lines;
            final_newline = !text.empty() && text.back() == '\n';
            std::size_t start = 0;
            while (start < text.size())
            {
                const auto end = text.find('\n', start);
                if (end == std::string_view::npos)
                {
                    lines.push_back(text.substr(start));
                    break;
                }
                lines.push_back(text.substr(start, end - start));
                start = end + 1;
            }
            return lines;
        }

        // "12,3" / "12" -> (12, 3) / (12, 1).
        [[nodiscard]] bool parse_hunk_range(std::string_view text, std::int64_t& start, std::int64_t& count)
        {
            const auto comma = text.find(',');
            const auto number = [](std::string_view digits, std::int64_t& value) {
                if (digits.empty() || digits.size() > 9)
                {
                    return false;
                }
                value = 0;
                for (const char c : digits)
                {
                    if (c < '0' || c > '9')
                    {
                        return false;
                    }
                    value = value * 10 + (c - '0');
                }
                return true;
            };
            if (comma == std::string_view::npos)
            {
                count = 1;
                return number(text, start);
            }
            return number(text.substr(0, comma), start) && number(text.substr(comma + 1), count);
        }

        [[nodiscard]] std::string quoted_line(std::string_view line)
        {
            constexpr std::size_t kMax = 120;
            if (line.size() <= kMax)
            {
                return "\"" + std::string(line) + "\"";
            }
            std::size_t cut = kMax;
            while (cut > 0 && (static_cast<unsigned char>(line[cut]) & 0xC0) == 0x80)
            {
                --cut;
            }
            return "\"" + std::string(line.substr(0, cut)) + "...\"";
        }
    } // namespace

    std::expected<std::optional<RolePolicyExport>, Error> export_role_policy(Database& db, std::int64_t workspace_id, std::string_view policy_key)
    {
        auto policy = find_role_policy_by_key(db, workspace_id, policy_key);
        if (!policy)
        {
            return std::unexpected(policy.error());
        }
        if (!policy->has_value())
        {
            return std::optional<RolePolicyExport>{};
        }
        auto revision = get_policy_revision(db, (*policy)->policy_id, (*policy)->current_revision);
        if (!revision)
        {
            return std::unexpected(revision.error());
        }
        if (!revision->has_value())
        {
            return std::unexpected(Error{.code = 0, .message = "role policy: policy \"" + std::string(policy_key) + "\" has no current revision"});
        }
        RolePolicyExport out{.policy = **policy, .revision = **revision, .variants = {}};
        auto variants = list_live_variants(db, (*policy)->policy_id);
        if (!variants)
        {
            return std::unexpected(variants.error());
        }
        for (const auto& v : *variants)
        {
            auto vrev = get_variant_revision(db, v.variant_id, v.current_revision);
            if (!vrev)
            {
                return std::unexpected(vrev.error());
            }
            if (vrev->has_value())
            {
                out.variants.emplace_back(v, **vrev);
                auto caps = read_run_caps(db, v.profile_id);
                if (!caps)
                {
                    return std::unexpected(caps.error());
                }
                if (caps->has_value())
                {
                    out.run_caps.emplace(v.variant_key, **caps);
                }
            }
        }
        return std::optional<RolePolicyExport>{std::move(out)};
    }

    std::expected<RolePolicyImportResult, Error> import_role_policy(
        Database& db, std::int64_t workspace_id, const RolePolicyDocument& doc, const RolePolicyImportOptions& options)
    {
        RolePolicyImportResult out;
        const auto refuse = [&out](PolicyEditRefusal kind, std::string message) {
            out.refusal_kind = kind;
            out.refusal = std::move(message);
            return out;
        };
        if (doc.key.empty())
        {
            return refuse(PolicyEditRefusal::Conflict, "document.key is required");
        }
        for (std::size_t i = 0; i < doc.variants.size(); ++i)
        {
            if (doc.variants[i].variant_key.empty())
            {
                return refuse(PolicyEditRefusal::Conflict, "variants[" + std::to_string(i) + "].variantKey is required");
            }
            for (std::size_t j = i + 1; j < doc.variants.size(); ++j)
            {
                if (doc.variants[i].variant_key == doc.variants[j].variant_key)
                {
                    return refuse(PolicyEditRefusal::Conflict, "variant \"" + doc.variants[i].variant_key + "\" appears twice in the document");
                }
            }
        }
        if (doc.category && doc.category->empty())
        {
            return refuse(PolicyEditRefusal::Conflict, "category cannot be empty");
        }
        if (doc.max_delegation_depth && (*doc.max_delegation_depth < 0 || *doc.max_delegation_depth > 5))
        {
            return refuse(PolicyEditRefusal::Conflict, "maxDelegationDepth must be between 0 and 5");
        }
        auto policy = find_role_policy_by_key(db, workspace_id, doc.key);
        if (!policy)
        {
            return std::unexpected(policy.error());
        }
        if (!policy->has_value())
        {
            if (!options.create)
            {
                return refuse(PolicyEditRefusal::NotFound,
                    "No role policy \"" + doc.key + "\" in this workspace; pass create:true to import it as a new role.");
            }
            return import_new_role(db, workspace_id, doc, options);
        }
        if (options.create)
        {
            return refuse(PolicyEditRefusal::Conflict, "Role policy \"" + doc.key + "\" already exists; import without create to update it.");
        }
        const RolePolicyRow& row = **policy;
        out.exists = true;
        out.current_revision = row.current_revision;
        auto current = get_policy_revision(db, row.policy_id, row.current_revision);
        if (!current)
        {
            return std::unexpected(current.error());
        }
        if (!current->has_value())
        {
            return refuse(PolicyEditRefusal::Conflict, "the policy's current revision cannot be resolved");
        }
        if (doc.permission_ceiling && *doc.permission_ceiling != (*current)->permission_ceiling)
        {
            return refuse(PolicyEditRefusal::Conflict, "permissionCeiling changes only through the set-ceiling action (stored \"" +
                    (*current)->permission_ceiling + "\", document \"" + *doc.permission_ceiling + "\").");
        }
        if (!doc.display_name.empty() && doc.display_name != row.display_name)
        {
            out.ignored.emplace_back("displayName");
        }
        RolePolicyPatch policy_patch;
        policy_patch.author_id = options.author_id;
        diff_policy_fields(doc, **current, out.policy_changes, policy_patch);
        out.prompt_before = (*current)->system_prompt_append;
        out.prompt_after = doc.prompt.value_or(out.prompt_before);

        auto live = list_live_variants(db, row.policy_id);
        if (!live)
        {
            return std::unexpected(live.error());
        }
        std::vector<std::pair<std::string, VariantPatch>> updates;
        std::vector<const RolePolicyDocumentVariant*> creates;
        for (const auto& v : doc.variants)
        {
            const auto existing = std::find_if(live->begin(), live->end(), [&v](const ExecutionVariantRow& r) { return r.variant_key == v.variant_key; });
            if (existing == live->end())
            {
                if (!v.harness || v.harness->empty())
                {
                    return refuse(PolicyEditRefusal::Conflict, "variant \"" + v.variant_key + "\" is new: harness is required (claude_code or codex)");
                }
                out.variant_changes.push_back(VariantImportChange{.variant_key = v.variant_key, .create = true, .changes = create_changes_of(v)});
                creates.push_back(&v);
                continue;
            }
            auto vrev = get_variant_revision(db, existing->variant_id, existing->current_revision);
            if (!vrev)
            {
                return std::unexpected(vrev.error());
            }
            if (!vrev->has_value())
            {
                return refuse(PolicyEditRefusal::Conflict, "variant \"" + v.variant_key + "\"'s current revision cannot be resolved");
            }
            VariantImportChange change{.variant_key = v.variant_key, .create = false, .changes = {}};
            VariantPatch patch;
            auto caps = read_run_caps(db, existing->profile_id);
            if (!caps)
            {
                return std::unexpected(caps.error());
            }
            diff_variant_fields(v, **vrev, *caps, change.changes, patch);
            if (!change.changes.empty())
            {
                out.variant_changes.push_back(std::move(change));
                updates.emplace_back(v.variant_key, std::move(patch));
            }
        }
        for (const auto& r : *live)
        {
            const bool named = std::any_of(doc.variants.begin(), doc.variants.end(), [&r](const RolePolicyDocumentVariant& v) { return v.variant_key == r.variant_key; });
            if (!named)
            {
                out.untouched_variants.push_back(r.variant_key);
            }
        }
        out.changed = !out.policy_changes.empty() || !out.variant_changes.empty();
        if (!options.apply)
        {
            return out;
        }

        // Apply: the revision the preview showed must still be the stored one (checked inside the caller's write).
        if (!options.expect_revision || *options.expect_revision != row.current_revision)
        {
            return refuse(PolicyEditRefusal::Stale, stale_refusal(doc.key, row.current_revision, options.expect_revision.value_or(0)));
        }
        if (!out.changed)
        {
            out.applied = true;
            out.policy_revision = row.current_revision;
            if (auto r = collect_variant_revisions(db, row.policy_id, doc, out); !r)
            {
                return std::unexpected(r.error());
            }
            return out;
        }
        auto sp = Savepoint::begin(db);
        if (!sp)
        {
            return std::unexpected(sp.error());
        }
        const PolicyBumpBatch batch; // ONE policy revision for the whole document
        const ScopedPolicyChangeSource source("import");
        if (!out.policy_changes.empty())
        {
            auto patched = update_role_policy(db, workspace_id, doc.key, policy_patch);
            if (!patched)
            {
                return std::unexpected(patched.error());
            }
            if (!patched->refusal.empty())
            {
                return refuse(PolicyEditRefusal::Conflict, patched->refusal);
            }
        }
        for (const auto& [variant_key, patch] : updates)
        {
            auto patched = update_variant_in_policy(db, workspace_id, doc.key, variant_key, patch, options.check);
            if (!patched)
            {
                return std::unexpected(patched.error());
            }
            if (!patched->found)
            {
                return refuse(PolicyEditRefusal::Conflict, "variant \"" + variant_key + "\" is no longer live");
            }
            if (!patched->refusal.empty())
            {
                return refuse(PolicyEditRefusal::Conflict, "variant \"" + variant_key + "\": " + patched->refusal);
            }
            for (const auto& field : patched->cleared)
            {
                out.cleared.push_back(variant_key + "." + field);
            }
        }
        for (const auto* v : creates)
        {
            auto created = create_variant_in_policy(db, workspace_id, doc.key, create_request_of(*v, options.author_id), options.check);
            if (!created)
            {
                return std::unexpected(created.error());
            }
            if (!created->refusal.empty())
            {
                return refuse(PolicyEditRefusal::Conflict, "variant \"" + v->variant_key + "\": " + created->refusal);
            }
            out.created.push_back(v->variant_key);
        }
        auto after = get_role_policy(db, row.policy_id);
        if (!after)
        {
            return std::unexpected(after.error());
        }
        if (!after->has_value())
        {
            return std::unexpected(Error{.code = 0, .message = "role policy: policy \"" + doc.key + "\" vanished during the import"});
        }
        std::int64_t revision_now = (*after)->current_revision;
        if (revision_now == row.current_revision && PolicyBumpBatch::variant_changed())
        {
            auto bumped = bump_policy_revision_copy(db, row.policy_id, options.author_id);
            if (!bumped)
            {
                return std::unexpected(bumped.error());
            }
            revision_now = *bumped;
        }
        if (auto r = collect_variant_revisions(db, row.policy_id, doc, out); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = sp->release(); !r)
        {
            return std::unexpected(r.error());
        }
        out.applied = true;
        out.policy_revision = revision_now;
        return out;
    }

    std::optional<PromptDiffBase> parse_prompt_diff_base(std::string_view diff)
    {
        bool unused = false;
        for (auto line : split_text_lines(diff, unused))
        {
            if (!line.empty() && line.back() == '\r')
            {
                line.remove_suffix(1);
            }
            if (line.substr(0, 4) != "--- ")
            {
                continue;
            }
            std::string_view path = line.substr(4);
            if (const auto tab = path.find('\t'); tab != std::string_view::npos)
            {
                path = path.substr(0, tab);
            }
            while (!path.empty() && path.back() == ' ')
            {
                path.remove_suffix(1);
            }
            while (!path.empty() && path.front() == ' ')
            {
                path.remove_prefix(1);
            }
            if (path.size() >= 2 && path.front() == '"' && path.back() == '"')
            {
                path = path.substr(1, path.size() - 2);
            }
            if (const auto slash = path.find_last_of("/\\"); slash != std::string_view::npos)
            {
                path = path.substr(slash + 1);
            }
            constexpr std::string_view kSuffix = ".prompt";
            if (path.size() > kSuffix.size() && path.substr(path.size() - kSuffix.size()) == kSuffix)
            {
                path.remove_suffix(kSuffix.size());
            }
            const auto at = path.rfind('@');
            if (at == std::string_view::npos || at == 0)
            {
                return std::nullopt;
            }
            const std::string_view digits = path.substr(at + 1);
            if (digits.empty() || digits.size() > 9 || !std::all_of(digits.begin(), digits.end(), [](char c) { return c >= '0' && c <= '9'; }))
            {
                return std::nullopt;
            }
            std::string_view key = path.substr(0, at);
            if (key.size() > kSuffix.size() && key.substr(key.size() - kSuffix.size()) == kSuffix)
            {
                key.remove_suffix(kSuffix.size());
            }
            return PromptDiffBase{.key = std::string(key), .revision = std::stoll(std::string(digits))};
        }
        return std::nullopt;
    }

    UnifiedDiffApplication apply_unified_diff(std::string_view original, std::string_view diff)
    {
        UnifiedDiffApplication out;
        const auto malformed = [&out](std::string message) {
            out.malformed = true;
            out.error = std::move(message);
            return out;
        };
        const auto conflict = [&out](std::string message) {
            out.error = std::move(message);
            return out;
        };
        const auto starts_with = [](std::string_view s, std::string_view prefix) { return s.substr(0, prefix.size()) == prefix; };

        bool original_newline = false;
        const auto source = split_text_lines(original, original_newline);
        bool unused = false;
        auto lines = split_text_lines(diff, unused);
        if (original.find('\r') == std::string_view::npos)
        {
            for (auto& line : lines)
            {
                if (!line.empty() && line.back() == '\r')
                {
                    line.remove_suffix(1);
                }
            }
        }
        std::size_t i = 0;
        while (i < lines.size() && !starts_with(lines[i], "--- "))
        {
            if (starts_with(lines[i], "@@"))
            {
                return malformed("a hunk comes before the --- header");
            }
            ++i;
        }
        if (i == lines.size())
        {
            return malformed("no --- header line");
        }
        ++i;
        if (i >= lines.size() || !starts_with(lines[i], "+++ "))
        {
            return malformed("the --- line is not followed by a +++ line");
        }
        ++i;

        std::vector<std::string_view> result;
        std::size_t pos = 0;
        int hunk_number = 0;
        bool reached_end = false;      // the last hunk consumed the original's last line
        bool new_without_newline = false; // a "\ No newline" marker on the new side of the last line
        while (i < lines.size())
        {
            const std::string_view header = lines[i];
            if (header.empty())
            {
                ++i;
                continue;
            }
            if (starts_with(header, "--- ") || starts_with(header, "diff "))
            {
                return malformed("the diff names more than one file");
            }
            if (!starts_with(header, "@@ -"))
            {
                return malformed("unexpected line " + quoted_line(header) + " between hunks");
            }
            ++hunk_number;
            const auto close = header.find(" @@", 3);
            if (close == std::string_view::npos)
            {
                return malformed("bad hunk header " + quoted_line(header));
            }
            const std::string_view ranges = header.substr(4, close - 4); // "a,b +c,d"
            const auto space = ranges.find(' ');
            std::int64_t old_start = 0;
            std::int64_t old_count = 0;
            std::int64_t new_start = 0;
            std::int64_t new_count = 0;
            if (space == std::string_view::npos || ranges.size() <= space + 1 || ranges[space + 1] != '+' ||
                !parse_hunk_range(ranges.substr(0, space), old_start, old_count) ||
                !parse_hunk_range(ranges.substr(space + 2), new_start, new_count) || (old_count > 0 && old_start < 1))
            {
                return malformed("bad hunk header " + quoted_line(header));
            }
            const std::string label = "Hunk " + std::to_string(hunk_number) + " (" + std::string(header.substr(0, close + 3)) + ")";
            const std::size_t start = static_cast<std::size_t>(old_count == 0 ? old_start : old_start - 1);
            if (start < pos || start > source.size())
            {
                return conflict(label + " does not apply: it starts at line " + std::to_string(old_start) +
                    (start > source.size() ? ", past the end of the text (" + std::to_string(source.size()) + " lines)"
                                           : ", inside the previous hunk"));
            }
            for (; pos < start; ++pos)
            {
                result.push_back(source[pos]);
            }
            ++i;
            std::int64_t old_seen = 0;
            std::int64_t new_seen = 0;
            char last_tag = 0;
            const auto marker = [&]() -> std::optional<UnifiedDiffApplication> {
                // "\ No newline at end of file" on the line just read.
                if (last_tag == '-' || last_tag == ' ')
                {
                    if (original_newline || pos != source.size())
                    {
                        return conflict(label + " does not apply: it marks line " + std::to_string(pos) +
                            " as the last line without a final newline, which the stored text does not match");
                    }
                }
                if (last_tag == '+' || last_tag == ' ')
                {
                    new_without_newline = true;
                }
                return std::nullopt;
            };
            while ((old_seen < old_count || new_seen < new_count) && i < lines.size())
            {
                const std::string_view line = lines[i];
                if (starts_with(line, "\\"))
                {
                    if (auto refused = marker())
                    {
                        return *refused;
                    }
                    ++i;
                    continue;
                }
                const char tag = line.empty() ? ' ' : line[0]; // an empty line = a blank context line whose space was trimmed
                const std::string_view body = line.empty() ? std::string_view() : line.substr(1);
                if (tag == ' ' || tag == '-')
                {
                    if (pos >= source.size() || source[pos] != body)
                    {
                        return conflict(label + " does not apply at line " + std::to_string(pos + 1) + ": expected " + quoted_line(body) +
                            ", found " + (pos >= source.size() ? std::string("the end of the text") : quoted_line(source[pos])) + ".");
                    }
                    if (tag == ' ')
                    {
                        result.push_back(body);
                        ++new_seen;
                    }
                    ++pos;
                    ++old_seen;
                }
                else if (tag == '+')
                {
                    result.push_back(body);
                    ++new_seen;
                }
                else
                {
                    return malformed("hunk " + std::to_string(hunk_number) + " has an unexpected line " + quoted_line(line));
                }
                last_tag = tag;
                ++i;
            }
            if (old_seen != old_count || new_seen != new_count)
            {
                return malformed("hunk " + std::to_string(hunk_number) + " is truncated (its header promises -" + std::to_string(old_count) +
                    " +" + std::to_string(new_count) + " lines)");
            }
            while (i < lines.size() && starts_with(lines[i], "\\"))
            {
                if (auto refused = marker())
                {
                    return *refused;
                }
                ++i;
            }
            reached_end = pos == source.size();
        }
        if (hunk_number == 0)
        {
            return malformed("no @@ hunk");
        }
        const bool tail_copied = pos < source.size();
        for (; pos < source.size(); ++pos)
        {
            result.push_back(source[pos]);
        }
        const bool final_newline = tail_copied || !reached_end ? original_newline : !new_without_newline;
        std::string text;
        for (std::size_t k = 0; k < result.size(); ++k)
        {
            if (k > 0)
            {
                text += '\n';
            }
            text.append(result[k]);
        }
        if (final_newline && !result.empty())
        {
            text += '\n';
        }
        out.ok = true;
        out.text = std::move(text);
        return out;
    }

    std::expected<PromptPatchResult, Error> patch_role_policy_prompt(Database& db, std::int64_t workspace_id, std::string_view policy_key,
        std::string_view diff, bool apply, std::optional<std::int64_t> author_id)
    {
        PromptPatchResult out;
        const auto refuse = [&out](PolicyEditRefusal kind, std::string message, bool malformed = false) {
            out.refusal_kind = kind;
            out.refusal = std::move(message);
            out.malformed = malformed;
            return out;
        };
        const auto base = parse_prompt_diff_base(diff);
        if (!base)
        {
            return refuse(PolicyEditRefusal::Conflict,
                "The diff's --- header must name the base revision: --- " + std::string(policy_key) + "@<N>.prompt", true);
        }
        if (base->key != policy_key)
        {
            return refuse(PolicyEditRefusal::Conflict, "The diff's base is \"" + base->key + "\", not \"" + std::string(policy_key) + "\".", true);
        }
        out.base_revision = base->revision;
        auto policy = find_role_policy_by_key(db, workspace_id, policy_key);
        if (!policy)
        {
            return std::unexpected(policy.error());
        }
        if (!policy->has_value())
        {
            return refuse(PolicyEditRefusal::NotFound, "No role policy \"" + std::string(policy_key) + "\" in this workspace.");
        }
        out.current_revision = (*policy)->current_revision;
        if (base->revision != (*policy)->current_revision)
        {
            return refuse(PolicyEditRefusal::Stale, stale_refusal(policy_key, (*policy)->current_revision, base->revision));
        }
        auto current = get_policy_revision(db, (*policy)->policy_id, (*policy)->current_revision);
        if (!current)
        {
            return std::unexpected(current.error());
        }
        if (!current->has_value())
        {
            return refuse(PolicyEditRefusal::Conflict, "the policy's current revision cannot be resolved");
        }
        auto patched = apply_unified_diff((*current)->system_prompt_append, diff);
        if (!patched.ok)
        {
            return patched.malformed ? refuse(PolicyEditRefusal::Conflict, "Not a unified diff: " + patched.error + ".", true)
                                     : refuse(PolicyEditRefusal::Conflict, patched.error);
        }
        out.before = (*current)->system_prompt_append;
        out.after = std::move(patched.text);
        out.changed = out.after != out.before;
        if (!apply)
        {
            return out;
        }
        out.applied = true;
        out.policy_revision = (*policy)->current_revision;
        if (!out.changed)
        {
            return out;
        }
        RolePolicyPatch patch;
        patch.system_prompt_append = out.after;
        patch.author_id = author_id;
        const ScopedPolicyChangeSource source("diff"); // a proposal apply's own "proposal:<id>" (outer) wins
        auto saved = update_role_policy(db, workspace_id, policy_key, patch);
        if (!saved)
        {
            return std::unexpected(saved.error());
        }
        if (!saved->refusal.empty())
        {
            out.applied = false;
            return refuse(PolicyEditRefusal::Conflict, saved->refusal);
        }
        out.policy_revision = saved->policy_revision;
        return out;
    }

    // ---- prompt proposals (v121) ----------------------------------------------------------------

    namespace
    {
        constexpr std::string_view kProposalSelect =
            "SELECT p.proposal_id, p.workspace_id, p.policy_id, r.policy_key, p.base_revision, p.diff, p.rationale, p.status, "
            "p.proposed_by_session, p.proposed_by_principal, p.created_at, p.decided_by, p.decided_at, p.decision_note, "
            "p.applied_revision FROM role_policy_proposal p JOIN role_policy r ON r.policy_id = p.policy_id ";

        [[nodiscard]] RolePolicyProposalRow proposal_from(const Statement& s)
        {
            return RolePolicyProposalRow{
                .proposal_id = s.column_text(0),
                .workspace_id = s.column_int64(1),
                .policy_id = s.column_text(2),
                .policy_key = s.column_text(3),
                .base_revision = s.column_int64(4),
                .diff = s.column_text(5),
                .rationale = s.column_text(6),
                .status = s.column_text(7),
                .proposed_by_session = text_col(s, 8),
                .proposed_by_principal = int_col(s, 9),
                .created_at = s.column_text(10),
                .decided_by = int_col(s, 11),
                .decided_at = text_col(s, 12),
                .decision_note = text_col(s, 13),
                .applied_revision = int_col(s, 14),
            };
        }

        [[nodiscard]] std::expected<std::optional<RolePolicyProposalRow>, Error> proposal_by_id(Database& db, std::string_view proposal_id)
        {
            return one<RolePolicyProposalRow>(db, std::string(kProposalSelect) + "WHERE p.proposal_id = ?", {text(proposal_id)}, proposal_from);
        }

        // The pending proposal `proposal_id` of `policy_key`, or the refusal already set on `out`.
        [[nodiscard]] std::expected<std::optional<RolePolicyProposalRow>, Error> pending_proposal(Database& db, std::int64_t workspace_id,
            std::string_view policy_key, std::string_view proposal_id, ProposalResult& out)
        {
            auto row = get_role_policy_proposal(db, workspace_id, policy_key, proposal_id);
            if (!row)
            {
                return std::unexpected(row.error());
            }
            if (!row->has_value())
            {
                out.refusal_kind = PolicyEditRefusal::NotFound;
                out.refusal = "Role \"" + std::string(policy_key) + "\" has no proposal " + std::string(proposal_id) + ".";
                return std::optional<RolePolicyProposalRow>{};
            }
            if ((*row)->status != "pending")
            {
                out.refusal_kind = PolicyEditRefusal::Conflict;
                out.refusal = "Proposal " + std::string(proposal_id) + " is already " + (*row)->status + ".";
                out.proposal = **row;
                return std::optional<RolePolicyProposalRow>{};
            }
            return *row;
        }
    } // namespace

    std::expected<ProposalResult, Error> create_role_policy_proposal(Database& db, std::int64_t workspace_id, std::string_view policy_key,
        std::string_view diff, std::string_view rationale, std::string_view proposed_by_session, std::optional<std::int64_t> proposed_by_principal)
    {
        ProposalResult out;
        if (rationale.find_first_not_of(" \t\r\n") == std::string_view::npos)
        {
            out.refusal_kind = PolicyEditRefusal::Conflict;
            out.malformed = true;
            out.refusal = "rationale is required: say why the prompt should change.";
            return out;
        }
        auto preview = patch_role_policy_prompt(db, workspace_id, policy_key, diff, /*apply=*/false, std::nullopt);
        if (!preview)
        {
            return std::unexpected(preview.error());
        }
        if (!preview->refusal.empty())
        {
            out.refusal_kind = preview->refusal_kind;
            out.refusal = preview->refusal;
            out.malformed = preview->malformed;
            return out;
        }
        if (!preview->changed)
        {
            out.refusal_kind = PolicyEditRefusal::Conflict;
            out.refusal = "The diff changes nothing: the prompt it produces is the stored one.";
            return out;
        }
        auto policy = find_role_policy_by_key(db, workspace_id, policy_key);
        if (!policy)
        {
            return std::unexpected(policy.error());
        }
        if (!policy->has_value())
        {
            out.refusal_kind = PolicyEditRefusal::NotFound;
            out.refusal = "No role policy \"" + std::string(policy_key) + "\" in this workspace.";
            return out;
        }
        auto proposal_id = new_id(db);
        if (!proposal_id)
        {
            return std::unexpected(proposal_id.error());
        }
        if (auto r = exec(db,
                "INSERT INTO role_policy_proposal (proposal_id, workspace_id, policy_id, base_revision, diff, rationale, status, "
                "proposed_by_session, proposed_by_principal, created_at) VALUES (?, ?, ?, ?, ?, ?, 'pending', ?, ?, {NOW})",
                {text(*proposal_id), integer(workspace_id), text((*policy)->policy_id), integer(preview->base_revision), text(diff),
                    text(rationale), text_or_null(proposed_by_session), integer_or_null(proposed_by_principal)});
            !r)
        {
            return std::unexpected(r.error());
        }
        auto row = proposal_by_id(db, *proposal_id);
        if (!row)
        {
            return std::unexpected(row.error());
        }
        out.proposal = std::move(*row);
        out.policy_revision = (*policy)->current_revision;
        return out;
    }

    std::expected<std::optional<std::vector<RolePolicyProposalRow>>, Error> list_role_policy_proposals(
        Database& db, std::int64_t workspace_id, std::string_view policy_key, std::string_view status)
    {
        auto policy = find_role_policy_by_key(db, workspace_id, policy_key);
        if (!policy)
        {
            return std::unexpected(policy.error());
        }
        if (!policy->has_value())
        {
            return std::optional<std::vector<RolePolicyProposalRow>>{};
        }
        auto rows = status.empty()
            ? many<RolePolicyProposalRow>(db, std::string(kProposalSelect) + "WHERE p.policy_id = ? ORDER BY p.created_at DESC, p.proposal_id DESC",
                  {text((*policy)->policy_id)}, proposal_from)
            : many<RolePolicyProposalRow>(db,
                  std::string(kProposalSelect) + "WHERE p.policy_id = ? AND p.status = ? ORDER BY p.created_at DESC, p.proposal_id DESC",
                  {text((*policy)->policy_id), text(status)}, proposal_from);
        if (!rows)
        {
            return std::unexpected(rows.error());
        }
        return std::optional<std::vector<RolePolicyProposalRow>>{std::move(*rows)};
    }

    std::expected<std::optional<RolePolicyProposalRow>, Error> get_role_policy_proposal(
        Database& db, std::int64_t workspace_id, std::string_view policy_key, std::string_view proposal_id)
    {
        auto row = proposal_by_id(db, proposal_id);
        if (!row)
        {
            return std::unexpected(row.error());
        }
        if (!row->has_value() || (*row)->workspace_id != workspace_id || (*row)->policy_key != policy_key)
        {
            return std::optional<RolePolicyProposalRow>{};
        }
        return *row;
    }

    std::expected<ProposalResult, Error> apply_role_policy_proposal(Database& db, std::int64_t workspace_id, std::string_view policy_key,
        std::string_view proposal_id, std::optional<std::int64_t> decided_by)
    {
        ProposalResult out;
        auto row = pending_proposal(db, workspace_id, policy_key, proposal_id, out);
        if (!row)
        {
            return std::unexpected(row.error());
        }
        if (!row->has_value())
        {
            return out;
        }
        out.proposal = **row;
        auto sp = Savepoint::begin(db);
        if (!sp)
        {
            return std::unexpected(sp.error());
        }
        const ScopedPolicyChangeSource source("proposal:" + std::string(proposal_id), (*row)->rationale);
        auto applied = patch_role_policy_prompt(db, workspace_id, policy_key, (*row)->diff, /*apply=*/true, decided_by);
        if (!applied)
        {
            return std::unexpected(applied.error());
        }
        if (!applied->refusal.empty())
        {
            out.refusal_kind = applied->refusal_kind;
            out.refusal = applied->refusal;
            out.malformed = false; // a stored proposal was valid when filed: a refusal now is a conflict
            return out;           // `sp` rolls back; the row stays pending
        }
        if (auto r = exec(db,
                "UPDATE role_policy_proposal SET status = 'applied', decided_by = ?, decided_at = {NOW}, applied_revision = ? "
                "WHERE proposal_id = ? AND status = 'pending'",
                {integer_or_null(decided_by), integer(applied->policy_revision), text(proposal_id)});
            !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = sp->release(); !r)
        {
            return std::unexpected(r.error());
        }
        auto after = proposal_by_id(db, proposal_id);
        if (!after)
        {
            return std::unexpected(after.error());
        }
        out.proposal = std::move(*after);
        out.policy_revision = applied->policy_revision;
        return out;
    }

    std::expected<ProposalResult, Error> reject_role_policy_proposal(Database& db, std::int64_t workspace_id, std::string_view policy_key,
        std::string_view proposal_id, std::optional<std::int64_t> decided_by, std::string_view note)
    {
        ProposalResult out;
        auto row = pending_proposal(db, workspace_id, policy_key, proposal_id, out);
        if (!row)
        {
            return std::unexpected(row.error());
        }
        if (!row->has_value())
        {
            return out;
        }
        if (auto r = exec(db,
                "UPDATE role_policy_proposal SET status = 'rejected', decided_by = ?, decided_at = {NOW}, decision_note = ? "
                "WHERE proposal_id = ? AND status = 'pending'",
                {integer_or_null(decided_by), text_or_null(note), text(proposal_id)});
            !r)
        {
            return std::unexpected(r.error());
        }
        auto after = proposal_by_id(db, proposal_id);
        if (!after)
        {
            return std::unexpected(after.error());
        }
        out.proposal = std::move(*after);
        return out;
    }

    std::expected<void, Error> seed_policies_from_profiles(Database& db)
    {
        auto workspaces = many<std::int64_t>(db, "SELECT DISTINCT workspace_id FROM agent_profile ORDER BY workspace_id", {},
            [](const Statement& s) { return s.column_int64(0); });
        if (!workspaces)
        {
            return std::unexpected(workspaces.error());
        }
        for (const std::int64_t workspace_id : *workspaces)
        {
            auto profiles = list_agent_profiles(db, workspace_id);
            if (!profiles)
            {
                return std::unexpected(profiles.error());
            }
            // The three exact legacy names first, so a lowercase twin can
            // never take a reserved key by name order.
            std::vector<const AgentProfileRow*> ordered;
            for (const auto& p : *profiles)
            {
                if (Orchestrator::reserved_policy_key_for_profile_name(p.name))
                {
                    ordered.push_back(&p);
                }
            }
            for (const auto& p : *profiles)
            {
                if (!Orchestrator::reserved_policy_key_for_profile_name(p.name))
                {
                    ordered.push_back(&p);
                }
            }
            for (const AgentProfileRow* profile : ordered)
            {
                auto mirrored = find_variant_by_profile(db, profile->profile_id);
                if (!mirrored)
                {
                    return std::unexpected(mirrored.error());
                }
                if (mirrored->has_value())
                {
                    continue; // replay-safe
                }
                if (auto created = create_policy_and_variant(db, *profile, /*write_legacy_alias=*/true); !created)
                {
                    return std::unexpected(created.error());
                }
            }
        }
        return {};
    }
} // namespace kaarne::Storage
