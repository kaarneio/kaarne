// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// Marker-based detection +
// `.kaarne/build.json` override overlay + the repo-row cache entry point
// (the resolved profile is cached ON THE REPO ROW, a
// committed `.kaarne/build.json` is what OVERRIDES detection, never a
// requirement — see BuildProfile.hpp's own header comment for the
// principle). Detects markers for all seven v1 ecosystems;
// only CMake and Cargo get real cache WIRING (a resolved launcher/root/
// env) this pass — every other system's `cache` stays honestly empty.
//
// Scope fence: this file did NOT edit
// src/kaarne/Orchestrator/Worktree.{hpp,cpp} — it reused that module's
// PUBLIC `cache_root()`/`build_root()` (Worktree.hpp) directly, but
// `resolve_sccache_executable()` lived inside
// Worktree.cpp's own anonymous namespace at the time — internal linkage,
// genuinely unreachable from another translation unit without either
// restructuring that file (forbidden under that pass's own scope) or adding a
// forwarding definition to it (also a Worktree.cpp edit, same
// restriction). BuildProfileDetector.cpp duplicated that same PATH-walk +
// documented-fallback logic locally as `resolve_sccache_executable_
// duplicate()` for that pass.
//
// A later step DOES own Worktree.{hpp,cpp} and de-duped
// this: `resolve_sccache_executable()` is now a real, externally-linked
// declaration in Worktree.hpp, and this file calls
// `kaarne::Orchestrator::resolve_sccache_executable()` directly —
// `resolve_sccache_executable_duplicate()` is gone.

#include "kaarne/BuildProfile/BuildProfile.hpp"
#include "kaarne/Error.hpp"

#include <chrono>
#include <expected>
#include <filesystem>
#include <optional>
#include <string_view>

namespace kaarne::Storage
{
    class Database;
} // namespace kaarne::Storage

namespace kaarne::Build
{
    // Marker-only detection — never reads `.kaarne/build.json` (that's
    // resolve_build_profile below). Root-level markers only decide the
    // PRIMARY system (a same-level tie is broken: CMake first,
    // Cargo second, then Gradle/Maven/Npm-Pnpm/Godot); a bounded recursive
    // scan (depth-limited, skips `.git`/`node_modules`/`build`/`target`/
    // `.kaarne`/vendor-ish directories) finds every OTHER marker in the
    // tree and records it in the returned profile's `secondary` list
    // (e.g. "kaarne: CMakeLists.txt + desktop/src-tauri/
    // Cargo.toml") — a root-level marker for a system that lost
    // the primary tie-break also lands in `secondary` with path ".".
    // No recognized marker anywhere → `system = None`, an honest "nothing
    // to build" profile, never a failure.
    //
    // `secondary_scan_deadline`/`secondary_
    // scan_truncated` are new, both defaulted so every existing call site
    // (every test in build_profile_test.cpp, Worktree.cpp's own four
    // provisioning-time calls) recompiles unchanged and keeps its EXACT
    // prior unbounded behavior — nullopt means "no deadline", the plain
    // depth-4 bound scan_for_secondary_markers always had. A caller that
    // DOES pass a deadline (today: only resolve_build_profile_bounded
    // below) gets the secondary-marker walk cut short the moment it's
    // exceeded, with `*secondary_scan_truncated = true` on return —
    // primary-system detection itself (a handful of root-directory
    // file_exists calls, never the recursive part) is unaffected either
    // way, so a truncated scan still returns a CORRECT system/configure/
    // build/test, just a possibly-incomplete `secondary` list.
    [[nodiscard]] BuildProfile detect_build_profile(
        const std::filesystem::path& repo_root,
        std::optional<std::chrono::steady_clock::time_point> secondary_scan_deadline = std::nullopt,
        bool* secondary_scan_truncated = nullptr);

    // detect_build_profile(repo_root), then overlays
    // `<repo_root>/.kaarne/build.json` if present (field-level: only keys
    // actually present in the override JSON replace the detected
    // default's own value for that field — nested `cache.*` fields
    // overlay individually too, not as one all-or-nothing block). A
    // missing override file changes nothing. A PRESENT but malformed one
    // (invalid JSON, or an unrecognized `system` string) never fails
    // resolution — it's logged to stderr and recorded in the returned
    // profile's own `warnings`, falling back to the plain detected
    // default for whatever couldn't be applied.
    //
    // `.kaarne/build.json` may carry
    // `"platforms": { "windows": {...}, "linux": {...} }`; the block named by
    // `platform` ("" = this build's own, Platform::platform_name()) is
    // overlaid after the top-level fields with the same field-level
    // semantics. `platform` exists so a test can resolve for the OTHER OS.
    [[nodiscard]] BuildProfile resolve_build_profile(const std::filesystem::path& repo_root, std::string_view platform = {});

    // Result of resolve_build_profile_bounded
    // below — `secondaryScanTruncated` is the one thing a caller needs to
    // decide "cache this and move on" vs. "cache it AND schedule a
    // background refresh" (ApiRoutes.cpp's GET /api/repos/:id route is the
    // one real caller today); `scanMs` is the same duration the
    // `build-profile-scan` log line (BuildProfileDetector.cpp) reports,
    // exposed here too so a caller/test can assert on it without scraping
    // server.log.
    struct BoundedBuildProfileResult
    {
        BuildProfile profile;
        bool secondaryScanTruncated = false;
        long long scanMs = 0;
    };

    // The evidence behind this bound (resolve_build_profile is called from
    // GET /api/repos/:id on a cache
    // miss): scan_for_secondary_markers' depth-4 recursive walk has no
    // wall-clock bound of its own — only a depth cap — so on a wide tree,
    // under real disk-I/O contention (a sibling `ninja -t clean && ninja`
    // in another worktree), a single cache-miss GET
    // can run long enough to trip this suite's own 60s per-case watchdog
    // (tests/support/watchdog.hpp) and SIGABRT the whole process, taking
    // every other queued test case down with it — not a request timing
    // out, a process crash. This wraps detect_build_profile with a REAL
    // deadline (steady_clock::now() + `deadline`, default read fresh from
    // KAARNE_BUILD_PROFILE_SCAN_DEADLINE_MS — see build_profile_scan_
    // deadline() in the .cpp, same "read every call" policy as every
    // other KAARNE_*_MS knob in this codebase, e.g. LockTrace.hpp's own
    // lock_trace_threshold_ms()) and applies the SAME `.kaarne/build.json`
    // override resolve_build_profile does. Primary system/configure/
    // build/test are always correct and always returned promptly — the
    // deadline only ever cuts the OPTIONAL secondary-marker walk short,
    // never the (cheap, root-directory-only) primary detection. Logs a
    // `build-profile-scan` line (LockTrace's own label style) whenever
    // the scan is truncated, or otherwise took at least lock_trace_
    // threshold_ms() — same threshold-gated posture Database.cpp's
    // Transaction::commit()/WriteQueue.cpp's run() already use for
    // `sqlite-write-hold`.
    [[nodiscard]] BoundedBuildProfileResult resolve_build_profile_bounded(
        const std::filesystem::path& repo_root, std::optional<std::chrono::milliseconds> deadline = std::nullopt);

    // The deadline Mcp::Server's background build-profile refresher
    // (Server.cpp's run_build_profile_refresh_worker) passes to the SECOND,
    // longer-budget resolve_build_profile_bounded call once the route's own
    // foreground scan has already truncated once. Exported (unlike
    // default_build_profile_scan_deadline, which stays file-local — the
    // foreground deadline has exactly one caller, resolve_build_profile_
    // bounded itself) so Server.cpp can read it without hardcoding the
    // 30000ms default a second time, and so a shutdown test can shrink it
    // via KAARNE_BUILD_PROFILE_BACKGROUND_SCAN_DEADLINE_MS to keep a
    // "destroy the Server while a refresh is mid-scan" test fast instead of
    // actually waiting out a real 30s budget. Same "read fresh every call"
    // policy as every other KAARNE_*_MS knob here (a doctest binary runs
    // many TEST_CASEs in one process, each wanting its own value via
    // ScopedEnv). 30000ms default: generous enough that a genuinely large
    // repo's full secondary-marker walk gets a real chance to finish even
    // under sustained sibling-build load, without being so long that a
    // storm of one-off misses (dedupe, Server.hpp's own inFlight set,
    // already prevents more than one refresh per repo) could pile up
    // indefinitely.
    [[nodiscard]] std::chrono::milliseconds background_build_profile_scan_deadline();

    // Test seam, same shape as Storage::set_slow_hang_
    // watchdog_sample_for_test/Storage::hang_watchdog_sample_count_for_test
    // (LockTrace.hpp): `slow_secondary_scan_for_test`, when set, makes the
    // VERY FIRST scan_for_secondary_markers call (depth == 1, i.e. once per
    // resolve_build_profile_bounded/detect_build_profile call) sleep ~300ms
    // before doing any real work — widens the window a shutdown test needs
    // to reliably destroy a Server WHILE its background build-profile
    // refresher (Mcp::Server.cpp) is still mid-scan, the same way the hang
    // watchdog's own 300ms seam does for ITS shutdown test
    // (tests/hang_watchdog_shutdown_test.cpp). `background_build_profile_
    // refresh_count_for_test` is bumped once per job Server's refresh
    // worker actually pops and starts running (before this sleep, if
    // enabled) — lets a test wait for "a refresh has genuinely started"
    // and, separately, assert exactly how many refreshes ran (the dedupe
    // proof: two concurrent truncated requests for the same repo must
    // produce exactly one). Both off/zero by default; global and test-
    // only, never read outside a doctest binary.
    void set_slow_secondary_scan_for_test(bool slow);
    [[nodiscard]] bool slow_secondary_scan_for_test();
    void reset_background_build_profile_refresh_count_for_test();
    [[nodiscard]] int background_build_profile_refresh_count_for_test();
    void increment_background_build_profile_refresh_count_for_test();

    // Test seam: while `hold` is true, the
    // VERY FIRST scan_for_secondary_markers call of each top-level scan
    // (depth == 1, same spot as slow_secondary_scan_for_test above) parks
    // until the flag is cleared again, and counts itself in
    // secondary_scan_parked_count_for_test() for exactly as long as it is
    // parked. Why it exists: the one thing tests/api_routes_test.cpp's "a
    // cache-miss BuildProfile scan does not hold dispatch_mutex_" case needs
    // is a scan that stays IN FLIGHT until the test says otherwise -- with a
    // real walk (or the fixed 300ms sleep above) the scan's duration is a
    // race against the probe request's own latency, which is exactly the
    // load-sensitive wall-clock bound that case used to carry. Parked, the
    // test can issue a concurrent request, wait for it to FINISH (any
    // latency), and only then release the scan: finishing while the scan is
    // still parked is the proof dispatch_mutex_ was free during it. Off by
    // default; global and test-only, never read outside a doctest binary.
    void set_hold_secondary_scan_for_test(bool hold);
    [[nodiscard]] int secondary_scan_parked_count_for_test();

    // The read half of
    // resolve_and_cache_build_profile, split out so a caller that must
    // NOT hold a lock across the filesystem walk (ApiRoutes.cpp's
    // GET /api/repos/:id) can do the cheap DB check — one SELECT, no
    // filesystem I/O — on its own, decide whether there's actually
    // anything to resolve, and only release its lock for a genuine miss.
    // Same "never a hard failure" posture as resolve_and_cache_build_
    // profile: a corrupt cached row is logged and treated exactly like a
    // miss (inner nullopt), not surfaced as an Error — the outer
    // std::expected is reserved for a real Storage read failure.
    [[nodiscard]] std::expected<std::optional<BuildProfile>, kaarne::Error> cached_build_profile(
        kaarne::Storage::Database& db, std::int64_t repo_id);

    // The write half — same JSON-serialization discipline as resolve_
    // and_cache_build_profile (RepoStore's column stays a plain TEXT
    // blob; this is the one place that produces it), just without the
    // filesystem walk, so a caller can run this AFTER re-acquiring
    // whatever lock it released for resolve_build_profile, instead of
    // paying for that walk a second time inside the locked section.
    [[nodiscard]] std::expected<void, kaarne::Error> cache_build_profile(
        kaarne::Storage::Database& db, std::int64_t repo_id, const BuildProfile& profile);

    // Storage requirement: the repo row caches the
    // resolved profile. Reads RepoStore's own cached TEXT column
    // first (Storage stays JSON-free — this is the one place that
    // actually parses it); a cache hit returns it straight from the row,
    // no filesystem walk at all. A cache miss (or a corrupt cached row —
    // treated the same as a miss, never a hard failure) calls
    // resolve_build_profile(repo_root), writes the JSON back onto the
    // row, and returns it. `repo_root` must be a real, locally-present
    // checkout (the caller's job — RepoStore::repo_local_root — to
    // confirm one exists; this function does no such check itself). This
    // is the entry point provisioning calls (a single
    // uninterrupted call is fine there — provisioning already runs
    // off the request-handling path). ApiRoutes.cpp's repo-detail route
    // does NOT call this directly any
    // more — see its own comment: it composes cached_build_profile/
    // resolve_build_profile/cache_build_profile instead, so it can
    // release dispatch_mutex_ around just the filesystem walk. Built on
    // top of the two halves above — kept as its own entry point (rather
    // than inlined at each call site) so a caller with no locking
    // concerns of its own (provisioning) still gets one function to call.
    [[nodiscard]] std::expected<BuildProfile, kaarne::Error> resolve_and_cache_build_profile(
        kaarne::Storage::Database& db, std::int64_t repo_id, const std::filesystem::path& repo_root);
} // namespace kaarne::Build
