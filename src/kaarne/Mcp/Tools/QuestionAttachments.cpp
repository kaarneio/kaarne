// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Mcp/Tools/QuestionAttachments.hpp"

#include "kaarne/Indexing/IndexConfig.hpp"          // is_denied_secret_path: a secret-named file is never read
#include "kaarne/Mcp/ContentRoutes.hpp"            // locate_content_path and its two fixed roots
#include "kaarne/Mcp/ToolDeps.hpp"                 // UnlockForSlowIo, deps.db
#include "kaarne/Orchestrator/WaitAttachments.hpp" // a session's own attachment folder
#include "kaarne/Orchestrator/Worktree.hpp"        // central_worktrees_root, resolves_under
#include "kaarne/Storage/AgentSessionStore.hpp"
#include "kaarne/Storage/RepoStore.hpp"
#include "kaarne/Storage/WorkStore.hpp"
#include "kaarne/Storage/WorkspaceStore.hpp"
#include "kaarne/Utf8Path.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <fstream>
#include <limits>
#include <memory>
#include <system_error>
#include <unordered_set>
#include <utility>

namespace kaarne::Mcp::Tools::question_attachments
{
    namespace
    {
        constexpr std::array<std::string_view, 4> kImageTypes = {"image/png", "image/jpeg", "image/gif", "image/webp"};

        [[nodiscard]] std::string ascii_lower(std::string_view text)
        {
            std::string out(text);
            for (char& c : out)
            {
                if (c >= 'A' && c <= 'Z')
                {
                    c = static_cast<char>(c - 'A' + 'a');
                }
            }
            return out;
        }

        [[nodiscard]] bool is_image_type(std::string_view media_type)
        {
            for (const auto type : kImageTypes)
            {
                if (media_type == type)
                {
                    return true;
                }
            }
            return false;
        }

        // The last component of a caller's path, for the dropped line: never
        // the directories.
        [[nodiscard]] std::string path_tail(const std::string& path)
        {
            const auto cut = path.find_last_of("/\\");
            return cut == std::string::npos ? path : path.substr(cut + 1);
        }
    } // namespace

    std::optional<std::string_view> sniff_image_type(std::string_view bytes)
    {
        const auto starts_with = [&bytes](std::string_view magic) { return bytes.substr(0, magic.size()) == magic; };
        if (starts_with(std::string_view("\x89PNG\r\n\x1a\n", 8)))
        {
            return kImageTypes[0];
        }
        if (starts_with(std::string_view("\xFF\xD8\xFF", 3)))
        {
            return kImageTypes[1];
        }
        if (starts_with("GIF87a") || starts_with("GIF89a"))
        {
            return kImageTypes[2];
        }
        if (bytes.size() >= 12 && starts_with("RIFF") && bytes.substr(8, 4) == "WEBP")
        {
            return kImageTypes[3];
        }
        return std::nullopt;
    }

    std::expected<QuestionAttachmentBatch, std::string> parse_question_attachments(const nlohmann::json& items, const PathAccess& paths)
    {
        QuestionAttachmentBatch batch;
        if (items.is_null())
        {
            return batch;
        }
        if (!items.is_array() || items.size() > channel_attachments::kChannelAttachmentsMax)
        {
            return std::unexpected(
                "`attachments` must be an array of at most " + std::to_string(channel_attachments::kChannelAttachmentsMax) +
                " items, each {mediaType, data (base64), name?}");
        }
        for (const auto& item : items)
        {
            if (item.is_object() && item.contains("path"))
            {
                if (paths.form == PathForm::Refuse)
                {
                    return std::unexpected(paths.refusal);
                }
                if (item.contains("data"))
                {
                    return std::unexpected("An attachment is either {mediaType, data (base64), name?} or {path, name?}, not both.");
                }
                if (!item.at("path").is_string() || item.at("path").get_ref<const std::string&>().empty())
                {
                    return std::unexpected("An attachment's `path` must be a non-empty string.");
                }
                std::string name = item.contains("name") && item.at("name").is_string() ? item.at("name").get<std::string>() : std::string{};
                if (name.empty())
                {
                    name = path_tail(item.at("path").get_ref<const std::string&>());
                }
                if (name.empty())
                {
                    name = "path";
                }
                if (paths.form != PathForm::Read || !paths.read)
                {
                    batch.dropped.push_back({.name = std::move(name), .media_type = {}, .reason = std::string(kPathUnavailableReason)});
                    continue;
                }
                // The caller's reader decides whether the file may be read at
                // all; what it returns is then an image by its first bytes, or
                // dropped -- a path carries no claimed type.
                auto bytes = paths.read(item.at("path").get_ref<const std::string&>());
                if (!bytes)
                {
                    batch.dropped.push_back({.name = std::move(name), .media_type = {}, .reason = std::move(bytes).error()});
                    continue;
                }
                const auto sniffed = sniff_image_type(*bytes);
                if (!sniffed)
                {
                    batch.dropped.push_back({.name = std::move(name), .media_type = {}, .reason = std::string(kNotAnImageContentReason)});
                    continue;
                }
                batch.accepted.push_back({.name = std::move(name), .media_type = std::string(*sniffed), .content = std::move(*bytes)});
                continue;
            }
            // One item at a time through the channels' parser: its shape
            // checks, its 7 MB cap and its base64 decoder are the rule here too.
            auto one = channel_attachments::parse_channel_attachments(nlohmann::json::array({item}));
            if (!one)
            {
                return std::unexpected(std::move(one).error());
            }
            for (auto& dropped : one->dropped)
            {
                batch.dropped.push_back(std::move(dropped));
            }
            for (auto& file : one->accepted)
            {
                if (!is_image_type(ascii_lower(file.media_type)))
                {
                    batch.dropped.push_back(
                        {.name = std::move(file.name), .media_type = std::move(file.media_type), .reason = std::string(kNotAnImageTypeReason)});
                    continue;
                }
                const auto sniffed = sniff_image_type(file.content);
                if (!sniffed)
                {
                    batch.dropped.push_back(
                        {.name = std::move(file.name), .media_type = std::move(file.media_type), .reason = std::string(kNotAnImageContentReason)});
                    continue;
                }
                file.media_type = std::string(*sniffed);
                batch.accepted.push_back(std::move(file));
            }
        }
        return batch;
    }

    namespace
    {
        namespace fs = std::filesystem;

        // ContentRoot::repo_id of the two roots that are the session's own
        // (kind Repo, so locate_content_path applies its rules to them; never
        // a real repo id, which is positive).
        constexpr std::int64_t kOwnWorktreeRoot = -1;
        constexpr std::int64_t kOwnAttachmentsRoot = -2;

        // What the calling session may read, from the store. Read once per
        // tool call, with dispatch_mutex_ held (deps.db).
        struct SessionPathScope
        {
            bool known = false; // the agent_session row exists
            std::int64_t workspace_id = 0;
            std::string working_dir;
            std::unordered_set<std::int64_t> visible_repos;
            std::vector<ContentRoot> repo_roots; // every visible repo with a local_root
        };

        // The repos visible from `workspace_id`: visible_repo_ids' three
        // branches for a member of exactly that workspace -- repos of no
        // workspace, its own, and one hop of workspace_link -- plus the one repo
        // each repo_link of the workspace names. Enumerated with
        // list_repos + repo_local_root, the pattern Server.cpp's worktree
        // scans use (Storage has no lighter workspace -> repos read).
        [[nodiscard]] std::expected<SessionPathScope, Error> read_session_path_scope(Storage::Database& db, const std::string& session_id)
        {
            SessionPathScope scope;
            auto row = Storage::get_agent_session(db, session_id);
            if (!row)
            {
                return std::unexpected(row.error());
            }
            if (!row->has_value())
            {
                return scope;
            }
            scope.known = true;
            scope.workspace_id = (*row)->workspace_id;
            scope.working_dir = (*row)->working_dir;

            std::vector<std::optional<std::int64_t>> owners{std::nullopt}; // repos of no workspace
            if (scope.workspace_id > 0)
            {
                owners.emplace_back(scope.workspace_id);
                auto summary = Storage::find_workspace_summary(db, scope.workspace_id);
                if (!summary)
                {
                    return std::unexpected(summary.error());
                }
                if (summary->has_value())
                {
                    auto links = Storage::list_workspace_links(db, (*summary)->slug);
                    if (!links)
                    {
                        return std::unexpected(links.error());
                    }
                    for (const auto& link : *links)
                    {
                        auto linked = Storage::find_workspace_id(db, link.to_slug);
                        if (!linked)
                        {
                            return std::unexpected(linked.error());
                        }
                        if (linked->has_value())
                        {
                            owners.emplace_back(**linked);
                        }
                    }
                }
            }
            std::vector<std::int64_t> repo_ids;
            for (const auto& owner : owners)
            {
                auto repos = Storage::list_repos(db, owner);
                if (!repos)
                {
                    return std::unexpected(repos.error());
                }
                for (const auto& repo : *repos)
                {
                    repo_ids.push_back(repo.repo_id);
                }
            }
            // The one repo each repo_link of the workspace names (files only, one hop).
            if (scope.workspace_id > 0)
            {
                auto targets = Storage::repo_link_targets(db, scope.workspace_id);
                if (!targets)
                {
                    return std::unexpected(targets.error());
                }
                repo_ids.insert(repo_ids.end(), targets->begin(), targets->end());
            }
            for (const auto repo_id : repo_ids)
            {
                if (!scope.visible_repos.insert(repo_id).second)
                {
                    continue;
                }
                auto local_root = Storage::repo_local_root(db, repo_id);
                if (!local_root)
                {
                    return std::unexpected(local_root.error());
                }
                if (!local_root->has_value() || (*local_root)->empty())
                {
                    continue; // not on this machine
                }
                scope.repo_roots.push_back(
                    ContentRoot{.kind = ContentRootKind::Repo, .path = kaarne::path_from_utf8(**local_root), .repo_id = repo_id, .stored_root = **local_root});
            }
            return scope;
        }

        // Every root the session's path may fall under. Filesystem and config
        // reads: called with dispatch_mutex_ released.
        [[nodiscard]] std::vector<ContentRoot> session_roots(const SessionPathScope& scope, const std::string& session_id)
        {
            std::vector<ContentRoot> roots;
            roots.reserve(scope.repo_roots.size() + 4);
            roots.push_back(ContentRoot{.kind = ContentRootKind::Evidence, .path = content_evidence_root(), .repo_id = 0, .stored_root = {}});
            roots.push_back(ContentRoot{.kind = ContentRootKind::BuildLogs, .path = content_build_log_root(), .repo_id = 0, .stored_root = {}});
            roots.insert(roots.end(), scope.repo_roots.begin(), scope.repo_roots.end());
            // The session's own worktree: its working directory, when that is a
            // worktree Kaarne made (under the central worktrees root). A session
            // launched into any other directory has no worktree of its own; a
            // repo checkout is already covered by the repo roots above.
            if (!scope.working_dir.empty())
            {
                const fs::path working_dir = kaarne::path_from_utf8(scope.working_dir);
                if (working_dir.is_absolute() && Orchestrator::resolves_under(Orchestrator::central_worktrees_root(), working_dir))
                {
                    roots.push_back(ContentRoot{.kind = ContentRootKind::Repo, .path = working_dir, .repo_id = kOwnWorktreeRoot, .stored_root = {}});
                }
            }
            if (auto attachments = Orchestrator::wait_attachments_dir(Orchestrator::wait_attachments_root(), session_id); attachments)
            {
                roots.push_back(ContentRoot{.kind = ContentRootKind::Repo, .path = *attachments, .repo_id = kOwnAttachmentsRoot, .stored_root = {}});
            }
            return roots;
        }

        // ContentRoutes' rule 4 for a session (its gate is keyed on a principal and
        // local to ContentRoutes.cpp; a session has no principal). Storage
        // only: dispatch_mutex_ held.
        [[nodiscard]] std::expected<bool, Error> session_may_read(
            Storage::Database& db, const SessionPathScope& scope, const ContentLocation& location)
        {
            switch (location.kind)
            {
            case ContentRootKind::Evidence:
            {
                // evidence_folder_readable for a non-admin member of exactly the
                // session's workspace: the first folder is a task id of that
                // workspace. The root itself and a folder that is no task id
                // are admin only there, so never here.
                if (location.first_segment.empty() || scope.workspace_id <= 0)
                {
                    return false;
                }
                auto workspace_id = Storage::find_work_entity_workspace_id(db, "task", location.first_segment);
                if (!workspace_id)
                {
                    return std::unexpected(workspace_id.error());
                }
                return workspace_id->has_value() && **workspace_id == scope.workspace_id;
            }
            case ContentRootKind::BuildLogs: return true; // any authenticated principal there: any agent session here
            case ContentRootKind::Repo:
            {
                if (location.repo_id == kOwnWorktreeRoot || location.repo_id == kOwnAttachmentsRoot)
                {
                    return true;
                }
                if (!scope.visible_repos.contains(location.repo_id))
                {
                    return false;
                }
                // The deepest registered repo that contains the path decides (a
                // repo nested in a visible one keeps its own gate). Spelled
                // from the stored root, so find_repo_id_for_path matches its
                // first tier and never runs git.
                const std::string spelled = location.relative.empty() ? location.stored_root : location.stored_root + "/" + location.relative;
                auto owner = Storage::find_repo_id_for_path(db, spelled);
                if (!owner)
                {
                    return std::unexpected(owner.error());
                }
                return owner->has_value() && scope.visible_repos.contains(**owner);
            }
            }
            return false;
        }

        // The file at `resolved` (locate_content_path's own resolved path, the
        // only one ever opened): a regular file within the cap, whole.
        [[nodiscard]] std::expected<std::string, std::string> read_located_file(const fs::path& resolved)
        {
            try
            {
                std::error_code ec;
                if (!fs::is_regular_file(resolved, ec) || ec)
                {
                    return std::unexpected(std::string(kPathNotAllowedReason));
                }
                const auto size = fs::file_size(resolved, ec);
                if (ec)
                {
                    return std::unexpected(std::string(kPathNotAllowedReason));
                }
                if (size > kPathFileMaxBytes)
                {
                    return std::unexpected(std::string(kPathTooLargeReason));
                }
                std::ifstream in(resolved, std::ios::binary);
                if (!in)
                {
                    return std::unexpected(std::string(kPathNotAllowedReason));
                }
                // One byte past the cap at most: a file that grew since the
                // stat is still refused, never read without bound.
                std::string bytes(kPathFileMaxBytes + 1, '\0');
                in.read(bytes.data(), static_cast<std::streamsize>(bytes.size()));
                const auto got = static_cast<std::size_t>(in.gcount());
                if (in.bad())
                {
                    return std::unexpected(std::string(kPathNotAllowedReason));
                }
                if (got > kPathFileMaxBytes)
                {
                    return std::unexpected(std::string(kPathTooLargeReason));
                }
                bytes.resize(got);
                return bytes;
            }
            catch (const std::exception&)
            {
                return std::unexpected(std::string(kPathNotAllowedReason));
            }
        }

        // A FILE a repo root (the own worktree and every visible or linked repo, not the
        // session's own attachment folder) holds under a name Indexing::is_denied_secret_path names is never read -- "never indexed,
        // never served", the same rule as ContentRoutes' rule 3b. Filesystem only.
        [[nodiscard]] bool is_denied_secret_file(const ContentLocation& location)
        {
            if (location.kind != ContentRootKind::Repo || location.repo_id == kOwnAttachmentsRoot || location.relative.empty())
            {
                return false;
            }
            std::error_code ec;
            if (fs::is_directory(location.resolved, ec))
            {
                return false; // a folder is refused by the read itself
            }
            return Indexing::is_denied_secret_path(location.relative, location.resolved);
        }

        // One `path` item of the calling session. The order is ContentRoutes'
        // admitted_location: scope (Storage) -> locate (filesystem) -> gate
        // (Storage) -> read (filesystem); the dispatch mutex is released around
        // each filesystem step.
        struct SessionPathReader
        {
            ToolDeps& deps;
            std::string session_id;
            std::optional<SessionPathScope> scope; // read on the first item

            [[nodiscard]] std::expected<std::string, std::string> read(const std::string& raw_path)
            {
                const auto refused = [] { return std::unexpected(std::string(kPathNotAllowedReason)); };
                if (!scope)
                {
                    auto loaded = read_session_path_scope(deps.db, session_id);
                    if (!loaded)
                    {
                        return refused(); // a store error admits nothing
                    }
                    scope = std::move(*loaded);
                }
                if (!scope->known)
                {
                    return refused(); // no agent_session row: not a session this store knows
                }
                std::optional<ContentLocation> location;
                {
                    UnlockForSlowIo unlocked(deps.dispatch_mutex_held_by_caller, deps.note_dispatch_unlocked_ms);
                    try
                    {
                        location = locate_content_path(raw_path, session_roots(*scope, session_id));
                        if (location && is_denied_secret_file(*location))
                        {
                            location.reset(); // The same refusal as a hidden folder
                        }
                    }
                    catch (const std::exception&)
                    {
                        location.reset();
                    }
                }
                if (!location)
                {
                    return refused();
                }
                auto readable = session_may_read(deps.db, *scope, *location);
                if (!readable || !*readable)
                {
                    return refused();
                }
                UnlockForSlowIo unlocked(deps.dispatch_mutex_held_by_caller, deps.note_dispatch_unlocked_ms);
                return read_located_file(location->resolved);
            }
        };
    } // namespace

    PathAccess path_access(ToolDeps& deps, bool local_caller)
    {
        PathAccess access;
        if (!local_caller)
        {
            return access; // Refuse, kPathRefusedMessage
        }
        if (!deps.own_agent_session_id || deps.own_agent_session_id->empty())
        {
            access.refusal = std::string(kPathSessionOnlyMessage);
            return access;
        }
        access.form = PathForm::Read;
        auto reader = std::make_shared<SessionPathReader>(SessionPathReader{.deps = deps, .session_id = *deps.own_agent_session_id, .scope = std::nullopt});
        access.read = [reader](const std::string& path) { return reader->read(path); };
        return access;
    }

    PathAccess path_access(ToolDeps& deps, const CallContext& context)
    {
        return path_access(deps, context.transport == CallContext::Transport::Stdio && !context.principal.has_value());
    }

    std::expected<std::vector<int>, std::string> parse_remove_attachments(const nlohmann::json& value)
    {
        std::vector<int> indices;
        if (value.is_null())
        {
            return indices;
        }
        const std::string message = "`removeAttachments` must be an array of image numbers (the `n` of the ruling's answerAttachments)";
        if (!value.is_array())
        {
            return std::unexpected(message);
        }
        for (const auto& entry : value)
        {
            if (!entry.is_number_integer() || entry.get<std::int64_t>() < 0 ||
                entry.get<std::int64_t>() > std::numeric_limits<int>::max())
            {
                return std::unexpected(message);
            }
            indices.push_back(static_cast<int>(entry.get<std::int64_t>()));
        }
        return indices;
    }

    std::size_t slot_room(const std::vector<Storage::QuestionAttachmentRecord>& records, Storage::QuestionAttachmentSlot slot,
        std::string_view proposal_id, const std::vector<int>& remove)
    {
        std::size_t staying = 0;
        for (const auto& record : records)
        {
            if (record.slot != slot || record.proposal_id != proposal_id)
            {
                continue;
            }
            if (std::find(remove.begin(), remove.end(), record.index) == remove.end())
            {
                ++staying;
            }
        }
        return staying >= channel_attachments::kChannelAttachmentsMax ? 0 : channel_attachments::kChannelAttachmentsMax - staying;
    }

    std::vector<DroppedAttachment> over_cap(const std::vector<Storage::ChannelAttachmentInput>& files, std::size_t room)
    {
        std::vector<DroppedAttachment> dropped;
        for (std::size_t i = room; i < files.size(); ++i)
        {
            dropped.push_back({.name = files[i].name, .media_type = files[i].media_type, .reason = std::string(kSlotFullReason)});
        }
        return dropped;
    }

    nlohmann::json attachments_json(const std::vector<Storage::QuestionAttachmentRecord>& records)
    {
        nlohmann::json out = nlohmann::json::array();
        for (const auto& record : records)
        {
            out.push_back({
                {"n", record.index},
                {"name", record.name},
                {"mediaType", record.media_type},
                {"bytes", record.bytes},
            });
        }
        return out;
    }

    std::string encode_base64(std::string_view bytes)
    {
        static constexpr char kAlphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
        std::string out;
        out.reserve((bytes.size() + 2) / 3 * 4);
        for (std::size_t i = 0; i < bytes.size(); i += 3)
        {
            const std::size_t left = bytes.size() - i;
            const std::uint32_t a = static_cast<unsigned char>(bytes[i]);
            const std::uint32_t b = left > 1 ? static_cast<unsigned char>(bytes[i + 1]) : 0U;
            const std::uint32_t c = left > 2 ? static_cast<unsigned char>(bytes[i + 2]) : 0U;
            const std::uint32_t triple = (a << 16) | (b << 8) | c;
            out.push_back(kAlphabet[(triple >> 18) & 0x3F]);
            out.push_back(kAlphabet[(triple >> 12) & 0x3F]);
            out.push_back(left > 1 ? kAlphabet[(triple >> 6) & 0x3F] : '=');
            out.push_back(left > 2 ? kAlphabet[triple & 0x3F] : '=');
        }
        return out;
    }

    std::expected<LoadedImages, Error> load_images(Storage::Database& db, const std::vector<Storage::QuestionAttachmentRecord>& records)
    {
        LoadedImages out;
        for (std::size_t i = 0; i < records.size(); ++i)
        {
            const auto& record = records[i];
            auto read = Storage::read_question_attachment(db, record.question_id, record.slot, record.proposal_id, record.index);
            if (!read)
            {
                return std::unexpected(read.error());
            }
            if (!read->has_value())
            {
                continue; // removed meanwhile, or its bytes are gone
            }
            out.images.push_back(Orchestrator::UserImageAttachment{
                .media_type = (*read)->attachment.media_type,
                .data = encode_base64((*read)->content),
                .name = (*read)->attachment.name,
            });
            out.record_of.push_back(i);
        }
        return out;
    }
} // namespace kaarne::Mcp::Tools::question_attachments
