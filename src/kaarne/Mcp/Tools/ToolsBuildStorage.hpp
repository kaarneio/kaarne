// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// MCP tools are backend-agnostic. This is the pure half of the per-job TEST STORAGE seam of the
// `build` tool (no job machinery, no DB); ToolsBuild.cpp applies it.
// docs/build-test-scopes.md section 11 is the reference.
//
//   * NO KNOB ON `build`: no `build` schema mentions a storage backend, and the
//     tool takes no storage argument. The backend comes from the calling
//     session's DEBUG OVERRIDE `test_storage` (the `debug` tool,
//     ToolsDebug.hpp). That tool exists only in KAARNE_ENABLE_DEBUG_TOOLS
//     builds, is kept in memory per session and is never persisted. The
//     dispatcher reads it ONCE, when a configure / build / test (full, quick,
//     touched) / all job is created (never a webtest); the Selection below
//     is that snapshot. With the option OFF the
//     lookup is compiled out, so every job is the default one. The vocabulary
//     is the storage.* config's own (Orchestrator::StorageBackend /
//     parse_storage_backend / storage_backend_label), not a second enum.
//   * The Postgres ROOT is never an argument: the daemon reads the
//     instance setting test_pg_root (Storage::get_instance_test_pg_root) for
//     every job and checks it here (pg_root_refusal).
//   * ENV RULE: the job environment always SETS KAARNE_TEST_STORAGE (sqlite
//     when there is no override, so an inherited value never leaks in). It
//     sets KAARNE_PG_ROOT only for postgres; otherwise the variable is REMOVED.
//   * PROVENANCE (no schema change), ONLY while an override is active:
//     "storage=<backend>" is added to the row's targets_json, the job's log
//     opens with provenance_log_line(), and its summary carries
//     summary.storage = {backend, pgRoot, banner}. A job without an override
//     keeps the legacy row, log, summary and verdict, byte for byte.
//   * PROOF (override only): the test binary prints `[kaarne-test-storage]
//     backend=<b> source=env` (kBannerMarker). check_banner() refuses a
//     mismatch or a missing line, and the verdict is then inconclusive, never
//     green. A postgres job never records a scope=full gate attestation (v1).

#include "kaarne/Orchestrator/RootsConfig.hpp"

#include <nlohmann/json.hpp>

#include <array>
#include <chrono>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace kaarne::Mcp::Tools::BuildStorage
{
    inline constexpr std::string_view kTestStorageEnv = "KAARNE_TEST_STORAGE"; // tests/support/TestDatabase.hpp reads it
    inline constexpr std::string_view kPgRootEnv = "KAARNE_PG_ROOT";
    // The CONFIGURE marker Cmake/Deps/Postgres.cmake reads. It is set on a configure/all job that has an
    // active override and removed on every other job.
    inline constexpr std::string_view kBuildStorageEnv = "KAARNE_BUILD_STORAGE";
    // targets_json entry. A user target starting with it is reserved: it would
    // otherwise be read back as a recorded backend by the restart reconcile.
    inline constexpr std::string_view kTargetPrefix = "storage=";
    // The test binary's own banner (printed on its first storage resolve).
    inline constexpr std::string_view kBannerMarker = "[kaarne-test-storage] backend=";
    // The job log's first line names the backend the job config chose.
    inline constexpr std::string_view kLogLinePrefix = "[kaarne-build] storage backend=";
    inline constexpr std::string_view kNoPostgresAttestation =
        "skipped: test storage postgres -- a postgres job never records a gate attestation in v1 (neither scope=full nor scope=lane); its evidence is the job row and its log";

    // The storage a job runs with. `overridden` = the calling session had an
    // active debug override `test_storage` when the job was created; the row's
    // targets then carry it. `pg_root` is set for postgres only.
    struct Selection
    {
        Orchestrator::StorageBackend backend = Orchestrator::StorageBackend::Sqlite;
        bool overridden = false;
        std::string pg_root;

        [[nodiscard]] bool postgres() const { return backend == Orchestrator::StorageBackend::Postgres; }
        [[nodiscard]] std::string label() const { return Orchestrator::storage_backend_label(backend); }
        [[nodiscard]] bool operator==(const Selection&) const = default;
    };

    // THE ONE SWITCH: a job records storage PROVENANCE (the
    // row's "storage=<b>" target, the log's first line, summary.storage) and
    // has its verdict banner-checked STRICTLY (a missing or mismatched banner
    // line in any doctest phase is inconclusive, sqlite included) only when a
    // debug override was active at its creation. Without one, the job keeps
    // legacy metadata and verdict byte for byte; only the ENV RULE applies.
    [[nodiscard]] bool records_provenance(const Selection& selection);

    // The backend a value names, spelled exactly as the storage.* config spells
    // it ("sqlite" | "postgres"); nullopt for anything else. Shared by the
    // override snapshot and the targets decoding, so the encodings match.
    [[nodiscard]] std::optional<Orchestrator::StorageBackend> parse_backend_value(std::string_view value);

    // The snapshot of an active override value: the backend with
    // `overridden` set (pg_root still empty; the dispatcher fills it in).
    // nullopt for a value that is not a backend; the debug tool's allowlist
    // never stores one.
    [[nodiscard]] std::optional<Selection> selection_from_override(std::string_view value);

#ifndef KAARNE_ENABLE_DEBUG_TOOLS
#error "KAARNE_ENABLE_DEBUG_TOOLS must be defined to 0 or 1 (CMakeLists.txt sets it PUBLIC on kaarne_mcp) -- an undefined value would silently read as OFF"
#endif
    // The three checks below build the debug-override refusal texts (they name the
    // `test_storage` override). Their only callers are the debug-override paths in
    // ToolsBuild.cpp, so a KAARNE_ENABLE_DEBUG_TOOLS=OFF (release) build does not
    // compile them and the shipped binary carries no such text.
#if KAARNE_ENABLE_DEBUG_TOOLS
    // The repo's profile `storageBackends` (empty = never opted in): postgres
    // must be listed. sqlite is always allowed when the list is empty.
    [[nodiscard]] std::optional<std::string> profile_refusal(
        const std::vector<std::string>& storage_backends, Orchestrator::StorageBackend backend);

    // The consumer's header list, mirrored from Cmake/Deps/Postgres.cmake
    // (the agreed names). Each `header` must exist under
    // <root>/<one of dirs>; the first match wins. tests/tools_build_test.cpp
    // pins the agreed values literally and stays hermetic: no consumer file
    // is read. The consumer's own side checks that it conforms.
    struct HeaderProbe
    {
        std::string_view header;
        std::array<std::string_view, 2> dirs;
    };
    [[nodiscard]] const std::array<HeaderProbe, 2>& consumer_header_probes();

    // Checks the test_pg_root and returns the refusal, or nullopt
    // when the root is usable. The root is refused when it is unset, or when
    // any of these is missing (the refusal names each one):
    //   * <root>/bin/initdb[.exe]
    //   * <root>/bin/pg_ctl[.exe]
    //   * <root>/bin/postgres[.exe]
    //   * a consumer header: libpq-fe.h under include|include/postgresql,
    //     and catalog/pg_type_d.h under
    //     include/server|include/postgresql/server.
    // A missing header is named with its alternative, e.g.
    // "include/libpq-fe.h (or include/postgresql/libpq-fe.h)".
    [[nodiscard]] std::optional<std::string> pg_root_refusal(const std::string& root);
#endif // KAARNE_ENABLE_DEBUG_TOOLS

    // Whether this job's env carries the CMake configure marker: an active
    // override (records_provenance) AND action "configure" or "all". all's
    // configure && build && test chain shares one env, so the marker spans
    // it, and that is acceptable (no launcher edit). These never get it: a job
    // without an override, `build` (its own `cmake --preset` keeps the
    // cache), a test, a scoped test and a rerun. ONE seam: every env decision
    // goes through this function.
    [[nodiscard]] bool emits_configure_marker(const Selection& selection, std::string_view action);

    // ENV RULE overlay for a job spawned with build_job_environment:
    //   * KAARNE_TEST_STORAGE=<b>: always set.
    //   * KAARNE_PG_ROOT=<root>: set for postgres, removed otherwise.
    //   * KAARNE_BUILD_STORAGE=<b>: set when emits_configure_marker(selection,
    //     action), removed otherwise, so an inherited value never reaches
    //     cmake.
    [[nodiscard]] std::vector<std::pair<std::string, std::string>> env_overrides(const Selection& selection, std::string_view action);
    [[nodiscard]] std::vector<std::string> env_removals(const Selection& selection, std::string_view action);

    [[nodiscard]] std::string target_for(Orchestrator::StorageBackend backend);
    // The backend the first "storage=<b>" entry names, nullopt when none.
    [[nodiscard]] std::optional<Orchestrator::StorageBackend> backend_from_targets(const std::vector<std::string>& targets);
    // `targets` without its "storage=" entries (the ninja targets of a row).
    [[nodiscard]] std::vector<std::string> strip_targets(std::vector<std::string> targets);

    // "[kaarne-build] storage backend=<b> source=job-config"
    [[nodiscard]] std::string provenance_log_line(const Selection& selection);

    // Every backend value the test binary's banner lines in `text` name, in order.
    [[nodiscard]] std::vector<std::string> banner_backends(std::string_view text);

    // The refusal for a gate log that is evidence of a postgres run, or
    // nullopt: the log opens with the postgres provenance line
    // (provenance_log_line) or any banner line names postgres. Shared by
    // every gate-attestation judgement (the job thread's automatic one, a
    // manual `build action=attest`), so a postgres run never stands in for
    // the SQLite merge gate by any path (v1). A log without those lines -- any
    // job created without an override -- is never refused here.
    [[nodiscard]] std::optional<std::string> postgres_gate_log_refusal(std::string_view log_text);

    struct BannerCheck
    {
        bool ok = true;
        std::string reason; // why not ok
        std::string banner; // the first banner line seen ("" = none)
    };
    // For a job that records_provenance(): at least one banner line, and every
    // one names the job's backend (either backend). Any other job is always ok:
    // it is not checked, and its verdict is the legacy one.
    [[nodiscard]] BannerCheck check_banner(const Selection& selection, std::string_view text);

    // A green/green_after_rerun verdict becomes "inconclusive" when `check`
    // failed; every other verdict is returned unchanged.
    [[nodiscard]] std::string gate_verdict_with_banner(const std::string& verdict, const BannerCheck& check);

    // summary.storage: {backend, pgRoot (null for sqlite), banner (null when
    // none)}. bannerMismatch is added only when `test_phase_ran` (a doctest
    // phase is in `log_text`) and check_banner failed; a configure never has
    // one.
    [[nodiscard]] nlohmann::json summary_json(const Selection& selection, std::string_view log_text, bool test_phase_ran);

    // ----------------------------------------------------------------------
    // Defence-in-depth reaper for the
    // test PG clusters an aborted/crashed shard left behind. The fixture
    // (tests/support/PgTestCluster.*) puts
    // <KAARNE_TEST_ROOT>/pg/p<pid>/{data,postgresql.log,cluster.identity} under the
    // job's scratch root; on Windows its postmaster is bound to a kill-on-close job
    // (log: owner_bound=yes), so this only matters when that binding failed, on
    // POSIX, or when the job was lost to a daemon stop. IDENTITY ONLY: a server is
    // touched only when its recorded (pid, start token) is alive AND its image
    // basename equals the recorded one; nothing is ever matched by image name.
    //
    // cluster.identity is key=value lines (owner_pid, owner_token, data, port,
    // server_pid, server_token, server_image) -- a CONSUMED contract pinned by a
    // golden-text test (tests/tools_build_reap_test.cpp); the parser is tolerant
    // (unknown keys, CRLF and blank lines ignored, a missing key = absent).
    // ----------------------------------------------------------------------
    struct PgClusterIdentity
    {
        long long owner_pid = 0;
        unsigned long long owner_token = 0;
        std::string data;
        long long port = 0;
        long long server_pid = 0;
        unsigned long long server_token = 0;
        std::string server_image;

        [[nodiscard]] bool has_owner() const { return owner_pid > 0 && owner_token != 0; }
        [[nodiscard]] bool has_server() const { return server_pid > 0 && server_token != 0 && !server_image.empty(); }
    };
    [[nodiscard]] PgClusterIdentity parse_pg_cluster_identity(std::string_view text);

    struct PgClusterOutcome
    {
        long long pid = 0; // the server pid (0 = none recorded)
        std::string data;
        // stopped (pg_ctl) | killed (signal_process) | gone (already dead) | owner-alive | unidentified |
        // identity-mismatch (pid reused by another process) | image-mismatch | foreign-data | LEAKED
        std::string outcome;
        bool keep_dir = false; // the cluster directory must NOT be removed
    };
    struct PgReapReport
    {
        std::vector<PgClusterOutcome> clusters;
        // The `Kaarne: PG CLUSTER <outcome> pid=<n> data=<path>` lines to append to the job log.
        [[nodiscard]] std::vector<std::string> log_lines() const;
        // The p<pid> directories (absolute) scratch cleanup must keep.
        std::vector<std::filesystem::path> keep_dirs;
    };
    [[nodiscard]] PgReapReport reap_pg_clusters(const std::filesystem::path& scratch_root, const std::string& pg_root);

    // Removes the job's scratch tree except the `keep_dirs` (PgReapReport::keep_dirs, each <scratch_root>/pg/p<n>);
    // with none it is exactly remove_all(scratch_root). Errors are swallowed (best effort, as before).
    void remove_scratch_tree(const std::filesystem::path& scratch_root, const std::vector<std::filesystem::path>& keep_dirs);

    // Test seam for the "proven gone" wait (production: Platform::wait_process_gone) -- lets a case force the
    // LEAKED outcome, which a real child of the test cannot refuse to produce. An empty function restores production.
    using PgGoneCheck = std::function<bool(long long pid, unsigned long long token, std::chrono::milliseconds bound)>;
    void set_pg_gone_check_for_test(PgGoneCheck check);

    // The pg_ctl runner seam: argv[0] is the pg_ctl path. Production spawns it
    // bounded (30 s) and returns its exit code (-1 when it could not run / timed
    // out); a test installs a recorder. An empty function restores production.
    // Process-global: hold it for one case and restore it (RAII).
    using PgCtlRunner = std::function<int(const std::vector<std::string>& argv)>;
    void set_pg_ctl_runner_for_test(PgCtlRunner runner);

    // The structured form of the `Kaarne: PG CLUSTER ...` lines found in a job
    // log: [{pid, data, outcome}] (empty when none).
    [[nodiscard]] nlohmann::json pg_clusters_json(std::string_view log_text);
    // Adds summary["pgClusters"] when the log names any cluster.
    void add_pg_clusters_summary(nlohmann::json& summary, std::string_view log_text);
} // namespace kaarne::Mcp::Tools::BuildStorage
