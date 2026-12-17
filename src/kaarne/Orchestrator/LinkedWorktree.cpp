// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Orchestrator/LinkedWorktree.hpp"

#include "kaarne/Storage/PathNormalize.hpp"
#include "kaarne/Utf8Path.hpp"

#include <algorithm>
#include <cctype>
#include <fstream>
#include <string>
#include <system_error>

namespace kaarne::Orchestrator
{
    namespace
    {
        [[nodiscard]] std::string lowered_normalized(const std::filesystem::path& path)
        {
            std::string text = Storage::normalize_path(kaarne::utf8_string(path));
            std::ranges::transform(text, text.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            return text;
        }

        [[nodiscard]] bool same_path(const std::filesystem::path& a, const std::filesystem::path& b)
        {
            return lowered_normalized(a) == lowered_normalized(b);
        }

        // First line of a git metadata file, right-trimmed (a CR-terminated
        // file); false when unreadable or empty.
        [[nodiscard]] bool read_metadata_line(const std::filesystem::path& file, std::string& line)
        {
            std::ifstream stream(file);
            if (!std::getline(stream, line))
            {
                return false;
            }
            while (!line.empty() && (line.back() == '\r' || line.back() == ' ' || line.back() == '\t'))
            {
                line.pop_back();
            }
            return !line.empty();
        }
    } // namespace

    std::optional<std::filesystem::path> linked_worktree_main_checkout(const std::filesystem::path& worktree)
    {
        std::error_code ec;
        const auto git_file = std::filesystem::weakly_canonical(worktree / ".git", ec);
        if (ec || !std::filesystem::is_regular_file(git_file, ec) || ec)
        {
            return std::nullopt;
        }
        std::string git_line;
        if (!read_metadata_line(git_file, git_line) || !git_line.starts_with("gitdir: "))
        {
            return std::nullopt;
        }
        auto git_dir = kaarne::path_from_utf8(git_line.substr(8));
        if (git_dir.is_relative())
        {
            git_dir = git_file.parent_path() / git_dir;
        }
        git_dir = std::filesystem::weakly_canonical(git_dir, ec);
        if (ec || !std::filesystem::is_directory(git_dir, ec) || ec)
        {
            return std::nullopt;
        }
        std::string common_line;
        if (!read_metadata_line(git_dir / "commondir", common_line))
        {
            return std::nullopt;
        }
        auto common_dir = kaarne::path_from_utf8(common_line);
        if (common_dir.is_relative())
        {
            common_dir = git_dir / common_dir;
        }
        common_dir = std::filesystem::weakly_canonical(common_dir, ec);
        if (ec || common_dir.filename() != ".git" || !std::filesystem::is_directory(common_dir, ec) || ec)
        {
            return std::nullopt;
        }
        // The expected shape: <main>/.git/worktrees/<name>, and the worktree's
        // own back-reference (<name>/gitdir) names this very .git file.
        if (!same_path(git_dir.parent_path(), common_dir / "worktrees"))
        {
            return std::nullopt;
        }
        std::string back_line;
        if (!read_metadata_line(git_dir / "gitdir", back_line))
        {
            return std::nullopt;
        }
        auto back_path = kaarne::path_from_utf8(back_line);
        if (back_path.is_relative())
        {
            back_path = git_dir / back_path;
        }
        back_path = std::filesystem::weakly_canonical(back_path, ec);
        if (ec || !same_path(back_path, git_file))
        {
            return std::nullopt;
        }
        const auto main_checkout = common_dir.parent_path();
        if (main_checkout.empty() || !std::filesystem::is_directory(main_checkout, ec) || ec)
        {
            return std::nullopt;
        }
        return main_checkout;
    }
} // namespace kaarne::Orchestrator
