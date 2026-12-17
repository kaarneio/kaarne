// SPDX-License-Identifier: AGPL-3.0-or-later
// Platform::DynamicLibrary -- Windows backend (LoadLibraryExW / GetProcAddress). See DynamicLibrary.hpp.

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "kaarne/Platform/DynamicLibrary.hpp"
#include "kaarne/Utf8Path.hpp"

#include <string>

namespace kaarne::Platform
{
    std::expected<LibraryHandle, std::string> load_library(const std::filesystem::path& path, bool dependencies_beside)
    {
        // A missing dependent DLL must come back as an error code, never as a modal dialog on a test box.
        DWORD previous_mode = 0;
        const BOOL mode_set = SetThreadErrorMode(SEM_FAILCRITICALERRORS | SEM_NOOPENFILEERRORBOX, &previous_mode);
        const bool altered = dependencies_beside && path.is_absolute();
        const HMODULE module = altered ? LoadLibraryExW(path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH) : LoadLibraryW(path.c_str());
        const DWORD code = module == nullptr ? GetLastError() : 0;
        if (mode_set)
        {
            SetThreadErrorMode(previous_mode, nullptr);
        }
        if (module == nullptr)
        {
            std::string why = "error " + std::to_string(code);
            if (code == ERROR_MOD_NOT_FOUND)
            {
                why += " (the library or one of the DLLs it imports was not found)";
            }
            else if (code == ERROR_BAD_EXE_FORMAT)
            {
                why += " (not a library for this architecture)";
            }
            else if (code == ERROR_PROC_NOT_FOUND)
            {
                why += " (a DLL it imports lacks an entry point it needs)";
            }
            return std::unexpected(utf8_string(path) + ": LoadLibrary " + why);
        }
        return LibraryHandle{reinterpret_cast<void*>(module)};
    }

    void* library_symbol(LibraryHandle library, const char* name)
    {
        if (library.native == nullptr || name == nullptr)
        {
            return nullptr;
        }
        return reinterpret_cast<void*>(GetProcAddress(static_cast<HMODULE>(library.native), name));
    }
} // namespace kaarne::Platform
