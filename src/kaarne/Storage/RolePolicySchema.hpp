// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once
#include <string_view>

namespace kaarne::Storage
{
    // Role policies and execution
    // variants. Shared by fresh schema creation
    // (kSchemaDdl) and the v98 migration, inside the schema owner's
    // transaction in both cases. Every statement is IF NOT EXISTS, so a
    // replay over an already-migrated database is a no-op.
    //
    //  role_policy                 one row per policy (stable policy_key)
    //  role_policy_revision        IMMUTABLE authority snapshot (P fields);
    //                              capability_bits holds LESSER bits only
    //                              (the store masks the rest)
    //  execution_variant           one row per variant (label = the legacy
    //                              roster profile name, enabled/approved/
    //                              default flags, retired_at once its profile
    //                              is deleted)
    //  execution_variant_revision  IMMUTABLE harness/endpoint/model snapshot
    //  legacy_role_alias           FROZEN map written once by the v98
    //                              migration: a pre-v98 agent_session row
    //                              (NULL binding) resolves its role label
    //                              here, never live by name
    //
    // agent_session's binding columns and task.preferred_variant are added by
    // the migration's guarded ALTERs and by kSchemaDdl's own table bodies.
    inline constexpr std::string_view kRolePolicyDdl = R"sql(
        CREATE TABLE IF NOT EXISTS role_policy (
            policy_id        TEXT PRIMARY KEY,
            workspace_id     INTEGER NOT NULL REFERENCES workspace(workspace_id),
            policy_key       TEXT NOT NULL,
            display_name     TEXT NOT NULL,
            current_revision INTEGER NOT NULL DEFAULT 1,
            created_at       TEXT NOT NULL,
            updated_at       TEXT NOT NULL,
            UNIQUE(workspace_id, policy_key)
        );
        CREATE TABLE IF NOT EXISTS role_policy_revision (
            policy_id            TEXT NOT NULL REFERENCES role_policy(policy_id),
            revision             INTEGER NOT NULL,
            category             TEXT NOT NULL DEFAULT '',
            capability_bits      INTEGER NOT NULL DEFAULT 0,
            max_delegation_depth INTEGER NOT NULL DEFAULT 0,
            allowed_tools        TEXT,
            system_prompt_append TEXT,
            default_brief_ref    TEXT,
            permission_ceiling   TEXT NOT NULL DEFAULT 'unrestricted'
                CHECK(permission_ceiling IN ('read_only','ask','accept_edits','unrestricted')),
            author_id            INTEGER,
            created_at           TEXT NOT NULL,
            PRIMARY KEY(policy_id, revision)
        );
        CREATE TABLE IF NOT EXISTS execution_variant (
            variant_id       TEXT PRIMARY KEY,
            workspace_id     INTEGER NOT NULL REFERENCES workspace(workspace_id),
            policy_id        TEXT NOT NULL REFERENCES role_policy(policy_id),
            variant_key      TEXT NOT NULL,
            label            TEXT NOT NULL,
            profile_id       TEXT,
            enabled          INTEGER NOT NULL DEFAULT 1,
            approved_by      INTEGER,
            approved_at      TEXT,
            is_default       INTEGER NOT NULL DEFAULT 0,
            current_revision INTEGER NOT NULL DEFAULT 1,
            retired_at       TEXT,
            created_at       TEXT NOT NULL,
            updated_at       TEXT NOT NULL
        );
        CREATE UNIQUE INDEX IF NOT EXISTS execution_variant_live_key_idx
            ON execution_variant(policy_id, variant_key) WHERE retired_at IS NULL;
        CREATE UNIQUE INDEX IF NOT EXISTS execution_variant_live_label_idx
            ON execution_variant(workspace_id, label) WHERE retired_at IS NULL;
        CREATE UNIQUE INDEX IF NOT EXISTS execution_variant_default_idx
            ON execution_variant(policy_id) WHERE is_default = 1 AND retired_at IS NULL;
        CREATE UNIQUE INDEX IF NOT EXISTS execution_variant_profile_idx
            ON execution_variant(profile_id) WHERE profile_id IS NOT NULL;
        CREATE TABLE IF NOT EXISTS execution_variant_revision (
            variant_id                TEXT NOT NULL REFERENCES execution_variant(variant_id),
            revision                  INTEGER NOT NULL,
            harness                   TEXT,
            endpoint_id               TEXT,
            model                     TEXT,
            effort                    TEXT,
            permission_mode           TEXT,
            instruction_mode          TEXT NOT NULL DEFAULT 'replace',
            enable_permission_prompts INTEGER NOT NULL DEFAULT 0,
            context_mode              TEXT NOT NULL DEFAULT 'off',
            context_threshold_tokens  INTEGER NOT NULL DEFAULT 300000,
            author_id                 INTEGER,
            created_at                TEXT NOT NULL,
            PRIMARY KEY(variant_id, revision)
        );
        CREATE TABLE IF NOT EXISTS legacy_role_alias (
            workspace_id     INTEGER NOT NULL,
            label            TEXT NOT NULL,
            policy_id        TEXT NOT NULL,
            policy_revision  INTEGER NOT NULL,
            variant_id       TEXT NOT NULL,
            variant_revision INTEGER NOT NULL,
            created_at       TEXT NOT NULL,
            PRIMARY KEY(workspace_id, label)
        );
    )sql";

    // The role -> policy REFERENCE. A row says "role policy_id shares
    // the policy of ref_policy_id" (the group's root; never a chain -- the
    // store refuses one). NO row = the role uses its own policy, today's 1:1,
    // which is why the v107 step adds the empty table and backfills nothing.
    // Sharing is materialised (RolePolicyStore.hpp share_policy_with_role):
    // a referencing role keeps its own role_policy row, key and revisions
    // (gate identity, sessions' bindings), and each edit of the group writes
    // the same P fields as a new revision of every member. ONE STRICT IF NOT
    // EXISTS DDL shared by fresh-create and the step, so a replay is a no-op.
    inline constexpr std::string_view kRolePolicyRefDdl = R"sql(
        CREATE TABLE IF NOT EXISTS role_policy_ref (
            policy_id     TEXT    NOT NULL PRIMARY KEY REFERENCES role_policy(policy_id),
            ref_policy_id TEXT    NOT NULL REFERENCES role_policy(policy_id),
            created_by    INTEGER,
            created_at    TEXT    NOT NULL,
            CHECK(policy_id <> ref_policy_id)
        ) STRICT;
        CREATE INDEX IF NOT EXISTS role_policy_ref_target_idx ON role_policy_ref(ref_policy_id);
    )sql";

    // Schema v121. role_policy_proposal: a prompt change PROPOSED as a unified
    // diff against base_revision (an agent session or a Contributor), applied
    // or rejected by a Maintainer -- never by an agent. Decided rows stay (the
    // history of what was proposed). ONE STRICT IF NOT EXISTS DDL shared by
    // fresh-create and the v121 step, so a replay is a no-op. No FK on the
    // session/principal ids: a proposal outlives the session that wrote it.
    inline constexpr std::string_view kRolePolicyProposalDdl = R"sql(
        CREATE TABLE IF NOT EXISTS role_policy_proposal (
            proposal_id           TEXT    NOT NULL PRIMARY KEY,
            workspace_id          INTEGER NOT NULL,
            policy_id             TEXT    NOT NULL REFERENCES role_policy(policy_id),
            base_revision         INTEGER NOT NULL,
            diff                  TEXT    NOT NULL,
            rationale             TEXT    NOT NULL,
            status                TEXT    NOT NULL DEFAULT 'pending' CHECK(status IN ('pending','applied','rejected')),
            proposed_by_session   TEXT,
            proposed_by_principal INTEGER,
            created_at            TEXT    NOT NULL,
            decided_by            INTEGER,
            decided_at            TEXT,
            decision_note         TEXT,
            applied_revision      INTEGER
        ) STRICT;
        CREATE INDEX IF NOT EXISTS role_policy_proposal_policy_idx ON role_policy_proposal(policy_id, status, created_at);
    )sql";

    // v121 too: the "why" of a revision row (the revisions ARE the history).
    // change_source: "ui" | "import" | "diff" | "proposal:<id>" | "profile";
    // change_note: free text. Both nullable, no backfill (older rows read
    // NULL = unknown). ONE array executed by BOTH fresh-create and the v121
    // step (each ALTER pragma_table_info-guarded there).
    struct RolePolicyRevisionHistoryColumn
    {
        std::string_view name;
        std::string_view ddl;
    };
    inline constexpr RolePolicyRevisionHistoryColumn kRolePolicyRevisionHistoryColumns[] = {
        {"change_source", "ALTER TABLE role_policy_revision ADD COLUMN change_source TEXT;"},
        {"change_note", "ALTER TABLE role_policy_revision ADD COLUMN change_note TEXT;"},
    };
} // namespace kaarne::Storage
