// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Indexing/DirectoryWalk.hpp"

#include "kaarne/Discovery/GitDiscovery.hpp"
#include "kaarne/Parsing/Languages.hpp"
#include "kaarne/Utf8Path.hpp"

namespace kaarne::Indexing
{
    std::string infer_language(std::string_view path)
    {
        const std::filesystem::path p{path};
        const std::string ext = p.extension().string();

        // Reads from LanguageSpec::extensions via Languages::find_by_extension
        // — the one place each language's extensions are declared (a separate
        // hardcoded if-chain would miss ".inl"/".ixx").
        if (const auto spec = Parsing::Languages::find_by_extension(ext))
        {
            return std::string(spec->name);
        }
        return {};
    }

    bool has_git_ancestor(std::filesystem::path dir)
    {
        // The loop's actual stopping condition (reached the filesystem root)
        // is the loop condition itself, not a `for (;;)` with the only exit
        // paths buried in `return`s inside the body, and `ec` is fresh per
        // probe rather than a single one reused (silently, unchecked) across
        // every iteration -- the same discipline as
        // GitDiscovery.cpp's own boundary scan. A
        // filesystem error on one probe (permission denied, etc.) is
        // treated the same as "not found here" — this function's whole
        // contract is "confirm or keep looking," not "explain why a
        // probe failed," so continuing to walk toward the root is the
        // honest behavior, not a swallowed error.
        bool reached_root = false;
        while (!reached_root)
        {
            std::error_code ec;
            if (std::filesystem::exists(dir / ".git", ec))
            {
                return true;
            }

            const auto parent = dir.parent_path();
            reached_root = (parent == dir);
            dir = parent;
        }
        return false; // walked to the filesystem root without finding .git
    }

    namespace
    {
        // Directories find_matching_files never descends into when there's
        // no authoritative git answer to fall back on — build artifacts,
        // VCS metadata, and dependency caches, none of which are source.
        // Deliberately NOT .gitignore-aware (still an open question); this is
        // the "simple built-in exclusion list" option, probably right for v1.
        //
        // Dot-prefixed names are excluded unconditionally — the
        // near-universal "hidden/config" convention (git, ripgrep, fd all
        // default to skipping these) and the thing that actually matters
        // here: .ssh, .aws, .venv, .npmrc, .env and similar secret-adjacent
        // paths are dot-prefixed by the same convention.
        [[nodiscard]] bool is_excluded_directory(const std::string& name)
        {
            if (name.starts_with('.'))
            {
                return true;
            }
            static const std::unordered_set<std::string> excluded = {"build", "_deps", "node_modules"};
            if (excluded.contains(name))
            {
                return true;
            }
            return name.starts_with("cmake-build-");
        }

        // Same dot-prefix convention as directories, for individual files —
        // a separate check because some dotfiles carry a non-empty
        // std::filesystem extension per the standard's own rule (a name
        // with more than one dot doesn't qualify for the "no extension"
        // exemption), e.g. ".env.local".extension() == ".local" — so
        // relying on the `extension` filter alone would not reliably have
        // excluded it if a caller's requested extension happened to match.
        [[nodiscard]] bool is_excluded_file(const std::string& name)
        {
            return name.starts_with('.');
        }
    } // namespace

    std::vector<std::filesystem::path> find_matching_files(
        const std::filesystem::path& root,
        const std::optional<std::string>& extension,
        const std::unordered_set<std::string>* git_tracked_files,
        bool* walk_complete,
        std::optional<int> max_depth,
        std::size_t* depth_pruned_directories,
        std::size_t entry_budget,
        std::size_t* entries_visited,
        bool* budget_exceeded,
        std::size_t* dot_entries_skipped)
    {
        std::vector<std::filesystem::path> files;
        if (dot_entries_skipped != nullptr)
        {
            *dot_entries_skipped = 0;
        }
        std::size_t visited = 0;
        bool over_budget = false;
        if (entries_visited != nullptr)
        {
            *entries_visited = 0;
        }
        if (budget_exceeded != nullptr)
        {
            *budget_exceeded = false;
        }
        if (depth_pruned_directories != nullptr)
        {
            *depth_pruned_directories = 0;
        }
        std::error_code ec;
        auto it = std::filesystem::recursive_directory_iterator(root, std::filesystem::directory_options::skip_permission_denied, ec);
        const auto end = std::filesystem::recursive_directory_iterator();
        for (; !ec && it != end; it.increment(ec))
        {
            if (entry_budget != 0 && visited >= entry_budget)
            {
                over_budget = true; // one more entry exists beyond the budget
                break;
            }
            ++visited;
            const auto& entry = *it;
            if (entry.is_directory())
            {
                // utf8_string, not path::string(): an astral-plane character (an emoji, 4
                // bytes of UTF-8) in a real directory name isn't
                // representable in the Windows ANSI codepage that
                // path::string() converts through, and that conversion can
                // THROW rather than silently mangle — an uncaught
                // exception here previously crashed the whole walk (same
                // bug, same fix, as GitDiscovery.cpp's find_nested_git_
                // boundaries).
                const std::string dir_name = kaarne::utf8_string(entry.path().filename());
                // The HARD dotfile rule prunes a
                // dot-prefixed directory in BOTH modes — git's answer no
                // longer contains anything below one (GitDiscovery drops
                // dot paths whatever their tag), so walking it is waste.
                const bool dot_directory = dir_name.starts_with('.');
                const bool should_skip = dot_directory ||
                    (git_tracked_files != nullptr ? Discovery::is_walk_noise_directory(dir_name) : is_excluded_directory(dir_name));
                if (should_skip)
                {
                    it.disable_recursion_pending();
                    if (dot_directory && dir_name != ".git" && dot_entries_skipped != nullptr)
                    {
                        ++*dot_entries_skipped;
                    }
                }
                else if (max_depth.has_value() && it.depth() >= *max_depth)
                {
                    // depth() is 0 for entries directly under root, so a
                    // directory at depth N holds files at depth N+1: one
                    // level past the cap. Not descended into.
                    it.disable_recursion_pending();
                    if (depth_pruned_directories != nullptr)
                    {
                        ++*depth_pruned_directories;
                    }
                }
                continue;
            }
            if (!entry.is_regular_file() || (extension.has_value() && kaarne::utf8_string(entry.path().extension()) != *extension))
            {
                continue;
            }
            if (is_excluded_file(kaarne::utf8_string(entry.path().filename())))
            {
                // The hard dotfile rule, both modes.
                if (dot_entries_skipped != nullptr)
                {
                    ++*dot_entries_skipped;
                }
                continue;
            }
            if (git_tracked_files != nullptr)
            {
                // git_tracked_files' entries are UTF-8 (that
                // is only real end-to-end if the consumer matches that —
                // GitDiscovery.cpp's own utf8_string comment has the full
                // reasoning). path::string() converts through the
                // platform's native encoding instead (the active code page
                // on Windows), which is a different byte sequence from
                // UTF-8 for any non-ASCII character and would silently
                // fail this membership check for exactly the non-ASCII
                // paths this conversion exists to handle.
                const std::u8string entry_u8 = entry.path().lexically_normal().u8string();
                const std::string entry_utf8(entry_u8.begin(), entry_u8.end());
                if (git_tracked_files->contains(entry_utf8))
                {
                    files.push_back(entry.path());
                }
            }
            else
            {
                files.push_back(entry.path());
            }
        }
        // `ec` is nonzero here either because construction itself failed
        // (it == end already, loop body never ran once) or a later
        // increment() failed partway through — either way, this walk is
        // not a confirmed exhaustive answer, and the caller needs to know
        // that before trusting an empty (or short) `files` for anything
        // destructive (see `walk_complete` in the header).
        if (walk_complete != nullptr)
        {
            *walk_complete = !ec && !over_budget;
        }
        if (entries_visited != nullptr)
        {
            *entries_visited = visited;
        }
        if (budget_exceeded != nullptr)
        {
            *budget_exceeded = over_budget;
        }
        return files;
    }
} // namespace kaarne::Indexing
