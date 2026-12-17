// SPDX-License-Identifier: AGPL-3.0-or-later
// Platform::DynamicLibrary -- POSIX backend (dlopen / dlsym). See DynamicLibrary.hpp.

#include "kaarne/Platform/DynamicLibrary.hpp"

#include <dlfcn.h>

#include <string>

namespace kaarne::Platform
{
    std::expected<LibraryHandle, std::string> load_library(const std::filesystem::path& path, bool)
    {
        ::dlerror(); // clear any stale error
        void* handle = ::dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
        if (handle == nullptr)
        {
            const char* why = ::dlerror();
            return std::unexpected(path.string() + ": " + (why != nullptr ? std::string(why) : std::string("dlopen failed")));
        }
        return LibraryHandle{handle};
    }

    void* library_symbol(LibraryHandle library, const char* name)
    {
        if (library.native == nullptr || name == nullptr)
        {
            return nullptr;
        }
        return ::dlsym(library.native, name);
    }
} // namespace kaarne::Platform
