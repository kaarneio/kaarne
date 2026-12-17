// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Discovery/GitRenameEvidence.hpp"

#include "kaarne/Env.hpp"
#include "kaarne/Utf8Path.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <fstream>
#include <map>
#include <optional>
#include <set>
#include <system_error>
#include <tuple>
#include <utility>

namespace kaarne::Discovery
{
    namespace
    {
        using Clock = std::chrono::steady_clock;

        constexpr std::string_view kBeforeDir = "before";
        constexpr std::string_view kAfterDir = "after";
        constexpr std::string_view kNoAttributesFile = "no-attributes";
        // An EMPTY directory of the scratch, handed to every scratch-side git call as an
        // explicit --git-dir. It is not a Git directory, so git runs as "outside any
        // repository" (setup_explicit_git_dir -> nongit) and never discovers one upward
        // from the scratch: no repository config, info/attributes, in-tree attributes,
        // filter or hook can reach the comparison, and nothing is written into one.
        constexpr std::string_view kNoRepositoryDir = "no-repository";
        constexpr std::size_t kBinaryProbeBytes = 8000; // git's own buffer_is_binary window

        struct Refused
        {
            RenameRefusal refusal = RenameRefusal::none;
            std::string message;
        };

        // Options every call carries: no optional lock (no index refresh write),
        // no fsmonitor daemon, no line-ending or quoting rewrite of what we read.
        std::vector<std::string> base_git_args()
        {
            return {"--no-optional-locks", "-c", "core.fsmonitor=false", "-c", "core.autocrlf=false", "-c", "core.safecrlf=false", "-c",
                "core.quotePath=false"};
        }

        std::string generic_utf8(const std::filesystem::path& path)
        {
            const auto text = path.lexically_normal().generic_u8string();
            return std::string(text.begin(), text.end());
        }

        std::string ascii_fold(std::string_view text)
        {
            std::string out(text);
            for (auto& c : out)
            {
                if (c >= 'A' && c <= 'Z')
                {
                    c = static_cast<char>(c - 'A' + 'a');
                }
            }
            return out;
        }

        bool looks_binary(std::string_view bytes) { return bytes.substr(0, kBinaryProbeBytes).find('\0') != std::string_view::npos; }

        // A repo-relative index path as the index stores it: '/' separators,
        // no absolute or drive form, no empty, "." or ".." component, no NUL,
        // backslash or ':' (a Windows stream/drive marker).
        bool safe_relative(std::string_view path)
        {
            if (path.empty() || path.front() == '/' || path.back() == '/')
            {
                return false;
            }
            if (path.find('\0') != std::string_view::npos || path.find('\\') != std::string_view::npos || path.find(':') != std::string_view::npos)
            {
                return false;
            }
            std::size_t start = 0;
            while (start <= path.size())
            {
                const std::size_t end = std::min(path.find('/', start), path.size());
                const std::string_view part = path.substr(start, end - start);
                if (part.empty() || part == "." || part == "..")
                {
                    return false;
                }
                start = end + 1;
            }
            return true;
        }

        // Two paths that differ only in ASCII case (in any prefix) cannot be laid
        // side by side in a scratch tree on a case-insensitive filesystem.
        std::optional<std::string> case_fold_collision(const std::vector<std::string>& paths)
        {
            std::map<std::string, std::string> seen;
            for (const auto& path : paths)
            {
                for (std::size_t end = 0; end != std::string::npos;)
                {
                    end = path.find('/', end + 1);
                    const std::string prefix = path.substr(0, end);
                    const auto [it, inserted] = seen.emplace(ascii_fold(prefix), prefix);
                    if (!inserted && it->second != prefix)
                    {
                        return path;
                    }
                }
            }
            return std::nullopt;
        }

        bool is_within(const std::filesystem::path& inner, const std::filesystem::path& outer)
        {
            std::error_code ec;
            const auto a = std::filesystem::weakly_canonical(inner, ec);
            if (ec)
            {
                return true; // unknown: treat as overlapping (fail closed)
            }
            const auto b = std::filesystem::weakly_canonical(outer, ec);
            if (ec)
            {
                return true;
            }
            const auto rel = a.lexically_relative(b);
            return !rel.empty() && *rel.begin() != "..";
        }

        enum class Seen
        {
            no,
            yes,
            unknown, // the filesystem could not answer (permission, I/O): fail closed
        };

        Seen seen_at(const std::filesystem::path& path)
        {
            std::error_code ec;
            const auto status = std::filesystem::symlink_status(path, ec);
            if (status.type() == std::filesystem::file_type::not_found || ec == std::errc::no_such_file_or_directory || ec == std::errc::not_a_directory)
            {
                return Seen::no; // also a path THROUGH a regular file: nothing exists beneath it
            }
            return ec || status.type() == std::filesystem::file_type::none ? Seen::unknown : Seen::yes;
        }

        // F1 (Verifier, R2 rev 3): Git discovers a repository UPWARD from its working
        // directory. A directory is taken for a repository when it holds a `.git` entry of
        // any kind (a directory, a gitdir file of a linked worktree or submodule, a link) or
        // is itself a Git directory: HEAD beside objects/, refs/ or commondir (a bare
        // repository, a main `.git`, a linked worktree's `.git/worktrees/<n>`). Broader than
        // Git's own test on purpose; an entry that cannot be checked counts as found.
        std::optional<std::string> repository_at(const std::filesystem::path& dir)
        {
            const auto dot_git = seen_at(dir / ".git");
            if (dot_git != Seen::no)
            {
                return dot_git == Seen::yes ? generic_utf8(dir / ".git") + " exists" : "cannot check " + generic_utf8(dir / ".git");
            }
            const auto head = seen_at(dir / "HEAD");
            if (head == Seen::unknown)
            {
                return "cannot check " + generic_utf8(dir / "HEAD");
            }
            if (head == Seen::yes)
            {
                for (const char* name : {"objects", "refs", "commondir"})
                {
                    if (seen_at(dir / name) != Seen::no)
                    {
                        return generic_utf8(dir) + " is a Git directory (HEAD and " + name + ")";
                    }
                }
            }
            return std::nullopt;
        }

        // The repository (if any) the scratch directory or one of its ancestors belongs to,
        // checked on the path as given AND as resolved (a junction or symlink on the way).
        std::optional<std::string> repository_around(const std::filesystem::path& dir)
        {
            std::error_code ec;
            const auto resolved = std::filesystem::weakly_canonical(dir, ec);
            if (ec)
            {
                return "the path cannot be resolved: " + ec.message();
            }
            for (const auto& start : {dir.lexically_normal(), resolved})
            {
                for (std::filesystem::path at = start;;)
                {
                    if (auto found = repository_at(at))
                    {
                        return found;
                    }
                    auto parent = at.parent_path();
                    if (!at.has_relative_path() || parent == at)
                    {
                        break;
                    }
                    at = std::move(parent);
                }
            }
            return std::nullopt;
        }

        std::vector<std::string_view> split_nul(std::string_view text)
        {
            std::vector<std::string_view> parts;
            std::size_t start = 0;
            while (start < text.size())
            {
                const std::size_t end = text.find('\0', start);
                if (end == std::string_view::npos)
                {
                    parts.push_back(text.substr(start)); // unterminated tail: the caller decides
                    break;
                }
                parts.push_back(text.substr(start, end - start));
                start = end + 1;
            }
            return parts;
        }

        enum class ReadResult
        {
            ok,
            too_large,
            unreadable,
        };

        ReadResult read_bounded(const std::filesystem::path& file, std::size_t max_bytes, std::string& out)
        {
            std::error_code ec;
            const auto size = std::filesystem::file_size(file, ec);
            if (ec)
            {
                return ReadResult::unreadable;
            }
            if (size > max_bytes)
            {
                return ReadResult::too_large;
            }
            std::ifstream in(file, std::ios::binary);
            if (!in)
            {
                return ReadResult::unreadable;
            }
            out.assign(static_cast<std::size_t>(size), '\0');
            in.read(out.data(), static_cast<std::streamsize>(size));
            if (static_cast<std::uintmax_t>(in.gcount()) != size || in.peek() != std::ifstream::traits_type::eof())
            {
                return ReadResult::unreadable; // changed size while being read
            }
            return ReadResult::ok;
        }

        bool write_file(const std::filesystem::path& file, std::string_view bytes)
        {
            std::error_code ec;
            std::filesystem::create_directories(file.parent_path(), ec);
            if (ec)
            {
                return false;
            }
            std::ofstream out(file, std::ios::binary | std::ios::trunc);
            out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
            out.close();
            return static_cast<bool>(out);
        }

        std::string trim(std::string text)
        {
            while (!text.empty() && (text.back() == '\n' || text.back() == '\r' || text.back() == ' '))
            {
                text.pop_back();
            }
            return text;
        }

        // What is on disk at a repo-relative path, judged by the EXACT name of every
        // component (a directory listing, never a case-insensitive open), without
        // following any link.
        enum class DiskState
        {
            absent,
            file,         // a regular file under exactly this name
            other,        // a directory under exactly this name
            link,         // a symlink, junction or special file under exactly this name
            case_variant, // only a name differing in ASCII case exists
            link_in_path, // a link or non-directory sits on the way
            unknown,      // a directory on the way could not be listed or an entry not be read (F3)
        };

        class DiskLookup
        {
        public:
            explicit DiskLookup(std::filesystem::path root) : root_(std::move(root)) {}

            DiskState find(std::string_view rel)
            {
                std::filesystem::path dir = root_;
                std::size_t start = 0;
                while (true)
                {
                    const std::size_t end = rel.find('/', start);
                    const bool last = end == std::string_view::npos;
                    const std::string_view part = rel.substr(start, last ? std::string_view::npos : end - start);
                    const std::string folded = ascii_fold(part);
                    const Entry* exact = nullptr;
                    bool variant = false;
                    const auto& listing = list(dir);
                    if (listing.failed)
                    {
                        return DiskState::unknown; // never "absent": an I/O or permission error is not a move
                    }
                    for (const auto& entry : listing.entries)
                    {
                        if (entry.name == part)
                        {
                            exact = &entry;
                            break;
                        }
                        variant = variant || ascii_fold(entry.name) == folded;
                    }
                    if (exact == nullptr)
                    {
                        return variant ? DiskState::case_variant : DiskState::absent;
                    }
                    if (exact->failed)
                    {
                        return DiskState::unknown;
                    }
                    if (last)
                    {
                        if (std::filesystem::is_symlink(exact->status))
                        {
                            return DiskState::link;
                        }
                        if (std::filesystem::is_regular_file(exact->status))
                        {
                            return DiskState::file;
                        }
                        return std::filesystem::is_directory(exact->status) ? DiskState::other : DiskState::link;
                    }
                    if (!std::filesystem::is_directory(exact->status))
                    {
                        // a junction (MSVC reports its own file_type), a symlink or a device on the way
                        return std::filesystem::is_regular_file(exact->status) ? DiskState::absent : DiskState::link_in_path;
                    }
                    dir = exact->path;
                    start = end + 1;
                }
            }

        private:
            struct Entry
            {
                std::string name;
                std::filesystem::path path;
                std::filesystem::file_status status;
                bool failed = false; // its status could not be read
            };
            struct Listing
            {
                bool failed = false; // the directory could not be listed (completely)
                std::vector<Entry> entries;
            };

            const Listing& list(const std::filesystem::path& dir)
            {
                auto [it, inserted] = cache_.try_emplace(dir);
                if (inserted)
                {
                    std::error_code ec;
                    for (std::filesystem::directory_iterator walk(dir, ec), done; !ec && walk != done; walk.increment(ec))
                    {
                        std::error_code status_ec;
                        const auto name = walk->path().filename().generic_u8string();
                        const auto status = walk->symlink_status(status_ec);
                        it->second.entries.push_back({std::string(name.begin(), name.end()), walk->path(), status,
                            static_cast<bool>(status_ec) || status.type() == std::filesystem::file_type::none});
                    }
                    it->second.failed = static_cast<bool>(ec);
                }
                return it->second;
            }

            std::filesystem::path root_;
            std::map<std::filesystem::path, Listing> cache_;
        };

        // The filesystem's own (possibly case-insensitive) answer, no link followed. An error
        // other than "not found" is `unknown`, never "not there" (F3).
        Seen os_sees(const std::filesystem::path& root, std::string_view rel) { return seen_at(root / path_from_utf8(rel)); }

        // The scratch copies are this call's own: removed on every exit path.
        class ScratchCopies
        {
        public:
            explicit ScratchCopies(std::filesystem::path root, bool created_root) : root_(std::move(root)), created_root_(created_root) {}
            ~ScratchCopies()
            {
                std::error_code ec;
                if (created_root_)
                {
                    std::filesystem::remove_all(root_, ec);
                    return;
                }
                std::filesystem::remove_all(root_ / kBeforeDir, ec);
                std::filesystem::remove_all(root_ / kAfterDir, ec);
                std::filesystem::remove(root_ / kNoAttributesFile, ec);
                std::filesystem::remove(root_ / kNoRepositoryDir, ec);
            }
            ScratchCopies(const ScratchCopies&) = delete;
            ScratchCopies& operator=(const ScratchCopies&) = delete;

        private:
            std::filesystem::path root_;
            bool created_root_ = false;
        };

        class GitCaller
        {
        public:
            GitCaller(const GitRenameRunner& runner, const RenameEvidenceLimits& limits, Clock::time_point start) :
                runner_(runner), limits_(limits), deadline_(start + std::chrono::milliseconds(limits.overall_timeout_ms))
            {
            }

            std::expected<GitRunOutput, Refused> call(
                const std::filesystem::path& cwd, const std::vector<std::string>& args, RenameRefusal on_error, std::size_t& output_bytes)
            {
                const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline_ - Clock::now()).count();
                if (remaining <= 0)
                {
                    return std::unexpected(Refused{RenameRefusal::timeout, "overall deadline of " + std::to_string(limits_.overall_timeout_ms) + " ms reached"});
                }
                const int timeout_ms = static_cast<int>(std::min<long long>(remaining, limits_.call_timeout_ms));
                const auto started = Clock::now();
                auto ran = runner_(cwd, args, timeout_ms);
                const auto took = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - started).count();
                if (!ran)
                {
                    if (took >= timeout_ms)
                    {
                        return std::unexpected(Refused{RenameRefusal::timeout, "git did not finish inside " + std::to_string(timeout_ms) + " ms: " + ran.error().message});
                    }
                    return std::unexpected(Refused{on_error, ran.error().message});
                }
                output_bytes += ran->output.size() + ran->error_output.size();
                if (ran->output.size() + ran->error_output.size() > limits_.max_git_output_bytes)
                {
                    return std::unexpected(Refused{RenameRefusal::output_bound,
                        "git answered " + std::to_string(ran->output.size() + ran->error_output.size()) + " bytes, above the bound of " +
                            std::to_string(limits_.max_git_output_bytes)});
                }
                return std::move(*ran);
            }

        private:
            const GitRenameRunner& runner_;
            const RenameEvidenceLimits& limits_;
            Clock::time_point deadline_;
        };

        enum class SourceRole
        {
            none,   // not compared
            moved,  // gone from disk: a rename candidate
            copied, // still on disk: compared only as a possible copy source
        };

        struct SourceState
        {
            const RenameSourceInput* input = nullptr;
            SourceRole role = SourceRole::none;
            std::size_t evidence = 0; // index into manifest.sources
        };

        struct DestinationState
        {
            std::string bytes;
            std::string hash;
            bool tracked = false;
        };

        // One R/C record of `git diff --raw -z`, prefixes stripped.
        struct RawRecord
        {
            std::string old_path;
            std::string new_path;
            std::string status;
            int score = 0;
            std::string old_blob;
            std::string new_blob;
        };

        // ":<mode> <mode> <blob> <blob> <status>\0<path>\0[<path>\0]" -- only R and C
        // records are kept; every record is validated.
        std::expected<std::vector<RawRecord>, Refused> parse_raw(std::string_view output, std::string_view old_prefix, std::string_view new_prefix)
        {
            if (!output.empty() && output.back() != '\0')
            {
                return std::unexpected(Refused{RenameRefusal::parse_error, "git diff answer is not NUL-terminated"});
            }
            std::vector<RawRecord> records;
            const auto parts = split_nul(output);
            for (std::size_t i = 0; i < parts.size();)
            {
                const std::string_view meta = parts[i];
                if (meta.empty() || meta.front() != ':')
                {
                    return std::unexpected(Refused{RenameRefusal::parse_error, "unexpected git diff record"});
                }
                std::vector<std::string_view> fields;
                for (std::size_t at = 1; at <= meta.size();)
                {
                    const std::size_t space = std::min(meta.find(' ', at), meta.size());
                    fields.push_back(meta.substr(at, space - at));
                    at = space + 1;
                }
                if (fields.size() != 5 || fields[4].empty())
                {
                    return std::unexpected(Refused{RenameRefusal::parse_error, "unexpected git diff record header"});
                }
                const char status = fields[4].front();
                const std::size_t path_count = status == 'R' || status == 'C' ? 2 : 1;
                if (i + path_count >= parts.size())
                {
                    return std::unexpected(Refused{RenameRefusal::parse_error, "truncated git diff record"});
                }
                if (path_count == 2)
                {
                    const std::string_view from = parts[i + 1];
                    const std::string_view to = parts[i + 2];
                    if (!from.starts_with(old_prefix) || !to.starts_with(new_prefix))
                    {
                        return std::unexpected(Refused{RenameRefusal::parse_error, "git diff named a path outside the comparison"});
                    }
                    RawRecord record;
                    record.old_path = std::string(from.substr(old_prefix.size()));
                    record.new_path = std::string(to.substr(new_prefix.size()));
                    record.status = std::string(fields[4]);
                    record.old_blob = std::string(fields[2]);
                    record.new_blob = std::string(fields[3]);
                    if (fields[4].size() < 2)
                    {
                        return std::unexpected(Refused{RenameRefusal::parse_error, "a git rename record without a score"});
                    }
                    for (const char c : fields[4].substr(1))
                    {
                        if (c < '0' || c > '9')
                        {
                            return std::unexpected(Refused{RenameRefusal::parse_error, "unexpected git similarity score"});
                        }
                        record.score = std::min(record.score * 10 + (c - '0'), 1000);
                    }
                    record.score = std::min(record.score, 100);
                    records.push_back(std::move(record));
                }
                i += 1 + path_count;
            }
            return records;
        }

        std::string escape_field(std::string_view text)
        {
            std::string out;
            out.reserve(text.size());
            for (const char c : text)
            {
                switch (c)
                {
                    case '\\': out += "\\\\"; break;
                    case '\t': out += "\\t"; break;
                    case '\n': out += "\\n"; break;
                    case '\r': out += "\\r"; break;
                    case '\0': out += "\\0"; break;
                    default: out += c; break;
                }
            }
            return out;
        }

        void finish(RenameEvidenceManifest& manifest, const ContentHasher& sha256, Clock::time_point start)
        {
            std::sort(manifest.pairs.begin(), manifest.pairs.end(), [](const RenamePair& a, const RenamePair& b) { return std::tie(a.from, a.to) < std::tie(b.from, b.to); });
            std::sort(manifest.sources.begin(), manifest.sources.end(),
                [](const RenameSourceEvidence& a, const RenameSourceEvidence& b) { return std::tie(a.path, a.file_id) < std::tie(b.path, b.file_id); });
            std::sort(manifest.destination_issues.begin(), manifest.destination_issues.end(),
                [](const RenameDestinationIssue& a, const RenameDestinationIssue& b) { return std::tie(a.path, a.reason) < std::tie(b.path, b.reason); });
            if (manifest.status == RenameEvidenceStatus::refused)
            {
                // Nothing of a refused run may be applied: every pair goes, every source is pending.
                manifest.pairs.clear();
                for (auto& source : manifest.sources)
                {
                    if (source.outcome == RenameSourceOutcome::paired || source.outcome == RenameSourceOutcome::unproven)
                    {
                        source.outcome = RenameSourceOutcome::no_candidate;
                        source.detail = "the run was refused";
                    }
                }
            }
            manifest.fingerprint = sha256 ? sha256(render_rename_manifest(manifest)) : std::string();
            manifest.elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start).count();
        }

        std::vector<std::string> shown_args(const std::vector<std::string>& args, const std::string& scratch_text)
        {
            std::vector<std::string> shown;
            for (const auto& arg : args)
            {
                std::string text = arg;
                if (const auto at = text.find(scratch_text); at != std::string::npos)
                {
                    text.replace(at, scratch_text.size(), "<scratch>");
                }
                shown.push_back(std::move(text));
            }
            return shown;
        }
    } // namespace

    RenameEvidenceManifest collect_git_rename_evidence(const RenameEvidenceRequest& request, const GitRenameRunner& run_git, const ContentHasher& sha256)
    {
        const auto start = Clock::now();
        RenameEvidenceManifest manifest;
        manifest.limits = request.limits;
        manifest.checkout = generic_utf8(request.checkout);
        const auto& limits = request.limits;
        auto refused = [&](RenameRefusal refusal, std::string message) -> RenameEvidenceManifest {
            manifest.status = RenameEvidenceStatus::refused;
            manifest.refusal = refusal;
            manifest.message = std::move(message);
            finish(manifest, sha256, start);
            return std::move(manifest);
        };
        auto refused_with = [&](Refused why) { return refused(why.refusal, std::move(why.message)); };

        if (!run_git || !sha256)
        {
            return refused(RenameRefusal::invalid_request, "no git runner or hasher was given");
        }
        // Every source is pending until proven otherwise.
        for (const auto& source : request.sources)
        {
            manifest.sources.push_back({source.path, source.file_id, RenameSourceOutcome::no_candidate, {}});
        }
        if (!request.checkout.is_absolute() || !std::filesystem::is_directory(request.checkout))
        {
            return refused(RenameRefusal::invalid_request, "checkout is not an absolute existing directory: " + manifest.checkout);
        }
        if (!request.scratch_dir.is_absolute() || is_within(request.scratch_dir, request.checkout) || is_within(request.checkout, request.scratch_dir))
        {
            return refused(RenameRefusal::scratch_unusable, "the scratch directory must be absolute and lie outside the checkout");
        }
        // F1: nothing is written and no git runs in a scratch that lies inside ANY repository
        // (another checkout, the main repository or `.git/worktrees/<n>` of a linked worktree,
        // a bare repository): its config, attributes, filters and hooks would otherwise reach
        // the comparison and could write into it. The explicit empty --git-dir below is the
        // second barrier (a repository created there after this check is still not used).
        if (const auto repository = repository_around(request.scratch_dir))
        {
            return refused(RenameRefusal::scratch_unusable,
                "the scratch directory lies inside a Git repository (" + *repository + "); a comparison there could read its config, attributes and filters and write into it");
        }
        if (request.sources.size() > limits.max_sources)
        {
            return refused(RenameRefusal::too_many_sources,
                std::to_string(request.sources.size()) + " sources, above the bound of " + std::to_string(limits.max_sources));
        }
        std::set<std::string> source_paths;
        for (const auto& source : request.sources)
        {
            if (!safe_relative(source.path) || !source_paths.insert(source.path).second)
            {
                return refused(RenameRefusal::invalid_request, "source path is not a unique repo-relative path: " + escape_field(source.path));
            }
        }
        // The injected runner's git inherits this process's environment and cannot clear it:
        // a variable that points git at another repository, work tree, index or object store
        // would make every answer below describe something other than the checkout.
        for (const char* name : kGitRepositorySelectingVariables)
        {
            const auto value = request.environment ? request.environment(name) : getenv_string(name);
            if (value)
            {
                return refused(RenameRefusal::git_environment,
                    std::string(name) + " is set in the environment git inherits; it selects another repository, work tree, index or object store than the checkout");
            }
        }

        GitCaller git(run_git, limits, start);
        std::size_t& output_bytes = manifest.git_output_bytes;

        // 1. Git itself.
        {
            auto version = git.call(request.checkout, {"--version"}, RenameRefusal::git_unavailable, output_bytes);
            if (!version)
            {
                auto why = version.error();
                why.message = "git is not available: " + why.message;
                return refused_with(std::move(why));
            }
            if (version->exit_code != 0)
            {
                return refused(RenameRefusal::git_unavailable, "git --version exited " + std::to_string(version->exit_code));
            }
            manifest.git_version = trim(version->output);
        }

        // 2. Root identity: the checkout must be a work tree's own top level.
        {
            auto args = base_git_args();
            args.insert(args.end(), {"rev-parse", "--show-toplevel"});
            auto top = git.call(request.checkout, args, RenameRefusal::git_failed, output_bytes);
            if (!top)
            {
                return refused_with(top.error());
            }
            if (top->exit_code != 0 || trim(top->output).empty())
            {
                return refused(RenameRefusal::not_a_worktree, "not a Git work tree: " + trim(top->error_output));
            }
            manifest.top_level = trim(top->output);
            std::error_code ec;
            if (!std::filesystem::equivalent(path_from_utf8(manifest.top_level), request.checkout, ec) || ec)
            {
                return refused(RenameRefusal::root_mismatch, "the checkout " + manifest.checkout + " is not its work tree's top level " + manifest.top_level);
            }
            auto head_args = base_git_args();
            head_args.insert(head_args.end(), {"rev-parse", "--verify", "--quiet", "HEAD^{commit}"});
            auto head = git.call(request.checkout, head_args, RenameRefusal::git_failed, output_bytes);
            if (!head)
            {
                return refused_with(head.error());
            }
            manifest.head = head->exit_code == 0 ? trim(head->output) : std::string(); // evidence only
        }

        // 3. Which paths exist now: tracked (committed or staged) and untracked-not-ignored.
        std::set<std::string> tracked;
        std::set<std::string> untracked;
        for (const bool others : {false, true})
        {
            auto args = base_git_args();
            args.insert(args.end(), {"ls-files", "-z"});
            if (others)
            {
                args.insert(args.end(), {"--others", "--exclude-standard"});
            }
            else
            {
                args.push_back("--cached");
            }
            auto listed = git.call(request.checkout, args, RenameRefusal::git_failed, output_bytes);
            if (!listed)
            {
                return refused_with(listed.error());
            }
            if (listed->exit_code != 0)
            {
                return refused(RenameRefusal::git_failed, "git ls-files exited " + std::to_string(listed->exit_code) + ": " + trim(listed->error_output));
            }
            if (!listed->output.empty() && listed->output.back() != '\0')
            {
                return refused(RenameRefusal::parse_error, "git ls-files answer is not NUL-terminated");
            }
            if (const auto warning = trim(listed->error_output); !warning.empty())
            {
                // e.g. "could not open directory 'x/': Permission denied" with exit 0: the listing
                // is incomplete, so a missing destination is not evidence of anything (F3).
                manifest.destination_issues.push_back({warning.substr(0, std::min<std::size_t>(warning.find_first_of("\r\n"), 300)), "git_warning"});
            }
            for (const auto part : split_nul(listed->output))
            {
                (others ? untracked : tracked).emplace(part);
            }
        }

        // 4. Sources: the indexed bytes must be what the index says they are; the disk is
        //    read by exact name, never through a case-insensitive open or a link.
        DiskLookup disk(request.checkout);
        std::set<std::string> known(request.indexed_paths.begin(), request.indexed_paths.end());
        known.insert(source_paths.begin(), source_paths.end());
        std::map<std::string, SourceState> sources;
        std::size_t total_bytes = 0;
        for (std::size_t i = 0; i < request.sources.size(); ++i)
        {
            const auto& input = request.sources[i];
            auto& evidence = manifest.sources[i];
            SourceState state{&input, SourceRole::none, i};
            if (input.content.size() > limits.max_file_bytes)
            {
                evidence.outcome = RenameSourceOutcome::before_too_large;
                evidence.detail = std::to_string(input.content.size()) + " bytes";
            }
            else if (sha256(input.content) != input.indexed_hash)
            {
                evidence.outcome = RenameSourceOutcome::before_hash_mismatch;
                evidence.detail = "the given before-content does not hash to the indexed hash";
            }
            else
            {
                switch (disk.find(input.path))
                {
                    case DiskState::absent:
                        switch (os_sees(request.checkout, input.path))
                        {
                            case Seen::yes:
                                // The exact listing has no such name but the filesystem resolves it: a
                                // case variant beyond ASCII folding (e.g. a non-ASCII case-only rename).
                                evidence.outcome = RenameSourceOutcome::case_variant_on_disk;
                                evidence.detail = "the filesystem resolves this path to a differently-named entry";
                                break;
                            case Seen::unknown:
                                evidence.outcome = RenameSourceOutcome::unreadable;
                                evidence.detail = "the filesystem could not say whether this path exists";
                                break;
                            case Seen::no: state.role = SourceRole::moved; break;
                        }
                        break;
                    case DiskState::unknown:
                        evidence.outcome = RenameSourceOutcome::unreadable;
                        evidence.detail = "a directory on this path could not be listed (permission or I/O error)";
                        break;
                    case DiskState::file:
                        evidence.outcome = RenameSourceOutcome::source_present;
                        state.role = SourceRole::copied;
                        break;
                    case DiskState::other:
                    case DiskState::link:
                        evidence.outcome = RenameSourceOutcome::source_present;
                        evidence.detail = "a directory or link is at this path now";
                        break;
                    case DiskState::case_variant:
                        evidence.outcome = RenameSourceOutcome::case_variant_on_disk;
                        evidence.detail = "only a differently-cased name exists: a case-only rename is not supported";
                        break;
                    case DiskState::link_in_path: evidence.outcome = RenameSourceOutcome::link_in_path; break;
                }
            }
            if (state.role != SourceRole::none)
            {
                total_bytes += input.content.size();
            }
            sources.emplace(input.path, state);
        }

        // 5. Destinations: every listed path the index does not hold, a plain file under its exact name.
        std::map<std::string, DestinationState> destinations;
        for (const auto* listing : {&tracked, &untracked})
        {
            for (const auto& path : *listing)
            {
                if (known.contains(path) || destinations.contains(path))
                {
                    continue;
                }
                if (!safe_relative(path))
                {
                    // F4: never dropped silently. `ls-files --others` names a nested repository
                    // as "dir/"; anything else unsafe cannot be laid into the scratch tree.
                    const bool nested = path.size() > 1 && path.back() == '/' && safe_relative(std::string_view(path).substr(0, path.size() - 1));
                    manifest.destination_issues.push_back({path, nested ? "nested_repository" : "unsafe_path"});
                    continue;
                }
                const auto state = disk.find(path);
                if (state == DiskState::absent)
                {
                    continue; // listed by Git but gone from disk: a deletion, not a new path
                }
                if (state != DiskState::file)
                {
                    manifest.destination_issues.push_back({path, state == DiskState::link ? "link"
                            : state == DiskState::case_variant                          ? "case_differs"
                            : state == DiskState::other                                 ? "directory" // a gitlink, or a directory where Git lists a file
                            : state == DiskState::unknown                               ? "unreadable"
                                                                                        : "link_in_path"});
                    continue;
                }
                if (destinations.size() >= limits.max_destinations)
                {
                    return refused(RenameRefusal::too_many_destinations, "more than " + std::to_string(limits.max_destinations) + " new paths");
                }
                DestinationState dest{{}, {}, listing == &tracked};
                const auto read = read_bounded(request.checkout / path_from_utf8(path), limits.max_file_bytes, dest.bytes);
                if (read != ReadResult::ok)
                {
                    manifest.destination_issues.push_back({path, read == ReadResult::too_large ? "too_large" : "unreadable"});
                    continue;
                }
                total_bytes += dest.bytes.size();
                if (total_bytes > limits.max_total_bytes)
                {
                    return refused(RenameRefusal::size_bound, "more than " + std::to_string(limits.max_total_bytes) + " bytes to compare");
                }
                dest.hash = sha256(dest.bytes);
                destinations.emplace(path, std::move(dest));
            }
        }
        if (total_bytes > limits.max_total_bytes)
        {
            return refused(RenameRefusal::size_bound, "more than " + std::to_string(limits.max_total_bytes) + " bytes to compare");
        }
        manifest.destinations_considered = destinations.size();

        std::vector<std::string> before_paths;
        for (const auto& [path, state] : sources)
        {
            if (state.role != SourceRole::none)
            {
                before_paths.push_back(path);
            }
        }
        std::vector<std::string> after_paths;
        for (const auto& [path, state] : destinations)
        {
            after_paths.push_back(path);
        }
        const auto limit = static_cast<unsigned long long>(std::max(limits.rename_limit, 0));
        if (static_cast<unsigned long long>(before_paths.size()) * after_paths.size() > limit * limit)
        {
            return refused(RenameRefusal::rename_limit, std::to_string(before_paths.size()) + " sources x " + std::to_string(after_paths.size()) +
                    " destinations exceed the rename limit " + std::to_string(limit));
        }

        // 6. The private comparisons: indexed before-bytes vs current after-bytes, outside the checkout.
        //    Forward (-C shows a source used twice: a split); reversed (a destination used twice: a merge).
        auto make_args = [&](std::string_view old_dir, std::string_view new_dir) {
            auto args = base_git_args();
            args.insert(args.begin(), "--git-dir=" + generic_utf8(request.scratch_dir / kNoRepositoryDir));
            args.insert(args.end(), {"-c", "diff.renameLimit=" + std::to_string(limit), "-c",
                "core.attributesFile=" + generic_utf8(request.scratch_dir / kNoAttributesFile), "diff", "--no-index", "--no-ext-diff",
                "--no-textconv", "--no-color", "--no-relative", "--raw", "-z", "--abbrev=40", "-M" + std::to_string(limits.min_score) + "%",
                "-C" + std::to_string(limits.min_score) + "%", "--", std::string(old_dir), std::string(new_dir)});
            return args;
        };
        const auto forward_args = make_args(kBeforeDir, kAfterDir);
        const auto reverse_args = make_args(kAfterDir, kBeforeDir);
        const std::string scratch_text = generic_utf8(request.scratch_dir);
        manifest.diff_args = shown_args(forward_args, scratch_text);
        manifest.reverse_diff_args = shown_args(reverse_args, scratch_text);

        std::vector<RawRecord> forward;
        std::vector<RawRecord> reverse;
        if (!before_paths.empty() && !after_paths.empty())
        {
            if (const auto collision = case_fold_collision(before_paths))
            {
                return refused(RenameRefusal::invalid_request, "source paths differ only in case and cannot be compared side by side: " + escape_field(*collision));
            }
            if (const auto collision = case_fold_collision(after_paths))
            {
                return refused(RenameRefusal::invalid_request, "new paths differ only in case and cannot be compared side by side: " + escape_field(*collision));
            }
            std::error_code ec;
            bool created_root = false;
            if (std::filesystem::exists(request.scratch_dir, ec))
            {
                if (!std::filesystem::is_directory(request.scratch_dir, ec) || !std::filesystem::is_empty(request.scratch_dir, ec))
                {
                    return refused(RenameRefusal::scratch_unusable, "the scratch directory exists and is not empty");
                }
            }
            else
            {
                std::filesystem::create_directories(request.scratch_dir, ec);
                if (ec)
                {
                    return refused(RenameRefusal::scratch_unusable, "cannot create the scratch directory: " + ec.message());
                }
                created_root = true;
            }
            ScratchCopies cleanup(request.scratch_dir, created_root);
            bool written = write_file(request.scratch_dir / kNoAttributesFile, {});
            std::filesystem::create_directory(request.scratch_dir / kNoRepositoryDir, ec);
            written = written && !ec && std::filesystem::is_empty(request.scratch_dir / kNoRepositoryDir, ec) && !ec;
            for (const auto& path : before_paths)
            {
                written = written && write_file(request.scratch_dir / kBeforeDir / path_from_utf8(path), sources.at(path).input->content);
            }
            for (const auto& path : after_paths)
            {
                written = written && write_file(request.scratch_dir / kAfterDir / path_from_utf8(path), destinations.at(path).bytes);
            }
            if (!written)
            {
                return refused(RenameRefusal::scratch_unusable, "cannot write the scratch copies");
            }

            for (const bool reversed : {false, true})
            {
                auto diff = git.call(request.scratch_dir, reversed ? reverse_args : forward_args, RenameRefusal::git_failed, output_bytes);
                if (!diff)
                {
                    return refused_with(diff.error());
                }
                if (diff->exit_code != 0 && diff->exit_code != 1)
                {
                    return refused(RenameRefusal::git_failed, "git diff --no-index exited " + std::to_string(diff->exit_code) + ": " + trim(diff->error_output));
                }
                if (diff->error_output.find("detection was skipped") != std::string::npos || diff->error_output.find("renameLimit") != std::string::npos)
                {
                    return refused(RenameRefusal::rename_limit, "git skipped rename detection: " + trim(diff->error_output));
                }
                const std::string old_prefix = std::string(reversed ? kAfterDir : kBeforeDir) + "/";
                const std::string new_prefix = std::string(reversed ? kBeforeDir : kAfterDir) + "/";
                auto records = parse_raw(diff->output, old_prefix, new_prefix);
                if (!records)
                {
                    return refused_with(records.error());
                }
                for (const auto& record : *records)
                {
                    const auto& source_path = reversed ? record.new_path : record.old_path;
                    const auto& destination_path = reversed ? record.old_path : record.new_path;
                    const auto source = sources.find(source_path);
                    if (source == sources.end() || source->second.role == SourceRole::none || !destinations.contains(destination_path))
                    {
                        return refused(RenameRefusal::parse_error, "git diff paired a path that was not compared");
                    }
                }
                (reversed ? reverse : forward) = std::move(*records);
            }
        }

        // 7. The inputs must not have moved under Git: every paired destination is re-read and
        //    re-hashed, every moved source must still be gone (a fresh look, not the cached listing).
        {
            DiskLookup fresh(request.checkout);
            std::set<std::string> touched;
            for (const auto* records : {&forward, &reverse})
            {
                for (const auto& record : *records)
                {
                    touched.insert(records == &forward ? record.new_path : record.old_path);
                }
            }
            for (const auto& path : touched)
            {
                std::string now;
                if (fresh.find(path) == DiskState::unknown)
                {
                    return refused(RenameRefusal::io_error, "the new path " + escape_field(path) + " could not be re-checked after Git compared it");
                }
                if (fresh.find(path) != DiskState::file ||
                    read_bounded(request.checkout / path_from_utf8(path), limits.max_file_bytes, now) != ReadResult::ok ||
                    sha256(now) != destinations.at(path).hash)
                {
                    return refused(RenameRefusal::inputs_changed, "the new path " + escape_field(path) + " changed while Git compared it");
                }
            }
            for (const auto& [path, state] : sources)
            {
                if (state.role != SourceRole::moved)
                {
                    continue;
                }
                const auto listed = fresh.find(path);
                const auto seen = os_sees(request.checkout, path);
                if (listed == DiskState::unknown || seen == Seen::unknown)
                {
                    return refused(RenameRefusal::io_error, "the source " + escape_field(path) + " could not be re-checked after Git compared it");
                }
                if (listed != DiskState::absent || seen == Seen::yes)
                {
                    return refused(RenameRefusal::inputs_changed, "the source " + escape_field(path) + " reappeared while Git compared it");
                }
            }
        }

        // 8. Labels. Git's pick is evidence; only an uncontested one-to-one pair is proposed.
        struct Evidence
        {
            const RawRecord* forward = nullptr;
            const RawRecord* reverse = nullptr;
        };
        std::map<std::pair<std::string, std::string>, Evidence> evidence;
        for (const auto& record : forward)
        {
            evidence[{record.old_path, record.new_path}].forward = &record;
        }
        for (const auto& record : reverse)
        {
            evidence[{record.new_path, record.old_path}].reverse = &record;
        }
        std::map<std::string, std::set<std::string>> destinations_of;
        std::map<std::string, std::set<std::string>> sources_of;
        for (const auto& [key, found] : evidence)
        {
            destinations_of[key.first].insert(key.second);
            sources_of[key.second].insert(key.first);
        }
        auto same_bytes_destinations = [&](const std::string& hash) {
            return std::count_if(destinations.begin(), destinations.end(), [&](const auto& entry) { return entry.second.hash == hash; });
        };
        // F2: the baseline is ambiguous when another indexed row had the same bytes -- whatever
        // happened to that row (still present, stale content, unreadable, not compared), Git's
        // choice between identical baselines is arbitrary, so neither pair is proposed.
        std::map<std::string, std::size_t> rows_with_baseline;
        for (const auto& input : request.sources)
        {
            ++rows_with_baseline[input.indexed_hash];
        }

        for (const auto& [key, found] : evidence)
        {
            const auto& source = sources.at(key.first);
            const auto& destination = destinations.at(key.second);
            RenamePair pair;
            pair.from = key.first;
            pair.to = key.second;
            pair.file_id = source.input->file_id;
            pair.indexed_hash = source.input->indexed_hash;
            pair.destination_hash = destination.hash;
            pair.destination_origin = destination.tracked ? "tracked" : "untracked";
            pair.binary = looks_binary(source.input->content) || looks_binary(destination.bytes);
            if (found.forward != nullptr)
            {
                pair.score = found.forward->score;
                pair.git_status = found.forward->status;
                pair.before_blob = found.forward->old_blob;
                pair.after_blob = found.forward->new_blob;
            }
            else
            {
                pair.score = found.reverse->score;
                pair.git_status = found.reverse->status + "(reversed)";
                pair.before_blob = found.reverse->new_blob;
                pair.after_blob = found.reverse->old_blob;
            }
            const bool same_bytes = pair.destination_hash == pair.indexed_hash;
            const bool git_identical = pair.score == 100 && pair.before_blob == pair.after_blob;
            if (source.role == SourceRole::copied)
            {
                pair.kind = RenamePairClass::copy;
            }
            else if (destinations_of[key.first].size() > 1 || (same_bytes && same_bytes_destinations(pair.indexed_hash) > 1))
            {
                pair.kind = RenamePairClass::one_to_many;
            }
            else if (sources_of[key.second].size() > 1 || rows_with_baseline[pair.indexed_hash] > 1)
            {
                pair.kind = RenamePairClass::many_to_one;
            }
            else if (found.forward == nullptr || found.reverse == nullptr || same_bytes != git_identical)
            {
                pair.kind = RenamePairClass::conflicting;
            }
            else if (same_bytes)
            {
                pair.kind = RenamePairClass::exact;
            }
            else if (pair.binary)
            {
                pair.kind = RenamePairClass::binary_edited;
            }
            else if (pair.score < limits.propose_score)
            {
                pair.kind = RenamePairClass::low_similarity;
            }
            else
            {
                pair.kind = RenamePairClass::edited;
            }
            pair.proposed = pair.kind == RenamePairClass::exact || pair.kind == RenamePairClass::edited;
            pair.needs_confirmation = true;
            manifest.pairs.push_back(std::move(pair));
        }

        // 9. Per-source outcome.
        for (const auto& [path, state] : sources)
        {
            auto& outcome = manifest.sources[state.evidence];
            std::string kinds;
            bool proposed = false;
            for (const auto& pair : manifest.pairs)
            {
                if (pair.from == path)
                {
                    proposed = proposed || pair.proposed;
                    kinds += (kinds.empty() ? "" : ",") + std::string(to_string(pair.kind)) + ":" + pair.to;
                }
            }
            if (state.role == SourceRole::copied)
            {
                outcome.detail = kinds.empty() ? std::string() : "copy evidence " + kinds;
            }
            else if (state.role == SourceRole::moved)
            {
                outcome.outcome = proposed ? RenameSourceOutcome::paired : kinds.empty() ? RenameSourceOutcome::no_candidate : RenameSourceOutcome::unproven;
                outcome.detail = proposed ? std::string() : kinds;
                if (outcome.outcome == RenameSourceOutcome::no_candidate && !manifest.destination_issues.empty())
                {
                    outcome.detail = std::to_string(manifest.destination_issues.size()) + " new path(s) were not compared (see not-compared)";
                }
            }
        }

        manifest.status = RenameEvidenceStatus::complete;
        manifest.refusal = RenameRefusal::none;
        finish(manifest, sha256, start);
        return manifest;
    }

    std::vector<RenameStaleInput> revalidate_rename_manifest(
        const RenameEvidenceManifest& manifest, const std::filesystem::path& checkout, const ContentHasher& sha256, const std::vector<RenameIndexRow>* current_index)
    {
        if (manifest.status != RenameEvidenceStatus::complete || !sha256)
        {
            return {{{}, {}, "manifest_refused"}};
        }
        std::error_code ec;
        if (!std::filesystem::equivalent(path_from_utf8(manifest.checkout), checkout, ec) || ec)
        {
            return {{{}, {}, "checkout_changed"}};
        }
        std::map<std::string, const RenameIndexRow*> index;
        if (current_index != nullptr)
        {
            for (const auto& row : *current_index)
            {
                index[row.path] = &row;
            }
        }
        DiskLookup disk(checkout);
        std::vector<RenameStaleInput> stale;
        for (const auto& pair : manifest.pairs)
        {
            if (!pair.proposed)
            {
                continue;
            }
            const auto from_listed = disk.find(pair.from);
            const auto from_seen = os_sees(checkout, pair.from);
            if (from_listed == DiskState::unknown || from_seen == Seen::unknown)
            {
                stale.push_back({pair.from, pair.to, "unverifiable"});
            }
            else if (from_listed != DiskState::absent || from_seen == Seen::yes)
            {
                stale.push_back({pair.from, pair.to, "source_reappeared"});
            }
            const auto to_listed = disk.find(pair.to);
            if (to_listed == DiskState::unknown)
            {
                stale.push_back({pair.from, pair.to, "unverifiable"});
            }
            else if (to_listed != DiskState::file)
            {
                stale.push_back({pair.from, pair.to, "destination_missing"});
            }
            else
            {
                std::string now;
                const auto read = read_bounded(checkout / path_from_utf8(pair.to), manifest.limits.max_file_bytes, now);
                if (read == ReadResult::unreadable)
                {
                    stale.push_back({pair.from, pair.to, "unverifiable"});
                }
                else if (read != ReadResult::ok || sha256(now) != pair.destination_hash)
                {
                    stale.push_back({pair.from, pair.to, "destination_changed"});
                }
            }
            if (current_index != nullptr)
            {
                const auto row = index.find(pair.from);
                if (row == index.end() || row->second->file_id != pair.file_id || row->second->indexed_hash != pair.indexed_hash)
                {
                    stale.push_back({pair.from, pair.to, "index_changed"});
                }
            }
        }
        return stale;
    }

    std::string render_rename_manifest(const RenameEvidenceManifest& manifest)
    {
        std::string out = "kaarne-git-rename-evidence\tv2\n";
        auto line = [&out](std::initializer_list<std::string_view> fields) {
            bool first = true;
            for (const auto field : fields)
            {
                if (!first)
                {
                    out += '\t';
                }
                out += escape_field(field);
                first = false;
            }
            out += '\n';
        };
        auto joined = [](const std::vector<std::string>& args) {
            std::string text;
            for (const auto& arg : args)
            {
                text += (text.empty() ? "" : " ") + arg;
            }
            return text;
        };
        line({"status", manifest.status == RenameEvidenceStatus::complete ? "complete" : "refused"});
        line({"refusal", to_string(manifest.refusal)});
        line({"basis", manifest.basis});
        line({"git", manifest.git_version});
        line({"checkout", manifest.checkout});
        line({"top_level", manifest.top_level});
        line({"head", manifest.head});
        line({"diff", joined(manifest.diff_args)});
        line({"reverse_diff", joined(manifest.reverse_diff_args)});
        const auto& l = manifest.limits;
        line({"limits", "sources=" + std::to_string(l.max_sources) + " destinations=" + std::to_string(l.max_destinations) +
                            " file_bytes=" + std::to_string(l.max_file_bytes) + " total_bytes=" + std::to_string(l.max_total_bytes) +
                            " output_bytes=" + std::to_string(l.max_git_output_bytes) + " rename_limit=" + std::to_string(l.rename_limit) +
                            " min_score=" + std::to_string(l.min_score) + " propose_score=" + std::to_string(l.propose_score) +
                            " call_ms=" + std::to_string(l.call_timeout_ms) + " overall_ms=" + std::to_string(l.overall_timeout_ms)});
        line({"destinations", std::to_string(manifest.destinations_considered)});
        for (const auto& pair : manifest.pairs)
        {
            line({"pair", pair.from, pair.to, pair.file_id, pair.indexed_hash, pair.destination_hash, to_string(pair.kind), std::to_string(pair.score),
                pair.git_status, pair.before_blob, pair.after_blob, pair.destination_origin, pair.binary ? "binary" : "text",
                pair.proposed ? "proposed" : "not-proposed", pair.needs_confirmation ? "needs-confirmation" : "confirmed"});
        }
        for (const auto& source : manifest.sources)
        {
            line({"source", source.path, source.file_id, to_string(source.outcome), source.detail});
        }
        for (const auto& issue : manifest.destination_issues)
        {
            line({"not-compared", issue.path, issue.reason});
        }
        return out;
    }

    std::string_view to_string(RenameRefusal refusal)
    {
        switch (refusal)
        {
            case RenameRefusal::none: return "none";
            case RenameRefusal::invalid_request: return "invalid_request";
            case RenameRefusal::git_unavailable: return "git_unavailable";
            case RenameRefusal::git_failed: return "git_failed";
            case RenameRefusal::timeout: return "timeout";
            case RenameRefusal::not_a_worktree: return "not_a_worktree";
            case RenameRefusal::root_mismatch: return "root_mismatch";
            case RenameRefusal::too_many_sources: return "too_many_sources";
            case RenameRefusal::too_many_destinations: return "too_many_destinations";
            case RenameRefusal::size_bound: return "size_bound";
            case RenameRefusal::output_bound: return "output_bound";
            case RenameRefusal::rename_limit: return "rename_limit";
            case RenameRefusal::scratch_unusable: return "scratch_unusable";
            case RenameRefusal::parse_error: return "parse_error";
            case RenameRefusal::git_environment: return "git_environment";
            case RenameRefusal::inputs_changed: return "inputs_changed";
            case RenameRefusal::io_error: return "io_error";
        }
        return "unknown";
    }

    std::string_view to_string(RenamePairClass kind)
    {
        switch (kind)
        {
            case RenamePairClass::exact: return "exact";
            case RenamePairClass::edited: return "edited";
            case RenamePairClass::low_similarity: return "low_similarity";
            case RenamePairClass::binary_edited: return "binary_edited";
            case RenamePairClass::copy: return "copy";
            case RenamePairClass::one_to_many: return "one_to_many";
            case RenamePairClass::many_to_one: return "many_to_one";
            case RenamePairClass::conflicting: return "conflicting";
        }
        return "unknown";
    }

    std::string_view to_string(RenameSourceOutcome outcome)
    {
        switch (outcome)
        {
            case RenameSourceOutcome::paired: return "paired";
            case RenameSourceOutcome::unproven: return "unproven";
            case RenameSourceOutcome::no_candidate: return "no_candidate";
            case RenameSourceOutcome::before_hash_mismatch: return "before_hash_mismatch";
            case RenameSourceOutcome::before_too_large: return "before_too_large";
            case RenameSourceOutcome::source_present: return "source_present";
            case RenameSourceOutcome::case_variant_on_disk: return "case_variant_on_disk";
            case RenameSourceOutcome::link_in_path: return "link_in_path";
            case RenameSourceOutcome::unreadable: return "unreadable";
        }
        return "unknown";
    }
} // namespace kaarne::Discovery
