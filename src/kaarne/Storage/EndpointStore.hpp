// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// Endpoints: the second of the Four Layers
// (Endpoint / Credential / Harness / Runner). Instance-level, a PURE named
// target -- WHERE requests go, nothing else.
// An endpoint is never a harness (the harness itself is an
// in-code registry -- claude-code today -- nothing here describes HOW to
// invoke a CLI or WHICH auth mode it runs under) and never a credential
// (that moved out to its own table entirely, sibling -- an
// endpoint carries no secret and no credential reference of any kind).
// Instance-level (no workspace_id -- a per-workspace endpoint
// catalog was premature; author_id keeps
// "who added this" attribution without workspace scoping). Storage stays
// JSON-free; ApiRoutes.cpp shapes the wire, same split as every other
// store in this directory.

#include "kaarne/Error.hpp"
#include "kaarne/Storage/Database.hpp"

#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace kaarne::Storage
{
    // `protocols` is the real list of wire protocols this endpoint speaks
    // (anthropic-messages | openai-chat | ollama-native | openai-responses
    // -- the schema's own CHECK constraint on endpoint_protocol enforces
    // exactly these four; Ollama speaks the first three). `can_agent`/`can_raw` are the Four
    // Layers table's capability flags: Agent = a harness can drive
    // interactive sessions against this target; Raw = direct model access
    // for embeddings/distill/compose. Both default true (capabilities
    // exposed, never locked behind the backend);
    // an admin narrows them explicitly only when a target genuinely can't
    // do one or the other.
    struct EndpointRow
    {
        std::string endpoint_id;
        std::string label;
        std::string base_url; // empty for a target with no network endpoint of its own (rare -- most real rows have one)
        std::vector<std::string> protocols; // anthropic-messages | openai-chat | ollama-native | openai-responses, ordered by protocol name
        std::string default_model;
        // Claude Code's real system prompt is written for
        // Claude's own agentic capabilities and confuses a small local
        // model dropped in behind it. Passed verbatim as --system-prompt
        // (ClaudeHarness.hpp), REPLACING the harness's own default rather
        // than appending to it. Empty means the harness's own default
        // applies unchanged -- opt-in per endpoint, never a global
        // override.
        std::string system_prompt;
        // JSON object for the long tail a harness's own recipe needs
        // beyond base_url (e.g. an OpenRouter-shaped recipe's
        // org-check-skip flags) -- empty until a recipe actually needs
        // it. Left as a raw string here (Storage stays JSON-free); the
        // harness registry parses it.
        std::string extra_env;
        bool can_agent{};
        bool can_raw{};
        // The Raw path's own vector width (Providers::EmbeddingConfig's
        // `dimensions`) -- nullopt for every non-embedding endpoint (the
        // field is meaningless there) and for an embedding-capable
        // endpoint not yet configured with one. RoleProviderResolver used to fall back to
        // KAARNE_EMBEDDING_DIMENSIONS from the environment even for a
        // DB-resolved endpoint, since this column didn't exist.
        std::optional<std::int64_t> dimensions;
        bool allow_remote{};
        std::optional<std::string> last_probe_at;
        std::optional<bool> last_probe_ok;
        std::string last_probe_message;
        std::vector<std::string> last_probe_models; // Ollama's own /api/tags listing; empty before any probe
        // Which server software answers at
        // base_url -- ollama | llama_server | generic (kEndpointServerKinds).
        // Orthogonal to `protocols`: Ollama and llama-server both speak
        // openai-chat but differ in how context and models are discovered.
        std::string server_kind = "generic";
        // Admin-configured context window in tokens; nullopt = unknown.
        std::optional<std::int64_t> context_tokens;
        // The connection probe's JSON (server version, per-model
        // context/capabilities), raw -- Storage stays JSON-free for
        // consumers; empty before any probe wrote it.
        std::string last_probe_detail;
        std::optional<std::int64_t> author_id;
        std::string created_at;
        std::string updated_at;
        // The (model host runner, server
        // name) that serves this endpoint -- both set = "managed" (the server
        // can queue model_apply for it), both empty = unmanaged.
        std::string model_host_runner_id;
        std::string model_host_server;
        // The model-host runtime recipe
        // (the JSON object ModelHost::parse_runtime reads), raw -- Storage
        // stays JSON-free; empty = NULL = no recipe.
        std::string runtime_json;
        std::optional<std::int64_t> daily_token_budget;
    };

    // Every field a caller may set on create -- `endpoint_id`/timestamps
    // are assigned by the store itself, never taken from the caller.
    // `protocols` defaults can_agent/can_raw to true when unset (the
    // caller's zero-value bool is indistinguishable from "explicitly
    // false" in a plain struct, so create_endpoint's own doc records the
    // real default -- callers that want a narrower endpoint set the flags
    // explicitly).
    struct EndpointDraft
    {
        std::string label;
        std::string base_url;
        std::vector<std::string> protocols;
        std::string default_model;
        std::string system_prompt;
        std::string extra_env;
        bool can_agent = true;
        bool can_raw = true;
        std::optional<std::int64_t> dimensions;
        bool allow_remote{};
        std::string server_kind = "generic"; // ollama | llama_server | generic
        std::optional<std::int64_t> context_tokens; // positive; nullopt = unknown
        std::string runtime_json;                    // raw JSON object; empty = NULL (v116)
        std::optional<std::int64_t> daily_token_budget;
    };

    // Every field PATCH may change; unset (nullopt) leaves that column
    // untouched -- the same "sparse update" convention RepoStore's PATCH
    // handlers use. Present-but-empty-string still means "set it to
    // empty", distinguished from "not given" by nullopt itself, not by a
    // sentinel value. `protocols`, when present, REPLACES the whole set
    // (same full-replace convention as last_probe_models) -- there is no
    // partial add/remove-one-protocol operation.
    struct EndpointUpdate
    {
        std::optional<std::string> label;
        std::optional<std::string> base_url;
        std::optional<std::vector<std::string>> protocols;
        std::optional<std::string> default_model;
        std::optional<std::string> system_prompt;
        std::optional<std::string> extra_env;
        std::optional<bool> can_agent;
        std::optional<bool> can_raw;
        // nullopt leaves the column untouched. 0 explicitly CLEARS it back
        // to NULL -- the same "0 is never a real dimension count" idiom
        // resolve_embedding_config_from_env already uses to reject a
        // present-but-invalid _DIMENSIONS env value, repurposed here as
        // the sparse-update clear sentinel (an optional<optional<>> would
        // say the same thing with more ceremony, for a field where 0 was
        // never going to be a legitimate value anyway).
        std::optional<std::int64_t> dimensions;
        std::optional<bool> allow_remote;
        std::optional<std::string> server_kind; // ollama | llama_server | generic
        // nullopt leaves it untouched; 0 clears it back to NULL (same
        // sentinel idiom as `dimensions`).
        std::optional<std::int64_t> context_tokens;
        // v116: raw runtime recipe JSON. nullopt leaves it untouched; an
        // empty string clears it back to NULL (the dimensions/context_tokens
        // sentinel idiom).
        std::optional<std::string> runtime_json;
        // 0 clears the nullable cap; nullopt leaves it unchanged.
        std::optional<std::int64_t> daily_token_budget;
    };

    // The closed sets enforced by both the store's validation and the
    // schema's CHECK constraints (v94).
    [[nodiscard]] bool is_valid_endpoint_protocol(std::string_view protocol);
    [[nodiscard]] bool is_valid_endpoint_server_kind(std::string_view server_kind);

    // An endpoint's base_url is the HOST form ("https://api.anthropic.com") -- the CLIs
    // append their own /v1/messages or /v1/chat/completions. Returns the refusal message when the URL's
    // path ends in /v1, /v1/messages, /v1/chat/completions or /api (case-insensitive, trailing slashes
    // and a query/fragment ignored), nullopt otherwise (and for an empty URL, which clears the field).
    // Called by POST/PATCH /api/endpoints, not by the store's create/update: seeded rows and presets
    // keep whatever they carry.
    [[nodiscard]] std::optional<std::string> endpoint_base_url_error(std::string_view base_url);

    // A claude_code session bound to an endpoint with a base_url needs a secret
    // (an endpoint-keyed token, a credential or a pool-assigned one) -- without one the child would start on
    // the ambient login while the user asked for the endpoint. ollama / llama_server need none (their recipe
    // supplies a placeholder), and neither does an ollama-native endpoint (an unauthenticated local Ollama,
    // whatever server_kind it was filed under).
    [[nodiscard]] bool endpoint_runs_without_secret(std::string_view server_kind, const std::vector<std::string>& protocols);
    [[nodiscard]] std::string endpoint_requires_secret_message(std::string_view endpoint_label);

    // The ONE metered classification -- an endpoint whose launches would bill
    // an API credential. True iff the base URL is non-empty (after trimming whitespace) AND the endpoint does not
    // run without a secret (endpoint_runs_without_secret: ollama / llama_server / an ollama-native protocol).
    // No base URL = ambient (the machine's own login), never metered. The endpoint row JSON's `metered`, the
    // dashboard badge and resolve_launch_binding's can_launch_metered refusal all read this, so they never disagree.
    [[nodiscard]] bool endpoint_is_metered(
        std::string_view server_kind, const std::vector<std::string>& protocols, std::string_view base_url);

    // author_id only -- endpoints carry no workspace of their own to
    // stamp (contrast role_default's provenance, which still needs the
    // caller's workspace_id passed as an explicit function argument since
    // role routing itself stays per-workspace).
    struct EndpointProvenance
    {
        std::optional<std::int64_t> author_id;
    };

    // An endpoint label is unique
    // per instance, case-insensitive after trim. create_endpoint and
    // update_endpoint store the TRIMMED label and refuse a label another
    // endpoint holds with an Error whose `code` is kEndpointLabelTakenCode and
    // whose message names the holder; the routes answer that code 409.
    inline constexpr int kEndpointLabelTakenCode = 409;

    [[nodiscard]] std::expected<std::string, Error> create_endpoint(
        Database& db, const EndpointDraft& draft, const EndpointProvenance& provenance);

    [[nodiscard]] std::expected<std::vector<EndpointRow>, Error> list_endpoints(Database& db);

    // The human-readable name of an endpoint id, as every
    // surface shows it -- the endpoint's label; "Ambient default" for an empty
    // id; "unknown endpoint <first 8 of the id>" for an id with no endpoint
    // row (never a bare hash). Never fails: a read error reads as unknown.
    inline constexpr std::string_view kAmbientEndpointLabel = "Ambient default";
    [[nodiscard]] std::string endpoint_display_label(Database& db, std::string_view endpoint_id);

    // nullopt = no such endpoint -- same "not found, not leaked"
    // discipline as JournalStore's resolve_journal_id, minus the
    // workspace half since endpoints aren't workspace-scoped.
    [[nodiscard]] std::expected<std::optional<EndpointRow>, Error> find_endpoint(Database& db, std::string_view endpoint_id);

    // Returns false (not an error) for an endpoint_id that doesn't exist
    // -- same "false means not found" convention as RepoStore's
    // set_repo_label/detach_repo.
    [[nodiscard]] std::expected<bool, Error> update_endpoint(
        Database& db, std::string_view endpoint_id, const EndpointUpdate& update);

    [[nodiscard]] std::expected<bool, Error> delete_endpoint(Database& db, std::string_view endpoint_id);

    // The connection probe's own write path: caches the result on
    // the endpoint row so the settings page can show live health without
    // re-probing on every load. `models` is ignored (left NULL) for a
    // target that never lists models (no ollama-native protocol) -- an
    // empty vector there is indistinguishable from "not applicable",
    // which is the honest reading.
    //
    // `detail_json`, when given, is written to last_probe_detail
    // in the SAME statement as the result (so ok/message/models and the
    // structured detail never disagree); empty clears the column to NULL
    // (same as record_probe_detail), and it must parse as JSON otherwise.
    // nullopt (the default) leaves last_probe_detail untouched -- every
    // earlier caller keeps its behaviour.
    [[nodiscard]] std::expected<bool, Error> record_probe_result(
        Database& db, std::string_view endpoint_id, bool ok, std::string_view message,
        const std::vector<std::string>& models, const std::optional<std::string>& detail_json = std::nullopt);

    // v94: caches the probe's structured detail (JSON text -- server
    // version, per-model context/capabilities) on the row. Empty clears it
    // to NULL; non-empty must parse as JSON. false = no such endpoint.
    [[nodiscard]] std::expected<bool, Error> record_probe_detail(
        Database& db, std::string_view endpoint_id, std::string_view detail_json);

    // Links an endpoint to the server
    // named `server_name` in the model-host.json of the model host
    // `runner_id` (= managed), or -- both empty -- unlinks it. Refuses
    // (Error) exactly one of the two empty, a runner that does not exist, is
    // revoked or is not a model host, and a server name longer than 128
    // bytes. false (not an error) = no such endpoint.
    inline constexpr std::size_t kMaxModelHostServerNameBytes = 128;
    [[nodiscard]] std::expected<bool, Error> set_endpoint_model_host(
        Database& db, std::string_view endpoint_id, std::string_view runner_id, std::string_view server_name);

    // The role-defaults routing table: `role` is a free string (embeddings,
    // summarization, wiki_generation, commit_messages, memory_distillation,
    // session_default, ...) -- the settings UI supplies the known role
    // catalog, this table just stores whatever mapping was set for it.
    // `endpoint_id`/`model` may be empty (role unassigned); `effort`/
    // `permission_mode` are only meaningful for a harness-session-shaped
    // role but stored generically -- callers that don't need them just
    // leave them empty. Stays workspace-scoped (unlike endpoint itself):
    // which endpoint handles a role is a per-workspace routing decision
    // even though the endpoint catalog it routes into is shared.
    struct RoleDefaultRow
    {
        std::string role;
        std::string endpoint_id; // empty = unassigned
        std::string model;
        std::string effort;
        std::string permission_mode;
        std::optional<std::int64_t> author_id;
        std::string updated_at;
    };

    struct RoleDefaultDraft
    {
        std::string endpoint_id; // empty clears the assignment
        std::string model;
        std::string effort;
        std::string permission_mode;
    };

    [[nodiscard]] std::expected<std::vector<RoleDefaultRow>, Error> list_role_defaults(Database& db, std::int64_t workspace_id);

    // Upsert by (workspace_id, role) -- the schema's own PRIMARY KEY.
    // Refuses (Error) a `draft.endpoint_id` that doesn't resolve to a
    // real endpoint; an empty endpoint_id always succeeds (explicitly
    // unassigning the role).
    [[nodiscard]] std::expected<void, Error> set_role_default(
        Database& db, std::int64_t workspace_id, std::string_view role, const RoleDefaultDraft& draft,
        const EndpointProvenance& provenance);

    // Provider-level quick presets, pointed at an endpoint: role_default's
    // twin, one tier down -- a NAMED model/effort/permission_mode combo
    // scoped to one endpoint (e.g. "Opus - thorough" on the Anthropic
    // subscription endpoint), so endpointPicker.js can offer a one-click
    // fill instead of hand-setting three fields every time. Unlike
    // role_default (one row per (workspace, role), upserted), this is
    // real CRUD: an endpoint can hold any number of named presets.
    // author_id/created_at/updated_at answer the "who added
    // Opus" attribution concern natively -- the reason a JSON column on
    // `endpoint` was rejected in favor of a real table.
    struct EndpointPresetRow
    {
        std::string preset_id;
        std::string endpoint_id;
        std::string label;
        std::string model;
        std::string effort;
        std::string permission_mode;
        std::optional<std::int64_t> author_id;
        std::string created_at;
        std::string updated_at;
    };

    struct EndpointPresetDraft
    {
        std::string label;
        std::string model;
        std::string effort;
        std::string permission_mode;
    };

    // Every preset for one endpoint, ordered by label. Empty (not an
    // error) for an endpoint with none, or an unknown endpoint_id --
    // callers that need "no presets" distinguished from "no such
    // endpoint" resolve the endpoint first via find_endpoint, same
    // pattern this file's other list functions already lean on.
    [[nodiscard]] std::expected<std::vector<EndpointPresetRow>, Error> list_endpoint_presets(
        Database& db, std::string_view endpoint_id);

    // Refuses (Error) an empty label, an `endpoint_id` that doesn't
    // resolve to a real endpoint, or a label already used by another
    // preset on the same endpoint (the schema's own UNIQUE(endpoint_id,
    // label), surfaced as a caller-facing Error rather than a raw SQLite
    // constraint message). Returns the minted preset_id.
    [[nodiscard]] std::expected<std::string, Error> create_endpoint_preset(
        Database& db, std::string_view endpoint_id, const EndpointPresetDraft& draft, const EndpointProvenance& provenance);

    // false (not an error) for an unknown preset_id, or one that belongs
    // to a DIFFERENT endpoint than named -- same "not found" answer
    // either way, so a guessed id from elsewhere can't be used to probe
    // for its existence.
    [[nodiscard]] std::expected<bool, Error> delete_endpoint_preset(
        Database& db, std::string_view preset_id, std::string_view endpoint_id);

    // Layer 3 of the Four Layers table: "which
    // model I like follows the person, not the workspace." A principal's
    // OWN session-launch default -- genuinely cross-workspace (no
    // workspace_id at all, unlike RoleDefaultRow above), one row per
    // principal. `endpoint_id`/`credential_id`/`model`/`effort`/
    // `permission_mode` empty = that field isn't personally set, so
    // resolve_session_default falls that one field back to the
    // workspace's own role_default('session_default') row. Internal-role
    // defaults (embeddings/distill/compose) never read this table --
    // those stay instance-level on role_default per layer 1.
    struct PrincipalSessionDefaultRow
    {
        std::int64_t principal_id{};
        std::string endpoint_id;
        std::string credential_id;
        std::string model;
        std::string effort;
        std::string permission_mode;
        std::string updated_at;
    };

    struct PrincipalSessionDefaultDraft
    {
        std::string endpoint_id;
        std::string credential_id;
        std::string model;
        std::string effort;
        std::string permission_mode;
    };

    // The fully-resolved answer the launch modal and composer picker
    // actually read: the principal's own row's fields win field-by-field,
    // anything left unset falls back to `workspace_id`'s own
    // role_default('session_default') row -- itself falling back to
    // fully empty (unassigned) if neither exists, same "empty means
    // unassigned" convention RoleDefaultRow already uses.
    struct ResolvedSessionDefault
    {
        std::string endpoint_id;
        std::string credential_id;
        std::string model;
        std::string effort;
        std::string permission_mode;
    };

    // nullopt = this principal has never set a personal session default.
    [[nodiscard]] std::expected<std::optional<PrincipalSessionDefaultRow>, Error> find_principal_session_default(
        Database& db, std::int64_t principal_id);

    // Refuses (Error) a `draft.endpoint_id` or `draft.credential_id` that
    // doesn't resolve to a real row (same validation find_endpoint/
    // find_credential already back RoleDefaultDraft's own endpoint_id
    // with); either left empty always succeeds (explicitly clearing that
    // half of the personal default). Upserts by principal_id.
    [[nodiscard]] std::expected<void, Error> set_principal_session_default(
        Database& db, std::int64_t principal_id, const PrincipalSessionDefaultDraft& draft);

    // Reads both layers and merges them per this header's own
    // ResolvedSessionDefault doc comment. Never fails for a principal/
    // workspace with no rows at all -- returns a fully-empty
    // ResolvedSessionDefault instead, the same "unassigned" shape
    // RoleDefaultRow's own empty endpoint_id already means.
    [[nodiscard]] std::expected<ResolvedSessionDefault, Error> resolve_session_default(
        Database& db, std::int64_t workspace_id, std::int64_t principal_id);
} // namespace kaarne::Storage
