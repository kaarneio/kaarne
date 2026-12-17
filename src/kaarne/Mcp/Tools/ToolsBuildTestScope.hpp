// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// `build action=test scope=quick|touched`, the
// Implementer's light self-check tier. The pure half lives here (no job
// machinery, no DB): the scope parameter and its targets_json encoding, the
// include-impact map (test file -> the repo files it #includes), the hub
// fallback, the selection a changed-path list produces, and the
// KAARNE_TEST_ARGS a scoped job hands the test binary. The job runner that uses
// it is ToolsBuild.cpp's run_scoped_test_job. docs/build-test-scopes.md is the
// reference.
//
// What a scoped job is NOT: a gate for main. It never takes the machine-wide
// gate lock for the quick set, never runs the exclusive phase, and never
// records a scope='full' gate_attestation row -- only a full `build
// action=test` job does (unchanged). The Verifier's full sweep stays mandatory
// before main. A scoped job given an explicit
// `base` (the lane tip) records ONE scope='lane' row (base_sha = the base) when
// green; without `base` it records nothing.

#include <nlohmann/json.hpp>

#include <cstddef>
#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace kaarne::Mcp::Tools::TestScope
{
    enum class Kind
    {
        Full,    // a plain `build action=test` -- the gate (web + concurrent + exclusive), the only one that attests
        Quick,   // the reviewed quick set Q + the web phase when a web file changed
        Touched, // Quick + the concurrent cases of the test files the change impacts; a directly touched test file with exclusive cases runs alone under the lock
        Cases,   // Exactly the cases a doctest -tc pattern names (quick AND exclusive), `repeat` rounds, under the gate lock; never attests
    };

    // "quick" | "touched" | "cases" -> the kind; anything else -> nullopt ("full" is
    // the plain job, which takes no `scope`).
    [[nodiscard]] std::optional<Kind> parse_kind(std::string_view text);
    [[nodiscard]] std::string_view to_string(Kind kind);

    // No schema change: the scope is recorded on the row's targets_json as
    // ["scope=quick"] / ["scope=touched"] (the pattern `webtest scope=browser`
    // set). A scoped job refuses user `targets`, and a plain `test` refuses a
    // target starting with "scope=", so the encoding is unambiguous.
    inline constexpr std::string_view kTargetPrefix = "scope=";
    [[nodiscard]] std::string target_for(Kind kind);
    [[nodiscard]] Kind kind_from_targets(std::string_view action, const std::vector<std::string>& targets);
    [[nodiscard]] Kind kind_from_targets_json(std::string_view action, std::string_view targets_json);

    // scope=cases
    // carries its doctest -tc pattern list on the same targets_json as
    // ["scope=cases","cases=<pattern>"] (no schema change), so a restart
    // survivor re-runs the same selection. "" = none (any other scope).
    inline constexpr std::string_view kCasesTargetPrefix = "cases=";
    inline constexpr std::size_t kMaxCasesPatternBytes = 512;
    inline constexpr int kMaxCasesRepeat = 3;
    [[nodiscard]] std::string cases_target_for(std::string_view pattern);
    [[nodiscard]] std::string cases_from_targets(std::string_view action, const std::vector<std::string>& targets);
    [[nodiscard]] std::string cases_from_targets_json(std::string_view action, std::string_view targets_json);
    // The rounds ride the same targets_json as "repeat=<n>" (written only when n != 1);
    // read back as 1..kMaxCasesRepeat, 1 when absent / malformed / out of range.
    inline constexpr std::string_view kCasesRepeatTargetPrefix = "repeat=";
    [[nodiscard]] std::string cases_repeat_target_for(int repeat);
    [[nodiscard]] int cases_repeat_from_targets(std::string_view action, const std::vector<std::string>& targets);
    [[nodiscard]] int cases_repeat_from_targets_json(std::string_view action, std::string_view targets_json);
    // "" when `pattern` is an acceptable `cases` value, else the refusal reason: non-empty,
    // <= kMaxCasesPatternBytes, no leading '-', no control character (CR/LF/TAB/NUL...), no '"'
    // (the value rides the launcher's environment), and not only wildcards (`*`, `**`, `*,*`: an
    // unattested full run). The doctest comma list is kept as given.
    [[nodiscard]] std::string validate_cases_pattern(std::string_view pattern);
    // The KAARNE_TEST_ARGS of one scope=cases round: "-tc=<pattern> -tse=known_flaky". tests/main.cpp
    // splits that variable on whitespace with no quoting, so a space inside a case name becomes `?`
    // (doctest's one-character wildcard: the same cases, one token) and a non-ASCII byte `*` (it does
    // not round-trip through CreateProcess; the rule build_tc_pattern applies). NO --kaarne-phase: quick
    // and exclusive cases both match.
    [[nodiscard]] std::string cases_step_args(std::string_view pattern);

    // The explicit `base` (the lane tip, already resolved to a
    // full 40-hex sha by the submit path) rides on the same targets_json as
    // ["scope=touched","base=<sha>"], so a restart survivor and the attestation
    // see the same base. Read only for a scoped job; "" = no base.
    inline constexpr std::string_view kBaseTargetPrefix = "base=";
    [[nodiscard]] std::string base_target_for(std::string_view base_sha);
    [[nodiscard]] std::string base_from_targets(std::string_view action, const std::vector<std::string>& targets);
    [[nodiscard]] std::string base_from_targets_json(std::string_view action, std::string_view targets_json);

    // THE HUB LIST (reviewed, edit to change):
    // modules whose header most of the suite includes. A change to one of
    // them selects only the module's OWN test file(s), never the include
    // fan-out (which is over half the suite); the Verifier's full gate covers
    // the rest.
    struct Hub
    {
        std::string_view stem;              // the module's file stem (src/**/<stem>.cpp|.hpp)
        std::vector<std::string_view> own;  // its own test file(s), tests/<name>
    };
    [[nodiscard]] const std::vector<Hub>& hubs();

    // A non-hub change whose include fan-out selects MORE test files than
    // this is treated like a hub (its own test file only). 25 is the ~p92 of
    // the fan-out on the tree when measured (median 2 files, p90 17).
    inline constexpr std::size_t kMaxImpactedTestFilesPerChange = 25;

    // "AgentSessionStore" -> "agent_session_store_test.cpp" (the audit's e1 rule).
    [[nodiscard]] std::string own_test_file_name(std::string_view stem);

    // ------------------------------------------------------------------
    // The include-impact map: built from the worktree's own tests/*.cpp at
    // job time (a build-tool step; deterministic; no node), never cached.
    // ------------------------------------------------------------------
    struct TestSource
    {
        std::string file; // "tools_build_test.cpp" (a direct child of tests/)
        std::string text;
    };

    struct ImpactMap
    {
        // test file -> repo-relative files it #includes directly ("src/kaarne/Mcp/Server.hpp",
        // "tests/support/ScopedEnv.hpp"); only includes that resolve to an existing file.
        std::map<std::string, std::vector<std::string>> includes_by_test;
        // the reverse index of the above
        std::map<std::string, std::set<std::string>> tests_by_include;
        // every test file (tests/*.cpp except main.cpp / main_known_flaky.cpp)
        std::set<std::string> test_files;
        // test files whose source names an exclusive description (`description("exclusive`)
        std::set<std::string> exclusive_test_files;
    };

    // `repo_file_exists` answers for a repo-relative path ("src/kaarne/X.hpp").
    [[nodiscard]] ImpactMap build_impact_map(const std::vector<TestSource>& sources, const std::function<bool(const std::string&)>& repo_file_exists);
    [[nodiscard]] ImpactMap build_impact_map_from_tree(const std::filesystem::path& repo_root);
    [[nodiscard]] nlohmann::json impact_map_json(const ImpactMap& map);

    // The profile's webTest.paths / exclude ("web/" = everything below web).
    struct WebPaths
    {
        std::vector<std::string> paths;
        std::vector<std::string> exclude;
    };
    [[nodiscard]] bool path_is_web(std::string_view path, const WebPaths& web);

    // GATE-CARGO: the profile's desktopTest.paths ("desktop/" =
    // everything below desktop). A change under one of them selects the
    // `desktop` cargo phase; no match, no phase (nothing spawned, no gate
    // time). Same entry grammar as WebPaths.paths.
    [[nodiscard]] bool path_is_desktop(std::string_view path, const std::vector<std::string>& desktop_paths);

    struct ChangeRule
    {
        std::string path;
        // "src" | "test" | "test-support" | "web" | "desktop" | "other"
        std::string kind;
        // "include-map" | "hub" | "fan-out-cap" | "no-test-include" | "direct" | "web-phase" | "desktop-phase" | "q-only" | "quick-scope"
        std::string rule;
        std::vector<std::string> tests; // the test files this change added
    };

    struct Selection
    {
        Kind kind = Kind::Quick;
        std::vector<std::string> changed_paths;
        std::vector<ChangeRule> changes;
        std::vector<std::string> touched_test_files;   // tests/<x>.cpp changed directly (Touched only)
        std::vector<std::string> impacted_test_files;  // their concurrent cases run beside Q (Touched only; includes touched_test_files)
        std::vector<std::string> exclusive_test_files; // touched test files with exclusive cases -> one -sf run alone under the gate lock
        bool web_touched = false;
        std::vector<std::string> web_files;
        // GATE-CARGO: a changed path lies under desktopTest.paths -> the gate's `desktop` phase runs.
        bool desktop_touched = false;
        std::vector<std::string> desktop_files;
    };

    // `changed_paths`: repo-relative, '/'-separated (git's own form).
    [[nodiscard]] Selection select(Kind kind, const std::vector<std::string>& changed_paths, const ImpactMap& map, const WebPaths& web,
        const std::vector<std::string>& desktop_paths = {});
    [[nodiscard]] nlohmann::json selection_json(const Selection& selection);

    // ------------------------------------------------------------------
    // KAARNE_TEST_ARGS of the scoped steps (tests/main.cpp parses them).
    // ------------------------------------------------------------------

    // Every scoped doctest step ends with this doctest filter option. It
    // changes nothing about which cases run (known_flaky is excluded from
    // every default run already), but it makes the step's banner line a
    // FILTERED run in the vocabulary the existing attestation judgement
    // already speaks (find_gate_filter_option: -tc=/-ts=/-sf= and their
    // excludes on a command echo or a phase banner): a scoped
    // job's log handed to `build action=attest` is refused as a filtered run
    // even where no count watermark exists yet. Do not drop it.
    inline constexpr std::string_view kFilteredRunMarker = "-tse=known_flaky";

    // "<concurrentArgs> --kaarne-quick [--kaarne-files=a_test.cpp,b_test.cpp] -tse=known_flaky"
    [[nodiscard]] std::string quick_step_args(std::string_view concurrent_args, const std::vector<std::string>& impacted_test_files);
    // "<exclusiveArgs> -sf=*\a_test.cpp,*/a_test.cpp,... -tse=known_flaky"
    [[nodiscard]] std::string exclusive_step_args(std::string_view exclusive_args, const std::vector<std::string>& exclusive_test_files);

    // The exclusive step's `-sf=...` token alone (what exclusive_step_args puts
    // before the marker).
    [[nodiscard]] std::string exclusive_step_filter_token(const std::vector<std::string>& exclusive_test_files);

    // The doctest-filter-shaped tokens a scoped job puts on its
    // own command lines for SELECTION (the marker, plus the exclusive step's
    // -sf= token). The lane attestation judgement ignores exactly these, never
    // any other filter option.
    [[nodiscard]] std::vector<std::string> selection_flag_tokens(const std::vector<std::string>& exclusive_test_files);

    // ------------------------------------------------------------------
    // THE DIFF BASE: the merge-base of the worktree's HEAD with the primary
    // checkout's HEAD (the tip), diffed against the WORKING TREE (committed +
    // staged + unstaged) plus untracked files -- exactly the tree the test
    // binary was built from. When the tip cannot be read (no primary root,
    // not a git checkout, no common history), the base falls back to HEAD
    // (uncommitted changes only) and `error` says why.
    // A non-empty `lane_base` (a full sha) replaces the
    // merge-base outright -- the diff is lane_base..working tree and the
    // primary checkout is not consulted (base_ref "lane base <sha>").
    // ------------------------------------------------------------------
    struct ChangedPaths
    {
        std::string tip_sha;  // "" when unresolved
        std::string base_sha; // the merge-base, or HEAD's sha on the fallback
        std::string base_ref; // "merge-base(HEAD, <tip>)" | "HEAD"
        std::string error;    // why the fallback was taken / why nothing could be read
        std::vector<std::string> paths;
        // Untracked repo-root files named like a libpq
        // conninfo (D1 strays) that were dropped from `paths`. Never silent:
        // emitted as "ignoredStray" and named in the SCOPE log line.
        std::vector<std::string> ignored_stray;
    };
    // True for a repo-root-level name (no '/'), containing a space, with
    // >= 2 `key=value` tokens whose keys are libpq connection keywords
    // (host, hostaddr, port, dbname, user, password, sslmode, connect_timeout,
    // application_name, options). Applied to UNTRACKED paths only.
    [[nodiscard]] bool is_stray_conninfo_path(std::string_view path);
    [[nodiscard]] ChangedPaths collect_changed_paths(
        const std::filesystem::path& worktree, const std::optional<std::filesystem::path>& primary_root, int timeout_ms = 15000,
        std::string_view lane_base = {});
    [[nodiscard]] nlohmann::json changed_paths_json(const ChangedPaths& changed);
} // namespace kaarne::Mcp::Tools::TestScope
