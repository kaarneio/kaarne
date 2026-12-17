// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Env.hpp"

#include <cstdlib>

namespace kaarne
{
    std::optional<std::string> getenv_string(const char* name)
    {
        if (is_brand_env_name(name))
        {
            return brand_env(name);
        }
        // std::getenv is not thread-safe against concurrent env mutation on
        // some platforms (MSVC recommends _dupenv_s), but every call site
        // in this codebase runs once at startup, single-threaded, before
        // there's any concurrent environment mutation to race against —
        // standard std::getenv is safe here.
#pragma warning(push)
#pragma warning(disable : 4996)
        const char* value = std::getenv(name);
#pragma warning(pop)
        if (value == nullptr)
        {
            return std::nullopt;
        }
        return std::string(value);
    }
} // namespace kaarne
