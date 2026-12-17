// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// The plug-in point is the BUILD
// SYSTEM, not the language table (Parsing/Languages.hpp describes how to
// *read* a file; this describes how to *build* a repo — a repo can be C++
// AND Rust at once, Kaarne's own checkout is). BuildProfile is the small,
// stable value type that provisioning (it writes the launcher scripts from
// it), the Cargo/desktop-shell profile, and foreign-repo
// acceptance all build on — get the shape right once here.
//
// PRINCIPLE ("no CMake wizardry per
// project"): a BuildProfile is resolved for a repo, never written into it.
// `.kaarne/build.json` (BuildProfileDetector.hpp's own overlay) exists only
// to OVERRIDE detection — a repo with no `.kaarne/` at all must still
// resolve to a correct, honest default profile (system=none for a repo
// with no recognized marker, never a fabricated command).

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace kaarne::Build
{
    // The v1 ecosystems: detected for
    // all seven, cache WIRING (BuildProfileCache below, actually
    // populated with a launcher/root/sourceCache) lands for CMake and
    // Cargo only this pass — every other system's `cache` stays the
    // all-empty default, documented, not silently wrong.
    enum class BuildSystem
    {
        None,
        CMake,
        Cargo,
        Gradle,
        Maven,
        Npm,
        Pnpm,
        Godot,
    };

    [[nodiscard]] std::string to_string(BuildSystem system);
    // Case-sensitive, matches to_string's own spelling exactly (lowercase,
    // e.g. "cmake"/"npm"/"none") — unrecognized text returns
    // BuildSystem::None rather than throwing, since both the detector's
    // own JSON round-trip and a malformed `.kaarne/build.json` need an
    // honest, non-throwing fallback here (BuildProfileDetector.cpp's
    // override-overlay is what turns an unrecognized value into a
    // `warnings` entry, not this free function).
    [[nodiscard]] BuildSystem build_system_from_string(std::string_view text);

    // The cache knobs, threaded through a BuildProfile instead
    // of re-resolved per caller: `launcher` is sccache's ABSOLUTE path (or
    // "" when unresolved — "never fail the launch," the same rule
    // resolve_sccache_executable already follows), `root` is cache_root()
    // (Worktree.hpp, public), `sourceCache` is `<root>/cpm` for CMake's
    // CPM_SOURCE_CACHE. Cargo's own cache vars (RUSTC_WRAPPER,
    // CARGO_TARGET_DIR, SCCACHE_DIR) live in BuildProfile::env instead,
    // since sccache/cargo read those from the process environment, not a
    // struct field of their own — same division write_cmake_user_presets
    // (Worktree.cpp) already draws between `cacheVariables` and
    // `environment`.
    struct BuildProfileCache
    {
        std::string launcher;    // absolute path to the compiler-cache launcher, "" = none resolved
        std::string root;        // cache_root() — Worktree.hpp, shared across every worktree on this machine
        std::string sourceCache; // e.g. <root>/cpm (CMake/CPM only in v1); "" for systems with no cache wiring yet

        [[nodiscard]] bool operator==(const BuildProfileCache&) const = default;
    };

    // Secondary systems are recorded: a multi-marker
    // repo (Kaarne: CMakeLists.txt at the root + desktop/src-tauri/Cargo.toml)
    // resolves ONE primary profile (the root marker) and lists every other
    // detected system here so a later step (the desktop-shell Cargo
    // profile) can hang its own profile off `path` without re-walking the
    // repo tree a second time.
    struct SecondaryBuildSystem
    {
        BuildSystem system = BuildSystem::None;
        std::string path; // relative to the repo root, e.g. "desktop/src-tauri"

        [[nodiscard]] bool operator==(const SecondaryBuildSystem&) const = default;
    };

    // Gate policy
    // AS DATA: the knobs the `build` MCP tool's job thread applies to a
    // `test` job's own output to decide a verdict, instead of every
    // Implementer/Verifier prompt re-stating "the gate is one foreground
    // run", "one red = rerun 3x alone + a green full rerun", "two reds =
    // stop" by hand (each of those properties
    // has already failed once as prompt text).
    // `summaryRegex`/`watchdogRegex` are ECMAScript-flavour (std::regex
    // default) patterns applied to a `test` job's own full log text — the
    // LAST match in the text wins, never a partial pre-halt summary a
    // watchdog abort or an early crash might leave printed earlier in the
    // same log (scripts/run-tests.sh's own :373-378 comment; `summaryRegex`
    // itself is that script's SUMMARY_RE/parse_summary, :62/:252, ported to
    // C++ — see ToolsBuild.cpp's own parse_gate_summary). `summaryRegex`'s
    // own capture-group COUNT selects which of three known shapes
    // parse_gate_summary applies (never a fixed-arity contract every
    // regex must fit): 4 groups = doctest's own (total, passed, failed,
    // skipped) — Kaarne's own committed `.kaarne/build.json` override uses
    // this shape, matching `test = "build/kaarne_tests.exe -d"`; 3 groups
    // = ctest's own (percent, failed, total) — the GENERIC CMake default
    // (BuildProfileDetector.cpp's detect_cmake), matching the generic
    // `test = "ctest ..."` default; 2 groups = cargo's own (passed,
    // failed) — the Cargo default (detect_cargo). Anything else (0, 1, or
    // >4 groups) is an honest parse failure (`inconclusive`), never a
    // guess at which number means what. `watchdogRegex` is checked
    // per-line; any match forces `red` regardless of the parsed summary.
    // `loadTolerant` is a
    // list of doctest TEST CASE NAMES (never file:line — those drift)
    // that are STILL required to go
    // through the ordinary rerun-alone path when they are the one red —
    // "fails alone = real" — this list exists for
    // documentation/board-display purposes only in v1, not as a free
    // pass; ToolsBuild.cpp's verdict state machine treats every single
    // red identically whether or not its name appears here. An UNSET
    // (nullopt) gate means this profile has no gate policy at all —
    // `verdict` stays permanently NULL for every `test` job run against
    // it, same as before this task existed.
    struct BuildProfileGate
    {
        std::string summaryRegex;
        std::string watchdogRegex;
        int singleRedRerunAlone = 3;
        bool singleRedRequiresGreenFull = true;
        int maxRedsBeforeStop = 2;
        std::vector<std::string> loadTolerant;
        // When BOTH
        // are non-empty, a top-level test job runs the test step twice:
        // with KAARNE_TEST_ARGS=concurrentArgs WITHOUT the machine-wide gate
        // lock (holding a concurrent-phase slot instead), then with
        // KAARNE_TEST_ARGS=exclusiveArgs under the lock. Empty (the default,
        // and every detected profile) = today's single whole-suite run.
        std::string concurrentArgs;
        std::string exclusiveArgs;
        // Doctest wildcard patterns forced exclusive without a rebuild. The
        // daemon never interprets them: the test binary reads them from the
        // same `.kaarne/build.json` (tests/main.cpp); carried here so the
        // profile round-trips them and `build` status can report the count.
        std::vector<std::string> exclusiveOverride;

        [[nodiscard]] bool phased() const { return !concurrentArgs.empty() && !exclusiveArgs.empty(); }

        [[nodiscard]] bool operator==(const BuildProfileGate&) const = default;
    };

    // The repo's web test command AS DATA, run
    // by `build action=webtest` on the caller's own worktree with no gate
    // lock. `command` runs with the worktree root as working directory (Node
    // expands the glob itself, Node >= 21, so it does not depend on the
    // shell). `paths` + `exclude` are the definition of "web-only" a later
    // task reads; carried and round-tripped here. `minNodeMajor` is the
    // floor the job's `node --version` probe enforces (below it the job
    // fails with reason node-too-old, never skips).
    // `webTest.browser`: the browser scenarios (web/browser/
    // *.browser.mjs) as their own command, run by `build action=webtest
    // scope="browser"`. ADVISORY: such a job records a
    // verdict and never a gate attestation. `maxRepeat` bounds the job's
    // `repeat` argument (exported to the command as REPEAT); a value below 1
    // is treated as 1 by the tool.
    // The commit limits (MB) a web
    // test step's whole process tree runs under: `maxProcessMemoryMb` for any
    // one process in it, `maxJobMemoryMb` for the tree's sum. nullopt = the
    // PROVISIONAL default below; 0 = no limit.
    // Read by the build tool for `webtest`, `webtest scope=browser` and the
    // web phase of test/all -- never for a C++ build or a kaarne_tests tree.
    // A negative or non-integer value in build.json is ignored (= unset).
    inline constexpr int kProvisionalWebProcessMemoryMb = 4096;
    inline constexpr int kProvisionalWebJobMemoryMb = 16384;
    inline constexpr int kProvisionalBrowserJobMemoryMb = 32768;

    struct BuildProfileWebBrowser
    {
        std::string command;
        int timeoutSec = 600;
        int maxRepeat = 10;
        // Override webTest's limits for the browser run
        // (process: browser > webTest > 4096; job: browser > 32768).
        std::optional<int> maxProcessMemoryMb;
        std::optional<int> maxJobMemoryMb;

        [[nodiscard]] bool operator==(const BuildProfileWebBrowser&) const = default;
    };

    struct BuildProfileWebTest
    {
        std::string command;
        std::vector<std::string> paths;
        std::vector<std::string> exclude;
        int timeoutSec = 300;
        int minNodeMajor = 21;
        // Nullopt = no browser lane (`scope="browser"` is refused).
        std::optional<BuildProfileWebBrowser> browser;
        // See kProvisionalWebProcessMemoryMb above.
        std::optional<int> maxProcessMemoryMb;
        std::optional<int> maxJobMemoryMb;

        [[nodiscard]] bool operator==(const BuildProfileWebTest&) const = default;
    };

    // The limits (MB, 0 = none) one web step runs under:
    // `browser` false = `webtest` and the gate's web phase, true = the
    // browser scope. Pure; the defaults are the PROVISIONAL constants above.
    struct WebTestMemoryLimitMb
    {
        int process_mb = 0;
        int job_mb = 0;

        [[nodiscard]] bool operator==(const WebTestMemoryLimitMb&) const = default;
    };
    [[nodiscard]] WebTestMemoryLimitMb resolve_web_test_memory_limit(const BuildProfileWebTest& web, bool browser);

    // `desktopTest`: the cargo tests of the
    // desktop shell as a CONDITIONAL gate phase `desktop`. The phase runs the
    // launcher's `--system cargo test` (own CARGO_TARGET_DIR under the cache
    // root) ONLY when a changed path lies under one of `paths` ("desktop/");
    // a job whose change touches none of them spawns nothing and adds no gate
    // time. `timeoutSec` bounds the cargo run. OVERRIDE-ONLY like webTest.
    struct BuildProfileDesktopTest
    {
        std::vector<std::string> paths;
        int timeoutSec = 900;

        [[nodiscard]] bool operator==(const BuildProfileDesktopTest&) const = default;
    };

    // `desktop`: the Tauri shell
    // as a CONFIG-DRIVEN build step. Present = the launcher gains a `desktop`
    // mode (`build action=build targets=["desktop"]`): it probes cargo+rustc
    // (absent -> a clear SKIPPED line, exit 3), runs `command` in `dir`, copies
    // `artifact` (relative to `dir`) to ONE known place `output` (token
    // `{buildRoot}` = the Kaarne build root; empty = "{buildRoot}/desktop"),
    // and writes a stamp file beside it (build sha, size, source worktree).
    // `inAll` opts the step into `build action=all` (default false -- a plain
    // `all` and the test gate never run cargo unless the profile says so; there
    // the step skips quietly when cargo is missing). OVERRIDE-ONLY like webTest.
    struct BuildProfileDesktop
    {
        std::string dir = "desktop/src-tauri";
        std::string command = "cargo build --release";
        std::string artifact = "target/release/kaarne-desktop.exe";
        std::string output; // "" = "{buildRoot}/desktop"
        bool inAll = false;

        [[nodiscard]] bool operator==(const BuildProfileDesktop&) const = default;
    };

    // A named build configuration besides
    // the default (Debug) one, e.g. "release". `configure` is the shell
    // command the generated launcher runs for `configure`/`build` when the job
    // asks for it (`build action=configure|build config="release"`, which sets
    // KAARNE_BUILD_CONFIG for the launcher). The configuration builds into its
    // OWN sibling directory `<central build dir>-<name>`, so it never
    // reconfigures or rebuilds the default one; the token `{buildDir}` in
    // `configure` is replaced by the generator with that directory. OVERRIDE-
    // ONLY: a committed `.kaarne/build.json`'s own `"configurations": {"release":
    // {"configure": "..."}}`; detection never invents one.
    struct BuildProfileConfiguration
    {
        std::string configure;

        [[nodiscard]] bool operator==(const BuildProfileConfiguration&) const = default;
    };

    // A configuration name is a launcher label and a directory suffix:
    // lowercase letters, digits and '-', 1..24 characters, starting with a
    // letter or digit.
    [[nodiscard]] bool is_valid_configuration_name(std::string_view name);

    // The resolved, cacheable profile for one repo (or one secondary
    // system within it). `configure`/`build`/`test` are plain shell
    // command strings (may be "" — Godot has no compile step, `system =
    // none` has nothing to build at all; an empty command is an honest
    // fact, never a reason to fail the acceptance pass). `env` carries
    // whatever process-environment variables the build needs beyond the
    // cache block (RUSTC_WRAPPER, CARGO_TARGET_DIR, SCCACHE_DIR, ...).
    // `buildDirPolicy` names the central-build-dir CONCEPT
    // (`build_root()`/`worktree_build_dir()` in Worktree.hpp) by string
    // only — this module never computes or owns an actual path itself.
    // `toolchainInit` is an absolute
    // path/command a shell must run before `configure` (e.g. MSVC's own
    // vcvars64.bat) — "" when the system needs
    // none (Cargo, Gradle's own wrapper, ...). `warnings` surfaces a
    // malformed `.kaarne/build.json` or an unrecognized override field
    // honestly (BuildProfileDetector's own overlay rule: "log + fall
    // back to detected... rather than failing").
    struct BuildProfile
    {
        int version = 1;
        BuildSystem system = BuildSystem::None;
        std::string configure;
        std::string build;
        std::string test;
        std::map<std::string, std::string> env;
        BuildProfileCache cache;
        std::string buildDirPolicy = "central"; // the only policy today — a name, not a path
        std::string toolchainInit;
        std::vector<SecondaryBuildSystem> secondary;
        std::vector<std::string> warnings;

        // An optional
        // list of cone-mode-compatible relative paths for an asset-heavy
        // repo whose full checkout is expensive. OVERRIDE-ONLY, same
        // discipline every other opt-in field here follows:
        // detect_build_profile (BuildProfileDetector.cpp) never sets this
        // from marker detection — it's populated exclusively by a
        // committed `.kaarne/build.json`'s own `"sparse": [...]` key
        // (BuildProfile::from_json below, reused verbatim by the
        // override overlay). Empty (the default, every repo that never
        // opts in) means today's full checkout, byte-identical — Worktree
        // .cpp's create_worktree only takes the sparse-checkout branch
        // when this is non-empty. See create_worktree's own doc comment
        // for the one shared-config write ( `extensions.worktreeConfig`
        // on the MAIN repo) taking this non-empty is now allowed to make.
        std::vector<std::string> sparse;

        // Nullopt = no gate policy for this
        // profile (every `test` job's own `verdict` column stays NULL,
        // unchanged from before this task). BuildProfileDetector.cpp sets a
        // system-appropriate default for CMake/Cargo (the "cache
        // wiring is CMake/Cargo only" precedent extends here); OVERRIDE-ONLY
        // fields on this struct (`sparse` above, `secondary`) never come
        // from detection alone — `gate` is the one exception: it DOES get a
        // detected default, because unlike sparse-checkout (an opt-in an
        // arbitrary repo has no reason to want unless it asks) every CMake/
        // Cargo repo this codebase resolves a profile for benefits from a
        // sane default gate policy, not just Kaarne's own committed
        // `.kaarne/build.json` override.
        std::optional<BuildProfileGate> gate;

        // Nullopt = this repo has no web lane (`build
        // action=webtest` refuses naming the missing block). OVERRIDE-ONLY:
        // detection never sets it, only a committed `.kaarne/build.json`'s
        // own `"webTest": {...}`.
        std::optional<BuildProfileWebTest> webTest;

        // Nullopt = no desktop phase. OVERRIDE-ONLY (a committed
        // `.kaarne/build.json`'s own `"desktopTest": {...}`).
        std::optional<BuildProfileDesktopTest> desktopTest;
        // Nullopt = no `desktop` launcher mode.
        std::optional<BuildProfileDesktop> desktop;

        // The test
        // storage backends a `build action=configure|test|all storage=...`
        // job may ask for in this repo ("sqlite", "postgres"; the
        // Orchestrator::StorageBackend labels). OVERRIDE-ONLY (a committed
        // `.kaarne/build.json`'s own `"storageBackends": [...]`). Empty (the
        // default) = the repo never opted in: an explicit storage="postgres"
        // is refused, storage absent or "sqlite" runs exactly as before.
        // Never a path -- the Postgres root is an instance setting.
        std::vector<std::string> storageBackends;

        // See BuildProfileConfiguration. Empty (the default) =
        // the launcher offers only the default configuration; names that fail
        // is_valid_configuration_name are dropped (with a warning) on load.
        std::map<std::string, BuildProfileConfiguration> configurations;

        [[nodiscard]] bool operator==(const BuildProfile&) const = default;

        // Round-trips through RepoStore's cached TEXT column (Storage
        // stays JSON-free — RepoStore.cpp only ever sees the raw string
        // these two produce/consume, never parses it itself) and through
        // ApiRoutes.cpp's own repo_row_json shaping.
        [[nodiscard]] nlohmann::json to_json() const;

        // Tolerant of unknown/missing fields (a forward-compatible cached
        // row from a newer Kaarne build, or a hand-edited `.kaarne/build.json`
        // — see BuildProfileDetector.hpp's own overlay for the field-level
        // override semantics built on top of this). Any field absent from
        // `j` keeps this BuildProfile's own default value (fresh
        // default-constructed instance if called as `from_json(j)` on a
        // temporary) rather than throwing — the caller decides what
        // "missing = what" means (a full parse starts from a
        // default-constructed profile; an overlay starts from the
        // already-detected one).
        static void from_json(const nlohmann::json& j, BuildProfile& out);
        [[nodiscard]] static BuildProfile from_json(const nlohmann::json& j);
    };
} // namespace kaarne::Build
