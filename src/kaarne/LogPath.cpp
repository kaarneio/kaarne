// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/LogPath.hpp"
#include "kaarne/AsyncLog.hpp"

#include "kaarne/Brand.hpp"
#include "kaarne/Env.hpp"
#include "kaarne/HomeMigration.hpp"
#include "kaarne/Platform/LogFile.hpp"
#include "kaarne/Platform/Paths.hpp"
#include "kaarne/ProjectRoot.hpp"

#include <cstddef>
#include <cstring>
#include <filesystem>
#include <system_error>
#include <type_traits>
#include <utility>

namespace kaarne
{
    namespace
    {
        void add_candidate(std::vector<std::string>& out, const std::optional<std::string>& value)
        {
            if (value && !value->empty())
            {
                out.push_back(*value);
            }
        }

        // Key layout: the roots joined by kRootSep, then kCwdMark + the
        // absolute cwd at the call, then kProfileMark + the user profile (the
        // default data root is under it: DB-LOCATION-CWD).
        constexpr char kRootSep = '\x1f';
        constexpr char kCwdMark = '\x1e';
        constexpr char kProfileMark = '\x1d';
    } // namespace

    namespace
    {
        // Lexical form for comparing two spellings of one directory: '/' and
        // '\' alike, no trailing separators, and this platform's case rule
        // (Platform::path_key: folded on Windows). No file-system access
        // (log_root_candidates runs per log line).
        std::string comparable_dir(std::string path)
        {
            for (char& c : path)
            {
                if (c == '\\')
                {
                    c = '/';
                }
            }
            while (path.size() > 1 && path.back() == '/')
            {
                path.pop_back();
            }
            return Platform::path_key(std::move(path));
        }
    } // namespace

    namespace
    {
        // The default location Orchestrator::kaarne_home_dir() falls back to
        // (RootsConfig.cpp; Kaarne core does not link Orchestrator):
        // %USERPROFILE%\.kaarne on Windows, $HOME/.kaarne elsewhere
        // (HomeMigration.hpp). Both profile variables are checked on every OS
        // (an unset one never matches).
        [[nodiscard]] bool names_default_home(const std::string& value)
        {
            const std::string key = comparable_dir(value);
            for (const char* profile_var : {"USERPROFILE", "HOME"})
            {
                const auto profile = getenv_string(profile_var);
                if (!profile || profile->empty())
                {
                    continue;
                }
                if (key == comparable_dir(*profile + "/" + std::string(Brand::kHomeDirName)))
                {
                    return true;
                }
            }
            return false;
        }
    } // namespace

    std::optional<std::string> explicit_private_kaarne_home()
    {
        auto home = brand_env("HOME");
        if (!home || home->empty())
        {
            return std::nullopt;
        }
        // Merely naming the default home (e.g. the Codex MCP config) is not private: the pre-54bb54cb behaviour.
        return names_default_home(*home) ? std::nullopt : home;
    }

    namespace
    {
        // CLAUDE_PROJECT_DIR is ambient and counts only for a source checkout, the
        // database's own rule (ProjectRoot.hpp). This runs per log line: the two stats happen once
        // per thread per value, so a caller holding a lock does not pay for them on every line.
        //
        // The per-thread cache is a plain char array, never a
        // thread_local std::string. A std::string thread_local is built on the first call on each logging
        // thread and its destructor runs when that thread exits; a Kaarne thread that outlives exit() ran it
        // after the STL's lock table was deleted (the debug runtime's string destructor takes std::_Lockit:
        // 0xC0000005, the same fault). A value too long for the array is simply not cached:
        // it is checked on every call, which is only slower, never wrong.
        struct SourceCheckoutCache
        {
            static constexpr std::size_t kCapacity = 512;
            char value[kCapacity];
            std::size_t length = 0; // 0 = nothing cached (an empty value never reaches this function)
            bool result = false;
        };
        static_assert(std::is_trivially_destructible_v<SourceCheckoutCache>);

        bool claude_dir_is_source_checkout(const std::string& value)
        {
            thread_local SourceCheckoutCache cache{};
            if (value.size() >= SourceCheckoutCache::kCapacity)
            {
                return is_kaarne_source_checkout(std::filesystem::path(value));
            }
            if (cache.length != value.size() || std::memcmp(cache.value, value.data(), value.size()) != 0)
            {
                cache.result = is_kaarne_source_checkout(std::filesystem::path(value));
                std::memcpy(cache.value, value.data(), value.size());
                cache.length = value.size();
            }
            return cache.result;
        }
    } // namespace

    std::vector<std::string> log_root_candidates()
    {
        std::vector<std::string> out;
        // An explicit PRIVATE home leads (LogPath.hpp); a
        // KAARNE_HOME that only names the default home keeps its old slot.
        const auto private_home = explicit_private_kaarne_home();
        add_candidate(out, private_home);
        add_candidate(out, brand_env("PROJECT_ROOT"));
        add_candidate(out, brand_env("REPO_ROOT"));
        if (!private_home)
        {
            add_candidate(out, brand_env("HOME"));
        }
        if (const auto claude_dir = getenv_string("CLAUDE_PROJECT_DIR"); claude_dir && !claude_dir->empty() && claude_dir_is_source_checkout(*claude_dir))
        {
            add_candidate(out, claude_dir);
        }
        return out;
    }

    std::filesystem::path server_log_file_under(const std::filesystem::path& root)
    {
        return LogPathDetail::recent_log(brand_dir_under(root));
    }

    std::string server_log_resolution_key()
    {
        const std::vector<std::string> roots = log_root_candidates();
        std::string key;
        for (std::size_t i = 0; i < roots.size(); ++i)
        {
            if (i != 0)
            {
                key += kRootSep;
            }
            key += roots[i];
        }
        // The cwd fallback must mean the cwd of THIS call (a scoped cwd may
        // be gone by the time the logger writes). GetCurrentDirectory reads
        // the process parameters -- no file I/O.
        std::error_code ec;
        const std::filesystem::path cwd = std::filesystem::current_path(ec);
        key += kCwdMark;
        if (!ec)
        {
            key += cwd.string();
        }
        key += kProfileMark;
        key += getenv_string(Platform::user_home_env_var()).value_or("");
        return key;
    }

    namespace LogPathDetail
    {
        std::filesystem::path logs_dir(const std::filesystem::path& kaarne_dir)
        {
            return kaarne_dir / "logs";
        }
        std::filesystem::path recent_dir(const std::filesystem::path& kaarne_dir)
        {
            return kaarne_dir / "logs" / "recent";
        }
        std::filesystem::path recent_log(const std::filesystem::path& kaarne_dir)
        {
            return kaarne_dir / "logs" / "recent" / "server.log";
        }
        std::filesystem::path writers_lock(const std::filesystem::path& kaarne_dir)
        {
            return kaarne_dir / "logs" / ".writers.lock";
        }

        Resolution resolve(std::string_view key)
        {
            Resolution out;
            const std::size_t cwd_mark = key.find(kCwdMark);
            const std::size_t profile_mark = key.find(kProfileMark);
            const std::string_view roots = key.substr(0, cwd_mark);
            std::size_t at = 0;
            while (!roots.empty() && at <= roots.size())
            {
                const std::size_t sep = roots.find(kRootSep, at);
                const std::string_view root = roots.substr(at, sep == std::string_view::npos ? std::string_view::npos : sep - at);
                if (!root.empty())
                {
                    // The first candidate is this process's own most-
                    // preferred, explicitly-set root: its directories are
                    // created so an explicit override always wins the log
                    // rather than falling through to a lower-priority
                    // candidate (or the cwd, which could reach a foreign
                    // checkout). Later candidates are never conjured into
                    // existence. A KAARNE_HOME naming the default
                    // home IS that data directory, not a root holding another one.
                    const std::string root_text(root);
                    out.candidates.push_back(Candidate{
                        names_default_home(root_text) ? std::filesystem::path(root_text) : brand_dir_under(std::filesystem::path(root_text)),
                        out.candidates.empty()});
                }
                if (sep == std::string_view::npos)
                {
                    break;
                }
                at = sep + 1;
            }
            // The cwd captured at the call (the logger's own if that failed).
            std::filesystem::path cwd;
            if (cwd_mark != std::string_view::npos)
            {
                const std::size_t cwd_end = profile_mark == std::string_view::npos ? std::string_view::npos : profile_mark - cwd_mark - 1;
                cwd = std::filesystem::path(std::string(key.substr(cwd_mark + 1, cwd_end)));
            }
            if (cwd.empty())
            {
                std::error_code ec;
                cwd = std::filesystem::current_path(ec);
            }
            // No override, the same default the
            // database takes -- the cwd only when it is a source checkout, else the
            // user profile, whatever .kaarne a random cwd happens to hold. Created
            // when it is the only candidate; the profile captured in the key decides.
            const std::string profile = profile_mark == std::string_view::npos ? std::string() : std::string(key.substr(profile_mark + 1));
            const std::filesystem::path holder = is_kaarne_source_checkout(cwd) || profile.empty() ? cwd : std::filesystem::path(profile);
            out.candidates.push_back(Candidate{brand_dir_under(holder), out.candidates.empty()});
            out.last_resort = cwd / "kaarne-server.log";
            return out;
        }

        bool prepare(const Candidate& c)
        {
            std::error_code ec;
            if (!c.create && !std::filesystem::is_directory(c.kaarne_dir, ec))
            {
                return false;
            }
            std::filesystem::create_directories(recent_dir(c.kaarne_dir), ec);
            return std::filesystem::is_directory(recent_dir(c.kaarne_dir), ec);
        }
    } // namespace LogPathDetail

    void append_server_log_line(std::string_view line) noexcept
    {
        try
        {
            AsyncLog::enqueue(line, server_log_resolution_key());
        }
        catch (...)
        {
            // A diagnostic line is never the reason a caller fails (the key's
            // allocation threw): the line is dropped.
        }
    }

    bool flush_server_log(std::chrono::milliseconds timeout) noexcept
    {
        return AsyncLog::flush(timeout);
    }

    namespace
    {
        // Same resolution as the logger thread, synchronously on the caller
        // (a startup/--stop call, not a log line): the first candidate whose
        // live file opens for append wins, else the sentinel.
        bool probe_append(const std::filesystem::path& path)
        {
            int err = 0;
            return Platform::LogFile::open(path, Platform::LogFile::Mode::append, err).valid(); // closed at once
        }

        // {kaarne dir, live file}; both empty when nothing opened.
        std::pair<std::filesystem::path, std::filesystem::path> resolve_now()
        {
            const LogPathDetail::Resolution r = LogPathDetail::resolve(server_log_resolution_key());
            for (const auto& c : r.candidates)
            {
                if (LogPathDetail::prepare(c) && probe_append(LogPathDetail::recent_log(c.kaarne_dir)))
                {
                    return {c.kaarne_dir, LogPathDetail::recent_log(c.kaarne_dir)};
                }
            }
            if (probe_append(r.last_resort))
            {
                return {r.last_resort.parent_path(), r.last_resort};
            }
            return {};
        }

        std::string absolute_string(const std::filesystem::path& p)
        {
            if (p.empty())
            {
                return {};
            }
            std::error_code ec;
            const auto absolute = std::filesystem::absolute(p, ec);
            return ec ? p.string() : absolute.string();
        }
    } // namespace

    std::string shared_server_log_path()
    {
        try
        {
            return absolute_string(resolve_now().second);
        }
        catch (...)
        {
            return {}; // a path conversion threw: same "every candidate failed" answer
        }
    }

    std::string shared_server_log_kaarne_dir()
    {
        try
        {
            return absolute_string(resolve_now().first);
        }
        catch (...)
        {
            return {};
        }
    }

    std::filesystem::path log_kaarne_dir_now()
    {
        try
        {
            const LogPathDetail::Resolution r = LogPathDetail::resolve(server_log_resolution_key());
            return r.candidates.empty() ? std::filesystem::path() : std::filesystem::absolute(r.candidates.front().kaarne_dir);
        }
        catch (...)
        {
            return {};
        }
    }

    std::filesystem::path crash_log_path_now()
    {
        const std::filesystem::path dir = log_kaarne_dir_now();
        return dir.empty() ? dir : dir / "crash.log";
    }
} // namespace kaarne
