// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// Platform::DynamicLibrary -- load a shared library at runtime and look up its symbols
// (the PostgreSQL driver loads
// libpq at runtime instead of linking it, so a SQLite-only Kaarne never needs libpq or the
// OpenSSL/libintl/zlib DLLs it imports, and no path is ever baked into a build).
//
// load_library:
//   win32  an ABSOLUTE path with `dependencies_beside` -> LoadLibraryExW(LOAD_WITH_ALTERED_SEARCH_PATH),
//          so the library's own imports resolve from ITS directory first; anything else -> LoadLibraryW
//          (the default DLL search order). The critical-error dialog is suppressed for the call.
//   posix  dlopen(RTLD_NOW | RTLD_LOCAL); `dependencies_beside` changes nothing there (the library's
//          own RPATH/RUNPATH decides).
//   The error string names the path and the OS error.
//
// LIFETIME (explicit): a library loaded here is NEVER unloaded. Callers keep raw function pointers into it
// for the life of the process; an unload under them would be a use-after-free with no error at all. There
// is deliberately no unload function.

#include <expected>
#include <filesystem>
#include <string>

namespace kaarne::Platform
{
    // An opaque handle of a loaded library; `native` is never null in a handle load_library returned.
    struct LibraryHandle
    {
        void* native = nullptr;
    };

    [[nodiscard]] std::expected<LibraryHandle, std::string> load_library(const std::filesystem::path& path, bool dependencies_beside);

    // The address of `name` in `library`, or nullptr when it does not export it (or the handle is empty).
    [[nodiscard]] void* library_symbol(LibraryHandle library, const char* name);
} // namespace kaarne::Platform
