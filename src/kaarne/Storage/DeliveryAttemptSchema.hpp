// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once
#include <string_view>

namespace kaarne::Storage
{
    // The harness-neutral delivery-outcome table.
    // Shared by fresh schema creation (kSchemaDdl) and the v91
    // migration, inside the schema owner's transaction in both cases. Every
    // statement is IF NOT EXISTS, so a replay over an already-migrated
    // database is a no-op.
    //
    // id = the ORIGINAL mailbox id (an explicit retry mints a fresh mailbox
    // id). No visibility timeout: a row here is never replayed by an ordinary
    // mailbox consumer, so a lost dispatcher cannot turn uncertain work into
    // automatic redelivery.
    inline constexpr std::string_view kDeliveryAttemptDdl = R"sql(
        CREATE TABLE IF NOT EXISTS delivery_attempt (
            id TEXT PRIMARY KEY,
            queue TEXT NOT NULL,
            generation TEXT NOT NULL CHECK (generation <> ''),
            request_id TEXT NOT NULL CHECK (request_id <> ''),
            thread_id TEXT NOT NULL,
            turn_id TEXT NOT NULL DEFAULT '',
            state TEXT NOT NULL CHECK (state IN ('dispatch_begun','accepted','rejected','uncertain','retried','discarded')),
            body TEXT NOT NULL,
            priority INTEGER NOT NULL,
            detail TEXT NOT NULL DEFAULT '',
            created TEXT NOT NULL DEFAULT (strftime('%Y-%m-%dT%H:%M:%fZ','now')),
            updated TEXT NOT NULL DEFAULT (strftime('%Y-%m-%dT%H:%M:%fZ','now')),
            UNIQUE(queue, generation, request_id)
        ) STRICT;
        CREATE INDEX IF NOT EXISTS delivery_attempt_queue_idx ON delivery_attempt(queue, created, id);
        CREATE INDEX IF NOT EXISTS delivery_attempt_generation_idx ON delivery_attempt(queue, generation, state);
        CREATE INDEX IF NOT EXISTS delivery_attempt_reap_idx ON delivery_attempt(state, updated, id);
    )sql";
} // namespace kaarne::Storage
