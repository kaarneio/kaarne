# SPDX-License-Identifier: AGPL-3.0-or-later
# SQLite ships no top-level CMakeLists.txt at all (same situation as
# tree-sitter's core) — the SQLite team's own stated position is that the
# amalgamation (sqlite3.c/sqlite3.h) is meant to be dropped into whatever
# build process the consumer already has. DOWNLOAD_ONLY + compile it
# ourselves, same pattern as every other dependency here.
CPMAddPackage(
    NAME sqlite3
    URL      https://sqlite.org/2026/sqlite-amalgamation-3530400.zip
    URL_HASH SHA3_256=628a44cfe82c66aed1ccbbe85a562d2e33ebe64b3288981ed76285612227934e
    DOWNLOAD_ONLY YES
)

add_library(sqlite3_amalgamation STATIC
    "${sqlite3_SOURCE_DIR}/sqlite3.c"
)
target_include_directories(sqlite3_amalgamation PUBLIC
    "${sqlite3_SOURCE_DIR}"
)
target_compile_definitions(sqlite3_amalgamation PUBLIC
    SQLITE_ENABLE_FTS5            # NOT on by default when compiling sqlite3.c directly (only via the amalgamation's own configure script, which isn't used here)
    SQLITE_THREADSAFE=1
    SQLITE_DQS=0                  # no double-quoted string literals (a common SQL-injection-adjacent footgun)
    SQLITE_ENABLE_MATH_FUNCTIONS
    SQLITE_DEFAULT_FOREIGN_KEYS=1
)
set_target_properties(sqlite3_amalgamation PROPERTIES C_STANDARD 11)
