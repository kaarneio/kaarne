// SPDX-License-Identifier: AGPL-3.0-or-later
// The local content routes. The route table, the roots, the six rules a path
// must pass (rule 5 is the git-ignore filter) and the lock
// discipline are in ContentRoutes.hpp.

#include "kaarne/Mcp/ContentRoutes.hpp"

#include "kaarne/Indexing/IndexConfig.hpp" // is_denied_secret_path: a secret-named file of a repo is never served
#include "kaarne/LogPath.hpp"               // append_server_log_line: rule 5's fail-closed line
#include "kaarne/Mcp/Tools/ToolsBuild.hpp" // Tools::read_build_log_range, the bounded UTF-8-safe range read
#include "kaarne/Net.hpp"                   // is_loopback_peer: a view's peer class
#include "kaarne/Orchestrator/Worktree.hpp" // build_root, resolves_under, is_reparse_point, run_git_bounded_with_input
#include "kaarne/Platform/Paths.hpp"        // path_key: the one case rule for path comparison
#include "kaarne/Platform/Time.hpp"         // utc_iso8601
#include "kaarne/Storage/RepoStore.hpp"
#include "kaarne/Storage/WorkStore.hpp"
#include "kaarne/Storage/WorkspaceStore.hpp"
#include "kaarne/Utf8Path.hpp"

// Same MSVC /W4 accommodation as HttpServer.cpp / ApiRoutes.cpp.
#pragma warning(push)
#pragma warning(disable : 4127)
#include <httplib.h>
#pragma warning(pop)

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <charconv>
#include <chrono>
#include <exception>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <random>
#include <system_error>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace kaarne::Mcp
{
    namespace
    {
        namespace fs = std::filesystem;

        // The one table (ContentRoutes.hpp). A new type is a new row, nothing else.
        constexpr std::array kContentTypes{
            ContentType{"png", "image/png", ContentKind::Binary, true, true},
            ContentType{"jpg", "image/jpeg", ContentKind::Binary, true, true},
            ContentType{"jpeg", "image/jpeg", ContentKind::Binary, true, true},
            ContentType{"gif", "image/gif", ContentKind::Binary, true, true},
            ContentType{"webp", "image/webp", ContentKind::Binary, true, true},
            ContentType{"pdf", "application/pdf", ContentKind::Binary, true, true},
            // Never attachment-safe: an SVG a poster uploads is served as opaque bytes. A local
            // one is served as an image under `sandbox` + nosniff and shown through <img> only.
            ContentType{"svg", "image/svg+xml", ContentKind::Binary, true, false},
            ContentType{"mp4", "video/mp4", ContentKind::Binary, false, false},
            ContentType{"webm", "video/webm", ContentKind::Binary, false, false},
            ContentType{"mp3", "audio/mpeg", ContentKind::Binary, false, false},
            ContentType{"wav", "audio/wav", ContentKind::Binary, false, false},
            ContentType{"txt", "text/plain", ContentKind::Text, true, true},
            ContentType{"log", "text/plain", ContentKind::Text, true, true},
            ContentType{"md", "text/markdown", ContentKind::Text, true, false},
            ContentType{"markdown", "text/markdown", ContentKind::Text, true, false},
            ContentType{"json", "application/json", ContentKind::Text, true, false},
            ContentType{"diff", "text/x-diff", ContentKind::Text, true, false},
            ContentType{"patch", "text/x-diff", ContentKind::Text, true, false},
            ContentType{"csv", "text/csv", ContentKind::Text, true, false},
            // HTML is only ever answered as source text (the JSON range shape), never as text/html.
            ContentType{"html", "text/html", ContentKind::Text, true, false},
            ContentType{"htm", "text/html", ContentKind::Text, true, false},
        };

        [[nodiscard]] std::string ascii_lower(std::string_view text)
        {
            std::string lowered(text);
            std::transform(lowered.begin(), lowered.end(), lowered.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            return lowered;
        }

        // '/'-separated UTF-8, no trailing separator, folded by the platform's case rule: two
        // spellings of one directory compare equal.
        [[nodiscard]] std::string compare_key(const fs::path& path)
        {
            const std::u8string generic = path.generic_u8string();
            std::string text(generic.begin(), generic.end());
            while (text.size() > 1 && text.back() == '/')
            {
                text.pop_back();
            }
            return Platform::path_key(std::move(text));
        }

        // Rule 1: what a request may spell at all. The result is absolute and lexically normal.
        [[nodiscard]] std::optional<fs::path> screened_request_path(std::string_view raw)
        {
            if (raw.empty() || raw.size() > kContentPathMaxBytes)
            {
                return std::nullopt;
            }
            for (const unsigned char c : raw)
            {
                if (c < 0x20 || c == 0x7F)
                {
                    return std::nullopt;
                }
            }
            // \\host\share, \\?\, \\.\ : refused HERE, before any filesystem call. The containment
            // check below would refuse them as well, but only after weakly_canonical had asked the
            // OS to resolve the path -- for a UNC name that is an outbound SMB connection, with the
            // daemon account's credentials, to a host the request chose.
            const auto is_separator = [](char c) { return c == '/' || c == '\\'; };
            if (raw.size() >= 2 && is_separator(raw[0]) && is_separator(raw[1]))
            {
                return std::nullopt;
            }
            fs::path path = kaarne::path_from_utf8(raw);
            if (!path.is_absolute())
            {
                return std::nullopt; // relative, drive-relative (C:x) and rooted-without-drive (\x) alike
            }
            // Where a path has a root name (a drive, "C:"), that is the only place a colon may be:
            // `file.txt:stream` and `x::$DATA` open an alternate data stream of the file. A platform
            // whose paths have no root name keeps `:` as an ordinary file-name character.
            if (path.has_root_name() && raw.find(':', kaarne::utf8_string(path.root_name()).size()) != std::string_view::npos)
            {
                return std::nullopt;
            }
            for (const auto& part : path)
            {
                if (part == "..")
                {
                    return std::nullopt;
                }
            }
            path = path.lexically_normal();
            if (!path.has_filename() && path.has_relative_path())
            {
                path = path.parent_path(); // a trailing separator
            }
            return path;
        }

        // Rule 3, the reparse half: walks `request` upwards to the root and refuses when any
        // component below the root is a reparse point. The root is recognised by its own spelling
        // (configured or canonical) first, so a root that is itself reached through a junction
        // still serves; any other spelling of it (an 8.3 name, an alias above it) by identity.
        [[nodiscard]] bool reparse_free_below_root(const fs::path& request, const fs::path& configured_root, const fs::path& canonical_root)
        {
            const std::string configured_key = compare_key(configured_root.lexically_normal());
            const std::string canonical_key = compare_key(canonical_root);
            fs::path cursor = request;
            for (int depth = 0; depth < 256; ++depth)
            {
                const std::string cursor_key = compare_key(cursor);
                if (cursor_key == configured_key || cursor_key == canonical_key)
                {
                    return true;
                }
                if (Orchestrator::is_reparse_point(cursor))
                {
                    return false;
                }
                std::error_code ec;
                if (fs::equivalent(cursor, canonical_root, ec) && !ec)
                {
                    return true;
                }
                const fs::path parent = cursor.parent_path();
                if (parent.empty() || parent == cursor)
                {
                    return false; // ran out of path without meeting the root
                }
                cursor = parent;
            }
            return false;
        }

        // ---- wire helpers -------------------------------------------------------------------

        [[nodiscard]] std::string dump_json(const nlohmann::json& body)
        {
            return body.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
        }

        void write_content_error(httplib::Response& res, int status, std::string_view code, std::string_view message, nlohmann::json extra = nlohmann::json::object())
        {
            extra["error"] = nlohmann::json{{"code", code}, {"message", message}};
            res.status = status;
            res.set_content(dump_json(extra), "application/json");
        }

        // THE 404: unknown, denied, outside every root, a reparse point, a malformed path, the
        // wrong kind of entry. One body, no header that depends on the request.
        void write_no_such_content(httplib::Response& res)
        {
            write_content_error(res, 404, "not_found", "No such content.");
        }

        // An absent parameter is nullopt-with-true; a present one must be a non-negative integer.
        [[nodiscard]] bool parse_optional_uint(const httplib::Request& req, const char* name, std::optional<std::uint64_t>& out)
        {
            out.reset();
            if (!req.has_param(name))
            {
                return true;
            }
            const std::string raw = req.get_param_value(name);
            std::uint64_t parsed = 0;
            const auto result = std::from_chars(raw.data(), raw.data() + raw.size(), parsed);
            if (raw.empty() || result.ec != std::errc{} || result.ptr != raw.data() + raw.size())
            {
                return false;
            }
            out = parsed;
            return true;
        }

        // ---- the caller's roots (Storage; dispatch_mutex_ held) -----------------------------

        struct CallerRepos
        {
            std::unordered_set<std::int64_t> visible;
            std::vector<ContentRoot> roots; // every visible repo with a local_root, repo_id order
        };

        [[nodiscard]] std::expected<CallerRepos, Error> caller_repos(Storage::Database& db, const Storage::AuthenticatedPrincipal& principal)
        {
            // Files only: a repo reached through a repo link is readable here too.
            // The link is read at request time (no cache); visible_repo_ids itself never sees it.
            auto visible = Storage::file_visible_repo_ids(db, principal.principal_id);
            if (!visible)
            {
                return std::unexpected(visible.error());
            }
            CallerRepos out;
            out.visible = std::move(*visible);
            std::vector<std::int64_t> ordered(out.visible.begin(), out.visible.end());
            std::sort(ordered.begin(), ordered.end());
            for (const std::int64_t repo_id : ordered)
            {
                auto local_root = Storage::repo_local_root(db, repo_id);
                if (!local_root)
                {
                    return std::unexpected(local_root.error());
                }
                if (!local_root->has_value() || (*local_root)->empty())
                {
                    continue; // not on this machine
                }
                out.roots.push_back(ContentRoot{
                    .kind = ContentRootKind::Repo, .path = kaarne::path_from_utf8(**local_root), .repo_id = repo_id, .stored_root = **local_root});
            }
            return out;
        }

        // Rule 4 for a located path (Storage; dispatch_mutex_ held).
        [[nodiscard]] std::expected<bool, Error> content_location_readable(
            Storage::Database& db, const Storage::AuthenticatedPrincipal& principal, const ContentLocation& location,
            const std::unordered_set<std::int64_t>& visible_repos)
        {
            switch (location.kind)
            {
            case ContentRootKind::Evidence: return evidence_folder_readable(db, principal, location.first_segment);
            case ContentRootKind::BuildLogs: return true; // as GET /api/build-jobs/:id/log: any authenticated principal
            case ContentRootKind::Repo:
            {
                if (!visible_repos.contains(location.repo_id))
                {
                    return false;
                }
                // The deepest registered repo that contains the path decides: a repo nested inside a
                // visible one is not readable through its parent. Spelled from the stored root, so
                // find_repo_id_for_path always matches its first tier (no git call).
                const std::string spelled = location.relative.empty() ? location.stored_root : location.stored_root + "/" + location.relative;
                auto owner = Storage::find_repo_id_for_path(db, spelled);
                if (!owner)
                {
                    return std::unexpected(owner.error());
                }
                return owner->has_value() && visible_repos.contains(**owner);
            }
            }
            return false;
        }

        // Every root a request may fall under: the two fixed ones, then the caller's repos.
        // Reads the build root (config), so it runs with the dispatch lock released.
        [[nodiscard]] std::vector<ContentRoot> all_roots(const std::vector<ContentRoot>& repo_roots)
        {
            std::vector<ContentRoot> roots;
            roots.reserve(repo_roots.size() + 2);
            roots.push_back(ContentRoot{.kind = ContentRootKind::Evidence, .path = content_evidence_root(), .repo_id = 0, .stored_root = {}});
            roots.push_back(ContentRoot{.kind = ContentRootKind::BuildLogs, .path = content_build_log_root(), .repo_id = 0, .stored_root = {}});
            roots.insert(roots.end(), repo_roots.begin(), repo_roots.end());
            return roots;
        }

        [[nodiscard]] std::string wire_path(const fs::path& path)
        {
            const std::u8string generic = path.lexically_normal().generic_u8string();
            return std::string(generic.begin(), generic.end());
        }

        // ---- rule 5, the ignore filter (filesystem + ONE git call; dispatch_mutex_ released) --

        enum class GitTree
        {
            None,  // not in a git work tree: nothing is asked, no git is started
            Top,   // the root is the top of a work tree
            Below, // the root lies below the top of a work tree
        };

        // git's own discovery rule, done on the filesystem: the nearest `.git` at the root or
        // above it that is a `gitdir:` file (a linked worktree, a submodule) or a directory
        // holding `HEAD` (a main checkout). A `.git` folder without `HEAD` is not a repository to
        // git either: git walks past it, and so does this. `HEAD` alone is a wider test than
        // git's (which also wants objects/ and refs/), on purpose: where the two disagree, git is
        // asked and fails, and the answer is the 404 -- never the other way round. Only a repo
        // root is ever looked at.
        [[nodiscard]] GitTree git_tree_of(const ContentLocation& location)
        {
            if (location.kind != ContentRootKind::Repo || location.root.empty())
            {
                return GitTree::None;
            }
            fs::path dir = location.root;
            for (int depth = 0; depth < 128; ++depth)
            {
                std::error_code ec;
                const fs::path dot_git = dir / ".git";
                const fs::file_status status = fs::status(dot_git, ec);
                if (fs::is_regular_file(status) || (fs::is_directory(status) && fs::exists(dot_git / "HEAD", ec)))
                {
                    return depth == 0 ? GitTree::Top : GitTree::Below;
                }
                const fs::path parent = dir.parent_path();
                if (parent.empty() || parent == dir)
                {
                    break;
                }
                dir = parent;
            }
            return GitTree::None;
        }

        // One line per minute at most: a root whose git cannot answer is asked on every request.
        void log_ignore_failure(const fs::path& root, std::string_view reason)
        {
            static std::atomic<std::int64_t> last_logged{0};
            const std::int64_t now = std::max<std::int64_t>(
                std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now().time_since_epoch()).count(), 1);
            std::int64_t previous = last_logged.load();
            if ((previous != 0 && now - previous < 60) || !last_logged.compare_exchange_strong(previous, now))
            {
                return;
            }
            std::string text(reason.substr(0, reason.find_first_of("\r\n")));
            if (text.size() > 300)
            {
                text.resize(300);
            }
            kaarne::append_server_log_line("content-ignore: git check-ignore gave no usable answer in " + kaarne::utf8_string(root) +
                " -- answered 404 (fail closed): " + text);
        }

        // Rule 5: which of `relative` (paths below location.root, '/'-separated) does git ignore?
        //   nullopt -> git gave no clean answer: the caller serves NONE of them (fail closed)
        //   flags   -> one per path; all false when the root itself is ignored by the work tree
        //              around it (ContentRoutes.hpp: served as a non-git root)
        // Starts no git for GitTree::None or an empty list; otherwise ONE git process, whatever
        // the number of paths.
        [[nodiscard]] std::optional<std::vector<bool>> git_ignored_below_root(
            const ContentLocation& location, GitTree tree, const std::vector<std::string>& relative)
        {
            std::vector<bool> ignored(relative.size(), false);
            if (tree == GitTree::None || relative.empty())
            {
                return ignored;
            }
            // `./name`, never `name`: check-ignore reads a leading ':' as pathspec magic (and
            // refuses --literal-pathspecs), so a name is never allowed to start a pathspec.
            static constexpr std::string_view kRootItself = ".";
            std::string input;
            std::unordered_map<std::string, std::size_t> asked;
            asked.reserve(relative.size());
            if (tree == GitTree::Below)
            {
                input += kRootItself;
                input += '\0';
            }
            for (std::size_t i = 0; i < relative.size(); ++i)
            {
                std::string name = "./" + relative[i];
                input += name;
                input += '\0';
                asked.emplace(std::move(name), i);
            }

            const Orchestrator::ScopedGitLogLabel label("content-ignore");
            auto result = Orchestrator::run_git_bounded_with_input(location.root, {"check-ignore", "--stdin", "-z"}, input, kContentIgnoreGitTimeoutMs);
            if (!result)
            {
                log_ignore_failure(location.root, result.error().message);
                return std::nullopt;
            }
            // 0 = at least one path is ignored, 1 = none is; anything else is git failing.
            if (result->exit_code != 0 && result->exit_code != 1)
            {
                log_ignore_failure(location.root, "exit " + std::to_string(result->exit_code) + ": " + result->error_output);
                return std::nullopt;
            }
            // stdout: the ignored paths, spelled as they were asked, each ended by a NUL.
            bool root_ignored = false;
            std::size_t named = 0;
            std::string_view rest = result->output;
            while (!rest.empty())
            {
                const std::size_t end = rest.find('\0');
                if (end == std::string_view::npos)
                {
                    log_ignore_failure(location.root, "an answer that does not end in NUL");
                    return std::nullopt;
                }
                const std::string name(rest.substr(0, end));
                rest.remove_prefix(end + 1);
                ++named;
                if (tree == GitTree::Below && name == kRootItself)
                {
                    root_ignored = true;
                    continue;
                }
                const auto found = asked.find(name);
                if (found == asked.end())
                {
                    log_ignore_failure(location.root, "an answer naming a path that was not asked");
                    return std::nullopt;
                }
                ignored[found->second] = true;
            }
            if ((result->exit_code == 0) != (named > 0))
            {
                log_ignore_failure(location.root, "exit " + std::to_string(result->exit_code) + " with " + std::to_string(named) + " ignored path(s)");
                return std::nullopt;
            }
            if (root_ignored)
            {
                return std::vector<bool>(relative.size(), false);
            }
            return ignored;
        }

        // ---- the reads (filesystem; dispatch_mutex_ released) -------------------------------

        struct FileRead
        {
            enum class Outcome
            {
                Missing,
                Unsupported,
                TooLarge,
                Text,
                Binary,
            };
            Outcome outcome = Outcome::Missing;
            const ContentType* type = nullptr;
            std::uint64_t size = 0;
            std::string name;
            Tools::BuildLogRange range; // Text
            std::string bytes;          // Binary
        };

        // Rule 5 for one file: true = git ignores it, or gave no clean answer (serve nothing). Asked
        // before the path is looked at, so an ignored file and a missing one take the same git call
        // and get the same answer. (The root itself is a folder: never asked.)
        [[nodiscard]] bool file_withheld_by_git(const ContentLocation& location)
        {
            if (const GitTree tree = git_tree_of(location); tree != GitTree::None && !location.relative.empty())
            {
                const auto ignored = git_ignored_below_root(location, tree, {location.relative});
                return !ignored || ignored->front();
            }
            return false;
        }

        [[nodiscard]] FileRead read_content_file(const ContentLocation& location, std::uint64_t since, std::size_t max_bytes)
        {
            FileRead out;
            try
            {
                if (file_withheld_by_git(location))
                {
                    return out;
                }
                std::error_code ec;
                if (!fs::is_regular_file(location.resolved, ec) || ec)
                {
                    return out;
                }
                const std::uint64_t size = fs::file_size(location.resolved, ec);
                if (ec)
                {
                    return out;
                }
                out.size = size;
                out.name = kaarne::utf8_string(location.resolved.filename());
                out.type = content_type_for_path(location.resolved);
                if (out.type == nullptr)
                {
                    out.outcome = FileRead::Outcome::Unsupported;
                    return out;
                }
                if (out.type->kind == ContentKind::Text)
                {
                    // final=true: a file is not a live stream, so the last bytes are delivered even
                    // when they end mid-sequence (a cut in the middle of the file still holds back).
                    out.range = Tools::read_build_log_range(location.resolved, since, max_bytes, /*final=*/true);
                    out.outcome = FileRead::Outcome::Text;
                    return out;
                }
                if (size > kContentBinaryMaxBytes)
                {
                    out.outcome = FileRead::Outcome::TooLarge;
                    return out;
                }
                std::ifstream file(location.resolved, std::ios::binary);
                if (!file.is_open())
                {
                    return out;
                }
                out.bytes.resize(static_cast<std::size_t>(size));
                file.read(out.bytes.data(), static_cast<std::streamsize>(out.bytes.size()));
                out.bytes.resize(static_cast<std::size_t>(std::max<std::streamsize>(file.gcount(), 0)));
                out.outcome = FileRead::Outcome::Binary;
                return out;
            }
            catch (const std::exception&)
            {
                return FileRead{};
            }
        }

        struct DirRead
        {
            bool found = false;
            bool truncated = false;
            nlohmann::json entries = nlohmann::json::array();
        };

        [[nodiscard]] DirRead read_content_dir(const ContentLocation& location)
        {
            DirRead out;
            try
            {
                const GitTree tree = git_tree_of(location);
                const bool ask_folder = tree != GitTree::None && !location.relative.empty(); // the root is never asked
                std::error_code ec;
                if (!fs::is_directory(location.resolved, ec) || ec)
                {
                    // The 404 either way. Rule 5's question is still put, so a folder that is
                    // missing and one that is ignored cost the same git call.
                    if (ask_folder)
                    {
                        (void)git_ignored_below_root(location, tree, {location.relative});
                    }
                    return out;
                }
                struct Entry
                {
                    std::string name;
                    bool is_dir = false;
                    std::uint64_t bytes = 0;
                    std::string modified_at;
                };
                std::vector<Entry> entries;
                // Without rule 5 the read stops at the cap, as it always did. With it, more is
                // read, because what git ignores is dropped before the cap is applied.
                const std::size_t scan_limit = tree == GitTree::None ? kContentDirMaxEntries : kContentDirScanMaxEntries;
                fs::directory_iterator it(location.resolved, fs::directory_options::skip_permission_denied, ec);
                if (ec)
                {
                    return out;
                }
                for (; it != fs::directory_iterator(); it.increment(ec))
                {
                    if (ec)
                    {
                        break;
                    }
                    const fs::path entry_path = it->path();
                    Entry entry;
                    entry.name = kaarne::utf8_string(entry_path.filename());
                    // What /file and /dir would refuse is not listed (rule 3).
                    if (entry.name.empty() || entry.name.front() == '.' || Orchestrator::is_reparse_point(entry_path))
                    {
                        continue;
                    }
                    std::error_code entry_ec;
                    const fs::file_status status = it->status(entry_ec);
                    if (entry_ec)
                    {
                        continue;
                    }
                    if (fs::is_directory(status))
                    {
                        entry.is_dir = true;
                    }
                    else if (fs::is_regular_file(status))
                    {
                        entry.bytes = it->file_size(entry_ec);
                        if (entry_ec)
                        {
                            continue;
                        }
                        // /file would refuse it, so it is not listed either.
                        if (location.kind == ContentRootKind::Repo &&
                            Indexing::is_denied_secret_path(location.relative.empty() ? entry.name : location.relative + "/" + entry.name, entry_path))
                        {
                            continue;
                        }
                    }
                    else
                    {
                        continue;
                    }
                    if (entries.size() >= scan_limit)
                    {
                        out.truncated = true; // one more entry exists than was read
                        break;
                    }
                    const auto modified = it->last_write_time(entry_ec);
                    if (!entry_ec)
                    {
                        entry.modified_at = Platform::utc_iso8601(std::chrono::clock_cast<std::chrono::system_clock>(modified));
                    }
                    entries.push_back(std::move(entry));
                }
                if (tree != GitTree::None)
                {
                    // Rule 5: the folder itself and everything it would list, in one git call.
                    std::vector<std::string> asked;
                    asked.reserve(entries.size() + 1);
                    if (ask_folder)
                    {
                        asked.push_back(location.relative);
                    }
                    for (const auto& entry : entries)
                    {
                        asked.push_back(location.relative.empty() ? entry.name : location.relative + "/" + entry.name);
                    }
                    const auto ignored = git_ignored_below_root(location, tree, asked);
                    if (!ignored || (ask_folder && ignored->front()))
                    {
                        return DirRead{}; // no clean answer, or the folder is ignored: the 404
                    }
                    const std::size_t first_entry = ask_folder ? 1 : 0;
                    std::size_t kept = 0;
                    for (std::size_t i = 0; i < entries.size(); ++i)
                    {
                        if ((*ignored)[first_entry + i])
                        {
                            continue;
                        }
                        if (kept != i)
                        {
                            entries[kept] = std::move(entries[i]);
                        }
                        ++kept;
                    }
                    entries.resize(kept);
                    if (entries.size() > kContentDirMaxEntries)
                    {
                        entries.resize(kContentDirMaxEntries);
                        out.truncated = true; // one more servable entry exists than the cap returns
                    }
                }
                std::sort(entries.begin(), entries.end(), [](const Entry& a, const Entry& b) { return a.name < b.name; });
                for (const auto& entry : entries)
                {
                    out.entries.push_back(nlohmann::json{
                        {"name", entry.name},
                        {"kind", entry.is_dir ? "dir" : "file"},
                        {"bytes", entry.is_dir ? nlohmann::json(nullptr) : nlohmann::json(entry.bytes)},
                        {"modifiedAt", entry.modified_at.empty() ? nlohmann::json(nullptr) : nlohmann::json(entry.modified_at)},
                    });
                }
                out.found = true;
                return out;
            }
            catch (const std::exception&)
            {
                return DirRead{};
            }
        }

        // Rule 3b: a FILE of a repo root that Indexing::is_denied_secret_path names
        // (credentials.*, *.pem, .env*, a config.json holding a token key, ...) is never served -- "never indexed, never
        // served". Evidence and build-log roots are not repos and keep serving their own names. Filesystem only.
        [[nodiscard]] bool is_denied_repo_file(const ContentLocation& location)
        {
            if (location.kind != ContentRootKind::Repo || location.relative.empty())
            {
                return false;
            }
            std::error_code ec;
            if (fs::is_directory(location.resolved, ec))
            {
                return false; // a folder: its entries are screened one by one
            }
            return Indexing::is_denied_secret_path(location.relative, location.resolved);
        }

        // Rules 1-4 for `raw_path` as `principal` (Storage with dispatch_mutex_ held; the filesystem
        // in slow_io). nullopt = not servable (the 404); an error = Storage failed (a 500).
        [[nodiscard]] std::expected<std::optional<ContentLocation>, Error> admit_content_path(
            const ContentRouteHost& host, const Storage::AuthenticatedPrincipal& principal, const std::string& raw_path)
        {
            auto repos = caller_repos(host.db(), principal);
            if (!repos)
            {
                return std::unexpected(repos.error());
            }
            std::optional<ContentLocation> location;
            host.slow_io([&] {
                location = locate_content_path(raw_path, all_roots(repos->roots));
                if (location && is_denied_repo_file(*location))
                {
                    location.reset(); // rule 3b: the same 404 as a dot-file
                }
            });
            if (!location)
            {
                return std::optional<ContentLocation>{};
            }
            auto readable = content_location_readable(host.db(), principal, *location, repos->visible);
            if (!readable)
            {
                return std::unexpected(readable.error());
            }
            if (!*readable)
            {
                return std::optional<ContentLocation>{};
            }
            return location;
        }

        // Rules 1-4 for one request's ?path=. nullopt = `res` is already answered (the 404, or a 500).
        [[nodiscard]] std::optional<ContentLocation> admitted_location(
            const ContentRouteHost& host, const Storage::AuthenticatedPrincipal& principal, const std::string& raw_path, httplib::Response& res)
        {
            auto location = admit_content_path(host, principal, raw_path);
            if (!location)
            {
                write_content_error(res, 500, "internal", location.error().message);
                return std::nullopt;
            }
            if (!location->has_value())
            {
                write_no_such_content(res);
                return std::nullopt;
            }
            return std::move(*location);
        }
        [[nodiscard]] std::optional<ContentLocation> admitted_location(
            const ContentRouteHost& host, const Storage::AuthenticatedPrincipal& principal, const httplib::Request& req, httplib::Response& res)
        {
            return admitted_location(host, principal, req.get_param_value("path"), res);
        }

        // ---- views (ContentRoutes.hpp "VIEWS") ----------------------------------

        std::atomic<std::int64_t> g_view_clock_offset_seconds{0};

        [[nodiscard]] std::chrono::steady_clock::time_point view_clock_now()
        {
            return std::chrono::steady_clock::now() + std::chrono::seconds(g_view_clock_offset_seconds.load());
        }

        constexpr std::size_t kViewIdHexChars = 64; // 256 bits

        [[nodiscard]] bool is_view_id(std::string_view text)
        {
            return text.size() == kViewIdHexChars &&
                std::all_of(text.begin(), text.end(), [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
        }

        // 32 bytes of std::random_device, one call per byte: PrincipalStore's generate_token, for the
        // reason given there (the OS CSPRNG on every platform Kaarne builds for).
        [[nodiscard]] std::string generate_view_id()
        {
            std::random_device rd;
            static constexpr char kHex[] = "0123456789abcdef";
            std::string id;
            id.reserve(kViewIdHexChars);
            for (std::size_t i = 0; i < kViewIdHexChars / 2; ++i)
            {
                const unsigned byte = rd() & 0xFFu;
                id += kHex[byte >> 4];
                id += kHex[byte & 0xFu];
            }
            return id;
        }

        struct ContentView
        {
            std::int64_t principal_id = 0;
            std::string folder;     // the canonical folder, '/'-separated: every request is spelled below it
            std::string folder_key; // compare_key of it: the containment test
            std::string mode;       // kViewModeBalanced | kViewModeInteractive
            std::string scheme;     // "http" | "https": the scheme <P> is built with
            // The class of the peer that made it. Only a peer of the same class is served.
            bool loopback_peer = true;
            // A view made from the network is bound to
            // the EXACT peer address that made it (Server::peer_address as the socket reports it, not normalised, so
            // ::ffff:a.b.c.d and a.b.c.d are two peers). Empty for a loopback view, which keeps the class rule.
            std::string peer_address;
            std::chrono::steady_clock::time_point created{}; // the absolute lifetime runs from here (set by create)
            std::chrono::steady_clock::time_point last_used{};
            std::uint64_t serial = 0; // last-use order, for the per-principal cap
        };

        // Memory only. Its mutex is a leaf: nothing is called under it but the map itself (no
        // Storage, no filesystem, no slow_io); callers may hold dispatch_mutex_ around it.
        class ContentViewRegistry
        {
        public:
            // Stores `view` under a fresh id. Drops expired views first, then, past the cap, the
            // owner's least recently used ones.
            [[nodiscard]] std::string create(ContentView view)
            {
                const auto now = view_clock_now();
                const std::lock_guard<std::mutex> lock(mutex_);
                drop_expired(now);
                std::size_t owned = 0;
                for (const auto& [id, live] : views_)
                {
                    owned += live.principal_id == view.principal_id ? 1 : 0;
                }
                while (owned >= kContentViewMaxPerPrincipal)
                {
                    auto oldest = views_.end();
                    for (auto it = views_.begin(); it != views_.end(); ++it)
                    {
                        if (it->second.principal_id == view.principal_id && (oldest == views_.end() || it->second.serial < oldest->second.serial))
                        {
                            oldest = it;
                        }
                    }
                    views_.erase(oldest);
                    --owned;
                }
                std::string id;
                do
                {
                    id = generate_view_id();
                } while (views_.contains(id));
                view.created = now;
                view.last_used = now;
                view.serial = ++serial_;
                views_.emplace(id, std::move(view));
                return id;
            }

            // A live view, its idle clock restarted; nullopt for an unknown or expired id (an
            // expired one is dropped here), for a peer whose class is not the one that made the
            // view and, for a view made from the network, for every peer address but the
            // one that made it: that refusal leaves the view exactly as it was -- its idle
            // clock is not restarted and it is not dropped, so another peer can neither keep it
            // alive nor end it.
            [[nodiscard]] std::optional<ContentView> touch(const std::string& id, const std::string& peer_address)
            {
                const ContentPeerClass peer_class = content_peer_class(peer_address);
                if (peer_class == ContentPeerClass::Unknown)
                {
                    return std::nullopt; // neither class -- served nothing, and no view is looked at
                }
                const bool loopback_peer = peer_class == ContentPeerClass::Loopback;
                const auto now = view_clock_now();
                const std::lock_guard<std::mutex> lock(mutex_);
                const auto found = views_.find(id);
                if (found == views_.end())
                {
                    return std::nullopt;
                }
                if (expired(found->second, now))
                {
                    views_.erase(found);
                    return std::nullopt;
                }
                if (found->second.loopback_peer != loopback_peer || (!loopback_peer && found->second.peer_address != peer_address))
                {
                    return std::nullopt;
                }
                found->second.last_used = now;
                found->second.serial = ++serial_;
                return found->second;
            }

            // Drops `id` when `principal_id` made it and it is still live.
            [[nodiscard]] bool drop(const std::string& id, std::int64_t principal_id)
            {
                const auto now = view_clock_now();
                const std::lock_guard<std::mutex> lock(mutex_);
                const auto found = views_.find(id);
                if (found == views_.end() || found->second.principal_id != principal_id)
                {
                    return false;
                }
                const bool live = !expired(found->second, now);
                views_.erase(found);
                return live;
            }

        private:
            // Idle (no served request for kContentViewIdleExpiry) or past the absolute lifetime
            // (counted from `created`, which nothing moves). The ONE expiry predicate: touch, drop,
            // create's sweep all use it.
            [[nodiscard]] static bool expired(const ContentView& view, std::chrono::steady_clock::time_point now)
            {
                return now - view.last_used >= kContentViewIdleExpiry || now - view.created >= kContentViewAbsoluteLifetime;
            }
            void drop_expired(std::chrono::steady_clock::time_point now)
            {
                std::erase_if(views_, [&](const auto& entry) { return expired(entry.second, now); });
            }

            std::mutex mutex_;
            std::unordered_map<std::string, ContentView> views_;
            std::uint64_t serial_ = 0;
        };

        // The type rows of /content-view/ only (ContentRoutes.hpp): added to the table above.
        struct ViewOnlyType
        {
            std::string_view extension;
            std::string_view media_type;
        };
        constexpr std::array kViewOnlyTypes{
            ViewOnlyType{"css", "text/css; charset=utf-8"},
            ViewOnlyType{"woff", "font/woff"},
            ViewOnlyType{"woff2", "font/woff2"},
            ViewOnlyType{"ttf", "font/ttf"},
            ViewOnlyType{"otf", "font/otf"},
            ViewOnlyType{"ico", "image/vnd.microsoft.icon"},
            ViewOnlyType{"xhtml", "application/xhtml+xml"},
        };

        struct ViewType
        {
            std::string media_type; // the Content-Type sent
            bool html = false;      // a page: answered only into a frame (Sec-Fetch-Dest: iframe)
            bool font = false;      // a CORS load: Access-Control-Allow-Origin: *
        };

        // `interactive`: the view's mode is Interactive, the only one with script rows.
        [[nodiscard]] std::optional<ViewType> view_type_for_path(const fs::path& path, bool interactive = false)
        {
            std::string extension = ascii_lower(kaarne::utf8_string(path.extension()));
            if (!extension.empty() && extension.front() == '.')
            {
                extension.erase(0, 1);
            }
            if (extension == "js" || extension == "mjs")
            {
                // A classic script a page of an Interactive view loads from its own folder. No CORS allowance:
                // a module script from the frame's opaque origin is a CORS load and stays refused.
                if (!interactive)
                {
                    return std::nullopt; // no script in Balanced
                }
                return ViewType{.media_type = "text/javascript; charset=utf-8", .html = false, .font = false};
            }
            if (extension.empty())
            {
                return std::nullopt;
            }
            for (const auto& row : kViewOnlyTypes)
            {
                if (row.extension == extension)
                {
                    const bool font = extension == "woff" || extension == "woff2" || extension == "ttf" || extension == "otf";
                    return ViewType{.media_type = std::string(row.media_type), .html = extension == "xhtml", .font = font};
                }
            }
            const ContentType* row = content_type_for_extension(extension);
            if (row == nullptr)
            {
                return std::nullopt;
            }
            std::string media_type(row->media_type);
            if (row->kind == ContentKind::Text)
            {
                media_type += "; charset=utf-8";
            }
            return ViewType{.media_type = std::move(media_type), .html = row->media_type == "text/html", .font = false};
        }

        // A Host header fit to stand in a CSP source: host[:port], an IPv6 literal in brackets.
        [[nodiscard]] bool plain_host(std::string_view host)
        {
            return !host.empty() && host.size() <= 255 && std::all_of(host.begin(), host.end(), [](char c) {
                return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '-' || c == ':' ||
                    c == '[' || c == ']';
            });
        }

        // The Balanced policy, <P> = `prefix`.
        [[nodiscard]] std::string balanced_view_policy(const std::string& prefix)
        {
            return "sandbox; default-src 'none'; form-action 'none'; base-uri 'none'; frame-ancestors 'self'; style-src " + prefix +
                " 'unsafe-inline'; img-src " + prefix + " data:; font-src " + prefix + "; media-src " + prefix;
        }
        // The same with no source at all: a request whose id or Host cannot stand in <P>.
        constexpr std::string_view kClosedViewPolicy = "sandbox; default-src 'none'; form-action 'none'; base-uri 'none'; frame-ancestors 'self'";

        // The Interactive policy, verbatim. Sent ONLY on
        // a served page (html / htm / xhtml, frame-only) of an Interactive view; every other answer of that view,
        // refusals included, keeps the Balanced policy (no script outside the frame; a refusal stays the identical 404).
        constexpr std::string_view kInteractivePolicyHead = "sandbox allow-scripts; default-src 'none'; form-action 'none'; base-uri 'none'; frame-ancestors 'self'";
        [[nodiscard]] std::string interactive_view_policy(const std::string& prefix)
        {
            return std::string(kInteractivePolicyHead) + "; script-src " + prefix + " 'unsafe-inline'; style-src " + prefix + " 'unsafe-inline'; img-src " +
                prefix + " data: blob:; font-src " + prefix + "; media-src " + prefix +
                "; connect-src 'none'; frame-src 'none'; child-src 'none'; worker-src 'none'; object-src 'none'; manifest-src 'none'";
        }

        constexpr std::string_view kViewModeBalanced = "balanced";
        constexpr std::string_view kViewModeInteractive = "interactive";

        void set_view_headers(httplib::Response& res, const std::string& policy)
        {
            res.set_header("Content-Security-Policy", policy);
            res.set_header("X-Content-Type-Options", "nosniff");
            res.set_header("Referrer-Policy", "no-referrer");
            res.set_header("Cache-Control", "private, no-store");
            res.set_header("X-DNS-Prefetch-Control", "off");
        }

        // Every byte outside RFC 3986's unreserved set, percent-encoded: the entry's name in `url`.
        [[nodiscard]] std::string percent_encode_segment(std::string_view text)
        {
            static constexpr char kHex[] = "0123456789ABCDEF";
            std::string out;
            for (const unsigned char c : text)
            {
                if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '.' || c == '_' || c == '~')
                {
                    out += static_cast<char>(c);
                    continue;
                }
                out += '%';
                out += kHex[c >> 4];
                out += kHex[c & 0xF];
            }
            return out;
        }

        // The <relative> of a /content-view/ request (already percent-decoded by httplib), checked
        // segment by segment before it is joined to the view's folder: no empty segment, no dot
        // segment (`..`, `.git`, `.env`), no backslash, no control character. Rules 1-3 run again
        // on the joined path; this only keeps a request from ever spelling its way out.
        [[nodiscard]] bool plain_relative(std::string_view relative)
        {
            if (relative.empty() || relative.size() > kContentPathMaxBytes)
            {
                return false;
            }
            std::size_t start = 0;
            while (start <= relative.size())
            {
                const std::size_t end = std::min(relative.find('/', start), relative.size());
                const std::string_view segment = relative.substr(start, end - start);
                if (segment.empty() || segment.front() == '.')
                {
                    return false;
                }
                for (const unsigned char c : segment)
                {
                    if (c < 0x20 || c == 0x7F || c == '\\')
                    {
                        return false;
                    }
                }
                start = end + 1;
            }
            return true;
        }

        // The bound principal as it is NOW: nullopt when it is gone or revoked.
        [[nodiscard]] std::expected<std::optional<Storage::AuthenticatedPrincipal>, Error> current_principal(
            Storage::Database& db, std::int64_t principal_id)
        {
            auto principals = Storage::list_principals(db);
            if (!principals)
            {
                return std::unexpected(principals.error());
            }
            for (const auto& row : *principals)
            {
                if (row.principal_id == principal_id)
                {
                    if (!row.revoked_at.empty())
                    {
                        return std::optional<Storage::AuthenticatedPrincipal>{};
                    }
                    return std::optional<Storage::AuthenticatedPrincipal>{Storage::AuthenticatedPrincipal{
                        .principal_id = row.principal_id, .slug = row.slug, .label = row.label, .is_admin = row.is_admin, .device = std::nullopt}};
                }
            }
            return std::optional<Storage::AuthenticatedPrincipal>{};
        }

        // Rule 5, then the file's bytes up to the cap; nullopt = the 404 (ignored, missing, not a
        // regular file, more than one hard link, over the cap, unreadable). Filesystem only.
        [[nodiscard]] std::optional<std::string> read_view_file(const ContentLocation& location)
        {
            try
            {
                if (file_withheld_by_git(location))
                {
                    return std::nullopt;
                }
                std::error_code ec;
                if (!fs::is_regular_file(location.resolved, ec) || ec)
                {
                    return std::nullopt;
                }
                // A hard link is not a reparse point (rule 3 cannot see it), and its bytes may be
                // those of a file outside the view's folder or every root. A file with more than one name is refused:
                // which of its names is the "real" one cannot be told. The view route only (the tokenless one).
                if (const std::uintmax_t links = fs::hard_link_count(location.resolved, ec); ec || links != 1)
                {
                    return std::nullopt;
                }
                const std::uint64_t size = fs::file_size(location.resolved, ec);
                if (ec || size > kContentBinaryMaxBytes)
                {
                    return std::nullopt;
                }
                std::ifstream file(location.resolved, std::ios::binary);
                if (!file.is_open())
                {
                    return std::nullopt;
                }
                std::string bytes(static_cast<std::size_t>(size), '\0');
                file.read(bytes.data(), static_cast<std::streamsize>(bytes.size()));
                bytes.resize(static_cast<std::size_t>(std::max<std::streamsize>(file.gcount(), 0)));
                return bytes;
            }
            catch (const std::exception&)
            {
                return std::nullopt;
            }
        }

        // POST /api/content/views: may `location` (rules 1-4 passed) be a view's entry? Rule 5, a
        // regular file, an html / htm / xhtml row. Filesystem only.
        enum class ViewEntry
        {
            Missing,
            NotAPage,
            Page,
        };
        [[nodiscard]] ViewEntry view_entry(const ContentLocation& location)
        {
            try
            {
                if (location.relative.empty() || file_withheld_by_git(location))
                {
                    return ViewEntry::Missing;
                }
                std::error_code ec;
                if (!fs::is_regular_file(location.resolved, ec) || ec)
                {
                    return ViewEntry::Missing;
                }
                const auto type = view_type_for_path(location.resolved);
                return type && type->html ? ViewEntry::Page : ViewEntry::NotAPage;
            }
            catch (const std::exception&)
            {
                return ViewEntry::Missing;
            }
        }

        // A /content-view/ path split into its id segment and the <relative> after it.
        struct ViewTarget
        {
            std::string id;
            std::string relative;
        };
        [[nodiscard]] ViewTarget split_view_target(std::string_view path)
        {
            std::string_view rest(path);
            rest.remove_prefix(std::min(rest.size(), kContentViewPrefix.size())); // callers guarantee the prefix
            const std::size_t slash = rest.find('/');
            return ViewTarget{
                .id = std::string(rest.substr(0, slash)),
                .relative = std::string(slash == std::string_view::npos ? std::string_view{} : rest.substr(slash + 1)),
            };
        }

        // The Content-Security-Policy of a /content-view/ answer: <P> from `id`, the request's Host and
        // `scheme`, or the closed policy when the id or the Host cannot stand in a source.
        [[nodiscard]] std::string view_policy_for(const httplib::Request& req, const std::string& id, const std::string& scheme)
        {
            const std::string request_host = req.get_header_value("Host");
            return is_view_id(id) && plain_host(request_host) ? balanced_view_policy(scheme + "://" + request_host + "/content-view/" + id + "/")
                                                              : std::string(kClosedViewPolicy);
        }

        // GET /content-view/<viewId>/<relative>, under host.locked (dispatch_mutex_ held). The header
        // set goes on first, so every answer below -- a refusal, a 500, a page -- carries it.
        void serve_content_view(const ContentRouteHost& host, ContentViewRegistry& views, const httplib::Request& req, httplib::Response& res)
        {
            const auto [id, relative] = split_view_target(req.path); // the route's pattern guarantees the prefix
            const bool id_well_formed = is_view_id(id);

            std::optional<ContentView> view;
            if (id_well_formed && req.method == "GET")
            {
                // The socket's peer address (never a header), read before the registry's
                // leaf mutex; touch derives the class from it and compares a network view's address.
                view = views.touch(id, host.peer_address(req));
            }
            const bool host_fits = plain_host(req.get_header_value("Host"));
            set_view_headers(res, view_policy_for(req, id, view ? view->scheme : "http"));
            // A served answer always carries the full Balanced policy, so a Host that cannot stand in
            // <P> is refused like everything else.
            if (!view || !host_fits || !plain_relative(relative))
            {
                write_no_such_content(res); // wrong method, malformed / unknown / expired id, a peer of the other class, a bad Host or relative
                return;
            }
            try
            {
                auto principal = current_principal(host.db(), view->principal_id);
                if (!principal)
                {
                    write_content_error(res, 500, "internal", principal.error().message);
                    return;
                }
                if (!principal->has_value())
                {
                    write_no_such_content(res);
                    return;
                }
                auto location = admit_content_path(host, **principal, view->folder + "/" + relative);
                if (!location)
                {
                    write_content_error(res, 500, "internal", location.error().message);
                    return;
                }
                // The view's folder and below, judged on the resolved path.
                if (!location->has_value() || !compare_key((*location)->resolved).starts_with(view->folder_key + "/"))
                {
                    write_no_such_content(res);
                    return;
                }
                const bool interactive = view->mode == kViewModeInteractive;
                const auto type = view_type_for_path((*location)->resolved, interactive);
                if (!type || (type->html && req.get_header_value("Sec-Fetch-Dest") != "iframe"))
                {
                    write_no_such_content(res);
                    return;
                }
                std::optional<std::string> bytes;
                host.slow_io([&] { bytes = read_view_file(**location); });
                if (!bytes)
                {
                    write_no_such_content(res);
                    return;
                }
                if (type->font)
                {
                    res.set_header("Access-Control-Allow-Origin", "*");
                }
                if (interactive && type->html)
                {
                    // The one answer that may run a script: replaces the Balanced policy set above (httplib's
                    // headers are a multimap, so set_header alone would send two policies). host_fits held above.
                    res.headers.erase("Content-Security-Policy");
                    res.set_header("Content-Security-Policy",
                        interactive_view_policy(view->scheme + "://" + req.get_header_value("Host") + "/content-view/" + id + "/"));
                }
                res.status = 200;
                res.set_content(std::move(*bytes), type->media_type);
            }
            catch (const std::exception&)
            {
                write_no_such_content(res);
            }
        }
    } // namespace

    const ContentType* content_type_for_extension(std::string_view extension)
    {
        if (!extension.empty() && extension.front() == '.')
        {
            extension.remove_prefix(1);
        }
        const std::string lowered = ascii_lower(extension);
        for (const auto& row : kContentTypes)
        {
            if (row.extension == lowered)
            {
                return &row;
            }
        }
        return nullptr;
    }

    const ContentType* content_type_for_path(const std::filesystem::path& path)
    {
        return content_type_for_extension(kaarne::utf8_string(path.extension()));
    }

    std::string safe_attachment_content_type(std::string_view media_type)
    {
        const std::string lowered = ascii_lower(media_type);
        for (const auto& row : kContentTypes)
        {
            if (row.attachment_safe && row.media_type == lowered)
            {
                return row.kind == ContentKind::Text ? lowered + "; charset=utf-8" : lowered;
            }
        }
        return "application/octet-stream";
    }

    std::string attachment_disposition(std::string_view name, bool inline_ok)
    {
        std::string ascii;
        std::string encoded;
        for (const unsigned char c : name)
        {
            const bool plain = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '-' || c == '_';
            if (plain)
            {
                encoded += static_cast<char>(c);
                ascii += static_cast<char>(c);
                continue;
            }
            static constexpr char kHex[] = "0123456789ABCDEF";
            encoded += '%';
            encoded += kHex[c >> 4];
            encoded += kHex[c & 0xF];
            ascii += '_';
        }
        if (ascii.empty())
        {
            ascii = "attachment";
        }
        return std::string(inline_ok ? "inline" : "attachment") + "; filename=\"" + ascii + "\"; filename*=UTF-8''" + encoded;
    }

    std::filesystem::path content_evidence_root()
    {
        return Orchestrator::build_root() / "evidence";
    }

    std::filesystem::path content_build_log_root()
    {
        // ToolsBuild.cpp's build_job_log_dir: build_root()/jobs/<repo-slug>/<branch-slug>/<jobId>.log,
        // the browser job's <jobId>-screenshots folder beside it.
        return Orchestrator::build_root() / "jobs";
    }

    std::optional<ContentLocation> locate_content_path(std::string_view raw_path, const std::vector<ContentRoot>& roots)
    {
        try
        {
            const auto request = screened_request_path(raw_path);
            if (!request)
            {
                return std::nullopt;
            }
            std::error_code ec;
            const fs::path resolved = fs::weakly_canonical(*request, ec);
            if (ec)
            {
                return std::nullopt;
            }
            const std::string resolved_key = compare_key(resolved);

            // Rule 2: the deepest root that contains the resolved path.
            const ContentRoot* best = nullptr;
            fs::path best_canonical;
            std::size_t best_length = 0;
            for (const auto& root : roots)
            {
                if (root.path.empty() || !root.path.is_absolute())
                {
                    continue;
                }
                std::error_code root_ec;
                const fs::path canonical_root = fs::weakly_canonical(root.path, root_ec);
                if (root_ec || !fs::is_directory(canonical_root, root_ec) || root_ec)
                {
                    continue; // a root that is not on this machine serves nothing
                }
                const std::string root_key = compare_key(canonical_root);
                if (root_key != resolved_key && !Orchestrator::resolves_under(root.path, *request))
                {
                    continue;
                }
                if (best == nullptr || root_key.size() > best_length)
                {
                    best = &root;
                    best_canonical = canonical_root;
                    best_length = root_key.size();
                }
            }
            if (best == nullptr)
            {
                return std::nullopt;
            }

            // Rule 3: nothing hidden and no reparse point below the root.
            ContentLocation location;
            location.kind = best->kind;
            location.repo_id = best->repo_id;
            location.stored_root = best->stored_root;
            location.root = best_canonical;
            location.resolved = resolved;
            if (compare_key(best_canonical) != resolved_key)
            {
                const fs::path relative = resolved.lexically_relative(best_canonical);
                if (relative.empty())
                {
                    return std::nullopt;
                }
                for (const auto& part : relative)
                {
                    const std::string name = kaarne::utf8_string(part);
                    if (name.empty() || name.front() == '.')
                    {
                        return std::nullopt; // covers a `..` the two canonical forms should never produce
                    }
                    if (location.first_segment.empty())
                    {
                        location.first_segment = name;
                    }
                    else
                    {
                        location.relative += '/';
                    }
                    location.relative += name;
                }
            }
            if (!reparse_free_below_root(*request, best->path, best_canonical))
            {
                return std::nullopt;
            }
            return location;
        }
        catch (const std::exception&)
        {
            return std::nullopt; // a path the platform cannot even convert is not servable
        }
    }

    std::expected<bool, Error> evidence_folder_readable(
        Storage::Database& db, const Storage::AuthenticatedPrincipal& principal, std::string_view folder)
    {
        if (principal.is_admin)
        {
            return true;
        }
        if (folder.empty())
        {
            return false; // the evidence root itself lists every task's folder
        }
        auto workspace_id = Storage::find_work_entity_workspace_id(db, "task", folder);
        if (!workspace_id)
        {
            return std::unexpected(workspace_id.error());
        }
        if (!workspace_id->has_value())
        {
            return false; // not a task id
        }
        auto role = Storage::membership_role(db, **workspace_id, principal.principal_id);
        if (!role)
        {
            return std::unexpected(role.error());
        }
        return role->has_value(); // any granted role: Viewer is the lowest
    }

    std::chrono::seconds exchange_content_view_clock_offset_for_test(std::chrono::seconds offset)
    {
        return std::chrono::seconds(g_view_clock_offset_seconds.exchange(offset.count()));
    }

    // ---- resolve (ContentRoutes.hpp "RESOLVE") ---------------------
    namespace
    {
        // The files of one repo root a bare `[[Name]]` may mean: every file of a served type below the root, relative
        // and '/'-separated, name-sorted. Dot entries and reparse points are not walked (rule 3); git's ignore rules are
        // NOT applied here (one `git check-ignore` call over the few candidates a target names does that, as for /file).
        struct ResolveWalk
        {
            std::vector<std::string> files;
            bool truncated = false; // the walk hit kContentResolveWalkMaxEntries or kContentResolveWalkMaxDepth
        };

        [[nodiscard]] ResolveWalk walk_root_files(const fs::path& root)
        {
            ResolveWalk out;
            struct Pending
            {
                fs::path dir;
                std::string relative; // '/'-terminated unless empty
                int depth = 0;
            };
            std::vector<Pending> stack;
            stack.push_back(Pending{root, {}, 0});
            std::size_t visited = 0;
            try
            {
                while (!stack.empty())
                {
                    Pending here = std::move(stack.back());
                    stack.pop_back();
                    std::error_code ec;
                    fs::directory_iterator it(here.dir, fs::directory_options::skip_permission_denied, ec);
                    if (ec)
                    {
                        continue;
                    }
                    for (; it != fs::directory_iterator(); it.increment(ec))
                    {
                        if (ec)
                        {
                            break;
                        }
                        if (++visited > kContentResolveWalkMaxEntries)
                        {
                            out.truncated = true;
                            std::sort(out.files.begin(), out.files.end());
                            return out;
                        }
                        const fs::path entry_path = it->path();
                        const std::string name = kaarne::utf8_string(entry_path.filename());
                        if (name.empty() || name.front() == '.' || Orchestrator::is_reparse_point(entry_path))
                        {
                            continue;
                        }
                        std::error_code status_ec;
                        const fs::file_status status = it->status(status_ec);
                        if (status_ec)
                        {
                            continue;
                        }
                        if (fs::is_directory(status))
                        {
                            if (here.depth + 1 > kContentResolveWalkMaxDepth)
                            {
                                out.truncated = true;
                                continue;
                            }
                            stack.push_back(Pending{entry_path, here.relative + name + "/", here.depth + 1});
                        }
                        else if (fs::is_regular_file(status) && content_type_for_path(entry_path) != nullptr)
                        {
                            out.files.push_back(here.relative + name);
                        }
                    }
                }
            }
            catch (const std::exception&)
            {
                out.truncated = true; // a name the platform cannot convert: what was read stands, and is said to be partial
            }
            std::sort(out.files.begin(), out.files.end());
            return out;
        }

        // Per root, kept kContentResolveWalkTtl: a note with twenty links walks the tree once, an edit shows up within
        // seconds. Memory only; the mutex is a leaf (nothing is called under it but the map). Its clock is the views'.
        class ResolveWalkCache
        {
        public:
            [[nodiscard]] std::shared_ptr<const ResolveWalk> find(const std::string& key)
            {
                const auto now = view_clock_now();
                const std::lock_guard<std::mutex> lock(mutex_);
                const auto found = entries_.find(key);
                if (found == entries_.end() || now - found->second.at >= kContentResolveWalkTtl)
                {
                    return nullptr;
                }
                return found->second.walk;
            }
            void put(const std::string& key, std::shared_ptr<const ResolveWalk> walk)
            {
                const auto now = view_clock_now();
                const std::lock_guard<std::mutex> lock(mutex_);
                std::erase_if(entries_, [&](const auto& entry) { return now - entry.second.at >= kContentResolveWalkTtl; });
                if (entries_.size() >= kContentResolveWalkCacheRoots)
                {
                    entries_.clear(); // a handful of roots at most: dropping all is simpler than ranking them
                }
                entries_[key] = Entry{now, std::move(walk)};
            }

        private:
            struct Entry
            {
                std::chrono::steady_clock::time_point at{};
                std::shared_ptr<const ResolveWalk> walk;
            };
            std::mutex mutex_;
            std::unordered_map<std::string, Entry> entries_;
        };

        // A target as a note spells it, '/'-separated, no leading or trailing '/', or nullopt when it can name no file
        // (empty, too long, a control character, a ':' -- a drive or a stream --, nothing left of it).
        [[nodiscard]] std::optional<std::string> clean_resolve_target(std::string_view raw)
        {
            if (raw.size() > kContentResolveTargetMaxBytes)
            {
                return std::nullopt;
            }
            std::string text;
            for (const char c : raw)
            {
                const unsigned char u = static_cast<unsigned char>(c);
                if (u < 0x20 || u == 0x7F || c == ':')
                {
                    return std::nullopt;
                }
                text += c == '\\' ? '/' : c;
            }
            const std::size_t first = text.find_first_not_of("/ \t");
            const std::size_t last = text.find_last_not_of("/ \t");
            if (first == std::string::npos)
            {
                return std::nullopt;
            }
            return text.substr(first, last - first + 1);
        }

        // `Name` is a note (Name.md first), `Name.png` is the file it says: a target whose extension is not one the
        // type table serves tries `<target>.md`, then the target itself.
        [[nodiscard]] std::vector<std::string> resolve_variants(const std::string& cleaned)
        {
            if (content_type_for_path(kaarne::path_from_utf8(cleaned)) != nullptr)
            {
                return {cleaned};
            }
            return {cleaned + ".md", cleaned};
        }

        // The spelling a caller of /file and /dir uses for a located file: a repo's own stored root plus the path below it.
        [[nodiscard]] std::string resolve_spelling(const ContentLocation& location)
        {
            if (location.kind != ContentRootKind::Repo)
            {
                return wire_path(location.resolved);
            }
            std::string root = location.stored_root;
            std::replace(root.begin(), root.end(), '\\', '/');
            while (root.size() > 1 && root.back() == '/')
            {
                root.pop_back();
            }
            return location.relative.empty() ? root : root + "/" + location.relative;
        }

        // Of `raw_paths`, the ones the caller may read as a FILE: rules 1-4 and 3b, an existing regular file of a served
        // type, and (rule 5) one `git check-ignore` per git root over every survivor. Index-aligned; nullopt = not
        // servable, whatever the reason (never said). Storage with dispatch_mutex_ held, the filesystem and git in slow_io.
        [[nodiscard]] std::expected<std::vector<std::optional<ContentLocation>>, Error> servable_files(
            const ContentRouteHost& host, const Storage::AuthenticatedPrincipal& principal, const CallerRepos& repos,
            const std::vector<std::string>& raw_paths)
        {
            std::vector<std::optional<ContentLocation>> located(raw_paths.size());
            if (raw_paths.empty())
            {
                return located;
            }
            host.slow_io([&] {
                const std::vector<ContentRoot> roots = all_roots(repos.roots);
                for (std::size_t i = 0; i < raw_paths.size(); ++i)
                {
                    auto location = locate_content_path(raw_paths[i], roots);
                    if (!location || is_denied_repo_file(*location))
                    {
                        continue;
                    }
                    std::error_code ec;
                    if (!fs::is_regular_file(location->resolved, ec) || ec || content_type_for_path(location->resolved) == nullptr)
                    {
                        continue;
                    }
                    located[i] = std::move(location);
                }
            });
            for (auto& slot : located)
            {
                if (!slot)
                {
                    continue;
                }
                auto readable = content_location_readable(host.db(), principal, *slot, repos.visible);
                if (!readable)
                {
                    return std::unexpected(readable.error());
                }
                if (!*readable)
                {
                    slot.reset();
                }
            }
            host.slow_io([&] {
                std::map<std::string, std::vector<std::size_t>> by_root; // compare_key(root) -> indices
                for (std::size_t i = 0; i < located.size(); ++i)
                {
                    if (located[i])
                    {
                        by_root[compare_key(located[i]->root)].push_back(i);
                    }
                }
                for (const auto& [key, indices] : by_root)
                {
                    const ContentLocation first = *located[indices.front()];
                    const GitTree tree = git_tree_of(first);
                    if (tree == GitTree::None)
                    {
                        continue;
                    }
                    std::vector<std::string> relatives;
                    std::unordered_map<std::string, std::size_t> asked;
                    for (const std::size_t i : indices)
                    {
                        if (asked.emplace(located[i]->relative, relatives.size()).second)
                        {
                            relatives.push_back(located[i]->relative);
                        }
                    }
                    const auto ignored = git_ignored_below_root(first, tree, relatives);
                    for (const std::size_t i : indices)
                    {
                        if (!ignored || (*ignored)[asked.at(located[i]->relative)])
                        {
                            located[i].reset(); // ignored, or git gave no clean answer: fail closed
                        }
                    }
                }
            });
            return located;
        }

        enum class ResolveVia
        {
            Root,
            Document,
            Name,
        };
        [[nodiscard]] std::string_view resolve_via_name(ResolveVia via)
        {
            switch (via)
            {
            case ResolveVia::Root: return "root";
            case ResolveVia::Document: return "document";
            case ResolveVia::Name: return "name";
            }
            return "name";
        }

        struct ResolveAnswer
        {
            bool settled = false;
            ResolveVia via = ResolveVia::Root;
            std::vector<std::string> paths; // one = found; more = ambiguous
        };

        struct ResolveTarget
        {
            std::string original;
            std::vector<std::string> variants; // empty: names no file -> none
            ResolveAnswer answer;
        };

        // One step over every target still open: `candidates_of(variant)` lists the raw paths that variant may be.
        // The first variant with a servable file decides the target (one = found, several = ambiguous).
        template <class CandidatesOf>
        [[nodiscard]] std::optional<Error> resolve_step(
            const ContentRouteHost& host, const Storage::AuthenticatedPrincipal& principal, const CallerRepos& repos, std::vector<ResolveTarget>& targets,
            ResolveVia via, CandidatesOf candidates_of)
        {
            struct Slot
            {
                std::size_t target = 0;
                std::size_t first = 0;
                std::size_t count = 0;
            };
            std::vector<Slot> slots;
            std::vector<std::string> flat;
            for (std::size_t t = 0; t < targets.size(); ++t)
            {
                if (targets[t].answer.settled)
                {
                    continue;
                }
                for (const std::string& variant : targets[t].variants)
                {
                    std::vector<std::string> raw = candidates_of(variant);
                    slots.push_back(Slot{t, flat.size(), raw.size()});
                    flat.insert(flat.end(), std::make_move_iterator(raw.begin()), std::make_move_iterator(raw.end()));
                }
            }
            auto served = servable_files(host, principal, repos, flat);
            if (!served)
            {
                return served.error();
            }
            for (const Slot& slot : slots)
            {
                ResolveTarget& target = targets[slot.target];
                if (target.answer.settled)
                {
                    continue; // an earlier variant of this target decided
                }
                std::vector<std::string> hits;
                std::unordered_set<std::string> seen;
                for (std::size_t i = slot.first; i < slot.first + slot.count; ++i)
                {
                    if ((*served)[i] && seen.insert(compare_key((*served)[i]->resolved)).second)
                    {
                        hits.push_back(resolve_spelling(*(*served)[i]));
                    }
                }
                if (hits.empty())
                {
                    continue;
                }
                std::sort(hits.begin(), hits.end());
                if (hits.size() > kContentResolveMaxCandidates)
                {
                    hits.resize(kContentResolveMaxCandidates);
                }
                target.answer = ResolveAnswer{true, via, std::move(hits)};
            }
            return std::nullopt;
        }
    } // namespace

    ContentHttpHandler register_content_routes(RouteRecorder& http, ContentRouteHost host_value)
    {
        const auto host = std::make_shared<const ContentRouteHost>(std::move(host_value));

        http.Get(
            "/api/content/roots",
            host->authed([host](const Storage::AuthenticatedPrincipal& principal, const httplib::Request&, httplib::Response& res) {
                auto repos = caller_repos(host->db(), principal);
                if (!repos)
                {
                    write_content_error(res, 500, "internal", repos.error().message);
                    return;
                }
                // The evidence root is something this caller may read when at least one of its
                // folders can be: an admin, or a member of any workspace.
                bool evidence = principal.is_admin;
                if (!evidence)
                {
                    auto role = Storage::highest_role(host->db(), principal.principal_id);
                    if (!role)
                    {
                        write_content_error(res, 500, "internal", role.error().message);
                        return;
                    }
                    evidence = role->has_value();
                }
                std::string evidence_root;
                std::string build_log_root;
                host->slow_io([&] {
                    evidence_root = wire_path(content_evidence_root());
                    build_log_root = wire_path(content_build_log_root());
                });
                nlohmann::json repo_rows = nlohmann::json::array();
                for (const auto& root : repos->roots)
                {
                    repo_rows.push_back(nlohmann::json{{"repoId", root.repo_id}, {"localRoot", root.stored_root}});
                }
                res.set_content(
                    dump_json(nlohmann::json{
                        {"evidence", evidence ? nlohmann::json(evidence_root) : nlohmann::json(nullptr)},
                        {"buildLogs", nlohmann::json::array({build_log_root})},
                        {"repos", std::move(repo_rows)},
                    }),
                    "application/json");
            }));

        http.Get(
            "/api/content/file",
            host->authed([host](const Storage::AuthenticatedPrincipal& principal, const httplib::Request& req, httplib::Response& res) {
                std::optional<std::uint64_t> since;
                std::optional<std::uint64_t> max_bytes;
                if (!parse_optional_uint(req, "since", since) || !parse_optional_uint(req, "maxBytes", max_bytes))
                {
                    write_content_error(res, 400, "bad_request", "`since` and `maxBytes` must be non-negative integers.");
                    return;
                }
                if (!req.has_param("path"))
                {
                    write_content_error(res, 400, "bad_request", "Pass ?path=<absolute path>.");
                    return;
                }
                const auto location = admitted_location(*host, principal, req, res);
                if (!location)
                {
                    return;
                }
                const std::size_t range_bytes = static_cast<std::size_t>(std::clamp<std::uint64_t>(
                    max_bytes.value_or(Tools::kBuildLogRangeMaxBytes), kContentTextMinBytes, Tools::kBuildLogRangeMaxBytes));
                FileRead read;
                host->slow_io([&] { read = read_content_file(*location, since.value_or(0), range_bytes); });
                switch (read.outcome)
                {
                case FileRead::Outcome::Missing: write_no_such_content(res); return;
                case FileRead::Outcome::Unsupported:
                    write_content_error(res, 415, "unsupported_type", "Kaarne does not serve this file type.", nlohmann::json{{"size", read.size}});
                    return;
                case FileRead::Outcome::TooLarge:
                    write_content_error(res, 413, "too_large",
                        "The file is larger than the " + std::to_string(kContentBinaryMaxBytes / (1024 * 1024)) + " MB limit for a file served whole.",
                        nlohmann::json{{"size", read.size}, {"maxBytes", kContentBinaryMaxBytes}});
                    return;
                case FileRead::Outcome::Text:
                case FileRead::Outcome::Binary: break;
                }
                res.set_header("Content-Disposition", attachment_disposition(read.name, read.type->inline_ok));
                res.set_header("X-Content-Type-Options", "nosniff");
                res.set_header("Content-Security-Policy", "sandbox; default-src 'none'");
                // Never stored -- "no-cache" let every engine keep a page's source (the viewer's
                // own read of it) in its disk cache; a ranged read gains nothing from revalidation.
                res.set_header("Cache-Control", "private, no-store");
                if (read.outcome == FileRead::Outcome::Text)
                {
                    res.set_content(
                        dump_json(nlohmann::json{
                            {"since", read.range.since},
                            {"next", read.range.next},
                            {"size", read.range.size},
                            {"text", read.range.text},
                            {"done", read.range.next >= read.range.size},
                            {"mediaType", read.type->media_type},
                        }),
                        "application/json");
                    return;
                }
                res.set_content(std::move(read.bytes), std::string(read.type->media_type));
            }));

        http.Get(
            "/api/content/dir",
            host->authed([host](const Storage::AuthenticatedPrincipal& principal, const httplib::Request& req, httplib::Response& res) {
                if (!req.has_param("path"))
                {
                    write_content_error(res, 400, "bad_request", "Pass ?path=<absolute path>.");
                    return;
                }
                const auto location = admitted_location(*host, principal, req, res);
                if (!location)
                {
                    return;
                }
                DirRead listing;
                host->slow_io([&] { listing = read_content_dir(*location); });
                if (!listing.found)
                {
                    write_no_such_content(res);
                    return;
                }
                res.set_header("X-Content-Type-Options", "nosniff");
                res.set_header("Cache-Control", "private, no-cache");
                res.set_content(dump_json(nlohmann::json{{"entries", std::move(listing.entries)}, {"truncated", listing.truncated}}), "application/json");
            }));

        // ---- resolve (ContentRoutes.hpp "RESOLVE") -----------------------------------
        const auto walks = std::make_shared<ResolveWalkCache>();

        http.Post(
            "/api/content/resolve",
            host->authed([host, walks](const Storage::AuthenticatedPrincipal& principal, const httplib::Request& req, httplib::Response& res) {
                const nlohmann::json body = nlohmann::json::parse(req.body, nullptr, /*allow_exceptions=*/false);
                if (!body.is_object() || !body.contains("from") || !body["from"].is_string() || !body.contains("targets") || !body["targets"].is_array() ||
                    body["targets"].size() > kContentResolveMaxTargets ||
                    !std::all_of(body["targets"].begin(), body["targets"].end(), [](const nlohmann::json& t) { return t.is_string(); }))
                {
                    write_content_error(res, 400, "bad_request",
                        "Pass {\"from\": <absolute path of the document>, \"targets\": [at most " + std::to_string(kContentResolveMaxTargets) + " names]}.");
                    return;
                }
                auto repos = caller_repos(host->db(), principal);
                if (!repos)
                {
                    write_content_error(res, 500, "internal", repos.error().message);
                    return;
                }
                // The document is read as /file would read it: every refusal is the one content 404.
                auto document = servable_files(*host, principal, *repos, {body["from"].get<std::string>()});
                if (!document)
                {
                    write_content_error(res, 500, "internal", document.error().message);
                    return;
                }
                if (!document->front())
                {
                    write_no_such_content(res);
                    return;
                }
                const ContentLocation from = std::move(*document->front());
                const fs::path root = from.root;
                const fs::path folder = from.resolved.parent_path();

                std::vector<ResolveTarget> targets;
                for (const auto& raw : body["targets"])
                {
                    ResolveTarget target;
                    target.original = raw.get<std::string>();
                    if (const auto cleaned = clean_resolve_target(target.original))
                    {
                        target.variants = resolve_variants(*cleaned);
                    }
                    targets.push_back(std::move(target));
                }

                // 1. the path from the repo root; 2. the path relative to the document.
                for (const ResolveVia via : {ResolveVia::Root, ResolveVia::Document})
                {
                    const fs::path& base = via == ResolveVia::Root ? root : folder;
                    if (auto failed = resolve_step(*host, principal, *repos, targets, via, [&](const std::string& variant) {
                            return std::vector<std::string>{wire_path((base / kaarne::path_from_utf8(variant)).lexically_normal())};
                        }))
                    {
                        write_content_error(res, 500, "internal", failed->message);
                        return;
                    }
                }
                // 3. a unique file name anywhere under the root: the bounded walk, cached briefly. Only for targets still open.
                bool walk_truncated = false;
                const bool any_open = std::any_of(targets.begin(), targets.end(), [](const ResolveTarget& t) { return !t.answer.settled && !t.variants.empty(); });
                if (any_open)
                {
                    std::shared_ptr<const ResolveWalk> walk;
                    host->slow_io([&] {
                        const std::string key = compare_key(root);
                        walk = walks->find(key);
                        if (!walk)
                        {
                            walk = std::make_shared<const ResolveWalk>(walk_root_files(root));
                            walks->put(key, walk);
                        }
                    });
                    walk_truncated = walk->truncated;
                    const std::string root_text = wire_path(root);
                    if (auto failed = resolve_step(*host, principal, *repos, targets, ResolveVia::Name, [&](const std::string& variant) {
                            std::vector<std::string> raw;
                            const std::string wanted = ascii_lower(wire_path(kaarne::path_from_utf8(variant)));
                            if (wanted.empty() || wanted.starts_with("..") || wanted.find("/..") != std::string::npos)
                            {
                                return raw; // a name that climbs is a path from the document, not a file name
                            }
                            const std::string suffix = "/" + wanted;
                            for (const std::string& file : walk->files)
                            {
                                if (raw.size() >= kContentResolveMaxExamined)
                                {
                                    break;
                                }
                                const std::string lowered = ascii_lower(file);
                                if (lowered == wanted || lowered.ends_with(suffix))
                                {
                                    raw.push_back(root_text + "/" + file);
                                }
                            }
                            return raw;
                        }))
                    {
                        write_content_error(res, 500, "internal", failed->message);
                        return;
                    }
                }

                nlohmann::json results = nlohmann::json::array();
                for (const ResolveTarget& target : targets)
                {
                    nlohmann::json row{{"target", target.original}};
                    if (!target.answer.settled)
                    {
                        row["status"] = "none";
                    }
                    else if (target.answer.paths.size() == 1)
                    {
                        row["status"] = "found";
                        row["path"] = target.answer.paths.front();
                        row["via"] = resolve_via_name(target.answer.via);
                    }
                    else
                    {
                        row["status"] = "ambiguous";
                        row["candidates"] = target.answer.paths;
                    }
                    results.push_back(std::move(row));
                }
                res.set_header("X-Content-Type-Options", "nosniff");
                res.set_header("Cache-Control", "private, no-store");
                res.set_content(dump_json(nlohmann::json{{"results", std::move(results)}, {"walkTruncated", walk_truncated}}), "application/json");
            }));

        // ---- views (ContentRoutes.hpp "VIEWS") ----------------------------------
        const auto views = std::make_shared<ContentViewRegistry>();

        http.Post(
            "/api/content/views",
            host->authed([host, views](const Storage::AuthenticatedPrincipal& principal, const httplib::Request& req, httplib::Response& res) {
                // A view is bound to its maker's peer class (and, from the network, address);
                // a peer whose address cannot be read has neither, so it makes no view. First, before any other work.
                const std::string peer = host->peer_address(req);
                const ContentPeerClass peer_class = content_peer_class(peer);
                if (peer_class == ContentPeerClass::Unknown)
                {
                    write_content_error(res, 403, "forbidden", "This connection's peer address cannot be read, so no view can be bound to it.");
                    return;
                }
                const nlohmann::json body = nlohmann::json::parse(req.body, nullptr, /*allow_exceptions=*/false);
                if (!body.is_object() || !body.contains("path") || !body["path"].is_string() || !body.contains("mode") || !body["mode"].is_string())
                {
                    write_content_error(res, 400, "bad_request", "Pass {\"path\": <absolute path of an html file>, \"mode\": \"balanced\" | \"interactive\"}.");
                    return;
                }
                const std::string mode = body["mode"].get<std::string>();
                if (mode != kViewModeBalanced && mode != kViewModeInteractive)
                {
                    write_content_error(res, 400, "bad_request", "`mode` must be \"balanced\" or \"interactive\".");
                    return;
                }
                const auto location = admitted_location(*host, principal, body["path"].get<std::string>(), res);
                if (!location)
                {
                    return;
                }
                ViewEntry entry = ViewEntry::Missing;
                host->slow_io([&] { entry = view_entry(*location); });
                if (entry == ViewEntry::Missing)
                {
                    write_no_such_content(res);
                    return;
                }
                if (entry == ViewEntry::NotAPage)
                {
                    write_content_error(res, 415, "unsupported_type", "Only an html, htm or xhtml file can be viewed.");
                    return;
                }
                // The scheme the dashboard reached the daemon with: the pre-routing Origin check has
                // already pinned a present Origin to http(s)://<Host>.
                const std::string request_host = req.get_header_value("Host");
                const std::string scheme = !request_host.empty() && req.get_header_value("Origin") == "https://" + request_host ? "https" : "http";
                const fs::path folder = location->resolved.parent_path();
                const std::string folder_text = wire_path(folder);
                const bool loopback_peer = peer_class == ContentPeerClass::Loopback;
                const std::string id = views->create(ContentView{
                    .principal_id = principal.principal_id,
                    .folder = folder_text,
                    .folder_key = compare_key(folder),
                    .mode = mode,
                    .scheme = scheme,
                    .loopback_peer = loopback_peer,                       // Only this class is ever served
                    .peer_address = loopback_peer ? std::string() : peer, // and from the network, only this peer
                });
                const auto made_at = std::chrono::system_clock::now() + std::chrono::seconds(g_view_clock_offset_seconds.load());
                const auto expires_at = made_at + kContentViewIdleExpiry;
                const auto ends_at = made_at + kContentViewAbsoluteLifetime;
                res.set_header("Cache-Control", "no-store");
                res.set_content(dump_json(nlohmann::json{
                                    {"viewId", id},
                                    {"url", "/content-view/" + id + "/" + percent_encode_segment(kaarne::utf8_string(location->resolved.filename()))},
                                    {"expiresAt", Platform::utc_iso8601(std::chrono::time_point_cast<std::chrono::system_clock::duration>(expires_at))},
                                    {"endsAt", Platform::utc_iso8601(std::chrono::time_point_cast<std::chrono::system_clock::duration>(ends_at))},
                                    {"mode", mode},
                                }),
                    "application/json");
            }));

        http.Delete(
            "/api/content/views",
            host->authed([views](const Storage::AuthenticatedPrincipal& principal, const httplib::Request& req, httplib::Response& res) {
                std::string id = req.get_param_value("viewId");
                if (id.empty() && !req.body.empty())
                {
                    const nlohmann::json body = nlohmann::json::parse(req.body, nullptr, /*allow_exceptions=*/false);
                    if (body.is_object() && body.contains("viewId") && body["viewId"].is_string())
                    {
                        id = body["viewId"].get<std::string>();
                    }
                }
                if (!is_view_id(id) || !views->drop(id, principal.principal_id))
                {
                    write_no_such_content(res);
                    return;
                }
                res.status = 204;
            }));

        // GET only: every other method, HEAD and a GET carrying a body never get here --
        // the daemon's pre-routing hook answers them (content_view_refused_before_body) before httplib
        // reads their body. The remaining GETs are not a registered route either
        // -- httplib consults the static mount at "/" before any route, so a file under
        // <web root>/content-view/ would be served in the route's place. The same pre-routing hook hands
        // every GET whose path starts with kContentViewPrefix to this handler instead (Server::
        // content_view_handler_), and the mount is never reached for that prefix.
        return host->locked([host, views](const httplib::Request& req, httplib::Response& res) {
            serve_content_view(*host, *views, req, res);
        });
    }

    namespace
    {
        // a.b.c.d, each part 1-3 decimal digits and at most 255.
        [[nodiscard]] bool numeric_ipv4(std::string_view text)
        {
            int parts = 0;
            std::size_t at = 0;
            while (true)
            {
                std::size_t end = at;
                unsigned value = 0;
                while (end < text.size() && end - at < 3 && text[end] >= '0' && text[end] <= '9')
                {
                    value = value * 10 + static_cast<unsigned>(text[end] - '0');
                    ++end;
                }
                if (end == at || value > 255)
                {
                    return false;
                }
                ++parts;
                if (end == text.size())
                {
                    return parts == 4;
                }
                if (text[end] != '.' || parts == 4)
                {
                    return false;
                }
                at = end + 1;
            }
        }

        // An IPv6 literal as getnameinfo(NI_NUMERICHOST) spells one: hex groups of 1-4 digits split by ':', at most
        // one `::`, an optional IPv4 tail, an optional %zone (letters, digits, `_`, `-`, `.`).
        [[nodiscard]] bool numeric_ipv6(std::string_view text)
        {
            if (const std::size_t percent = text.find('%'); percent != std::string_view::npos)
            {
                const std::string_view zone = text.substr(percent + 1);
                if (zone.empty() || zone.size() > 32 || !std::all_of(zone.begin(), zone.end(), [](char c) {
                        return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_' || c == '-' || c == '.';
                    }))
                {
                    return false;
                }
                text = text.substr(0, percent);
            }
            const std::size_t last_colon = text.rfind(':');
            if (text.size() < 2 || text.size() > 45 || last_colon == std::string_view::npos)
            {
                return false;
            }
            if (const std::string_view tail = text.substr(last_colon + 1); tail.find('.') != std::string_view::npos)
            {
                if (!numeric_ipv4(tail))
                {
                    return false;
                }
                text = text.substr(0, last_colon + 1);
            }
            const std::size_t elision = text.find("::");
            if (elision != std::string_view::npos && text.find("::", elision + 1) != std::string_view::npos)
            {
                return false;
            }
            std::size_t group = 0;
            for (const char c : text)
            {
                if (c == ':')
                {
                    group = 0;
                    continue;
                }
                if (std::isxdigit(static_cast<unsigned char>(c)) == 0 || ++group > 4)
                {
                    return false;
                }
            }
            return true;
        }
    } // namespace

    ContentPeerClass content_peer_class(std::string_view address)
    {
        if (!numeric_ipv4(address) && !numeric_ipv6(address))
        {
            return ContentPeerClass::Unknown;
        }
        return kaarne::is_loopback_peer(address) ? ContentPeerClass::Loopback : ContentPeerClass::Network;
    }

    bool content_view_refused_before_body(const httplib::Request& req)
    {
        if (!req.path.starts_with(kContentViewPrefix))
        {
            return false;
        }
        return req.method != "GET" || req.has_header("Transfer-Encoding") || req.get_header_value_u64("Content-Length") > 0;
    }

    void write_content_view_refusal(const httplib::Request& req, httplib::Response& res)
    {
        // As serve_content_view answers a request it does not look the view up for: scheme http.
        set_view_headers(res, view_policy_for(req, split_view_target(req.path).id, "http"));
        write_no_such_content(res);
    }

    void ensure_content_view_headers(const httplib::Request& req, httplib::Response& res)
    {
        // req.path is empty when httplib refused the request line before decoding it; the raw target
        // still names the prefix then.
        if (!req.path.starts_with(kContentViewPrefix) && !req.target.starts_with(kContentViewPrefix))
        {
            return;
        }
        const std::string policy = res.get_header_value("Content-Security-Policy");
        if ((policy.starts_with(kClosedViewPolicy) || policy.starts_with(kInteractivePolicyHead))
            && res.get_header_value_count("Content-Security-Policy") == 1)
        {
            return; // the route's own answer (or the pre-routing refusal): its header set stands, an Interactive page's too
        }
        for (const char* name : {"Content-Security-Policy", "X-Content-Type-Options", "Referrer-Policy", "Cache-Control", "X-DNS-Prefetch-Control",
                 "Access-Control-Allow-Origin"})
        {
            res.headers.erase(name);
        }
        set_view_headers(res, std::string(kClosedViewPolicy));
    }
} // namespace kaarne::Mcp
