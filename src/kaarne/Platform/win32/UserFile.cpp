// SPDX-License-Identifier: AGPL-3.0-or-later
// Platform::UserFile, Windows backend -- see UserFile.hpp.
#include "kaarne/Platform/UserFile.hpp"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <Windows.h>
#include <sddl.h>
#include <shellapi.h>

#include <algorithm>
#include <vector>

// Same #pragma comment(lib, ...) idiom NetworkInfo.cpp uses.
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "shell32.lib")

namespace kaarne::Platform
{
    namespace
    {
        [[nodiscard]] std::string last_error_text(const char* what)
        {
            return std::string(what) + " (Windows error " + std::to_string(GetLastError()) + ")";
        }

        // The current user's SID as text, from the process token.
        [[nodiscard]] std::expected<std::wstring, std::string> current_user_sid_text()
        {
            HANDLE token = nullptr;
            if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token))
            {
                return std::unexpected(last_error_text("OpenProcessToken"));
            }
            DWORD size = 0;
            GetTokenInformation(token, TokenUser, nullptr, 0, &size);
            std::vector<BYTE> buffer(size == 0 ? 1 : size);
            std::expected<std::wstring, std::string> result = std::unexpected(std::string("no user SID"));
            if (GetTokenInformation(token, TokenUser, buffer.data(), size, &size))
            {
                LPWSTR text = nullptr;
                if (ConvertSidToStringSidW(reinterpret_cast<TOKEN_USER*>(buffer.data())->User.Sid, &text))
                {
                    result = std::wstring(text);
                    LocalFree(text);
                }
                else
                {
                    result = std::unexpected(last_error_text("ConvertSidToStringSid"));
                }
            }
            else
            {
                result = std::unexpected(last_error_text("GetTokenInformation"));
            }
            CloseHandle(token);
            return result;
        }
    } // namespace

    // CREATE_NEW with a protected DACL ("P") holding ONE allow entry (file-all for the current user's SID).
    std::expected<void, std::string> write_user_only_file(const std::filesystem::path& path, std::string_view content)
    {
        const auto sid = current_user_sid_text();
        if (!sid)
        {
            return std::unexpected(sid.error());
        }
        const std::wstring sddl = L"D:PAI(A;;FA;;;" + *sid + L")";
        PSECURITY_DESCRIPTOR descriptor = nullptr;
        if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1, &descriptor, nullptr))
        {
            return std::unexpected(last_error_text("ConvertStringSecurityDescriptorToSecurityDescriptor"));
        }
        SECURITY_ATTRIBUTES attributes{};
        attributes.nLength = sizeof(attributes);
        attributes.lpSecurityDescriptor = descriptor;
        attributes.bInheritHandle = FALSE;
        HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, &attributes, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        LocalFree(descriptor);
        if (file == INVALID_HANDLE_VALUE)
        {
            return std::unexpected(last_error_text("CreateFile"));
        }
        std::expected<void, std::string> result;
        std::size_t written_total = 0;
        while (written_total < content.size())
        {
            DWORD written = 0;
            const DWORD chunk = static_cast<DWORD>(std::min<std::size_t>(content.size() - written_total, std::size_t{1} << 20));
            if (!WriteFile(file, content.data() + written_total, chunk, &written, nullptr) || written == 0)
            {
                result = std::unexpected(last_error_text("WriteFile"));
                break;
            }
            written_total += written;
        }
        CloseHandle(file);
        return result;
    }

    // verb "open", no parameters, never "runas": the user's import in the WireGuard UI is the elevation.
    OpenApplicationResult open_application(const std::filesystem::path& program)
    {
        const std::filesystem::path directory = program.parent_path();
        const HINSTANCE result = ShellExecuteW(nullptr, L"open", program.c_str(), nullptr, directory.empty() ? nullptr : directory.c_str(), SW_SHOWNORMAL);
        const auto code = reinterpret_cast<INT_PTR>(result);
        if (code <= 32)
        {
            return {false, "ShellExecute failed (code " + std::to_string(static_cast<long long>(code)) + ")"};
        }
        return {true, {}};
    }
} // namespace kaarne::Platform
