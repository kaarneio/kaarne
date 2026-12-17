// SPDX-License-Identifier: AGPL-3.0-or-later
// See BuildReserve.hpp.
#include "kaarne/Orchestrator/BuildReserve.hpp"

#include "kaarne/Orchestrator/Worktree.hpp"
#include "kaarne/Storage/AgentSessionStore.hpp"
#include "kaarne/Storage/RepoStore.hpp"
#include "kaarne/Storage/WorkspaceStore.hpp"
#include "kaarne/Utf8Path.hpp"

#include <algorithm>
#include <iostream>
#include <system_error>

namespace kaarne::Orchestrator
{
    namespace
    {
        [[nodiscard]] bool is_lower_alnum(char c) noexcept
        {
            return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
        }

        [[nodiscard]] char lower_ascii(char c) noexcept
        {
            return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
        }

        void trim_edges(std::string& text)
        {
            const auto is_edge = [](char c) { return c == '-' || c == '.' || c == '_'; };
            while (!text.empty() && is_edge(text.back()))
            {
                text.pop_back();
            }
            std::size_t first = 0;
            while (first < text.size() && is_edge(text[first]))
            {
                ++first;
            }
            text.erase(0, first);
        }

        [[nodiscard]] std::string path_text(const std::filesystem::path& path)
        {
            return utf8_string(path);
        }

        // Clamp a requested ttl to (0, kMaxReserveTtlHours]; the error is the refusal sentence.
        [[nodiscard]] std::expected<std::int64_t, std::string> effective_ttl(
            std::optional<std::int64_t> requested, ReserveKind kind, bool& clamped)
        {
            clamped = false;
            if (!requested.has_value())
            {
                return default_reserve_ttl_hours(kind);
            }
            if (*requested <= 0)
            {
                return std::unexpected(std::string("ttlHours must be a positive whole number of hours"));
            }
            if (*requested > kMaxReserveTtlHours)
            {
                clamped = true;
                return kMaxReserveTtlHours;
            }
            return *requested;
        }

        // <root>/<kind>, created and verified to be a plain directory (never a link out of the root).
        [[nodiscard]] std::expected<std::filesystem::path, std::string> ensure_kind_dir(const std::filesystem::path& root, ReserveKind kind)
        {
            const std::filesystem::path kind_dir = (root / std::string(reserve_kind_name(kind))).lexically_normal();
            std::error_code ec;
            std::filesystem::create_directories(kind_dir, ec);
            ec.clear();
            if (!std::filesystem::is_directory(kind_dir, ec) || ec || is_reparse_point(kind_dir))
            {
                return std::unexpected("the " + std::string(reserve_kind_name(kind)) + " folder under the build root is not a plain directory");
            }
            return kind_dir;
        }

        [[nodiscard]] std::expected<std::filesystem::path, std::string> folder_for(
            const std::filesystem::path& kind_dir, std::string_view slug, std::string_view label)
        {
            const std::filesystem::path folder = (kind_dir / path_from_utf8(std::string(slug) + "-" + std::string(label))).lexically_normal();
            // Belt and braces over the sanitiser: exactly one component below the kind folder.
            if (folder.parent_path() != kind_dir || folder.filename().empty())
            {
                return std::unexpected(std::string("the folder name does not stay directly under the reserved root"));
            }
            return folder;
        }
    } // namespace

    std::string_view reserve_kind_name(ReserveKind kind) noexcept
    {
        return kind == ReserveKind::ExtraBuild ? "extra-build" : "scratch";
    }

    std::optional<ReserveKind> parse_reserve_kind(std::string_view name) noexcept
    {
        if (name == "scratch")
        {
            return ReserveKind::Scratch;
        }
        if (name == "extra-build")
        {
            return ReserveKind::ExtraBuild;
        }
        return std::nullopt;
    }

    DirKind reserve_dir_kind(ReserveKind kind) noexcept
    {
        return kind == ReserveKind::ExtraBuild ? DirKind::ExtraBuild : DirKind::Scratch;
    }

    std::int64_t default_reserve_ttl_hours(ReserveKind kind) noexcept
    {
        return kind == ReserveKind::ExtraBuild ? kDefaultExtraBuildTtlHours : kDefaultScratchTtlHours;
    }

    std::expected<std::string, std::string> sanitise_reserve_label(std::string_view label)
    {
        std::string out;
        out.reserve(label.size());
        for (const char raw : label)
        {
            const char c = lower_ascii(raw);
            out.push_back((is_lower_alnum(c) || c == '.' || c == '_' || c == '-') ? c : '-');
        }
        // No "..": every run of dots becomes one; runs of '-' collapse too.
        std::string collapsed;
        collapsed.reserve(out.size());
        for (const char c : out)
        {
            if (!collapsed.empty() && collapsed.back() == c && (c == '.' || c == '-'))
            {
                continue;
            }
            collapsed.push_back(c);
        }
        trim_edges(collapsed);
        if (collapsed.size() > kMaxReserveLabelChars)
        {
            collapsed.resize(kMaxReserveLabelChars);
            trim_edges(collapsed);
        }
        if (collapsed.empty())
        {
            return std::unexpected(std::string("label has no usable character (use letters, digits, '.', '_' or '-')"));
        }
        return collapsed;
    }

    std::string reserve_owner_slug(std::string_view session_id)
    {
        std::string slug;
        for (const char raw : session_id)
        {
            const char c = lower_ascii(raw);
            slug.push_back(is_lower_alnum(c) ? c : '-');
        }
        if (slug.size() > kMaxOwnerSlugChars)
        {
            slug.resize(kMaxOwnerSlugChars);
        }
        trim_edges(slug);
        return slug;
    }

    std::expected<ReservedFolder, std::string> reserve_folder(
        const std::filesystem::path& root, const ReserveRequest& request, std::chrono::system_clock::time_point now)
    {
        if (root.empty())
        {
            return std::unexpected(std::string("the daemon has no build root configured"));
        }
        const std::string slug = reserve_owner_slug(request.session_id);
        if (slug.empty())
        {
            return std::unexpected(std::string("the calling session has no usable id to name a folder after"));
        }
        auto label = sanitise_reserve_label(request.label);
        if (!label)
        {
            return std::unexpected(label.error());
        }
        bool clamped = false;
        auto ttl = effective_ttl(request.ttl_hours, request.kind, clamped);
        if (!ttl)
        {
            return std::unexpected(ttl.error());
        }
        auto kind_dir = ensure_kind_dir(root, request.kind);
        if (!kind_dir)
        {
            return std::unexpected(kind_dir.error());
        }
        auto folder = folder_for(*kind_dir, slug, *label);
        if (!folder)
        {
            return std::unexpected(folder.error());
        }

        ReservedFolder out;
        out.path = *folder;
        out.kind = request.kind;
        out.label = *label;
        out.owner_session_id = request.session_id;
        out.ttl_hours = *ttl;
        out.ttl_clamped = clamped;

        std::error_code ec;
        if (std::filesystem::exists(std::filesystem::symlink_status(*folder, ec)))
        {
            ec.clear();
            if (is_reparse_point(*folder) || !std::filesystem::is_directory(*folder, ec))
            {
                return std::unexpected("\"" + path_text(*folder) + "\" exists and is not a plain folder; pick another label");
            }
        }
        else
        {
            ec.clear();
            const bool made = std::filesystem::create_directory(*folder, ec);
            if (ec)
            {
                return std::unexpected("cannot create \"" + path_text(*folder) + "\": " + ec.message());
            }
            out.created = made;
        }

        const DirManifestRead existing = read_dir_manifest(*folder);
        if (existing.manifested())
        {
            if (existing.manifest->owner_session_id != request.session_id)
            {
                return std::unexpected("\"" + path_text(*folder) + "\" already belongs to another session; pick another label");
            }
            out.created = false;
            out.keep_until = existing.manifest->keep_until;
            out.made_by = std::string(dir_made_by_name(existing.manifest->made_by));
            out.manifest_outcome = std::string(dir_manifest_write_outcome_name(DirManifestWriteOutcome::AlreadyPresent));
            return out;
        }

        const DirManifestWrite written = write_dir_manifest_if_absent(*folder,
            DirManifestSpec{.kind = reserve_dir_kind(request.kind),
                .made_by = request.made_by,
                .owner_session_id = request.session_id,
                .owner_working_dir = request.session_working_dir,
                .workspace = request.workspace,
                .repo = request.repo,
                .task_id = request.task_id,
                .label = *label,
                .keep_for = std::chrono::hours{*ttl}},
            now);
        if (written.outcome == DirManifestWriteOutcome::Failed)
        {
            if (out.created)
            {
                std::error_code rm_ec;
                std::filesystem::remove(*folder, rm_ec); // our own, still empty, creation only
            }
            return std::unexpected("the manifest could not be written in \"" + path_text(*folder) + "\": " + written.error);
        }
        const DirManifestRead after = read_dir_manifest(*folder);
        if (!after.manifested())
        {
            return std::unexpected("\"" + path_text(*folder) + "\" did not end up with a readable manifest");
        }
        if (after.manifest->owner_session_id != request.session_id)
        {
            return std::unexpected("\"" + path_text(*folder) + "\" already belongs to another session; pick another label");
        }
        out.keep_until = after.manifest->keep_until;
        out.made_by = std::string(dir_made_by_name(after.manifest->made_by));
        out.manifest_outcome = std::string(dir_manifest_write_outcome_name(written.outcome));
        return out;
    }

    std::expected<RenewedFolder, std::string> renew_folder(
        const std::filesystem::path& root, const RenewRequest& request, std::chrono::system_clock::time_point now)
    {
        if (root.empty())
        {
            return std::unexpected(std::string("the daemon has no build root configured"));
        }
        if (request.session_id.empty())
        {
            return std::unexpected(std::string("only an agent session can renew a reserved folder"));
        }

        std::filesystem::path folder;
        ReserveKind kind = ReserveKind::Scratch;
        if (!request.path.empty())
        {
            folder = request.path.lexically_normal();
            while (!folder.empty() && !folder.has_filename())
            {
                folder = folder.parent_path(); // a trailing separator
            }
            const std::filesystem::path kind_dir = folder.parent_path();
            const auto parsed = parse_reserve_kind(utf8_string(kind_dir.filename()));
            std::error_code ec;
            if (!parsed || !std::filesystem::exists(kind_dir, ec) || ec || !std::filesystem::equivalent(kind_dir.parent_path(), root, ec) ||
                ec)
            {
                return std::unexpected("\"" + path_text(request.path) +
                    "\" is not a folder reserved under <build root>/scratch or <build root>/extra-build");
            }
            kind = *parsed;
        }
        else
        {
            if (!request.kind.has_value() || request.label.empty())
            {
                return std::unexpected(std::string("renew needs `path`, or `kind` and `label`"));
            }
            kind = *request.kind;
            auto label = sanitise_reserve_label(request.label);
            if (!label)
            {
                return std::unexpected(label.error());
            }
            const std::string slug = reserve_owner_slug(request.session_id);
            if (slug.empty())
            {
                return std::unexpected(std::string("the calling session has no usable id to name a folder after"));
            }
            const std::filesystem::path kind_dir = (root / std::string(reserve_kind_name(kind))).lexically_normal();
            auto named = folder_for(kind_dir, slug, *label);
            if (!named)
            {
                return std::unexpected(named.error());
            }
            folder = *named;
        }

        std::error_code ec;
        if (!std::filesystem::is_directory(folder, ec) || ec || is_reparse_point(folder) || is_reparse_point(folder.parent_path()))
        {
            return std::unexpected("\"" + path_text(folder) + "\" is not a reserved folder");
        }
        const DirManifestRead current = read_dir_manifest(folder);
        if (!current.manifested())
        {
            return std::unexpected(
                "\"" + path_text(folder) + "\" carries no manifest (" + current.detail + "); only a reserved folder can be renewed");
        }
        if (current.manifest->kind != reserve_dir_kind(kind))
        {
            return std::unexpected("\"" + path_text(folder) + "\" is not a reserved " + std::string(reserve_kind_name(kind)) + " folder");
        }

        bool clamped = false;
        auto ttl = effective_ttl(request.ttl_hours, kind, clamped);
        if (!ttl)
        {
            return std::unexpected(ttl.error());
        }
        const DirManifestRenew renewed = extend_dir_manifest_keep_until(folder, request.session_id, std::chrono::hours{*ttl}, now);
        switch (renewed.outcome)
        {
        case DirManifestRenewOutcome::Extended:
        case DirManifestRenewOutcome::NotExtended:
            break;
        case DirManifestRenewOutcome::NotOwner:
            return std::unexpected("\"" + path_text(folder) + "\" belongs to another session; only its owner can renew it");
        case DirManifestRenewOutcome::Unmanifested:
        case DirManifestRenewOutcome::Failed:
            return std::unexpected("\"" + path_text(folder) + "\" could not be renewed: " + renewed.error);
        }
        RenewedFolder out;
        out.path = folder;
        out.kind = kind;
        out.label = current.manifest->label;
        out.previous_keep_until = renewed.previous_keep_until;
        out.keep_until = renewed.keep_until;
        out.extended = renewed.outcome == DirManifestRenewOutcome::Extended;
        out.ttl_hours = *ttl;
        out.ttl_clamped = clamped;
        return out;
    }

    ReserveOwnerNames reserve_owner_names(Storage::Database& db, std::int64_t workspace_id, const std::optional<std::int64_t>& repo_id)
    {
        ReserveOwnerNames names;
        try
        {
            std::string slug;
            if (auto workspace = Storage::find_workspace_summary(db, workspace_id); workspace && workspace->has_value())
            {
                slug = (*workspace)->slug;
                names.workspace = slug;
            }
            if (repo_id)
            {
                if (auto live = Storage::live_repo_name(db, *repo_id); live && live->has_value())
                {
                    // "<slug>/<key>" (or the root path for a repo with no workspace): the name after the last separator.
                    std::string repo = **live;
                    const std::size_t cut = repo.find_last_of("/\\");
                    names.repo = cut == std::string::npos ? std::move(repo) : repo.substr(cut + 1);
                }
            }
        }
        catch (...)
        {
            // best effort: whatever was found so far is kept
        }
        return names;
    }

    ReserveOwnerNames reserve_owner_names_for_session(Storage::Database& db, std::string_view session_id)
    {
        try
        {
            const auto row = Storage::get_agent_session(db, std::string(session_id));
            if (row && row->has_value())
            {
                return reserve_owner_names(db, (*row)->workspace_id, (*row)->repo_id);
            }
        }
        catch (...)
        {
        }
        return {};
    }

    std::vector<std::pair<std::string, std::string>> session_reserve_env(
        const std::filesystem::path& root, std::string_view session_id, const std::filesystem::path& working_dir,
        const ReserveOwnerNames& names, std::chrono::system_clock::time_point now)
    {
        std::vector<std::pair<std::string, std::string>> env;
        if (root.empty() || session_id.empty())
        {
            return env;
        }
        const std::pair<ReserveKind, const char*> wanted[] = {
            {ReserveKind::Scratch, "KAARNE_SCRATCH_ROOT"}, {ReserveKind::ExtraBuild, "KAARNE_EXTRA_BUILD_ROOT"}};
        for (const auto& [kind, variable] : wanted)
        {
            try
            {
                auto reserved = reserve_folder(root,
                    ReserveRequest{.kind = kind,
                        .session_id = std::string(session_id),
                        .session_working_dir = working_dir,
                        .workspace = names.workspace,
                        .repo = names.repo,
                        .label = std::string(kDefaultReserveLabel),
                        .made_by = DirMadeBy::Daemon},
                    now);
                if (reserved)
                {
                    env.emplace_back(variable, path_text(reserved->path));
                }
                else
                {
                    std::cerr << "[kaarne] reserve: " << variable << " not set for session " << session_id << ": " << reserved.error()
                              << std::endl;
                }
            }
            catch (...)
            {
            }
        }
        return env;
    }
} // namespace kaarne::Orchestrator
