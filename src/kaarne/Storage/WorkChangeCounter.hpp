// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// The change counter
// the polled work-board routes (GET /api/work/questions, GET /api/work/plans)
// serve as their ETag. An unchanged board then answers 304 from one keyed read
// instead of the whole-board read.
//
// THE CONTRACT (what a counter source must give this seam):
//   - the counter is ONE row of kaarne_meta, key kWorkChangeCounterKey, a
//     decimal string;
//   - every committed write to a table of kWorkChangeCounterTables, from ANY
//     process and any code path, moves it, in the SAME transaction as the
//     write (so a reader that reads it in the same read transaction as the
//     board gets exactly the value that board was built at);
//   - it never walks back to a value it already had while holding different
//     data (a re-created row starts at a random value, never 0/1);
//   - no row = no counter: the routes then send no ETag and every poll is a
//     200. A frozen value is never served.
// A counter in daemon memory cannot meet the second point: every agent
// session's MCP server is its own stdio kaarne.exe that writes the SHARED
// database file itself (RegistryProxyClient.hpp: only launch/send/interrupt/
// stop go to the daemon).
//
// THE SOURCE: the schema step whose rung is
// kWorkChangeCounterStep in Schema.cpp (v145) installs PERSISTENT triggers, AFTER
// INSERT / UPDATE / DELETE on every table of kWorkChangeCounterTables, that
// add 1 to the row -- inside the writing statement's own transaction, on
// whichever connection writes (the daemon, a stdio kaarne.exe, kaarne index, an
// older build opened with KAARNE_ALLOW_NEWER_SCHEMA). install_work_change_counter
// below is the ONE place that DDL lives: fresh-create, the step and every
// later migration walk run it (a step that rebuilds a counted table would
// otherwise drop that table's triggers without a sound), and the import
// drops and re-installs it inside its own transaction.

#include "kaarne/Error.hpp"

#include <array>
#include <expected>
#include <optional>
#include <string>
#include <string_view>

namespace kaarne::Storage
{
    class Database;

    inline constexpr std::string_view kWorkChangeCounterKey = "work_change_counter";

    // Every table whose rows shape GET /api/work/questions or GET /api/work/plans
    // (the rows themselves, their links / edit trail / proposals / attachments,
    // the waits_on resolution over task/question/change, the org chart name on
    // a plan, and the caller's scope: workspace ids/slugs, memberships, the
    // principal's admin flag and slugs). Audited against the tables the routes
    // actually read by the route-level test (work_board_etag_test.cpp).
    inline constexpr std::array<std::string_view, 12> kWorkChangeCounterTables = {
        "plan",
        "task",
        "question",
        "question_proposal",
        "question_attachment",
        "work_link",
        "work_edit_history",
        "change",
        "org_chart",
        "workspace",
        "workspace_member",
        "principal",
    };

    // Tables the two routes also read whose writes do NOT move the counter --
    // they change far too often (agent_session on every heartbeat, memory on
    // every session touch, file on every index pass) and feed only link LABELS
    // (a linked memory's title / card, a session link's agent/named flags) and
    // the plan-doc chip. The ETag carries a time bucket
    // (kWorkBoardEtagBucketSeconds, ApiRoutes.cpp) that bounds how stale those
    // can be. The counter row's own table is listed too.
    inline constexpr std::array<std::string_view, 5> kWorkBoardTimeBoundedTables = {
        "agent_session",
        "memory",
        "file",
        "repo",
        "kaarne_meta",
    };

    // The trigger the counter source puts on `table` for `op` ("INSERT" |
    // "UPDATE" | "DELETE"): kaarne_wcc_<table>_<ins|upd|del>.
    [[nodiscard]] std::string work_change_trigger_name(std::string_view table, std::string_view op);

    // Idempotent, both backends, run inside the caller's transaction:
    //   1. the counter row, seeded at a random value in [2^40, 2^62) when it
    //      is missing (INSERT ... ON CONFLICT(key) DO NOTHING -- an existing
    //      value is never reset);
    //   2. SQLite: CREATE TRIGGER IF NOT EXISTS, FOR EACH ROW, per table and
    //      op (3 x kWorkChangeCounterTables.size());
    //      Postgres: CREATE OR REPLACE FUNCTION kaarne_work_change_bump() and
    //      CREATE OR REPLACE TRIGGER ... FOR EACH STATEMENT per table and op.
    // A counted table that does not exist is skipped (a hand-built test
    // fixture; at kWorkChangeCounterStep every one of them exists).
    [[nodiscard]] std::expected<void, Error> install_work_change_counter(Database& db);

    // Step 2 of install_work_change_counter alone: the triggers (and the
    // Postgres function), never the row. The import re-installs with this --
    // the row is the export's, and adding one would break its row counts.
    [[nodiscard]] std::expected<void, Error> install_work_change_triggers(Database& db);

    // Drops every trigger install_work_change_counter puts in (IF EXISTS; the
    // row and the Postgres function stay). The import runs it inside its
    // transaction before the wipe and install_work_change_triggers before
    // COMMIT, so the load reproduces the export's counter row exactly and no
    // other connection ever sees the triggers missing.
    [[nodiscard]] std::expected<void, Error> drop_work_change_triggers(Database& db);

    // The counter as stored, or nullopt when there is none to trust: no row,
    // an empty value, or not SQLite (the Postgres half of the step keeps the
    // row moving, but no route serves an ETag from it yet). Read it in the
    // same read transaction as the board it tags.
    [[nodiscard]] std::expected<std::optional<std::string>, Error> read_work_change_counter(Database& db);

    // A random value drawn once per process (hex): mixed into the ETag so a tag
    // from before a daemon restart never matches after it (a database restored
    // from an older copy may walk counter values the old process served).
    [[nodiscard]] const std::string& work_change_process_nonce();
} // namespace kaarne::Storage
