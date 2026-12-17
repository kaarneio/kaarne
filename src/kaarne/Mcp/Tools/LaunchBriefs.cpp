// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Mcp/Tools/LaunchBriefs.hpp"
#include "kaarne/Brand.hpp"

#include "kaarne/Hash.hpp"
#include "kaarne/HomeMigration.hpp"
#include "kaarne/Orchestrator/Worktree.hpp"
#include "kaarne/Storage/BriefStore.hpp" // make_store_brief_lookup only; the file functions stay Storage-free

#include <algorithm>
#include <fstream>
#include <iterator>
#include <system_error>

namespace kaarne::Mcp::Tools
{
    namespace
    {
        constexpr std::string_view kBriefExtension = ".md";

        [[nodiscard]] bool is_name_start(char c)
        {
            return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
        }

        [[nodiscard]] bool is_name_char(char c)
        {
            return is_name_start(c) || c == '_' || c == '-';
        }

        // The ref with anything unprintable (or non-ASCII) replaced, for an
        // error message that must not be able to smuggle a line break in.
        [[nodiscard]] std::string printable(std::string_view text)
        {
            std::string out;
            for (const char c : text)
            {
                out += (c >= 0x20 && c < 0x7F) ? c : '?';
            }
            return out;
        }

        [[nodiscard]] std::string known_list_text(const std::filesystem::path& root, const std::vector<std::string>& known)
        {
            if (known.empty())
            {
                return "known briefRefs: (none -- no brief files under " + briefs_directory(root).generic_string() + ")";
            }
            std::string out = "known briefRefs: ";
            for (std::size_t i = 0; i < known.size(); ++i)
            {
                out += (i == 0 ? "" : ", ") + known[i];
            }
            return out;
        }

        [[nodiscard]] std::string malformed_message(std::string_view ref, const std::string& known_text)
        {
            return "briefRef \"" + printable(ref) + "\" is malformed -- expected `<name>@v<N>` (e.g. worker-rules@v2); " + known_text;
        }

        // N of a well-formed `<name>@v<N>` (at most six digits).
        [[nodiscard]] std::int64_t revision_of(std::string_view ref)
        {
            std::int64_t n = 0;
            for (const char c : ref.substr(ref.find('@') + 2))
            {
                n = n * 10 + (c - '0');
            }
            return n;
        }

        // The directory entry whose filename equals `<ref>.md` byte-for-byte
        // (rule 2); empty when there is none.
        [[nodiscard]] std::filesystem::path find_brief_file(const std::filesystem::path& root, std::string_view ref)
        {
            if (root.empty())
            {
                return {};
            }
            const std::string wanted = std::string(ref) + std::string(kBriefExtension);
            // The new directory first, so a ref in both reads the new copy.
            for (const auto& directory : brief_directories(root))
            {
                std::error_code ec;
                std::filesystem::directory_iterator it(directory, ec);
                if (ec)
                {
                    continue;
                }
                for (const std::filesystem::directory_iterator end; it != end; it.increment(ec))
                {
                    if (ec)
                    {
                        break;
                    }
                    std::error_code entry_ec;
                    if (it->path().filename().string() == wanted && it->is_regular_file(entry_ec))
                    {
                        return it->path();
                    }
                }
            }
            return {};
        }

        [[nodiscard]] std::expected<std::string, std::string> read_brief_file(const std::filesystem::path& found, std::string_view ref)
        {
            std::error_code size_ec;
            const auto size = std::filesystem::file_size(found, size_ec);
            if (size_ec)
            {
                return std::unexpected(
                    "briefRef \"" + std::string(ref) + "\": could not read " + found.generic_string() + ": " + size_ec.message());
            }
            if (size > kMaxBriefBytes)
            {
                return std::unexpected(
                    "briefRef \"" + std::string(ref) + "\": " + found.generic_string() + " is " + std::to_string(size) +
                    " bytes, over the " + std::to_string(kMaxBriefBytes) + "-byte brief limit");
            }
            std::ifstream in(found, std::ios::binary);
            if (!in)
            {
                return std::unexpected("briefRef \"" + std::string(ref) + "\": could not open " + found.generic_string());
            }
            return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
        }

        [[nodiscard]] ExpandedBrief make_brief(std::string_view ref, std::string text, std::string_view source)
        {
            ExpandedBrief brief;
            brief.ref = std::string(ref);
            brief.text = std::move(text);
            brief.source = std::string(source);
            brief.revision = revision_of(ref);
            brief.sha256 = kaarne::sha256_hex(brief.text);
            return brief;
        }
    } // namespace

    bool is_well_formed_brief_ref(std::string_view ref)
    {
        const auto at = ref.find('@');
        if (at == std::string_view::npos || at == 0 || ref.find('@', at + 1) != std::string_view::npos)
        {
            return false;
        }
        const auto name = ref.substr(0, at);
        if (!is_name_start(name.front()) || !std::all_of(name.begin(), name.end(), is_name_char))
        {
            return false;
        }
        const auto version = ref.substr(at + 1);
        // "v" + a positive integer with no leading zero, at most 6 digits.
        if (version.size() < 2 || version.size() > 7 || version.front() != 'v')
        {
            return false;
        }
        const auto digits = version.substr(1);
        return digits.front() >= '1' && digits.front() <= '9' &&
            std::all_of(digits.begin(), digits.end(), [](char c) { return c >= '0' && c <= '9'; });
    }

    std::filesystem::path resolve_brief_lookup_root(
        const std::optional<std::string>& own_repo_root, const std::filesystem::path& caller_working_dir)
    {
        std::error_code ec;
        // KAARNE_REPO_ROOT naming the user profile only binds a process to the default
        // data root (own_database_root_env, ProjectRoot.hpp); briefs live in the repo the caller works in.
        if (own_repo_root && !own_repo_root->empty() && std::filesystem::is_directory(std::filesystem::path(*own_repo_root), ec)
            && std::filesystem::path(*own_repo_root).lexically_normal() != default_home_root().lexically_normal())
        {
            return std::filesystem::path(*own_repo_root);
        }
        if (!caller_working_dir.empty())
        {
            const Orchestrator::ScopedGitLogLabel git_label("launch-briefs");
            const auto canonical = Orchestrator::resolve_canonical_repo_root(caller_working_dir);
            if (std::filesystem::is_directory(canonical, ec))
            {
                return canonical;
            }
            return caller_working_dir;
        }
        return {};
    }

    std::vector<std::filesystem::path> brief_directories(const std::filesystem::path& root)
    {
        return {root / Brand::kHomeDirName / "briefs"}; // C2b-B10: the one briefs directory
    }

    std::filesystem::path briefs_directory(const std::filesystem::path& root)
    {
        const auto directories = brief_directories(root);
        for (const auto& directory : directories)
        {
            std::error_code ec;
            if (std::filesystem::is_directory(directory, ec))
            {
                return directory;
            }
        }
        return directories.front();
    }

    std::vector<std::string> list_known_briefs(const std::filesystem::path& root)
    {
        std::vector<std::string> known;
        if (root.empty())
        {
            return known;
        }
        for (const auto& directory : brief_directories(root))
        {
            std::error_code ec;
            std::filesystem::directory_iterator it(directory, ec);
            if (ec)
            {
                continue;
            }
            for (const std::filesystem::directory_iterator end; it != end; it.increment(ec))
            {
                if (ec)
                {
                    break;
                }
                std::error_code entry_ec;
                if (!it->is_regular_file(entry_ec))
                {
                    continue;
                }
                const std::string file_name = it->path().filename().string();
                if (file_name.size() <= kBriefExtension.size() || !file_name.ends_with(kBriefExtension))
                {
                    continue;
                }
                std::string ref = file_name.substr(0, file_name.size() - kBriefExtension.size());
                if (is_well_formed_brief_ref(ref))
                {
                    known.push_back(std::move(ref));
                }
            }
        }
        std::sort(known.begin(), known.end());
        known.erase(std::unique(known.begin(), known.end()), known.end());
        return known;
    }

    std::expected<ExpandedBrief, std::string> expand_brief_ref(const std::filesystem::path& root, std::string_view ref)
    {
        if (!is_well_formed_brief_ref(ref))
        {
            return std::unexpected(malformed_message(ref, known_list_text(root, list_known_briefs(root))));
        }
        const auto found = find_brief_file(root, ref);
        if (found.empty())
        {
            return std::unexpected("unknown briefRef \"" + std::string(ref) + "\"; " + known_list_text(root, list_known_briefs(root)));
        }
        auto text = read_brief_file(found, ref);
        if (!text)
        {
            return std::unexpected(std::move(text).error());
        }
        return make_brief(ref, std::move(*text), "file");
    }

    std::vector<std::string> list_known_briefs(const std::filesystem::path& root, const BriefDbLookup& db)
    {
        auto known = list_known_briefs(root);
        if (db.list_refs)
        {
            if (auto db_refs = db.list_refs(); db_refs)
            {
                for (auto& ref : *db_refs)
                {
                    if (is_well_formed_brief_ref(ref))
                    {
                        known.push_back(std::move(ref));
                    }
                }
            }
        }
        std::sort(known.begin(), known.end());
        known.erase(std::unique(known.begin(), known.end()), known.end());
        return known;
    }

    std::expected<ExpandedBrief, std::string> expand_brief_ref(
        const std::filesystem::path& root, std::string_view ref, const BriefDbLookup& db)
    {
        if (!is_well_formed_brief_ref(ref))
        {
            return std::unexpected(malformed_message(ref, known_list_text(root, list_known_briefs(root, db))));
        }
        const std::string_view name = ref.substr(0, ref.find('@'));

        std::optional<DbBriefRevision> stored;
        if (db.find)
        {
            auto hit = db.find(name, revision_of(ref));
            if (!hit)
            {
                return std::unexpected("briefRef \"" + std::string(ref) + "\": the brief store could not be read: " + hit.error());
            }
            stored = std::move(*hit);
        }

        const auto found = find_brief_file(root, ref);
        if (!stored)
        {
            if (found.empty())
            {
                return std::unexpected(
                    "unknown briefRef \"" + std::string(ref) + "\"; " + known_list_text(root, list_known_briefs(root, db)));
            }
            auto text = read_brief_file(found, ref);
            if (!text)
            {
                return std::unexpected(std::move(text).error());
            }
            return make_brief(ref, std::move(*text), "file");
        }

        // The bytes the child gets are hashed here (they equal the stored
        // column unless the row was altered behind the store's back).
        ExpandedBrief brief = make_brief(ref, std::move(stored->text), "db");
        if (!found.empty())
        {
            // Same ref in both places: the DB wins; a differing file is a
            // warning naming both hashes -- never a silent pick. A file that
            // cannot be read is a warning too (the DB bytes are still good).
            if (auto file_text = read_brief_file(found, ref); !file_text)
            {
                brief.warnings.push_back("briefRef \"" + brief.ref + "\": used the DB revision (sha256 " + brief.sha256 +
                                         "); the same-ref file could not be compared: " + file_text.error());
            }
            else if (const auto file_sha = kaarne::sha256_hex(*file_text); file_sha != brief.sha256)
            {
                brief.warnings.push_back("briefRef \"" + brief.ref + "\": the DB revision (sha256 " + brief.sha256 + ") and the file " +
                                         found.generic_string() + " (sha256 " + file_sha +
                                         ") differ -- the DB revision was used; a published revision is immutable, so publish the "
                                         "change as a new revision instead of editing the file in place");
            }
        }
        return brief;
    }

    BriefDbLookup make_store_brief_lookup(Storage::Database& db, std::int64_t workspace_id)
    {
        static_assert(Storage::kMaxBriefRevisionBytes == kMaxBriefBytes, "the DB and file brief size caps must agree");
        BriefDbLookup lookup;
        lookup.find = [&db, workspace_id](
                          std::string_view name, std::int64_t revision) -> std::expected<std::optional<DbBriefRevision>, std::string> {
            auto row = Storage::find_brief_revision(db, workspace_id, name, revision);
            if (!row)
            {
                return std::unexpected(row.error().message);
            }
            if (!*row)
            {
                return std::optional<DbBriefRevision>{};
            }
            return std::optional<DbBriefRevision>(DbBriefRevision{.text = std::move((*row)->text), .sha256 = std::move((*row)->sha256)});
        };
        lookup.list_refs = [&db, workspace_id]() -> std::expected<std::vector<std::string>, std::string> {
            auto refs = Storage::list_brief_refs(db, workspace_id);
            if (!refs)
            {
                return std::unexpected(refs.error().message);
            }
            return std::move(*refs);
        };
        return lookup;
    }

    std::string brief_revision_link_target(const ExpandedBrief& brief)
    {
        return brief.ref + "#" + brief.source + ":" + brief.sha256;
    }

    std::string compose_prompt_with_brief(std::string_view delta_prompt, const ExpandedBrief& brief)
    {
        std::string out;
        out.reserve(delta_prompt.size() + 2 + brief.text.size());
        out.append(delta_prompt);
        out.append("\n\n");
        out.append(brief.text);
        return out;
    }
} // namespace kaarne::Mcp::Tools
