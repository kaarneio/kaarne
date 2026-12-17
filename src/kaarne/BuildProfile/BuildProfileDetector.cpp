// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/BuildProfile/BuildProfileDetector.hpp"

#include "kaarne/Env.hpp"
#include "kaarne/HomeMigration.hpp"
#include "kaarne/Orchestrator/Worktree.hpp"
#include "kaarne/Platform/PlatformName.hpp"
#include "kaarne/Storage/Database.hpp"
#include "kaarne/Storage/LockTrace.hpp"
#include "kaarne/Storage/RepoStore.hpp"
#include "kaarne/Utf8Path.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <fstream>
#include <iostream>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace kaarne::Build
{
    namespace
    {
        // Test seams — see this file's own BuildProfileDetector.hpp
        // declarations for the full design.
        // Plain globals, not atomics with acquire/release dances: every
        // production caller of the flag/counter these back is single-
        // threaded relative to the OTHER test-seam globals this codebase
        // already uses this exact way (Orchestrator::build_dir_walk_
        // count_for_test, Storage::hang_watchdog_sample_count_for_test) —
        // a doctest binary is never testing two DIFFERENT scenarios that
        // race on the SAME global at once, and std::atomic is used below
        // anyway purely so a background refresh worker thread and a test's
        // own polling thread never technically data-race on the read/write
        // (same belt-and-braces posture those two precedents already take).
        std::atomic<bool> g_slow_secondary_scan_for_test{false};
        std::atomic<int> g_background_build_profile_refresh_count_for_test{0};
        std::atomic<bool> g_hold_secondary_scan_for_test{false};
        std::atomic<int> g_secondary_scan_parked_count_for_test{0};
    } // namespace

    void set_hold_secondary_scan_for_test(bool hold)
    {
        g_hold_secondary_scan_for_test.store(hold, std::memory_order_release);
    }

    int secondary_scan_parked_count_for_test()
    {
        return g_secondary_scan_parked_count_for_test.load(std::memory_order_acquire);
    }

    void set_slow_secondary_scan_for_test(bool slow)
    {
        g_slow_secondary_scan_for_test.store(slow, std::memory_order_relaxed);
    }

    bool slow_secondary_scan_for_test()
    {
        return g_slow_secondary_scan_for_test.load(std::memory_order_relaxed);
    }

    void reset_background_build_profile_refresh_count_for_test()
    {
        g_background_build_profile_refresh_count_for_test.store(0, std::memory_order_relaxed);
    }

    int background_build_profile_refresh_count_for_test()
    {
        return g_background_build_profile_refresh_count_for_test.load(std::memory_order_relaxed);
    }

    void increment_background_build_profile_refresh_count_for_test()
    {
        g_background_build_profile_refresh_count_for_test.fetch_add(1, std::memory_order_relaxed);
    }

    namespace
    {
        [[nodiscard]] bool file_exists(const std::filesystem::path& p)
        {
            std::error_code ec;
            return std::filesystem::exists(p, ec) && !ec && !std::filesystem::is_directory(p, ec);
        }

        [[nodiscard]] std::expected<nlohmann::json, std::string> read_json_file(const std::filesystem::path& path)
        {
            std::ifstream in(path, std::ios::binary);
            if (!in)
            {
                return std::unexpected("could not open " + kaarne::utf8_string(path));
            }
            std::stringstream buffer;
            buffer << in.rdbuf();
            try
            {
                return nlohmann::json::parse(buffer.str());
            }
            catch (const std::exception& e)
            {
                return std::unexpected(std::string("JSON parse error: ") + e.what());
            }
        }

        // std::filesystem::path::generic_string() re-mangles through the
        // native narrow codepage on Windows the exact same way .string()
        // does (Utf8Path.hpp's own header comment) — this composes
        // utf8_string's correct conversion with a plain backslash swap,
        // for JSON fields where forward slashes read better cross-
        // platform (same convention Worktree.cpp's own generic_separators
        // follows for CMakeUserPresets.json).
        [[nodiscard]] std::string generic_slashes(const std::filesystem::path& p)
        {
            std::string text = kaarne::utf8_string(p);
            std::replace(text.begin(), text.end(), '\\', '/');
            return text;
        }

        // Every marker filename this detector recognizes, in its own
        // priority order for breaking a same-directory tie (CMake first,
        // Cargo second, then Gradle/Maven/Npm-or-Pnpm/Godot). `Npm` here
        // stands for "package.json present" — the Npm-vs-Pnpm distinction
        // is a second, separate check (pnpm-lock.yaml) applied only to
        // whichever directory wins as npm/pnpm's marker.
        struct MarkerFiles
        {
            BuildSystem system;
            std::array<const char*, 4> filenames;
        };
        constexpr std::array<MarkerFiles, 6> kMarkerPriority{{
            {BuildSystem::CMake, {"CMakeLists.txt", nullptr, nullptr, nullptr}},
            {BuildSystem::Cargo, {"Cargo.toml", nullptr, nullptr, nullptr}},
            {BuildSystem::Gradle, {"build.gradle", "build.gradle.kts", "settings.gradle", "settings.gradle.kts"}},
            {BuildSystem::Maven, {"pom.xml", nullptr, nullptr, nullptr}},
            {BuildSystem::Npm, {"package.json", nullptr, nullptr, nullptr}},
            {BuildSystem::Godot, {"project.godot", nullptr, nullptr, nullptr}},
        }};

        [[nodiscard]] bool has_marker(const std::filesystem::path& dir, const MarkerFiles& marker)
        {
            for (const char* name : marker.filenames)
            {
                if (name != nullptr && file_exists(dir / name))
                {
                    return true;
                }
            }
            return false;
        }

        // The FIRST system (in kMarkerPriority order) with a marker
        // present directly in `dir` — nullopt if none match. Used both for
        // the repo root's own primary pick and for a subdirectory's
        // secondary-system check.
        [[nodiscard]] std::optional<BuildSystem> detect_marker_in_dir(const std::filesystem::path& dir)
        {
            for (const auto& marker : kMarkerPriority)
            {
                if (has_marker(dir, marker))
                {
                    return marker.system;
                }
            }
            return std::nullopt;
        }

        // Bounded recursive scan for cross-ecosystem secondary markers
        // (e.g. Kaarne's root CMakeLists.txt +
        // desktop/src-tauri/Cargo.toml). Depth-limited and skips
        // hidden directories (`.git`, `.kaarne`, ...) plus the common
        // heavy/vendor names below — a full unbounded walk risks minutes
        // on a large checkout for no benefit (build markers inside
        // `node_modules`/`target`/`build` describe a DEPENDENCY's build,
        // never this repo's own). Records every marker whose system
        // differs from `primary`; the SAME system found again in a
        // subdirectory (e.g. a second, unrelated CMakeLists.txt) is not
        // recorded — the "secondary" concept is about a DIFFERENT ecosystem coexisting
        // in the repo, not nested modules of the same one.
        constexpr int kMaxSecondaryScanDepth = 4;
        constexpr std::array<const char*, 11> kSkippedDirNames{
            "node_modules", "build", "target", "dist", ".cache", "vendor", "third_party", "_deps", ".venv", "venv",
            "__pycache__"};

        // `deadline` is nullopt for every
        // caller path that passes none (detect_build_profile's own default
        // parameter, unset) — nothing changes
        // in that case, not even an extra steady_clock
        // read per entry. When set (resolve_build_profile_bounded below),
        // this checks the deadline before opening EACH directory and
        // before visiting each entry inside it — never preemptive (a
        // single in-flight directory_iterator open or is_directory()
        // stat can still run past the deadline once started; there is no
        // portable way to cancel a blocking filesystem syscall mid-
        // flight), but it bounds the number of REMAINING syscalls this
        // walk can still issue once the deadline has passed to
        // approximately zero, which is what turns "unbounded under I/O
        // contention" into "bounded to roughly `deadline` plus the
        // latency of whichever single syscall was already in flight when
        // it expired". Sets `*truncated = true` the moment it bails for
        // this reason (never cleared once set, and short-circuits the
        // rest of this and every ancestor call in the recursion via the
        // early-return checks below) so the caller can tell "found
        // everything" apart from "gave up partway through".
        void scan_for_secondary_markers(
            const std::filesystem::path& dir, const std::filesystem::path& repo_root, BuildSystem primary, int depth,
            std::vector<SecondaryBuildSystem>& out, const std::optional<std::chrono::steady_clock::time_point>& deadline,
            bool& truncated)
        {
            // Test seam: exactly once per
            // top-level call (depth == 1 -- detect_build_profile's own
            // entry point, never a recursive re-entry), sleep ~300ms before
            // doing anything else. See slow_secondary_scan_for_test's own
            // BuildProfileDetector.hpp comment for what this is for. A
            // deadline this run already carries is checked normally right
            // below, AFTER this sleep — a short (e.g. 1ms, test-forced)
            // deadline still truncates correctly, just after this fixed
            // extra delay; off by default, zero cost in production.
            if (depth == 1 && slow_secondary_scan_for_test())
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(300));
            }
            // Test seam: park here, counted, until the test
            // clears the flag. See set_hold_secondary_scan_for_test's own
            // BuildProfileDetector.hpp comment.
            if (depth == 1 && g_hold_secondary_scan_for_test.load(std::memory_order_acquire))
            {
                g_secondary_scan_parked_count_for_test.fetch_add(1, std::memory_order_acq_rel);
                while (g_hold_secondary_scan_for_test.load(std::memory_order_acquire))
                {
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                }
                g_secondary_scan_parked_count_for_test.fetch_sub(1, std::memory_order_acq_rel);
            }
            if (depth > kMaxSecondaryScanDepth || truncated)
            {
                return;
            }
            if (deadline && std::chrono::steady_clock::now() >= *deadline)
            {
                truncated = true;
                return;
            }
            std::error_code iter_ec;
            std::filesystem::directory_iterator it(dir, iter_ec);
            if (iter_ec)
            {
                return;
            }
            for (const auto& entry : it)
            {
                if (deadline && std::chrono::steady_clock::now() >= *deadline)
                {
                    truncated = true;
                    return;
                }
                std::error_code is_dir_ec;
                if (!entry.is_directory(is_dir_ec) || is_dir_ec)
                {
                    continue;
                }
                const std::string name = kaarne::utf8_string(entry.path().filename());
                if (name.empty() || name.front() == '.')
                {
                    continue; // hidden dirs, incl. .git and .kaarne itself
                }
                if (std::find_if(kSkippedDirNames.begin(), kSkippedDirNames.end(), [&](const char* skip) { return name == skip; })
                    != kSkippedDirNames.end())
                {
                    continue;
                }
                if (auto found = detect_marker_in_dir(entry.path()); found && *found != primary)
                {
                    std::error_code rel_ec;
                    auto relative = std::filesystem::relative(entry.path(), repo_root, rel_ec);
                    out.push_back(SecondaryBuildSystem{
                        .system = *found,
                        .path = rel_ec ? kaarne::utf8_string(entry.path()) : generic_slashes(relative),
                    });
                }
                scan_for_secondary_markers(entry.path(), repo_root, primary, depth + 1, out, deadline, truncated);
                if (truncated)
                {
                    return;
                }
            }
        }

        // KAARNE_BUILD_PROFILE_SCAN_DEADLINE_MS override for
        // resolve_build_profile_bounded's default deadline — same "read
        // fresh every call" policy as LockTrace.hpp's own lock_trace_
        // threshold_ms()/hang_watchdog_threshold_ms() (a doctest binary
        // runs many TEST_CASEs in one process, each wanting its own value
        // via ScopedEnv). 5000ms default: generous next to how long the
        // detect_marker_in_dir root-level checks alone take (a handful of
        // file_exists calls, effectively instant), tiny next to the 60s
        // per-case watchdog (tests/support/watchdog.hpp), and still
        // comfortably above how long a real
        // (non-pathological) secondary-marker scan takes even under
        // moderate sibling-build load.
        [[nodiscard]] std::chrono::milliseconds default_build_profile_scan_deadline()
        {
            constexpr long long kDefaultMs = 5000;
            const auto value = kaarne::brand_env("BUILD_PROFILE_SCAN_DEADLINE_MS");
            if (!value || value->empty())
            {
                return std::chrono::milliseconds(kDefaultMs);
            }
            long long parsed = 0;
            const auto result = std::from_chars(value->data(), value->data() + value->size(), parsed);
            if (result.ec != std::errc{} || parsed <= 0)
            {
                return std::chrono::milliseconds(kDefaultMs);
            }
            return std::chrono::milliseconds(parsed);
        }

        // The `.kaarne/build.json` override overlay, shared verbatim by
        // resolve_build_profile and resolve_build_profile_bounded so the
        // bounded path (ApiRoutes.cpp's GET /api/repos/:id route) applies
        // the EXACT same overlay semantics as the plain one, not a
        // second, drift-prone copy.
        void apply_build_json_override(BuildProfile& profile, const std::filesystem::path& repo_root, std::string_view platform)
        {
            const std::filesystem::path override_path = project_config_file(repo_root, "build.json");
            // The spelling that was actually read, for every warning below.
            const std::string override_label = "`" + kaarne::utf8_string(override_path.parent_path().filename()) + "/build.json`";
            std::error_code exists_ec;
            if (!std::filesystem::exists(override_path, exists_ec) || exists_ec)
            {
                return; // no override -- the plain detected default
            }

            auto parsed = read_json_file(override_path);
            if (!parsed)
            {
                std::cerr << "[kaarne] resolve_build_profile: " << kaarne::utf8_string(override_path) << ": " << parsed.error()
                          << " -- falling back to the detected default" << std::endl;
                profile.warnings.push_back(override_label + " could not be parsed (" + parsed.error() + ") -- using the detected default profile.");
                return;
            }
            if (!parsed->is_object())
            {
                profile.warnings.push_back(override_label + " is not a JSON object -- ignored, using the detected default profile.");
                return;
            }

            // An unrecognized `system` string would otherwise silently flip
            // the resolved profile to BuildSystem::None via
            // BuildProfile::from_json's own tolerant parsing -- surfaced as a
            // warning and the offending key dropped instead, so every OTHER
            // present field in the override still applies normally.
            if (auto it = parsed->find("system"); it != parsed->end() && it->is_string())
            {
                const std::string text = it->get<std::string>();
                if (text != "none" && build_system_from_string(text) == BuildSystem::None)
                {
                    profile.warnings.push_back(override_label + ": unrecognized system \"" + text + "\" -- ignored, keeping the detected system.");
                    parsed->erase("system");
                }
            }

            // An optional per-platform block,
            // `"platforms": { "<windows|linux>": { ...any override field... } }`,
            // applied AFTER the top-level fields with the exact same field-level
            // overlay semantics -- so a repo whose `test`/`toolchainInit` differ
            // per OS (vcvars + build/kaarne_tests.exe on Windows, neither on
            // Linux) says so in one committed file, and a platform with no block
            // resolves exactly as the top-level fields say (Windows is unchanged).
            nlohmann::json platform_block;
            if (auto platforms = parsed->find("platforms"); platforms != parsed->end() && platforms->is_object())
            {
                if (auto block = platforms->find(std::string(platform)); block != platforms->end() && block->is_object())
                {
                    platform_block = *block;
                    platform_block.erase("system"); // the build system is not a per-platform choice
                    platform_block.erase("platforms");
                }
            }
            parsed->erase("platforms");

            BuildProfile::from_json(*parsed, profile);
            if (platform_block.is_object())
            {
                BuildProfile::from_json(platform_block, profile);
            }
        }

        [[nodiscard]] BuildProfileCache cmake_cache_defaults()
        {
            BuildProfileCache cache;
            if (auto sccache = kaarne::Orchestrator::resolve_sccache_executable())
            {
                cache.launcher = generic_slashes(*sccache);
            }
            const auto root = kaarne::Orchestrator::cache_root();
            cache.root = generic_slashes(root);
            cache.sourceCache = generic_slashes(root / "cpm");
            return cache;
        }

        [[nodiscard]] BuildProfile detect_cmake(const std::filesystem::path& repo_root)
        {
            BuildProfile profile;
            profile.system = BuildSystem::CMake;
            // The generated (never committed) CMakeUserPresets.json
            // carries the shared-cache preset by this exact name — if a
            // worktree was already provisioned, prefer it; otherwise the
            // plain configure line still builds, just uncached (same
            // "never fail the launch" rule it already follows).
            profile.configure = file_exists(repo_root / "CMakeUserPresets.json") ? "cmake --preset kaarne-central-build"
                                                                                  : "cmake -S . -B build -G Ninja";
            profile.build = "cmake --build build";
            // A generic doctest-binary sniff isn't reliable across
            // arbitrary CMake projects (target names vary) — `ctest` is
            // the honest general default; a repo that wants its specific
            // test binary invoked directly overrides `test` in
            // `.kaarne/build.json` (Kaarne's own committed override does
            // exactly this).
            profile.test = "ctest --test-dir build --output-on-failure";
            profile.cache = cmake_cache_defaults();
            // The GENERIC CMake default, matched to the
            // `test` command directly above (plain `ctest`), for every
            // CMake repo that never overrides `test` in its own
            // `.kaarne/build.json`. Kaarne's OWN committed override (this
            // repo's `.kaarne/build.json`) replaces both `test` (a direct
            // `build/kaarne_tests.exe -d` invocation) and `gate.summaryRegex`
            // together — a repo that changes one without the other gets an
            // honestly-non-matching (never a crashing) regex, same
            // "degrade, don't fail" posture as every other override field
            // here.
            profile.gate = BuildProfileGate{
                .summaryRegex = R"((\d+)% tests passed, (\d+) tests failed out of (\d+))",
                .watchdogRegex = "^WATCHDOG:",
                .singleRedRerunAlone = 3,
                .singleRedRequiresGreenFull = true,
                .maxRedsBeforeStop = 2,
                .loadTolerant = {},
            };
            return profile;
        }

        [[nodiscard]] BuildProfile detect_cargo(const std::filesystem::path& repo_root)
        {
            BuildProfile profile;
            profile.system = BuildSystem::Cargo;
            profile.build = "cargo build";
            profile.test = "cargo test";
            const auto cache_root = kaarne::Orchestrator::cache_root();
            profile.cache.root = generic_slashes(cache_root);
            // No CPM-equivalent shared source cache for Cargo (crates.io's
            // own registry cache already lives under CARGO_HOME, untouched
            // here) — left "" deliberately, not an oversight.
            profile.cache.sourceCache.clear();
            if (auto sccache = kaarne::Orchestrator::resolve_sccache_executable())
            {
                const std::string launcher = generic_slashes(*sccache);
                profile.cache.launcher = launcher;
                profile.env["RUSTC_WRAPPER"] = launcher;
            }
            // Set the FULL sccache triple, not
            // SCCACHE_DIR alone — SCCACHE_SERVER_PORT and
            // SCCACHE_CACHE_SIZE matter exactly as much for cargo/rustc as
            // for the CMake/Ninja preset. Setting SCCACHE_DIR without the
            // other two lets whichever process spawns the sccache server
            // FIRST pick its own defaults (an ephemeral port, sccache's own
            // 10 GiB cap) for that server's whole lifetime — the identical
            // failure mode cache_stats() already
            // documented and fixed for the CMake/board side. Reuses
            // Worktree.hpp's own sccache_environment() (the SAME triple
            // write_cmake_user_presets/write_build_launchers already derive
            // for CMake) rather than hand-rolling a second, drift-prone
            // computation of the 20G cap here.
            const auto sccache_env = kaarne::Orchestrator::sccache_environment(cache_root);
            profile.env["SCCACHE_SERVER_PORT"] = sccache_env.server_port;
            profile.env["SCCACHE_DIR"] = generic_slashes(sccache_env.dir);
            profile.env["SCCACHE_CACHE_SIZE"] = sccache_env.cache_size;

            // Target-dir decision: CARGO_TARGET_DIR nests INSIDE
            // worktree_build_dir(repo_root) — the exact same central,
            // per-worktree directory the CMake build's own object files/
            // PDBs already live in, and the ONE directory the
            // reaper's delete_build already deletes wholesale on cleanup
            // (Worktree.hpp's own worktree_build_dir/reap_one_worktree doc
            // comments). This is the default for a repo whose PRIMARY
            // system is Cargo (this function's general case, and what a
            // bare-Cargo foreign repo gets). When Cargo is Kaarne's own
            // SECONDARY system inside a CMake-primary worktree,
            // Worktree.cpp's own launcher generation (find_cargo_secondary's
            // caller in generate_kaarne_build_bat/sh) OVERRIDES this to a
            // SHARED, repo-level directory instead — see that file's own
            // comment for why the secondary case needs a different answer
            // (this function is called there with the SECONDARY's own
            // subdirectory as `repo_root`, e.g. `<worktree>/desktop/
            // src-tauri`, not the worktree root, so a value derived from
            // `repo_root` here would be keyed off "src-tauri" for every
            // worktree of this repo rather than a real per-worktree or
            // per-repo identity).
            profile.env["CARGO_TARGET_DIR"] = generic_slashes(kaarne::Orchestrator::worktree_build_dir(repo_root) / "cargo-target");
            // The GENERIC Cargo default, matched to
            // `cargo test`'s own summary line ("test result: ok. N passed;
            // N failed; ..."), 2 capture groups (passed, failed) — see
            // BuildProfile.hpp's own BuildProfileGate comment for the
            // group-count dispatch this relies on. No watchdog concept for
            // a bare `cargo test` run — left "".
            profile.gate = BuildProfileGate{
                // Non-capturing (?:...) so the group count stays 2
                // (passed, failed) — cargo prints "ok." only when nothing
                // failed and "FAILED." otherwise; matching only "ok."
                // would make a real red silently fail to parse at all.
                .summaryRegex = R"(test result: (?:ok|FAILED)\. (\d+) passed; (\d+) failed)",
                .watchdogRegex = "",
                .singleRedRerunAlone = 3,
                .singleRedRequiresGreenFull = true,
                .maxRedsBeforeStop = 2,
                .loadTolerant = {},
            };
            return profile;
        }

        [[nodiscard]] BuildProfile detect_gradle(const std::filesystem::path& repo_root)
        {
            BuildProfile profile;
            profile.system = BuildSystem::Gradle;
            if (file_exists(repo_root / "gradlew.bat"))
            {
                profile.build = "gradlew.bat build";
                profile.test = "gradlew.bat test";
            }
            else if (file_exists(repo_root / "gradlew"))
            {
                profile.build = "./gradlew build";
                profile.test = "./gradlew test";
            }
            else
            {
                profile.build = "gradle build";
                profile.test = "gradle test";
            }
            // No cache wiring in v1 (CMake/Cargo only) — left empty,
            // documented, never a silently-wrong guess.
            return profile;
        }

        [[nodiscard]] BuildProfile detect_maven(const std::filesystem::path&)
        {
            BuildProfile profile;
            profile.system = BuildSystem::Maven;
            profile.build = "mvn -q package";
            profile.test = "mvn -q test";
            return profile;
        }

        [[nodiscard]] BuildProfile detect_npm(const std::filesystem::path& repo_root)
        {
            BuildProfile profile;
            const bool is_pnpm = file_exists(repo_root / "pnpm-lock.yaml");
            profile.system = is_pnpm ? BuildSystem::Pnpm : BuildSystem::Npm;
            const std::string runner = is_pnpm ? "pnpm" : "npm";
            profile.configure = runner + " install";

            bool has_build_script = false;
            bool has_test_script = false;
            if (auto parsed = read_json_file(repo_root / "package.json"); parsed && parsed->is_object())
            {
                if (auto scripts = parsed->find("scripts"); scripts != parsed->end() && scripts->is_object())
                {
                    has_build_script = scripts->contains("build");
                    has_test_script = scripts->contains("test");
                }
            }
            else if (!parsed)
            {
                profile.warnings.push_back("package.json present but could not be parsed (" + parsed.error() + ") -- build/test left empty.");
            }

            const bool has_tsconfig = file_exists(repo_root / "tsconfig.json");
            if (has_build_script)
            {
                profile.build = runner + " run build";
            }
            else if (has_tsconfig)
            {
                // A TypeScript-only project with no "build" script of its
                // own commonly compiles via a bare `tsc` — noted per the
                // "note tsc if tsconfig.json" rule rather
                // than assumed silently.
                profile.build = "npx tsc";
            }
            if (has_test_script)
            {
                profile.test = runner + " test";
            }
            // No cache wiring in v1 (CMake/Cargo only).
            return profile;
        }

        [[nodiscard]] BuildProfile detect_godot(const std::filesystem::path&)
        {
            BuildProfile profile;
            profile.system = BuildSystem::Godot;
            // Godot (GDScript) has no
            // compile step. Empty configure/build/test is the correct
            // answer, never a fabricated one, and never a reason for
            // an acceptance pass to treat this repo as failed.
            return profile;
        }

        [[nodiscard]] BuildProfile detect_none()
        {
            BuildProfile profile;
            profile.system = BuildSystem::None;
            return profile;
        }
    } // namespace

    BuildProfile detect_build_profile(
        const std::filesystem::path& repo_root, std::optional<std::chrono::steady_clock::time_point> secondary_scan_deadline,
        bool* secondary_scan_truncated)
    {
        std::optional<BuildSystem> primary = detect_marker_in_dir(repo_root);

        BuildProfile profile = [&]() -> BuildProfile {
            if (!primary)
            {
                return detect_none();
            }
            switch (*primary)
            {
            case BuildSystem::CMake:
                return detect_cmake(repo_root);
            case BuildSystem::Cargo:
                return detect_cargo(repo_root);
            case BuildSystem::Gradle:
                return detect_gradle(repo_root);
            case BuildSystem::Maven:
                return detect_maven(repo_root);
            case BuildSystem::Npm:
            case BuildSystem::Pnpm:
                return detect_npm(repo_root);
            case BuildSystem::Godot:
                return detect_godot(repo_root);
            case BuildSystem::None:
                return detect_none();
            }
            return detect_none();
        }();

        // Any OTHER root-level marker besides the one that won primary
        // (the tie-break) is itself a secondary system at path "." —
        // e.g. a repo with both CMakeLists.txt and Cargo.toml at its own
        // root, not just in a subdirectory.
        for (const auto& marker : kMarkerPriority)
        {
            if (marker.system == profile.system)
            {
                continue;
            }
            if (has_marker(repo_root, marker))
            {
                profile.secondary.push_back(SecondaryBuildSystem{.system = marker.system, .path = "."});
            }
        }

        std::error_code exists_ec;
        if (std::filesystem::exists(repo_root, exists_ec) && !exists_ec)
        {
            bool truncated = false;
            scan_for_secondary_markers(repo_root, repo_root, profile.system, /*depth=*/1, profile.secondary, secondary_scan_deadline, truncated);
            if (secondary_scan_truncated != nullptr)
            {
                *secondary_scan_truncated = truncated;
            }
        }

        return profile;
    }

    BuildProfile resolve_build_profile(const std::filesystem::path& repo_root, std::string_view platform)
    {
        BuildProfile profile = detect_build_profile(repo_root);
        apply_build_json_override(profile, repo_root, platform.empty() ? std::string_view(kaarne::Platform::platform_name()) : platform);
        return profile;
    }

    BoundedBuildProfileResult resolve_build_profile_bounded(const std::filesystem::path& repo_root, std::optional<std::chrono::milliseconds> deadline)
    {
        const auto scan_start = std::chrono::steady_clock::now();
        const std::chrono::milliseconds budget = deadline.value_or(default_build_profile_scan_deadline());
        bool truncated = false;
        BuildProfile profile = detect_build_profile(repo_root, scan_start + budget, &truncated);
        apply_build_json_override(profile, repo_root, kaarne::Platform::platform_name());
        if (truncated)
        {
            profile.warnings.push_back(
                "secondary-marker scan exceeded its " + std::to_string(budget.count())
                + " ms deadline (likely I/O contention from a sibling build) -- `secondary` may be incomplete; "
                  "a background refresh will retry with a longer budget.");
        }
        const auto scan_ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - scan_start).count();

        // Label style as LockTrace.hpp/.cpp -- same threshold-
        // gated "only log when it actually took a while" posture Database
        // .cpp's Transaction::commit() and WriteQueue.cpp's run() already
        // use for `sqlite-write-hold`, plus an unconditional log on
        // truncation (that's the one outcome worth a line even if it
        // happened to land just under the threshold).
        if (truncated || scan_ms >= kaarne::Storage::lock_trace_threshold_ms())
        {
            kaarne::Storage::append_lock_trace_log(
                "build-profile-scan pid=" + std::to_string(kaarne::Storage::current_process_id())
                + " transport=" + kaarne::Storage::current_transport() + " label=\"" + generic_slashes(repo_root)
                + "\" scanMs=" + std::to_string(scan_ms) + " truncated=" + (truncated ? "true" : "false"));
        }

        return BoundedBuildProfileResult{.profile = std::move(profile), .secondaryScanTruncated = truncated, .scanMs = scan_ms};
    }

    std::chrono::milliseconds background_build_profile_scan_deadline()
    {
        // See this function's own
        // BuildProfileDetector.hpp declaration for the full design. Same
        // parse/fallback shape as default_build_profile_scan_deadline()
        // above (file-local, single caller) — duplicated rather than
        // shared because the two knobs answer different questions (a
        // route's own foreground scan vs. Mcp::Server's background
        // refresher) and this one alone needs to be reachable from
        // Server.cpp, outside this file's anonymous namespace.
        constexpr long long kDefaultMs = 30000;
        const auto value = kaarne::brand_env("BUILD_PROFILE_BACKGROUND_SCAN_DEADLINE_MS");
        if (!value || value->empty())
        {
            return std::chrono::milliseconds(kDefaultMs);
        }
        long long parsed = 0;
        const auto result = std::from_chars(value->data(), value->data() + value->size(), parsed);
        if (result.ec != std::errc{} || parsed <= 0)
        {
            return std::chrono::milliseconds(kDefaultMs);
        }
        return std::chrono::milliseconds(parsed);
    }

    std::expected<std::optional<BuildProfile>, kaarne::Error> cached_build_profile(kaarne::Storage::Database& db, std::int64_t repo_id)
    {
        auto cached = kaarne::Storage::repo_build_profile_json(db, repo_id);
        if (!cached)
        {
            return std::unexpected(cached.error());
        }
        if (cached->has_value() && !(**cached).empty())
        {
            try
            {
                return BuildProfile::from_json(nlohmann::json::parse(**cached));
            }
            catch (const std::exception& e)
            {
                std::cerr << "[kaarne] cached_build_profile: cached row for repo_id=" << repo_id << " is not valid JSON ("
                          << e.what() << ") -- treating as a miss" << std::endl;
                // fall through to nullopt, same "never fail, degrade honestly" posture as the override overlay above
            }
        }
        return std::optional<BuildProfile>{};
    }

    std::expected<void, kaarne::Error> cache_build_profile(kaarne::Storage::Database& db, std::int64_t repo_id, const BuildProfile& profile)
    {
        return kaarne::Storage::set_repo_build_profile_json(db, repo_id, profile.to_json().dump());
    }

    std::expected<BuildProfile, kaarne::Error> resolve_and_cache_build_profile(
        kaarne::Storage::Database& db, std::int64_t repo_id, const std::filesystem::path& repo_root)
    {
        auto cached = cached_build_profile(db, repo_id);
        if (!cached)
        {
            return std::unexpected(cached.error());
        }
        if (cached->has_value())
        {
            return **cached;
        }

        BuildProfile resolved = resolve_build_profile(repo_root);
        if (auto written = cache_build_profile(db, repo_id, resolved); !written)
        {
            return std::unexpected(written.error());
        }
        return resolved;
    }
} // namespace kaarne::Build
