// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/BuildProfile/ContentProfile.hpp"

#include "kaarne/BuildProfile/BuildProfile.hpp"
#include "kaarne/BuildProfile/BuildProfileDetector.hpp"
#include "kaarne/Storage/Database.hpp"
#include "kaarne/Storage/RepoStore.hpp"
#include "kaarne/Utf8Path.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <system_error>

namespace kaarne::Build
{
    namespace
    {
        constexpr std::string_view kCode = "code";
        constexpr std::string_view kDocuments = "documents";

        // Documents are at least this share of the indexed files for the extension share alone to call a repo documents.
        constexpr std::int64_t kDocumentsPercent = 60;

        constexpr auto kDocumentExtensions = std::to_array<std::string_view>({
            "md", "markdown", "mdx", "txt", "rst", "adoc", "asciidoc", "org", "tex", "rtf", "docx", "odt"});
        constexpr auto kCodeExtensions = std::to_array<std::string_view>({
            "c",   "cc",  "cpp", "cxx", "h",   "hh",  "hpp", "hxx",  "inl",  "rs",  "py",   "pyi",  "js", "mjs", "cjs",
            "jsx", "ts",  "tsx", "go",  "java", "kt", "kts", "cs",   "rb",   "php", "swift", "scala", "lua", "gd", "gdshader",
            "sh",  "bash", "ps1", "bat", "cmake", "sql", "html", "css", "scss", "dart", "zig", "hs",  "ex", "exs"});

        [[nodiscard]] std::string lower(std::string_view text)
        {
            std::string out(text);
            std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            return out;
        }

        // The extension of a repo-relative path's file name: the text after its last dot, "" when the name has none or
        // starts with its only dot (".gitignore").
        [[nodiscard]] std::string extension_of(std::string_view path)
        {
            const auto slash = path.find_last_of("/\\");
            const std::string_view name = slash == std::string_view::npos ? path : path.substr(slash + 1);
            const auto dot = name.find_last_of('.');
            if (dot == std::string_view::npos || dot == 0 || dot + 1 >= name.size())
            {
                return {};
            }
            return lower(name.substr(dot + 1));
        }

        [[nodiscard]] std::string files_sentence(const ContentProfileEvidence& e)
        {
            const std::int64_t total = e.documents_files + e.code_files + e.other_files;
            return "Of the " + std::to_string(total) + " indexed files, " + std::to_string(e.documents_files) +
                   " are documents (such as .md and .txt) and " + std::to_string(e.code_files) + " are source code.";
        }
    } // namespace

    nlohmann::json ContentProfile::to_json() const
    {
        return nlohmann::json{{"profile", profile}, {"reasons", reasons}};
    }

    std::optional<ContentProfile> ContentProfile::from_json(const nlohmann::json& j)
    {
        if (!j.is_object() || !j.contains("profile") || !j.at("profile").is_string() || !j.contains("reasons") || !j.at("reasons").is_array())
        {
            return std::nullopt;
        }
        ContentProfile out;
        out.profile = j.at("profile").get<std::string>();
        if (out.profile != kCode && out.profile != kDocuments)
        {
            return std::nullopt;
        }
        for (const auto& reason : j.at("reasons"))
        {
            if (!reason.is_string())
            {
                return std::nullopt;
            }
            out.reasons.push_back(reason.get<std::string>());
        }
        return out;
    }

    bool is_document_extension(std::string_view extension)
    {
        return std::find(kDocumentExtensions.begin(), kDocumentExtensions.end(), extension) != kDocumentExtensions.end();
    }

    bool is_code_extension(std::string_view extension)
    {
        return std::find(kCodeExtensions.begin(), kCodeExtensions.end(), extension) != kCodeExtensions.end();
    }

    ContentProfile classify_content_profile(const ContentProfileEvidence& e)
    {
        ContentProfile out;
        const bool has_build = !e.build_system.empty();
        const std::int64_t total = e.documents_files + e.code_files + e.other_files;
        const std::string build_sentence =
            "A build system was detected at the root (" + e.build_system + "), which is how a code project looks.";
        const std::string obsidian_sentence = "The root has an .obsidian directory, which is how an Obsidian vault looks.";

        if (e.obsidian && has_build)
        {
            out.reasons.push_back(obsidian_sentence);
            out.reasons.push_back(build_sentence);
            if (e.documents_files > e.code_files)
            {
                out.profile = std::string(kDocuments);
                out.reasons.push_back("Both are present, and documents are the larger part of the indexed files (" +
                                      std::to_string(e.documents_files) + " against " + std::to_string(e.code_files) +
                                      " source files), so it reads as documents.");
            }
            else if (e.documents_files == 0 && e.code_files == 0)
            {
                out.profile = std::string(kCode);
                out.reasons.push_back(
                    "Both are present and no document or source file is indexed to tell them apart, so the build system stands: code.");
            }
            else
            {
                out.profile = std::string(kCode);
                out.reasons.push_back("Both are present, and source files are at least as many as documents in the indexed files (" +
                                      std::to_string(e.code_files) + " against " + std::to_string(e.documents_files) +
                                      "), so it reads as code.");
            }
        }
        else if (e.obsidian)
        {
            out.profile = std::string(kDocuments);
            out.reasons.push_back(obsidian_sentence);
            if (total > 0)
            {
                out.reasons.push_back(files_sentence(e));
            }
        }
        else if (has_build)
        {
            out.profile = std::string(kCode);
            out.reasons.push_back(build_sentence);
            if (total > 0)
            {
                out.reasons.push_back(files_sentence(e));
            }
        }
        else if (total == 0)
        {
            out.profile = std::string(kCode);
            out.reasons.push_back("Nothing is indexed yet and no vault or build marker was found, so it is treated as code.");
        }
        else if (e.documents_files * 100 >= total * kDocumentsPercent)
        {
            out.profile = std::string(kDocuments);
            out.reasons.push_back(files_sentence(e));
            out.reasons.push_back("Documents are at least " + std::to_string(kDocumentsPercent) + " % of the indexed files, so it reads as documents.");
        }
        else
        {
            out.profile = std::string(kCode);
            out.reasons.push_back(files_sentence(e));
            out.reasons.push_back("Documents are under " + std::to_string(kDocumentsPercent) + " % of the indexed files, so it is treated as code.");
        }

        if (e.checkout_present && !e.own_git_repository)
        {
            out.reasons.push_back("It is not its own git repository.");
        }
        return out;
    }

    std::expected<ContentProfileEvidence, kaarne::Error> gather_content_profile_evidence(kaarne::Storage::Database& db, std::int64_t repo_id)
    {
        ContentProfileEvidence evidence;

        auto local_root = kaarne::Storage::repo_local_root(db, repo_id);
        if (!local_root)
        {
            return std::unexpected(local_root.error());
        }
        if (local_root->has_value() && !(**local_root).empty())
        {
            const std::filesystem::path root = kaarne::path_from_utf8(**local_root);
            std::error_code ec;
            if (std::filesystem::is_directory(root, ec) && !ec)
            {
                evidence.checkout_present = true;
                ec.clear();
                evidence.obsidian = std::filesystem::is_directory(root / ".obsidian", ec);
                ec.clear();
                evidence.own_git_repository = std::filesystem::exists(root / ".git", ec);
                // Marker detection only: the root-level files, never the recursive secondary scan (a deadline of "now"
                // cuts it before it starts) and never the `.kaarne/build.json` overlay.
                const BuildProfile detected = detect_build_profile(root, std::chrono::steady_clock::now());
                if (detected.system != BuildSystem::None)
                {
                    evidence.build_system = to_string(detected.system);
                }
            }
        }

        auto paths = kaarne::Storage::list_repo_file_paths(db, repo_id);
        if (!paths)
        {
            return std::unexpected(paths.error());
        }
        for (const std::string& path : *paths)
        {
            const std::string extension = extension_of(path);
            if (is_document_extension(extension))
            {
                ++evidence.documents_files;
            }
            else if (is_code_extension(extension))
            {
                ++evidence.code_files;
            }
            else
            {
                ++evidence.other_files;
            }
        }
        return evidence;
    }

    std::expected<ContentProfile, kaarne::Error> detect_content_profile(kaarne::Storage::Database& db, std::int64_t repo_id)
    {
        auto evidence = gather_content_profile_evidence(db, repo_id);
        if (!evidence)
        {
            return std::unexpected(evidence.error());
        }
        return classify_content_profile(*evidence);
    }

    std::expected<ContentProfile, kaarne::Error> refresh_content_profile(kaarne::Storage::Database& db, std::int64_t repo_id)
    {
        auto detected = detect_content_profile(db, repo_id);
        if (!detected)
        {
            return std::unexpected(detected.error());
        }
        if (auto written = kaarne::Storage::set_repo_content_profile_json(db, repo_id, detected->to_json().dump()); !written)
        {
            return std::unexpected(written.error());
        }
        return detected;
    }

    std::expected<std::size_t, kaarne::Error> backfill_content_profiles(kaarne::Storage::Database& db)
    {
        auto missing = kaarne::Storage::list_repos_without_content_profile(db);
        if (!missing)
        {
            return std::unexpected(missing.error());
        }
        std::size_t filled = 0;
        std::optional<kaarne::Error> first_error;
        for (const auto& row : *missing)
        {
            if (auto refreshed = refresh_content_profile(db, row.repo_id); refreshed)
            {
                ++filled;
            }
            else if (!first_error)
            {
                first_error = refreshed.error();
            }
        }
        if (first_error)
        {
            return std::unexpected(*first_error);
        }
        return filled;
    }

    nlohmann::json content_profile_wire(const std::string& guess_json, const std::string& override_profile)
    {
        std::optional<ContentProfile> guess;
        if (!guess_json.empty())
        {
            try
            {
                guess = ContentProfile::from_json(nlohmann::json::parse(guess_json));
            }
            catch (const std::exception&)
            {
                guess.reset(); // a corrupt cached row reads as never guessed
            }
        }
        const bool by_hand = override_profile == kCode || override_profile == kDocuments;
        if (!guess && !by_hand)
        {
            return nullptr;
        }
        return nlohmann::json{
            {"profile", by_hand ? override_profile : guess->profile},
            {"reasons", guess ? nlohmann::json(guess->reasons) : nlohmann::json::array()},
            {"setByHand", by_hand},
            {"guessedProfile", guess ? nlohmann::json(guess->profile) : nlohmann::json(nullptr)},
        };
    }
} // namespace kaarne::Build
