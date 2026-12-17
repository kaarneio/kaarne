// SPDX-License-Identifier: AGPL-3.0-or-later
// Platform::TreeWalk, Windows backend -- see TreeWalk.hpp.
#include "kaarne/Platform/TreeWalk.hpp"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <Windows.h>

#include <algorithm>
#include <string>
#include <string_view>
#include <vector>

namespace kaarne::Platform
{
    namespace
    {
        [[nodiscard]] std::int64_t filetime_unix_seconds(const FILETIME& time)
        {
            const std::uint64_t ticks = (static_cast<std::uint64_t>(time.dwHighDateTime) << 32) | time.dwLowDateTime;
            constexpr std::uint64_t kEpochDelta = 116444736000000000ULL; // 1601-01-01 -> 1970-01-01, in 100 ns
            if (ticks <= kEpochDelta)
            {
                return 0;
            }
            return static_cast<std::int64_t>((ticks - kEpochDelta) / 10000000ULL);
        }

        // `\\?\` form so a deep build tree (_deps/..., node_modules/...) past MAX_PATH is still walked.
        [[nodiscard]] std::wstring extended_path(const std::filesystem::path& path)
        {
            std::wstring text = path.lexically_normal().make_preferred().wstring();
            while (text.size() > 3 && text.back() == L'\\')
            {
                text.pop_back();
            }
            if (text.starts_with(L"\\\\?\\"))
            {
                return text;
            }
            if (text.starts_with(L"\\\\"))
            {
                return L"\\\\?\\UNC\\" + text.substr(2);
            }
            if (text.size() >= 2 && text[1] == L':')
            {
                return L"\\\\?\\" + text;
            }
            return text;
        }
    } // namespace

    TreeUsage walk_tree_usage(const std::filesystem::path& dir, const std::function<bool()>& should_stop)
    {
        TreeUsage usage;
        std::vector<std::wstring> stack{extended_path(dir)};
        while (!stack.empty())
        {
            if (should_stop && should_stop())
            {
                usage.stopped = true;
                break;
            }
            const std::wstring current = std::move(stack.back());
            stack.pop_back();
            WIN32_FIND_DATAW data{};
            const std::wstring pattern = current + L"\\*";
            HANDLE handle = FindFirstFileExW(pattern.c_str(), FindExInfoBasic, &data, FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
            if (handle == INVALID_HANDLE_VALUE)
            {
                const DWORD error = GetLastError();
                if (error != ERROR_FILE_NOT_FOUND && error != ERROR_PATH_NOT_FOUND)
                {
                    ++usage.errors;
                }
                continue;
            }
            do
            {
                const std::wstring_view name(data.cFileName);
                if (name == L"." || name == L"..")
                {
                    continue;
                }
                if ((data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0)
                {
                    if ((data.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) == 0)
                    {
                        stack.push_back(current + L"\\" + std::wstring(name));
                    }
                    continue;
                }
                usage.bytes += (static_cast<std::uint64_t>(data.nFileSizeHigh) << 32) | data.nFileSizeLow;
                ++usage.files;
                usage.newest = std::max(usage.newest, filetime_unix_seconds(data.ftLastWriteTime));
            } while (FindNextFileW(handle, &data));
            if (GetLastError() != ERROR_NO_MORE_FILES)
            {
                ++usage.errors;
            }
            FindClose(handle);
        }
        return usage;
    }

    NodeInfo stat_node_no_follow(const std::filesystem::path& path)
    {
        NodeInfo info;
        WIN32_FILE_ATTRIBUTE_DATA data{};
        if (!GetFileAttributesExW(extended_path(path).c_str(), GetFileExInfoStandard, &data))
        {
            return info;
        }
        info.exists = true;
        info.directory = (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        info.link = (data.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
        info.size = info.directory ? 0 : (static_cast<std::uint64_t>(data.nFileSizeHigh) << 32) | data.nFileSizeLow;
        info.mtime = filetime_unix_seconds(data.ftLastWriteTime);
        return info;
    }
} // namespace kaarne::Platform
