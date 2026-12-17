// SPDX-License-Identifier: AGPL-3.0-or-later
// Platform::Paths -- POSIX backend (Linux; /proc/self/exe).

#include "kaarne/Platform/Paths.hpp"

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <vector>

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

namespace kaarne::Platform
{
    namespace
    {
        [[nodiscard]] std::string octal_mode(mode_t mode)
        {
            char text[16];
            std::snprintf(text, sizeof(text), "%04o", static_cast<unsigned>(mode & 07777));
            return text;
        }
    } // namespace

    std::string path_key(std::string text)
    {
        return text; // POSIX filesystems are case-sensitive: the path is its own key
    }

    std::filesystem::path self_exe()
    {
        std::vector<char> buffer(4096);
        while (true)
        {
            const ssize_t len = ::readlink("/proc/self/exe", buffer.data(), buffer.size());
            if (len < 0)
            {
                return {};
            }
            if (static_cast<std::size_t>(len) < buffer.size())
            {
                return std::filesystem::path(std::string(buffer.data(), static_cast<std::size_t>(len)));
            }
            if (buffer.size() >= (1U << 20))
            {
                return {};
            }
            buffer.resize(buffer.size() * 2);
        }
    }

    std::string self_module_identity()
    {
        return {}; // a PE/CodeView notion: nothing to report on POSIX
    }

    char path_list_separator()
    {
        return ':';
    }

    const char* user_home_env_var() noexcept
    {
        return "HOME";
    }

    std::vector<std::string> temp_dir_env_names()
    {
        return {"TEMP", "TMP", "TMPDIR"};
    }

    std::expected<void, FileError> write_secret_file(const std::filesystem::path& path, std::string_view bytes)
    {
        const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
        if (fd < 0)
        {
            return std::unexpected(FileError{FileError::Stage::open, "could not open " + path.string() + ": " + std::strerror(errno)});
        }
        std::size_t written = 0;
        while (written < bytes.size())
        {
            const ssize_t n = ::write(fd, bytes.data() + written, bytes.size() - written);
            if (n < 0)
            {
                if (errno == EINTR)
                {
                    continue;
                }
                const std::string reason = std::strerror(errno);
                ::close(fd);
                return std::unexpected(FileError{FileError::Stage::write, "write failed for " + path.string() + ": " + reason});
            }
            written += static_cast<std::size_t>(n);
        }
        if (::close(fd) != 0)
        {
            return std::unexpected(FileError{FileError::Stage::write, "close failed for " + path.string() + ": " + std::strerror(errno)});
        }
        return {};
    }

    void create_private_file_if_missing(const std::filesystem::path& path)
    {
        const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
        if (fd >= 0)
        {
            ::close(fd);
        }
        // EEXIST (the normal case) and every other failure: leave it to the caller's own open to report.
    }

    std::error_code ensure_private_dir(const std::filesystem::path& path)
    {
        std::error_code ec;
        if (path.empty() || std::filesystem::is_directory(path, ec))
        {
            return {};
        }
        // Missing ancestors, deepest first; then create them top-down so each gets 0700.
        std::vector<std::filesystem::path> missing;
        for (std::filesystem::path p = path; !p.empty(); p = p.parent_path())
        {
            std::error_code probe;
            if (std::filesystem::exists(p, probe))
            {
                break;
            }
            missing.push_back(p);
            if (p == p.parent_path())
            {
                break;
            }
        }
        for (auto it = missing.rbegin(); it != missing.rend(); ++it)
        {
            if (::mkdir(it->c_str(), 0700) != 0 && errno != EEXIST)
            {
                return std::error_code(errno, std::generic_category());
            }
        }
        return {};
    }

    std::optional<std::string> check_private(const std::filesystem::path& path)
    {
        struct stat st{};
        if (::stat(path.c_str(), &st) != 0)
        {
            return std::nullopt;
        }
        if ((st.st_mode & 0077) == 0)
        {
            return std::nullopt;
        }
        const bool is_dir = S_ISDIR(st.st_mode);
        return path.string() + " is accessible by group/other (mode " + octal_mode(st.st_mode) +
               ") but holds secrets (tokens, credentials, or the database) -- run: chmod " + (is_dir ? "700 " : "600 ") + path.string();
    }

    bool directory_held_open(const std::filesystem::path&)
    {
        return false; // a process's cwd never stops a delete on POSIX
    }
} // namespace kaarne::Platform
