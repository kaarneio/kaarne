// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// The Harness layer — HOW a session
// is driven — is an in-code registry, never a DB row. Kaarne
// is the one spawning these processes, so code must already support each
// one; a principal merely picks an entry and configures credentials
// against it (the Copilot-in-IDE analogy).
//
// claude_code is the sole entry today, with two AUTH MODES:
//   - ambient-subscription: Claude's own OS-level login (`claude
//     setup-token`/OAuth keychain), no endpoint row involved at all —
//     the harness spawns with NO env overrides and inherits whatever
//     login already exists on this machine.
//   - byok-endpoint: an explicit credential driving an Endpoint (the
//     BYOK Claude API is the SAME claude_code harness, just
//     byok-endpoint mode — no second registry entry). Recipes
//     below translate (harness, auth mode, endpoint protocol) into the
//     concrete env vars `claude -p` reads.
//
// Auth modes carry CAPABILITY flags (headless_ok at minimum) rather than
// being schema assumptions — -p/headless mode may stop supporting subs
// in the future, which is modelled as a capability flag. If that day comes, capabilities_for(claude_code,
// AmbientSubscription).headless_ok flips to false and nothing else in
// this codebase needs to change shape.
//
// This module is a PURE mapping — no Storage, no Providers, no
// filesystem/network I/O. Resolving WHICH credential a session actually
// uses (splitting lookup by storage_kind, reading the real secret value)
// is done elsewhere; this registry only turns an already-
// resolved secret + endpoint shape into env vars. Kept that way
// deliberately so the recipe logic is trivially unit-testable without a
// database.

#include <cstdint>
#include <expected>
#include <functional>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace kaarne::Orchestrator
{
    enum class AuthMode
    {
        AmbientSubscription,
        ByokEndpoint,
    };

    // "ambient-subscription" | "byok-endpoint" — the wire/storage-shaped
    // key a session-default row or launch request would carry. Round-trips
    // with auth_mode_from_key.
    [[nodiscard]] std::string_view auth_mode_key(AuthMode mode);
    [[nodiscard]] std::optional<AuthMode> auth_mode_from_key(std::string_view key);

    struct AuthModeCapabilities
    {
        // Can this auth mode drive claude's own -p/headless mode at all.
        // See this file's own header comment on the "subs may lose -p"
        // future this flag exists for.
        bool headless_ok = true;
    };

    // What a harness can DO, as a token
    // set the launch form greys against and the launch path checks, instead
    // of "if key == codex" branches. Names are wire-visible (`capabilities:
    // [...]` on /api/harnesses and on every AgentSessionJson row).
    inline constexpr std::string_view kCapDeliveryOutcomes = "delivery_outcomes";
    inline constexpr std::string_view kCapToolResultReceipts = "tool_result_receipts";
    inline constexpr std::string_view kCapProtocolInterrupt = "protocol_interrupt";
    inline constexpr std::string_view kCapSlashCompact = "slash_compact";
    inline constexpr std::string_view kCapUsageEvents = "usage_events";
    inline constexpr std::string_view kCapImages = "images";
    inline constexpr std::string_view kCapResume = "resume";

    // Every token this build defines, in display order (the grey-out list).
    [[nodiscard]] std::span<const std::string_view> all_harness_capabilities();

    struct HarnessInfo
    {
        std::string key; // "claude_code" | "codex"
        std::string display_name;
        std::vector<AuthMode> auth_modes;
        std::set<std::string, std::less<>> capabilities;
        // Does THIS build have a session adapter that can spawn and drive the
        // harness. Independent of the instance gate: enabling codex before
        // its adapter lands must refuse the launch, never spawn Claude under
        // a codex row. Flipped to true once the adapter exists.
        bool launchable = false;
        // The platforms on which this harness
        // has RECORDED protection parity: a gate-bearing
        // execution variant (non-zero code-table gate bits,
        // Orchestrator/PolicyGates.hpp) may only be enabled or launched on a
        // harness listed for the running platform. Empty = none recorded.
        std::set<std::string, std::less<>> protection_parity_platforms;
    };

    // The short, in-code list of harnesses Kaarne knows how to spawn —
    // claude_code today, someday codex. Never
    // user-registered; principals only configure auth/credentials
    // against whichever entry they pick.
    [[nodiscard]] std::span<const HarnessInfo> known_harnesses();

    // nullptr for an unknown key — same "not found, not leaked"
    // discipline the Storage layer's find_* functions use, just without
    // an Error type since this never touches a database.
    [[nodiscard]] const HarnessInfo* find_harness(std::string_view harness_key);

    // Persisted Claude sessions use "claude-code" while registry entries use
    // "claude_code". Normalize ONCE at each launch/resume boundary; codex is
    // a recognized key whether or not the instance enables it (enabling is
    // resolve_harness' job). nullopt for anything else.
    [[nodiscard]] std::optional<std::string_view> normalize_harness_key(std::string_view key);

    // Does the harness (any spelling normalize_harness_key accepts) carry the
    // capability token. false for an unknown harness or token.
    [[nodiscard]] bool harness_has_capability(std::string_view harness_key, std::string_view capability);

    // The tokens a harness carries, in all_harness_capabilities() order
    // (JSON-ready). A legacy or empty harness string reads as claude_code
    // ("old sessions reopen as Claude"); an unknown non-empty key reads as
    // empty.
    [[nodiscard]] std::vector<std::string> harness_capability_list(std::string_view harness_key);

    // What a profile's context policy demands of its harness: rotate needs
    // usage_events (the threshold is read off usage), compact additionally
    // needs slash_compact. "off"/unknown demand nothing.
    // Does `harness_key` carry recorded protection parity on
    // `platform` ("windows" | "linux", Platform::platform_name())?
    [[nodiscard]] bool harness_has_protection_parity(std::string_view harness_key, std::string_view platform);

    [[nodiscard]] std::vector<std::string_view> capabilities_required_by_context_mode(std::string_view context_mode);

    // Inputs to the launch-time harness choice, all already read by the
    // caller (this module stays I/O-free).
    struct HarnessSelection
    {
        std::string requested;        // explicit per-launch value; empty = none
        std::string profile_harness;  // the launching profile's harness; empty = inherit
        std::string instance_default; // instance default; empty = claude_code
        bool codex_enabled = false;   // instance gate
        std::vector<std::string_view> required_capabilities;
    };

    struct HarnessRefusal
    {
        std::string code;    // "bad_request" | "unsupported_harness"
        std::string message; // caller-facing
    };

    // Per-launch request > profile > instance default > claude_code. Refuses
    // an unknown key, codex while the instance has not enabled it ("codex is
    // not enabled on this instance"), and a harness lacking a required
    // capability (the message names the token). Returns the NORMALIZED key.
    [[nodiscard]] std::expected<std::string, HarnessRefusal> resolve_harness(const HarnessSelection& selection);

    // Resume boundary: a session resumes under the harness it was SAVED with
    // (empty / legacy "claude-code" = claude_code), never the profile's or
    // instance's current default - changing harness means a new session. An
    // explicit `requested` harness that differs from the saved one is
    // refused for that reason. Refuses an unknown saved key and a harness
    // this build has no session adapter for. Returns the NORMALIZED key.
    // `codex_enabled` is the instance gate the
    // resume route reads; a codex row is refused while it is off ("codex is
    // not enabled on this instance", same code/message as a launch). Claude
    // rows never consult it. Defaults to true only so pure callers that have
    // no instance (tests of the saved-harness rule) keep their meaning.
    [[nodiscard]] std::expected<std::string, HarnessRefusal> resolve_resume_harness(
        std::string_view saved_harness, std::string_view requested_harness = {}, bool codex_enabled = true);

    // Default capabilities (headless_ok = true) for a harness_key/mode
    // pair this registry doesn't otherwise recognize — a harness or mode
    // this registry has no bespoke capability entry for is assumed to
    // support ordinary headless use, never assumed broken.
    [[nodiscard]] AuthModeCapabilities capabilities_for(std::string_view harness_key, AuthMode mode);

    // Inputs already resolved by the caller — this struct is deliberately
    // a flat bag of strings, not a Storage::EndpointRow/CredentialRow,
    // so this module never needs to know either type exists.
    struct RecipeInput
    {
        AuthMode auth_mode;
        // The full protocol list an endpoint advertises (Storage::
        // EndpointRow::protocols) — ignored entirely for
        // AmbientSubscription (no endpoint is involved). For
        // ByokEndpoint, build_recipe picks ONE recipe from this set by
        // priority (see its own comment on why: ollama-native first,
        // since Ollama's own compat layer needs its own unconditional-
        // API-key-clear handling regardless of what else it advertises;
        // then openai-chat, the gateway-shaped recipe; then bare
        // anthropic-messages, the plain API-key recipe).
        std::vector<std::string> protocols;
        std::string base_url;
        // The already-resolved credential secret value, fetched elsewhere
        // from wherever storage_kind says it lives.
        // Empty means "no credential" (e.g. an unauthenticated local
        // Ollama).
        std::string secret;
        // Raw JSON text from Storage::EndpointRow::extra_env — the long
        // tail a recipe needs beyond base_url/secret (e.g. a gateway's
        // own per-tier model alias map). Parsed defensively; malformed
        // or absent JSON just means "nothing extra", never a hard
        // failure — same tolerant-parse discipline EndpointStore's own
        // last_probe_models column uses.
        std::string extra_env_json;
        // Storage::EndpointRow::server_kind: ollama |
        // llama_server | generic. ollama / llama_server select the
        // kind-aware local recipe (key isolation, simple system prompt,
        // placeholder auth token); anything else (generic, empty) keeps the
        // protocol-driven recipes unchanged.
        std::string server_kind = "generic";
    };

    // The frame delimiter of the harness's
    // stdout -- the ONLY harness-specific input the agent host takes (the
    // host never interprets the bytes, it scans for
    // this to build its resume index). Claude and Codex are both
    // newline-framed (SessionHarness.hpp), so every recipe keeps the default.
    inline constexpr std::string_view kDefaultSpoolDelimiter = "\n";

    struct HarnessRecipe
    {
        std::vector<std::pair<std::string, std::string>> env_overrides;
        std::string spool_delimiter = std::string(kDefaultSpoolDelimiter);
    };

    // nullopt for an unknown harness_key, an auth_mode the harness
    // doesn't support, or (ByokEndpoint) an endpoint whose protocol list
    // matches none of this harness's known recipes.
    [[nodiscard]] std::optional<HarnessRecipe> build_recipe(std::string_view harness_key, const RecipeInput& input);
} // namespace kaarne::Orchestrator
