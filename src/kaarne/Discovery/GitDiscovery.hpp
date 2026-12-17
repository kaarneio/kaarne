// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace kaarne::Discovery
{
    // The authoritative alternative to index_directory's built-in
    // dotfile/hardcoded-name exclusion heuristic: asks `git` itself which
    // files under `root` are tracked or untracked-but-not-ignored,
    // respecting the repo's REAL `.gitignore` rules — including nested
    // ones for ordinary subdirectories (git resolves those hierarchically
    // on its own, no extra work needed here) and, separately, any nested
    // git submodules (vendored dependencies with their own `.gitignore`,
    // e.g. their own build-artifact conventions) — those need their own
    // invocation, since `git ls-files --recurse-submodules` is not
    // combinable with the flags used here (verified against this
    // machine's git 2.45.1: "ls-files --recurse-submodules unsupported
    // mode").
    //
    // Returns nullopt when `root` isn't inside a git working tree, or `git`
    // itself can't be run at all — the caller should fall back to the
    // built-in heuristic in that case, not treat an empty set as "nothing
    // to index".
    //
    // No shell is ever invoked (Windows CreateProcessW, direct argv — see
    // GitDiscovery.cpp): `root`'s path is passed via the child process's
    // working directory, never concatenated into a command string, so
    // nothing about its contents can be interpreted as command syntax.
    //
    // `failed_boundaries`, when given, is appended with the path of every
    // nested git boundary (a submodule or nested worktree) whose OWN
    // `git ls-files` call failed — e.g. an uninitialized submodule whose
    // `.git` file points at a `.git/modules/...` directory that doesn't
    // exist. That boundary's files are silently absent from the returned
    // set either way (the safe direction to fail in — see the .cpp), but a
    // caller that wants to surface *why* some directory came back empty
    // rather than just wondering can pass this in rather than guessing.
    //
    // `skipped_worktrees`, when given, is appended with the path of every
    // nested git boundary deliberately EXCLUDED from the result:
    // a linked worktree of the same repository as `root` (equal
    // git_common_dir) or a boundary under a dot-prefixed directory such as
    // `.agents/worktrees/x`. Boundaries nested inside a skipped one are
    // skipped with it and not listed separately.
    //
    // The HARD dotfile rule:
    // a git-listed path with ANY dot-prefixed component is never
    // in the returned set — tracked or untracked alike (a TRACKED
    // dot path such as `.github/workflows/ci.yml` is dropped too).
    // `dot_rule_dropped`, when given, is appended with the absolute,
    // lexically-normal UTF-8 path of every listed path that rule dropped.
    [[nodiscard]] std::optional<std::unordered_set<std::string>> discover_git_tracked_files(
        const std::filesystem::path& root, std::vector<std::string>* failed_boundaries = nullptr,
        std::vector<std::string>* skipped_worktrees = nullptr, std::vector<std::string>* dot_rule_dropped = nullptr);

    // What happens to the
    // files of a nested git boundary (a submodule, a nested plain repo, a
    // linked worktree of a DIFFERENT repo). `Full` keeps them in the returned
    // set (the original behaviour: folded into the parent repo) and so does
    // `Partial` (the same files, indexed declarations-only by the job —
    // the planner narrows them to code-grammar files); Exclude and Link (the
    // files belong to another, standalone repo row) leave them out. The
    // planner decides the mode; discovery only applies it.
    enum class NestedMode
    {
        Exclude,
        Partial,
        Full,
        Link,
    };

    [[nodiscard]] std::string_view nested_mode_name(NestedMode mode);
    [[nodiscard]] std::optional<NestedMode> parse_nested_mode(std::string_view name);

    // The per-boundary mode map, keyed by the boundary's path RELATIVE TO
    // THE DISCOVERY ROOT with '/' separators ("Lib/rmlui-godot"); a boundary
    // not in the map gets `default_mode`. Only top-level boundaries are
    // looked up: a boundary nested inside another one always follows its
    // outer boundary's mode.
    struct NestedModes
    {
        std::unordered_map<std::string, NestedMode> modes;
        NestedMode default_mode = NestedMode::Full;
    };

    // One top-level nested boundary, as discovered.
    struct NestedBoundary
    {
        std::filesystem::path absolute; // lexically normal
        std::string relative;           // relative to the discovery root, '/' separators
        std::string kind;               // "submodule" | "nested_repo" | "worktree"
        // Files git lists inside the boundary (tracked + untracked-not-
        // ignored, after the hard dot rule), including every boundary
        // nested inside it. Counted whatever the mode — it is what `full`
        // would add before the index's own filters (extensions, denylist).
        std::size_t file_count = 0;
        std::optional<std::string> url; // from the root's .gitmodules (http(s) credentials stripped)
        NestedMode mode = NestedMode::Full;
        bool files_included = true; // mode == Full or Partial
        bool broken = false;        // its own `git ls-files` failed (also in failed_boundaries)
    };

    struct GitDiscoveryReport
    {
        std::vector<std::string> failed_boundaries;
        std::vector<std::string> skipped_worktrees;
        std::vector<std::string> dot_rule_dropped;
        std::vector<NestedBoundary> boundaries; // top-level only, discovery order
    };

    // The per-boundary form: as above, plus the per-boundary mode map and the list of
    // top-level boundaries. A boundary whose mode is not Full contributes
    // nothing to the returned set — neither its own `git ls-files` answer
    // nor any path the ROOT's listing places under it — and its dot-rule
    // drops are not reported (its files were never candidates).
    [[nodiscard]] std::optional<std::unordered_set<std::string>> discover_git_tracked_files(
        const std::filesystem::path& root, const NestedModes& nested_modes, GitDiscoveryReport& report);

    // `user[:password]@` stripped from an http(s):// URL — a .gitmodules URL
    // can carry a token (https://<token>@host/...). Other forms unchanged.
    [[nodiscard]] std::string strip_url_credentials(std::string_view url);

    // Directories skipped during a walk purely for performance — never a
    // security boundary. `.git` itself is never source and can be huge;
    // build/_deps/node_modules/cmake-build-* are conventionally huge and
    // essentially never contain anything meant to be indexed. Shared
    // between find_nested_git_boundaries (here) and index_directory's own
    // walk (DirectoryWalk.cpp). It deliberately does NOT skip dot-prefixed
    // names in general, because the boundary scan must still SEE a nested
    // worktree under a dot directory to report it as skipped; the index
    // walk prunes dot-prefixed directories itself (the hard dotfile rule).
    [[nodiscard]] bool is_walk_noise_directory(const std::string& name);

    // Repo identity: `git rev-parse --path-format=absolute
    // --git-common-dir`, which resolves to the SAME shared `.git`
    // directory regardless of which checkout of a repo you ask from —
    // the main working tree and every `git worktree`-linked checkout of
    // it alike (a linked worktree's own `.git` is a plain text file
    // pointing back at this same shared directory; that's exactly what
    // makes it authoritative here rather than a heuristic). Storage's
    // repo-identity resolution (RepoStore.cpp's find_repo_id_for_path)
    // uses this to recognize "this worktree path is the SAME repo as
    // that other path" without needing a schema change or a second repo
    // row — two paths are the same repo iff this function returns the
    // same answer for both.
    //
    // Returns nullopt when `path` isn't inside a git working tree at all
    // or `git` itself can't be run — the caller's own fallback (typically
    // "these two paths are not known to be the same repo") applies, same
    // "absence is not proof of the opposite" convention discover_git_tracked_files
    // already documents for its own nullopt.
    [[nodiscard]] std::optional<std::filesystem::path> git_common_dir(const std::filesystem::path& path);

    // `git rev-parse --path-format=absolute
    // --show-toplevel`, run with cwd = `path`. Unlike git_common_dir
    // above, this does NOT collapse a linked worktree back to the main
    // checkout's shared `.git` — each worktree has its own top-level
    // working-tree root, and --show-toplevel resolves to THAT one, which
    // is exactly what's needed to turn an arbitrary subdirectory (e.g.
    // `working_dir` on an orchestrator launch, which may legitimately be
    // several levels below the checkout root — nothing upstream
    // validates it IS the root) back into the checkout's actual top
    // level, whichever checkout (main or linked worktree) it happens to
    // belong to.
    //
    // Returns nullopt when `path` isn't inside a git working tree at all
    // or `git` itself can't be run — same convention as git_common_dir:
    // absence is not proof of the opposite, and the caller's fallback
    // (typically "treat `path` itself as the root," the pre-existing
    // behavior for a genuinely repo-less scratch directory) applies.
    [[nodiscard]] std::optional<std::filesystem::path> git_top_level(const std::filesystem::path& path);

    // Where `directory` sits
    // inside its own checkout, from ONE `git rev-parse
    // --path-format=absolute --show-toplevel --git-common-dir
    // --show-prefix` run with cwd = `directory` (which must exist).
    // `prefix` is the directory relative to `top_level`, forward slashes,
    // no trailing slash, empty at the top level itself -- spelled by git,
    // so two positions compare without depending on how a caller spelled
    // its path (drive case, short names). Two directories are the same
    // place in two checkouts of one repository iff their common_dir and
    // prefix are equal. nullopt when `directory` is not inside a git
    // working tree (a bare repo or a .git directory included) or git
    // cannot run -- same convention as git_common_dir.
    struct CheckoutPosition
    {
        std::filesystem::path top_level;
        std::filesystem::path common_dir;
        std::string prefix;
    };
    [[nodiscard]] std::optional<CheckoutPosition> git_checkout_position(const std::filesystem::path& directory);
} // namespace kaarne::Discovery
