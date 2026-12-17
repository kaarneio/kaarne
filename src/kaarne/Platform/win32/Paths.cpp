// SPDX-License-Identifier: AGPL-3.0-or-later
// Platform::Paths -- Windows backend.
//
// Secret files: honest no-op. A new file under the user's profile inherits the profile ACL (owner,
// SYSTEM, Administrators), which is the Windows equivalent of 0600/0700 for everything Kaarne keeps
// there; this backend adds nothing on top and check_private never reports anything.

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "kaarne/Platform/Paths.hpp"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <vector>

namespace kaarne::Platform
{
    std::string path_key(std::string text)
    {
        return path_key_fold_ascii(std::move(text));
    }

    std::filesystem::path self_exe()
    {
        std::vector<wchar_t> buffer(MAX_PATH);
        while (true)
        {
            const DWORD len = GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
            if (len == 0)
            {
                return {};
            }
            if (len < buffer.size())
            {
                return std::filesystem::path(std::wstring(buffer.data(), len));
            }
            if (buffer.size() >= 32768) // the longest path Windows can express
            {
                return {};
            }
            buffer.resize(buffer.size() * 2);
        }
    }

    std::string self_module_identity()
    {
        const auto* base = reinterpret_cast<const unsigned char*>(GetModuleHandleW(nullptr));
        if (base == nullptr)
        {
            return {};
        }
        const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
        if (dos->e_magic != IMAGE_DOS_SIGNATURE)
        {
            return {};
        }
        const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
        if (nt->Signature != IMAGE_NT_SIGNATURE)
        {
            return {};
        }
        const IMAGE_DATA_DIRECTORY& debug = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_DEBUG];
        if (debug.VirtualAddress == 0)
        {
            return {};
        }
        const auto* entries = reinterpret_cast<const IMAGE_DEBUG_DIRECTORY*>(base + debug.VirtualAddress);
        for (std::size_t i = 0; i < debug.Size / sizeof(IMAGE_DEBUG_DIRECTORY); ++i)
        {
            const IMAGE_DEBUG_DIRECTORY& entry = entries[i];
            if (entry.Type != IMAGE_DEBUG_TYPE_CODEVIEW || entry.AddressOfRawData == 0 || entry.SizeOfData < 24)
            {
                continue;
            }
            const unsigned char* rsds = base + entry.AddressOfRawData;
            if (std::memcmp(rsds, "RSDS", 4) != 0)
            {
                continue;
            }
            // RSDS: 'RSDS', GUID (16), age (4), NUL-terminated PDB path.
            GUID guid{};
            std::memcpy(&guid, rsds + 4, sizeof(guid));
            char guid_text[40] = {};
            std::snprintf(guid_text, sizeof(guid_text), "%08lX%04X%04X%02X%02X%02X%02X%02X%02X%02X%02X", static_cast<unsigned long>(guid.Data1),
                static_cast<unsigned>(guid.Data2), static_cast<unsigned>(guid.Data3), guid.Data4[0], guid.Data4[1], guid.Data4[2], guid.Data4[3],
                guid.Data4[4], guid.Data4[5], guid.Data4[6], guid.Data4[7]);
            std::uint32_t age = 0;
            std::memcpy(&age, rsds + 20, sizeof(age));
            const char* path_begin = reinterpret_cast<const char*>(rsds + 24);
            std::size_t path_len = 0;
            while (path_len < entry.SizeOfData - 24 && path_begin[path_len] != '\0')
            {
                ++path_len;
            }
            std::string pdb(path_begin, path_len);
            const std::size_t slash = pdb.find_last_of("\\/");
            if (slash != std::string::npos)
            {
                pdb.erase(0, slash + 1);
            }
            return pdb + " guid=" + guid_text + " age=" + std::to_string(age);
        }
        return {};
    }

    char path_list_separator()
    {
        return ';';
    }

    const char* user_home_env_var() noexcept
    {
        return "USERPROFILE";
    }

    std::vector<std::string> temp_dir_env_names()
    {
        return {"TEMP", "TMP"};
    }

    std::expected<void, FileError> write_secret_file(const std::filesystem::path& path, std::string_view bytes)
    {
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        if (!out)
        {
            return std::unexpected(FileError{FileError::Stage::open, "could not open " + path.string()});
        }
        out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        if (!out)
        {
            return std::unexpected(FileError{FileError::Stage::write, "write failed for " + path.string()});
        }
        return {};
    }

    void create_private_file_if_missing(const std::filesystem::path&)
    {
        // no-op: the profile ACL applies to whatever creates the file.
    }

    std::error_code ensure_private_dir(const std::filesystem::path& path)
    {
        std::error_code ec;
        std::filesystem::create_directories(path, ec);
        return ec;
    }

    std::optional<std::string> check_private(const std::filesystem::path&)
    {
        return std::nullopt;
    }

    bool directory_held_open(const std::filesystem::path& dir)
    {
        const HANDLE handle = CreateFileW(dir.c_str(), DELETE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
            FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        if (handle != INVALID_HANDLE_VALUE)
        {
            CloseHandle(handle);
            return false;
        }
        return GetLastError() == ERROR_SHARING_VIOLATION;
    }
} // namespace kaarne::Platform
