// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Platform/Terminal.hpp"

#include <unistd.h>

namespace kaarne::Platform
{
    bool stdin_is_terminal()
    {
        return isatty(STDIN_FILENO) == 1;
    }
} // namespace kaarne::Platform
