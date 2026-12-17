// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// ON WHICH MACHINE a session runs. Two kinds of row:
//   - 'server': exactly one, the server process itself -- today's implicit
//     "local" convention (AgentSessionStore's own `runner` column), made
//     an honest first-class row via ensure_server_runner. Carries no
//     token: the server never authenticates to itself over an outbound
//     channel.
//   - 'client': a registered machine, admin-minted via create_runner --
//     the exact same "admin mints, raw secret shown once, never again"
//     shape PrincipalStore::create_principal already uses for a
//     principal's own bearer token. "Admin-approved" (the plan's own
//     phrase) IS the act of minting one; there is no separate two-phase
//     request/approve flow in this v1.
//
// This store owns IDENTITY only -- who/what a runner is, and its bearer
// credential. Liveness (last_seen_at, machine_fingerprint reported by a
// live connection) and the actual outbound command channel are a later
// step's job; this table's columns for those
// exist now so that step doesn't need its own migration, but nothing here
// writes them yet.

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
    // token_sha256 is deliberately NOT here -- same "never round-trip the
    // hash, let alone the secret" discipline AuthenticatedPrincipal/
    // PrincipalRecord already follow. `machine_fingerprint`/`last_seen_at`
    // are empty until the outbound command channel (a later step)
    // reports them; a fresh registration having neither is a real,
    // honestly-incomplete state (registered but never yet connected), not
    // an error.
    struct RunnerRow
    {
        std::string runner_id;
        std::string label;
        std::string kind; // "server" | "client"
        std::string machine_fingerprint;
        std::optional<std::int64_t> author_id; // the admin who minted a client row; nullopt for the seeded server row
        std::string last_seen_at;
        std::string registered_at;
        std::string revoked_at; // empty = active
        // A client runner that is a model
        // host (`kaarne model-host run`) -- it may receive model_apply /
        // model_stop commands and report its status. A capability on a
        // client row, never on the server row.
        bool model_host{};
        // The host's latest status report, raw JSON text (Storage stays
        // JSON-free; the shape is the host's model-host-status.json) and
        // when it arrived. Both empty until the first report.
        std::string model_host_status;
        std::string model_host_status_at;
    };

    // Returned ONCE, at mint time -- same shape as PrincipalStore's own
    // MintedPrincipal. There is no way to retrieve `token` again after
    // this call returns; a lost token means revoke_runner + create_runner
    // a replacement, same as a principal's own token.
    struct MintedRunner
    {
        std::string runner_id;
        std::string token;
    };

    struct RunnerProvenance
    {
        std::optional<std::int64_t> author_id;
    };

    // Always mints a 'client' row -- the lone 'server' row is seeded
    // separately by ensure_server_runner, never through this admin-facing
    // path. Refuses (Error) an empty label. `model_host`
    // marks the row as a model host at mint time; there is no later flip.
    [[nodiscard]] std::expected<MintedRunner, Error> create_runner(
        Database& db, std::string_view label, const RunnerProvenance& provenance, bool model_host = false);

    // Idempotent: returns the existing 'server' row's runner_id if one
    // already exists, otherwise creates one (label "Server", no token,
    // no author_id -- nobody "mints" the server's own identity) and
    // returns the new id. Safe to call on every startup (Server::create's
    // own use), matching ensure_schema's own idempotent-on-every-call
    // contract.
    [[nodiscard]] std::expected<std::string, Error> ensure_server_runner(Database& db);

    // Every runner, server row included, ordered with 'server' first
    // (there is at most one) then 'client' rows by label -- the
    // dashboard's own natural reading order, not an arbitrary id sort.
    [[nodiscard]] std::expected<std::vector<RunnerRow>, Error> list_runners(Database& db);

    // nullopt for an unknown/revoked token, or a raw_token that happens to
    // match nothing (the server row has no token at all, so it can never
    // match here) -- same "not found, not leaked" discipline as
    // PrincipalStore::authenticate_token.
    [[nodiscard]] std::expected<std::optional<RunnerRow>, Error> authenticate_runner_token(
        Database& db, std::string_view raw_token);

    // Sets revoked_at = now. false (not an error) for an unknown
    // runner_id. Idempotent: a second revoke just overwrites the
    // timestamp, same convention as revoke_principal.
    [[nodiscard]] std::expected<bool, Error> revoke_runner(Database& db, std::string_view runner_id);

    // The outbound command channel's own
    // heartbeat, "riding the same channel" as the command poll per the
    // plan doc's own wording -- ApiRoutes.cpp calls this on every
    // GET /api/runners/me/commands poll. Always sets last_seen_at = now;
    // `machine_fingerprint` empty leaves the column untouched (a runner
    // that already reported one doesn't re-report every poll), non-empty
    // always overwrites. false (not an error) for an unknown runner_id --
    // shouldn't happen in practice (the caller already authenticated this
    // exact runner_id via its token), kept honest rather than assumed.
    [[nodiscard]] std::expected<bool, Error> touch_runner_heartbeat(
        Database& db, std::string_view runner_id, std::string_view machine_fingerprint);

    // nullopt for an unknown runner_id -- same "not found, not leaked"
    // discipline as find_endpoint. The
    // dashboard's per-session staleness check (is_runner_stale below)
    // needs a single row, not the whole catalog list_runners returns.
    [[nodiscard]] std::expected<std::optional<RunnerRow>, Error> find_runner(Database& db, std::string_view runner_id);

    // Offline reconciliation: "runner misses
    // heartbeats" made concrete. A runner counts as unreachable if it's
    // been revoked, was NEVER seen at all (last_seen_at empty --
    // registered but never once polled), its last heartbeat is older
    // than `stale_after_seconds`, or the runner_id doesn't resolve at
    // all (can't confirm alive if it doesn't exist). The age comparison
    // runs in SQL (julianday arithmetic) rather than parsing the stored
    // timestamp string in C++ -- SQLite already does this correctly and
    // this store's other timestamp columns are never touched outside SQL
    // either.
    //
    // 60s (kDefaultHeartbeatStaleSeconds) is a judgment call, not
    // calibrated against a real runner client's own poll interval --
    // none exists yet in this codebase (every task in this plan has
    // disclosed the same gap). Generous enough to tolerate ordinary
    // network jitter or a slow poll cycle; easy to retune once a real
    // client's cadence is known.
    inline constexpr std::int64_t kDefaultHeartbeatStaleSeconds = 60;
    [[nodiscard]] std::expected<bool, Error> is_runner_stale(
        Database& db, std::string_view runner_id, std::int64_t stale_after_seconds = kDefaultHeartbeatStaleSeconds);

    // Stores a model host's status report
    // (raw JSON text, opaque here) on ITS OWN row and stamps
    // model_host_status_at = now. The caller passes the runner_id its
    // runner token authenticated -- never one taken from the request body.
    // false (not an error) unless the row exists, is a model host and is
    // not revoked. Refuses (Error) empty status text.
    [[nodiscard]] std::expected<bool, Error> record_model_host_status(
        Database& db, std::string_view runner_id, std::string_view status_json);
} // namespace kaarne::Storage
