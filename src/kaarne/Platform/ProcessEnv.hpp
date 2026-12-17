// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// Platform::set_process_env -- set one variable in THIS process's environment.
// Platform::DetachedChild starts its child with the inherited environment and
// applies no env_overrides, so `kaarne desktop` hands the shell its server address (KAARNE_URL) by setting it here,
// right before DetachedChild::launch, in a short-lived CLI process that exits afterwards. Header-only, like
// PlatformName.hpp: the answer is a compile-time constant of the build.
//
// Not thread-safe against concurrent getenv/setenv on POSIX; call it from the single CLI thread only.

#include <cstdlib>
#include <string>

namespace kaarne::Platform
{
    // true when the variable was set.
    [[nodiscard]] inline bool set_process_env(const std::string& name, const std::string& value)
    {
#ifdef _WIN32
        return _putenv_s(name.c_str(), value.c_str()) == 0;
#else
        return setenv(name.c_str(), value.c_str(), 1) == 0;
#endif
    }

    // true when the variable is gone. Same thread rule as set_process_env.
    [[nodiscard]] inline bool unset_process_env(const std::string& name)
    {
#ifdef _WIN32
        return _putenv_s(name.c_str(), "") == 0; // the CRT's way to remove a variable, from the OS block too
#else
        return unsetenv(name.c_str()) == 0;
#endif
    }
} // namespace kaarne::Platform
