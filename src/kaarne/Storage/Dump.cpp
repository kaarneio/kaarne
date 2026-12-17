// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Storage/Dump.hpp"
#include "kaarne/Platform/Paths.hpp"
#include "kaarne/Platform/Time.hpp"
#include "kaarne/Storage/LockTrace.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <system_error>
#include <vector>

#ifdef _WIN32
#include <windows.h>

#include <dbghelp.h>
// Same #pragma comment(lib, ...) idiom DaemonControl.cpp also uses for
// advapi32.lib -- MSVC/clang-cl both honor it, avoiding a new CMake
// target_link_libraries edit (and the risk of forgetting it on some OTHER
// target that also links this translation unit) for a single Windows-only
// API this file alone calls.
#pragma comment(lib, "Dbghelp.lib")
#endif

namespace kaarne::Storage
{
    namespace
    {
        // Same fopen-free, filesystem-time-independent stamp shape as
        // LockTrace.cpp's own write_timestamped_line -- sortable
        // (zero-padded, most-significant-first) and filename-safe (no ':').
        [[nodiscard]] std::string utc_stamp_for_filename()
        {
            const std::time_t now = std::time(nullptr);
            std::tm utc{};
            Platform::utc_tm(now, utc);
            char buf[32] = "unknown-time";
            std::strftime(buf, sizeof(buf), "%Y%m%dT%H%M%SZ", &utc);
            return buf;
        }

        // A build id goes into a file name: keep letters, digits, '.', '_' and '-'; anything else (the "+" of
        // "1a2b3c4+dirty") becomes '_'. Empty -> "unknown".
        [[nodiscard]] std::string filename_safe_build_id(std::string_view build_id)
        {
            std::string out;
            for (const char c : build_id)
            {
                const bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '.' || c == '_' || c == '-';
                out.push_back(ok ? c : '_');
            }
            return out.empty() ? std::string("unknown") : out;
        }

        // True for a name rotation owns: "hang-*.dmp".
        [[nodiscard]] bool is_hang_dump_name(const std::filesystem::path& path)
        {
            return path.filename().string().rfind("hang-", 0) == 0 && path.extension() == ".dmp";
        }
    } // namespace

    std::string_view dump_role_name(DumpRole role) noexcept
    {
        switch (role)
        {
        case DumpRole::daemon:
            return "daemon";
        case DumpRole::stdio:
            return "stdio";
        case DumpRole::unknown:
            break;
        }
        return "unknown";
    }

    std::string hang_dump_file_name(std::string_view utc_stamp, DumpRole role, std::uint32_t pid, std::string_view build_id)
    {
        std::string name = "hang-";
        name.append(utc_stamp);
        name += "-";
        name.append(dump_role_name(role));
        name += "-p" + std::to_string(pid) + "-b" + filename_safe_build_id(build_id) + ".dmp";
        return name;
    }

    DumpRole hang_dump_file_role(std::string_view file_name)
    {
        // "hang-" + a 16-character stamp, then the role suffix of the new shape. Anything else -- the legacy
        // "hang-<utc>.dmp", an unknown role, a hand-copied name -- is the legacy class.
        constexpr std::size_t kSuffixAt = 5 + 16;
        if (file_name.size() <= kSuffixAt || file_name.rfind("hang-", 0) != 0)
        {
            return DumpRole::unknown;
        }
        const std::string_view rest = file_name.substr(kSuffixAt);
        if (rest.rfind("-daemon-p", 0) == 0)
        {
            return DumpRole::daemon;
        }
        if (rest.rfind("-stdio-p", 0) == 0)
        {
            return DumpRole::stdio;
        }
        return DumpRole::unknown;
    }

    // Deletes, per role class, every "hang-*.dmp" file in `dir` beyond the `keep_newest` most recent of THAT class --
    // lexical filename order == chronological order (the stamp is zero-padded and most-significant-first and leads the
    // name), so a plain sort is enough. A class never loses a file because another class is busy: 20 stdio dumps cannot
    // push the daemon's newest out (the 11-20 loss). Touches nothing but hang-*.dmp. Best-effort: any enumeration/
    // removal error just leaves the extra files in place for next time rather than propagating.
    void rotate_hang_dumps(const std::filesystem::path& dir, int keep_newest)
    {
        if (keep_newest < 0)
        {
            return;
        }
        std::vector<std::filesystem::path> by_class[3]; // daemon, stdio, legacy/unknown
        std::error_code list_ec;
        std::filesystem::directory_iterator it(dir, list_ec);
        if (list_ec)
        {
            return;
        }
        for (const auto& entry : it)
        {
            const auto& path = entry.path();
            if (!is_hang_dump_name(path))
            {
                continue;
            }
            switch (hang_dump_file_role(path.filename().string()))
            {
            case DumpRole::daemon:
                by_class[0].push_back(path);
                break;
            case DumpRole::stdio:
                by_class[1].push_back(path);
                break;
            case DumpRole::unknown:
                by_class[2].push_back(path);
                break;
            }
        }
        for (auto& dumps : by_class)
        {
            if (dumps.size() <= static_cast<std::size_t>(keep_newest))
            {
                continue;
            }
            std::sort(dumps.begin(), dumps.end());
            const std::size_t remove_count = dumps.size() - static_cast<std::size_t>(keep_newest);
            for (std::size_t i = 0; i < remove_count; ++i)
            {
                std::error_code remove_ec;
                std::filesystem::remove(dumps[i], remove_ec);
            }
        }
    }

    std::string describe_dump_identity(const MinidumpResult& dump)
    {
        std::string out = " role=" + std::string(dump_role_name(dump.role)) + " pid=" + std::to_string(dump.pid)
            + " build=" + (dump.build_id.empty() ? std::string("unknown") : dump.build_id);
        if (!dump.parent_session_id.empty())
        {
            out += " parentSession=" + dump.parent_session_id;
        }
        if (!dump.module_id.empty())
        {
            out += " module=\"" + dump.module_id + "\"";
        }
        return out;
    }

#ifdef _WIN32
    std::optional<MinidumpResult> write_hang_minidump(const std::filesystem::path& dir, const DumpIdentity& identity, int keep_newest)
    {
        std::error_code create_ec;
        std::filesystem::create_directories(dir, create_ec);
        if (create_ec && !std::filesystem::exists(dir))
        {
            return std::nullopt;
        }

        const std::uint32_t pid = static_cast<std::uint32_t>(current_process_id());
        const std::filesystem::path path = dir / hang_dump_file_name(utc_stamp_for_filename(), identity.role, pid, identity.build_id);

        const HANDLE file = CreateFileW(
            path.wstring().c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file == INVALID_HANDLE_VALUE)
        {
            return std::nullopt;
        }

        // MiniDumpWithThreadInfo (thread names/priorities on top of the
        // bare stacks every dump type includes) | MiniDumpWithDataSegs
        // (global/static data -- readable module-level state without a
        // full heap/memory dump) -- deliberately NOT MiniDumpWithFullMemory
        // or any Memory* flag.
        const MINIDUMP_TYPE dump_type = static_cast<MINIDUMP_TYPE>(MiniDumpWithThreadInfo | MiniDumpWithDataSegs);
        const BOOL ok =
            MiniDumpWriteDump(GetCurrentProcess(), GetCurrentProcessId(), file, dump_type, nullptr, nullptr, nullptr);
        CloseHandle(file);
        if (!ok)
        {
            std::error_code remove_ec;
            std::filesystem::remove(path, remove_ec);
            return std::nullopt;
        }

        std::error_code size_ec;
        std::uintmax_t size_bytes = std::filesystem::file_size(path, size_ec);
        if (size_ec)
        {
            size_bytes = 0;
        }

        rotate_hang_dumps(dir, keep_newest);

        return MinidumpResult{
            .path = path,
            .size_bytes = size_bytes,
            .role = identity.role,
            .pid = pid,
            .build_id = identity.build_id.empty() ? std::string("unknown") : identity.build_id,
            .parent_session_id = identity.parent_session_id,
            .module_id = Platform::self_module_identity(),
        };
    }
#else
    std::optional<MinidumpResult> write_hang_minidump(const std::filesystem::path&, const DumpIdentity&, int)
    {
        return std::nullopt;
    }
#endif
} // namespace kaarne::Storage
