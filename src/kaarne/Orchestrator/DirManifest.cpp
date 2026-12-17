// SPDX-License-Identifier: AGPL-3.0-or-later
// See DirManifest.hpp.
#include "kaarne/Orchestrator/DirManifest.hpp"

#include "kaarne/Platform/LogFile.hpp"
#include "kaarne/Platform/Time.hpp"
#include "kaarne/Utf8Path.hpp"

#include <nlohmann/json.hpp>

#include <array>
#include <atomic>
#include <cstdio>
#include <ctime>
#include <fstream>
#include <iostream>
#include <iterator>
#include <system_error>

namespace kaarne::Orchestrator
{
    namespace
    {
        constexpr std::array<DirKind, 8> kAllKinds{DirKind::SessionBuild, DirKind::ExtraBuild, DirKind::TestScratch, DirKind::JobLogs,
            DirKind::JobTemp, DirKind::Scratch, DirKind::Evidence, DirKind::Legacy};

        constexpr std::array<DirMadeBy, 3> kAllMadeBy{DirMadeBy::Daemon, DirMadeBy::AgentReserve, DirMadeBy::Adopted};

        // A manifest is a few hundred bytes; anything far larger is not one.
        constexpr std::uintmax_t kMaxManifestBytes = 64 * 1024;

        std::atomic<unsigned long long> temp_counter{0};

        // "YYYY-MM-DDTHH:MM:SSZ", digits where digits belong.
        [[nodiscard]] bool is_manifest_time(std::string_view text) noexcept
        {
            constexpr std::string_view shape = "dddd-dd-ddTdd:dd:ddZ";
            if (text.size() != shape.size())
            {
                return false;
            }
            for (std::size_t i = 0; i < shape.size(); ++i)
            {
                const char want = shape[i];
                const char got = text[i];
                if (want == 'd' ? (got < '0' || got > '9') : got != want)
                {
                    return false;
                }
            }
            return true;
        }

        [[nodiscard]] nlohmann::json string_or_null(const std::string& value)
        {
            return value.empty() ? nlohmann::json(nullptr) : nlohmann::json(value);
        }

        [[nodiscard]] DirManifestRead unmanifested(UnmanifestedReason reason, std::string detail, std::optional<int> schema_seen = std::nullopt)
        {
            DirManifestRead read;
            read.status = DirManifestStatus::Unmanifested;
            read.reason = reason;
            read.detail = std::move(detail);
            read.schema_seen = schema_seen;
            return read;
        }

        // An optional string field: absent or null -> "", a string -> it, anything else -> false.
        [[nodiscard]] bool read_optional_string(const nlohmann::json& object, const char* key, std::string& out)
        {
            const auto it = object.find(key);
            if (it == object.end() || it->is_null())
            {
                out.clear();
                return true;
            }
            if (!it->is_string())
            {
                return false;
            }
            out = it->get<std::string>();
            return true;
        }

        [[nodiscard]] DirManifestRead parse_dir_manifest_impl(std::string_view text)
        {
            const nlohmann::json doc = nlohmann::json::parse(text.begin(), text.end(), nullptr, /*allow_exceptions=*/false);
            if (doc.is_discarded() || !doc.is_object())
            {
                return unmanifested(UnmanifestedReason::Corrupt, "not a JSON object");
            }

            const auto schema_it = doc.find("schema");
            if (schema_it == doc.end() || !schema_it->is_number_integer())
            {
                return unmanifested(UnmanifestedReason::WrongSchema, "no integer \"schema\"");
            }
            const auto schema64 = schema_it->get<long long>();
            const int schema = schema64 > 1'000'000 ? 1'000'000 : (schema64 < -1'000'000 ? -1'000'000 : static_cast<int>(schema64));
            if (schema != kDirManifestSchema)
            {
                return unmanifested(UnmanifestedReason::WrongSchema,
                    "schema " + std::to_string(schema) + ", this binary reads schema " + std::to_string(kDirManifestSchema), schema);
            }

            DirManifest manifest;
            manifest.schema = schema;

            const auto kind_it = doc.find("kind");
            if (kind_it == doc.end() || !kind_it->is_string())
            {
                return unmanifested(UnmanifestedReason::Invalid, "no string \"kind\"", schema);
            }
            const auto kind = parse_dir_kind(kind_it->get_ref<const std::string&>());
            if (!kind)
            {
                return unmanifested(UnmanifestedReason::Invalid, "unknown kind \"" + kind_it->get<std::string>() + "\"", schema);
            }
            manifest.kind = *kind;

            const auto made_by_it = doc.find("madeBy");
            if (made_by_it == doc.end() || !made_by_it->is_string())
            {
                return unmanifested(UnmanifestedReason::Invalid, "no string \"madeBy\"", schema);
            }
            const auto made_by = parse_dir_made_by(made_by_it->get_ref<const std::string&>());
            if (!made_by)
            {
                return unmanifested(UnmanifestedReason::Invalid, "unknown madeBy \"" + made_by_it->get<std::string>() + "\"", schema);
            }
            manifest.made_by = *made_by;

            const auto created_it = doc.find("createdAt");
            if (created_it == doc.end() || !created_it->is_string() || !is_manifest_time(created_it->get_ref<const std::string&>()))
            {
                return unmanifested(UnmanifestedReason::Invalid, "no \"createdAt\" of the form YYYY-MM-DDTHH:MM:SSZ", schema);
            }
            manifest.created_at = created_it->get<std::string>();

            if (!read_optional_string(doc, "keepUntil", manifest.keep_until) ||
                (!manifest.keep_until.empty() && !is_manifest_time(manifest.keep_until)))
            {
                return unmanifested(UnmanifestedReason::Invalid, "\"keepUntil\" is neither null nor YYYY-MM-DDTHH:MM:SSZ", schema);
            }

            struct OptionalField
            {
                const char* key;
                std::string* target;
            };
            const std::array<OptionalField, 6> fields{{
                {"ownerSessionId", &manifest.owner_session_id},
                {"ownerWorkingDir", &manifest.owner_working_dir},
                {"workspace", &manifest.workspace},
                {"repo", &manifest.repo},
                {"taskId", &manifest.task_id},
                {"label", &manifest.label},
            }};
            for (const auto& field : fields)
            {
                if (!read_optional_string(doc, field.key, *field.target))
                {
                    return unmanifested(UnmanifestedReason::Invalid, std::string("\"") + field.key + "\" is neither a string nor null", schema);
                }
            }

            DirManifestRead read;
            read.status = DirManifestStatus::Manifested;
            read.reason = UnmanifestedReason::None;
            read.manifest = std::move(manifest);
            read.schema_seen = schema;
            return read;
        }

        [[nodiscard]] std::filesystem::path temp_path_for(const std::filesystem::path& dir)
        {
            const auto n = temp_counter.fetch_add(1, std::memory_order_relaxed);
            return dir /
                path_from_utf8(std::string(kDirManifestFileName) + ".tmp-" + std::to_string(Platform::current_process_id()) + "-" +
                    std::to_string(n));
        }

        [[nodiscard]] bool write_whole_file(const std::filesystem::path& path, const std::string& text, std::string& error)
        {
            std::ofstream out(path, std::ios::binary | std::ios::trunc);
            if (!out.is_open())
            {
                error = "cannot open " + utf8_string(path) + " for writing";
                return false;
            }
            out.write(text.data(), static_cast<std::streamsize>(text.size()));
            out.close();
            if (out.fail())
            {
                error = "cannot write " + utf8_string(path);
                return false;
            }
            return true;
        }

        [[nodiscard]] DirManifestWrite write_impl(const std::filesystem::path& dir, const DirManifestSpec& spec, std::chrono::system_clock::time_point now)
        {
            DirManifestWrite result;
            result.path = dir / path_from_utf8(kDirManifestFileName);

            std::error_code dir_ec;
            if (!std::filesystem::is_directory(dir, dir_ec) || dir_ec)
            {
                result.outcome = DirManifestWriteOutcome::Failed;
                result.error = utf8_string(dir) + " is not an existing directory";
                return result;
            }

            const DirManifestRead existing = read_dir_manifest(dir);
            if (existing.manifested() ||
                (existing.reason == UnmanifestedReason::WrongSchema && existing.schema_seen.has_value() && *existing.schema_seen > kDirManifestSchema))
            {
                result.outcome = DirManifestWriteOutcome::AlreadyPresent;
                return result;
            }

            const std::string text = serialize_dir_manifest(make_dir_manifest(spec, now));
            const std::filesystem::path tmp = temp_path_for(dir);
            if (!write_whole_file(tmp, text, result.error))
            {
                std::error_code rm_ec;
                std::filesystem::remove(tmp, rm_ec);
                result.outcome = DirManifestWriteOutcome::Failed;
                return result;
            }

            if (existing.reason == UnmanifestedReason::Missing)
            {
                bool exists = false;
                if (Platform::rename_no_replace(tmp, result.path, exists))
                {
                    result.outcome = DirManifestWriteOutcome::Written;
                    return result;
                }
                std::error_code rm_ec;
                std::filesystem::remove(tmp, rm_ec);
                if (exists && read_dir_manifest(dir).manifested())
                {
                    // A concurrent writer got there first with a valid manifest: keep it.
                    result.outcome = DirManifestWriteOutcome::AlreadyPresent;
                    return result;
                }
                result.outcome = DirManifestWriteOutcome::Failed;
                result.error = exists ? utf8_string(result.path) + " appeared concurrently and is not a valid manifest"
                                      : "cannot rename the manifest into " + utf8_string(result.path);
                return result;
            }

            // Unreadable / corrupt / invalid / an older schema: replace it.
            std::error_code rename_ec;
            std::filesystem::rename(tmp, result.path, rename_ec);
            if (rename_ec)
            {
                std::error_code rm_ec;
                std::filesystem::remove(tmp, rm_ec);
                result.outcome = DirManifestWriteOutcome::Failed;
                result.error = "cannot replace " + utf8_string(result.path) + " (" + std::string(unmanifested_reason_name(existing.reason)) +
                    "): " + rename_ec.message();
                return result;
            }
            result.outcome = DirManifestWriteOutcome::Replaced;
            return result;
        }
    } // namespace

    std::string_view dir_kind_name(DirKind kind) noexcept
    {
        switch (kind)
        {
        case DirKind::SessionBuild:
            return "session-build";
        case DirKind::ExtraBuild:
            return "extra-build";
        case DirKind::TestScratch:
            return "test-scratch";
        case DirKind::JobLogs:
            return "job-logs";
        case DirKind::JobTemp:
            return "job-temp";
        case DirKind::Scratch:
            return "scratch";
        case DirKind::Evidence:
            return "evidence";
        case DirKind::Legacy:
            return "legacy";
        }
        return "legacy";
    }

    std::optional<DirKind> parse_dir_kind(std::string_view name) noexcept
    {
        for (const DirKind kind : kAllKinds)
        {
            if (dir_kind_name(kind) == name)
            {
                return kind;
            }
        }
        return std::nullopt;
    }

    std::span<const DirKind> all_dir_kinds() noexcept
    {
        return kAllKinds;
    }

    std::string_view dir_made_by_name(DirMadeBy made_by) noexcept
    {
        switch (made_by)
        {
        case DirMadeBy::Daemon:
            return "daemon";
        case DirMadeBy::AgentReserve:
            return "agent-reserve";
        case DirMadeBy::Adopted:
            return "adopted";
        }
        return "daemon";
    }

    std::optional<DirMadeBy> parse_dir_made_by(std::string_view name) noexcept
    {
        for (const DirMadeBy made_by : kAllMadeBy)
        {
            if (dir_made_by_name(made_by) == name)
            {
                return made_by;
            }
        }
        return std::nullopt;
    }

    std::span<const DirMadeBy> all_dir_made_by() noexcept
    {
        return kAllMadeBy;
    }

    std::string_view dir_manifest_status_name(DirManifestStatus status) noexcept
    {
        return status == DirManifestStatus::Manifested ? "manifested" : "unmanifested";
    }

    std::string_view unmanifested_reason_name(UnmanifestedReason reason) noexcept
    {
        switch (reason)
        {
        case UnmanifestedReason::None:
            return "none";
        case UnmanifestedReason::Missing:
            return "missing";
        case UnmanifestedReason::Unreadable:
            return "unreadable";
        case UnmanifestedReason::Corrupt:
            return "corrupt";
        case UnmanifestedReason::WrongSchema:
            return "wrong-schema";
        case UnmanifestedReason::Invalid:
            return "invalid";
        }
        return "invalid";
    }

    std::string_view dir_manifest_write_outcome_name(DirManifestWriteOutcome outcome) noexcept
    {
        switch (outcome)
        {
        case DirManifestWriteOutcome::Written:
            return "written";
        case DirManifestWriteOutcome::Replaced:
            return "replaced";
        case DirManifestWriteOutcome::AlreadyPresent:
            return "already-present";
        case DirManifestWriteOutcome::Failed:
            return "failed";
        }
        return "failed";
    }

    std::string format_dir_manifest_time(std::chrono::system_clock::time_point time)
    {
        const std::time_t seconds = std::chrono::system_clock::to_time_t(time);
        std::tm utc{};
        if (!Platform::utc_tm(seconds, utc))
        {
            return "1970-01-01T00:00:00Z";
        }
        char stamp[32] = {};
        std::strftime(stamp, sizeof(stamp), "%Y-%m-%dT%H:%M:%SZ", &utc);
        return stamp;
    }

    DirManifest make_dir_manifest(const DirManifestSpec& spec, std::chrono::system_clock::time_point now)
    {
        DirManifest manifest;
        manifest.schema = kDirManifestSchema;
        manifest.kind = spec.kind;
        manifest.made_by = spec.made_by;
        manifest.owner_session_id = spec.owner_session_id;
        manifest.owner_working_dir = spec.owner_working_dir.empty() ? std::string{} : utf8_string(spec.owner_working_dir);
        manifest.workspace = spec.workspace;
        manifest.repo = spec.repo;
        manifest.task_id = spec.task_id;
        manifest.label = spec.label;
        manifest.created_at = format_dir_manifest_time(now);
        if (spec.keep_for.has_value())
        {
            manifest.keep_until = format_dir_manifest_time(now + *spec.keep_for);
        }
        return manifest;
    }

    std::string serialize_dir_manifest(const DirManifest& manifest)
    {
        // nlohmann::json (ordered by key) is fine: readers look keys up by name.
        const nlohmann::json doc{
            {"schema", manifest.schema},
            {"kind", std::string(dir_kind_name(manifest.kind))},
            {"ownerSessionId", string_or_null(manifest.owner_session_id)},
            {"ownerWorkingDir", string_or_null(manifest.owner_working_dir)},
            {"workspace", string_or_null(manifest.workspace)},
            {"repo", string_or_null(manifest.repo)},
            {"taskId", string_or_null(manifest.task_id)},
            {"createdAt", manifest.created_at},
            {"keepUntil", string_or_null(manifest.keep_until)},
            {"label", string_or_null(manifest.label)},
            {"madeBy", std::string(dir_made_by_name(manifest.made_by))},
        };
        // `replace`: a path that is not valid UTF-8 is written with U+FFFD, never a throw.
        return doc.dump(2, ' ', false, nlohmann::json::error_handler_t::replace) + "\n";
    }

    DirManifestRead parse_dir_manifest(std::string_view text) noexcept
    {
        try
        {
            return parse_dir_manifest_impl(text);
        }
        catch (...)
        {
            try
            {
                return unmanifested(UnmanifestedReason::Corrupt, "the manifest text could not be parsed");
            }
            catch (...)
            {
                return DirManifestRead{.status = DirManifestStatus::Unmanifested, .reason = UnmanifestedReason::Corrupt};
            }
        }
    }

    DirManifestRead read_dir_manifest(const std::filesystem::path& dir) noexcept
    {
        try
        {
            const std::filesystem::path path = dir / path_from_utf8(kDirManifestFileName);
            std::error_code ec;
            const auto status = std::filesystem::status(path, ec);
            if (ec || !std::filesystem::exists(status))
            {
                if (ec && ec != std::errc::no_such_file_or_directory && ec != std::errc::not_a_directory)
                {
                    return unmanifested(UnmanifestedReason::Unreadable, "cannot stat " + utf8_string(path) + ": " + ec.message());
                }
                return unmanifested(UnmanifestedReason::Missing, "no " + std::string(kDirManifestFileName));
            }
            if (!std::filesystem::is_regular_file(status))
            {
                return unmanifested(UnmanifestedReason::Unreadable, utf8_string(path) + " is not a regular file");
            }
            const auto size = std::filesystem::file_size(path, ec);
            if (ec || size > kMaxManifestBytes)
            {
                return unmanifested(UnmanifestedReason::Unreadable, ec ? "cannot size " + utf8_string(path) : utf8_string(path) + " is too large");
            }
            std::ifstream in(path, std::ios::binary);
            if (!in.is_open())
            {
                return unmanifested(UnmanifestedReason::Unreadable, "cannot open " + utf8_string(path));
            }
            const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
            if (in.bad())
            {
                return unmanifested(UnmanifestedReason::Unreadable, "cannot read " + utf8_string(path));
            }
            return parse_dir_manifest(text);
        }
        catch (...)
        {
            return DirManifestRead{.status = DirManifestStatus::Unmanifested, .reason = UnmanifestedReason::Unreadable};
        }
    }

    DirManifestWrite write_dir_manifest_if_absent(
        const std::filesystem::path& dir, const DirManifestSpec& spec, std::chrono::system_clock::time_point now) noexcept
    {
        try
        {
            return write_impl(dir, spec, now);
        }
        catch (const std::exception& e)
        {
            DirManifestWrite failed;
            failed.outcome = DirManifestWriteOutcome::Failed;
            try
            {
                failed.error = e.what();
            }
            catch (...)
            {
            }
            return failed;
        }
        catch (...)
        {
            return DirManifestWrite{.outcome = DirManifestWriteOutcome::Failed};
        }
    }

    std::string_view dir_manifest_renew_outcome_name(DirManifestRenewOutcome outcome) noexcept
    {
        switch (outcome)
        {
        case DirManifestRenewOutcome::Extended:
            return "extended";
        case DirManifestRenewOutcome::NotExtended:
            return "not-extended";
        case DirManifestRenewOutcome::NotOwner:
            return "not-owner";
        case DirManifestRenewOutcome::Unmanifested:
            return "unmanifested";
        case DirManifestRenewOutcome::Failed:
            return "failed";
        }
        return "failed";
    }

    DirManifestRenew extend_dir_manifest_keep_until(const std::filesystem::path& dir, std::string_view owner_session_id,
        std::chrono::seconds keep_for, std::chrono::system_clock::time_point now) noexcept
    {
        DirManifestRenew result;
        try
        {
            const DirManifestRead existing = read_dir_manifest(dir);
            if (!existing.manifested())
            {
                result.outcome = DirManifestRenewOutcome::Unmanifested;
                result.error = existing.detail;
                return result;
            }
            DirManifest manifest = *existing.manifest;
            result.previous_keep_until = manifest.keep_until;
            result.keep_until = manifest.keep_until;
            result.manifest = manifest;
            if (owner_session_id.empty() || manifest.owner_session_id != owner_session_id)
            {
                result.outcome = DirManifestRenewOutcome::NotOwner;
                result.error = "the manifest in " + utf8_string(dir) + " does not name the calling session as its owner";
                return result;
            }
            // The fixed "YYYY-MM-DDTHH:MM:SSZ" shape sorts as text.
            const std::string candidate = format_dir_manifest_time(now + keep_for);
            if (!manifest.keep_until.empty() && manifest.keep_until >= candidate)
            {
                result.outcome = DirManifestRenewOutcome::NotExtended;
                return result;
            }
            manifest.keep_until = candidate;
            const std::filesystem::path path = dir / path_from_utf8(kDirManifestFileName);
            const std::filesystem::path tmp = temp_path_for(dir);
            if (!write_whole_file(tmp, serialize_dir_manifest(manifest), result.error))
            {
                std::error_code rm_ec;
                std::filesystem::remove(tmp, rm_ec);
                result.outcome = DirManifestRenewOutcome::Failed;
                return result;
            }
            std::error_code rename_ec;
            std::filesystem::rename(tmp, path, rename_ec);
            if (rename_ec)
            {
                std::error_code rm_ec;
                std::filesystem::remove(tmp, rm_ec);
                result.outcome = DirManifestRenewOutcome::Failed;
                result.error = "cannot replace " + utf8_string(path) + ": " + rename_ec.message();
                return result;
            }
            result.outcome = DirManifestRenewOutcome::Extended;
            result.keep_until = candidate;
            result.manifest = std::move(manifest);
            return result;
        }
        catch (...)
        {
            result.outcome = DirManifestRenewOutcome::Failed;
            if (result.error.empty())
            {
                result.error = "unexpected error while renewing the manifest";
            }
            return result;
        }
    }

    DirManifestWriteOutcome record_dir_manifest(const std::filesystem::path& dir, const DirManifestSpec& spec, std::string_view site) noexcept
    {
        const DirManifestWrite written = write_dir_manifest_if_absent(dir, spec);
        if (written.outcome == DirManifestWriteOutcome::Failed)
        {
            try
            {
                std::cerr << "[kaarne] dir-manifest: " << site << ": " << dir_kind_name(spec.kind) << " manifest not written in "
                          << utf8_string(dir) << ": " << (written.error.empty() ? std::string("unknown error") : written.error)
                          << " (the folder is unmanifested; nothing else is affected)" << std::endl;
            }
            catch (...)
            {
            }
        }
        return written.outcome;
    }
} // namespace kaarne::Orchestrator
