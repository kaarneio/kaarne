// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Platform/Terminal.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

namespace kaarne::Platform
{
    bool stdin_is_terminal()
    {
        // A console input handle answers GetConsoleMode; a pipe, a file and NUL (a character device _isatty would
        // accept) do not.
        const HANDLE input = GetStdHandle(STD_INPUT_HANDLE);
        if (input == nullptr || input == INVALID_HANDLE_VALUE)
        {
            return false;
        }
        DWORD mode = 0;
        return GetConsoleMode(input, &mode) != 0;
    }
} // namespace kaarne::Platform
