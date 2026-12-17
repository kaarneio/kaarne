// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// The PostgreSQL
// driver behind Driver.hpp.
//
// LIBPQ IS LOADED AT RUNTIME, never linked, and TYPED BY
// THE OFFICIAL HEADERS. PgDriver.cpp includes
// <libpq-fe.h> and <catalog/pg_type_d.h> and types its function table as
// decltype(&PQxxx); Platform::DynamicLibrary binds it on the first open. The
// headers are found at CONFIGURE time under the KAARNE_PG_ROOT cache variable
// (Cmake/Deps/Postgres.cmake): a build that has them compiles PgDriver.cpp, a
// build without them compiles PgDriverUnavailable.cpp instead -- CMake source
// selection, so no #ifdef in Storage, no compile definition, no path baked into
// a source. postgres_driver_built() says which one this binary carries. A
// SQLite-only process never touches libpq either way.
//
// WHERE LIBPQ COMES FROM is the caller's explicit choice, never a path baked
// into the build and never an environment variable read here: the `client_root`
// a driver is made with -- a PostgreSQL installation root (its bin/libpq.dll
// on Windows, lib/libpq.so.5 elsewhere, loaded so that the DLLs it imports
// resolve from that same directory). An empty root means the OS default
// library search for the plain name. Who supplies the root: the
// instance setting (production wiring and the recorded per-job storage seam
// are their own tasks; this driver only takes the value).
//
// LIFETIME -- AN INTENDED PROCESS SINGLETON: libpq is loaded at most once per
// process and never unloaded; every PgConnection and PgStatement keeps raw
// function pointers into it (the table is heap-allocated once and never freed,
// so it outlives static destructors too). The FIRST successful load wins for
// the life of the process. A later open through a driver whose root resolves to
// a DIFFERENT library file is refused by name with nothing loaded
// (postgres_client_conflict): two libpq copies are never mixed. The comparison
// is on the normalised path (lexically_normal, '/', ASCII case-folded on
// Windows), so a differently spelled path to the same file through a junction
// or symlink is refused too -- the safe direction. An EMPTY root accepts
// whatever is already loaded (the OS default search resolves the plain name to
// the loaded module anyway). A failed load is not cached: each open retries.
// Switching roots therefore means restarting the process, which is how a
// storage config change is applied anyway.
//
// SQL: every text goes through Pg::render() (PgSchema.hpp) -- one source,
// rendered; SQLite never runs any of it. Values travel as libpq text
// parameters (int64 -> int8, double -> float8, blob -> binary bytea, text/null
// inferred by the server). Results are read in text format; bool -> "1"/"0"
// and bytea -> its bytes, so column_text/column_int64 read like SQLite's.
// Errors: PgError.hpp.
//
// Foreign keys: render() lifts every REFERENCES out of a CREATE TABLE; the
// connection adds each one (ALTER TABLE ... ADD) as soon as the table it
// references exists, and commit() refuses while any is still pending.

#include "kaarne/Error.hpp"
#include "kaarne/Storage/Driver.hpp"

#include <algorithm>
#include <chrono>
#include <expected>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace kaarne::Storage
{
    // True when this binary carries the real driver (the libpq headers were
    // found at configure time); false = every open is refused by name.
    [[nodiscard]] bool postgres_driver_built();

    // A "postgres" Driver that loads libpq from `client_root` (see above). Not
    // registered anywhere by itself: DriverRegistry carries no "postgres" entry
    // until production enablement is decided; a caller that owns that decision
    // (a test fixture, later the server's storage wiring) adds it.
    [[nodiscard]] std::shared_ptr<Driver> make_postgres_driver(std::filesystem::path client_root);

    // The library files a root resolves to, in the order they are tried.
    [[nodiscard]] std::vector<std::filesystem::path> postgres_client_candidates(const std::filesystem::path& client_root);

    // The singleton decision (see LIFETIME), pure: "" when a process whose libpq
    // came from `loaded_from` (a client_library_key) may serve a driver made with
    // `client_root`, else the refusal text.
    [[nodiscard]] std::string postgres_client_conflict(std::string_view loaded_from, const std::filesystem::path& client_root);

    // The comparison form of a library path: lexically_normal, generic '/', ASCII
    // case-folded on Windows.
    [[nodiscard]] std::string client_library_key(const std::filesystem::path& library);

    // Loads libpq from `client_root` if no libpq is loaded yet: "<path> (libpq <version>)",
    // or why it could not be loaded (every attempt named). For `storage check`.
    [[nodiscard]] std::expected<std::string, Error> postgres_client_library(const std::filesystem::path& client_root);

    // A LOST CONNECTION AND THE BOUNDED RECONNECT.
    // A PgConnection whose server went away (stopped, restarted, crashed) does not stay
    // dead: the statement whose round trip found the connection gone fails at once (code 14,
    // "connection lost: postgres <SQLSTATE>: ..." -- the server's SQLSTATE, e.g. 57P01 for an
    // administrator shutdown, else 08006 connection_failure; its outcome on the server is unknown,
    // so it is NEVER re-sent), and the NEXT statement on that connection first reconnects, bounded by:
    //   * kPgReconnectMaxAttempts connect attempts AND the kPgReconnectDeadline wall clock for all
    //     of them together (each attempt's connect_timeout is cut to what is left of the deadline);
    //   * fail fast: an attempt REFUSED (nothing listens on the port / the unix socket is gone, i.e.
    //     the postmaster is verifiably not running) ends the reconnect at once.
    // A reconnect that gives up returns code 14 (SQLITE_CANTOPEN's value: the database cannot be
    // reached), "postgres 08006: ...", naming the attempts, the time and libpq's last message (an
    // open that cannot connect says "postgres 08001: could not connect: ..."); the next statement tries
    // again under the same bound -- there is never a loop inside one call. A reconnect that works
    // restores the session: the schema (CREATE SCHEMA for a Writer, search_path) and lock_timeout.
    // A connection lost INSIDE a transaction never reconnects into autocommit: every statement,
    // begin() and COMMIT fail (code 14) until the caller rolls back (rollback()/ROLLBACK, which
    // succeed without a round trip: the server ended that transaction with the session).
    // Nothing here throws, and nothing is retried in a destructor or close path.
    inline constexpr int kPgConnectTimeoutSeconds = 10; // libpq connect_timeout of an open (per address)
    inline constexpr int kPgReconnectMaxAttempts = 3;
    inline constexpr std::chrono::milliseconds kPgReconnectDeadline{15000};
    inline constexpr std::chrono::milliseconds kPgReconnectBackoff{250}; // before attempt n+1: n * this
    inline constexpr int kPgMinConnectTimeoutSeconds = 2; // libpq treats a smaller connect_timeout as 2

    enum class PgReconnectStep
    {
        attempt,
        give_up_refused,  // the last attempt was refused: the postmaster is not running
        give_up_attempts, // kPgReconnectMaxAttempts made
        give_up_deadline, // not enough of the deadline left for another attempt
    };

    // The reconnect decision, pure: what to do after `attempts_made` attempts, `elapsed` since the
    // first, the last one refused or not. The first attempt is always made.
    [[nodiscard]] inline PgReconnectStep pg_reconnect_next(int attempts_made, std::chrono::milliseconds elapsed, bool last_refused,
                                                           int max_attempts = kPgReconnectMaxAttempts,
                                                           std::chrono::milliseconds deadline = kPgReconnectDeadline)
    {
        if (attempts_made <= 0)
        {
            return PgReconnectStep::attempt;
        }
        if (last_refused)
        {
            return PgReconnectStep::give_up_refused;
        }
        if (attempts_made >= max_attempts)
        {
            return PgReconnectStep::give_up_attempts;
        }
        const auto next_backoff = kPgReconnectBackoff * attempts_made;
        if (elapsed + next_backoff + std::chrono::seconds(kPgMinConnectTimeoutSeconds) > deadline)
        {
            return PgReconnectStep::give_up_deadline;
        }
        return PgReconnectStep::attempt;
    }

    // An attempt's connect_timeout (seconds) with `remaining` of the deadline left:
    // kPgConnectTimeoutSeconds at most, kPgMinConnectTimeoutSeconds at least.
    [[nodiscard]] inline int pg_reconnect_timeout_seconds(std::chrono::milliseconds remaining)
    {
        const auto whole = static_cast<int>(std::chrono::duration_cast<std::chrono::seconds>(remaining).count());
        return std::clamp(whole, kPgMinConnectTimeoutSeconds, kPgConnectTimeoutSeconds);
    }

    // True when libpq's connect failure says nothing listens there: TCP "Connection refused"
    // (Windows appends the WSA code 10061, which survives a localized message text) or a unix
    // socket file that no longer exists.
    [[nodiscard]] inline bool pg_connect_refused(std::string_view libpq_message)
    {
        return libpq_message.find("Connection refused") != std::string_view::npos || libpq_message.find("/10061)") != std::string_view::npos ||
               (libpq_message.find("socket") != std::string_view::npos && libpq_message.find("No such file or directory") != std::string_view::npos);
    }
} // namespace kaarne::Storage
