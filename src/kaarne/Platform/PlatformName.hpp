// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// Platform::platform_name -- the key under which a `.kaarne/build.json` "platforms" block is looked up.
// Header-only: the answer is a compile-time constant of the build.

namespace kaarne::Platform
{
    // "windows" or "linux". macOS is not a target (ruling Q10/Q12); any other POSIX reports "linux".
    [[nodiscard]] constexpr const char* platform_name()
    {
#ifdef _WIN32
        return "windows";
#else
        return "linux";
#endif
    }
} // namespace kaarne::Platform
