// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// Platform::Terminal: is this process's standard input a
// terminal a person types into? The model host's download gate reads its `yes` only from one
// ("not argv, not env, not a file"): a pipe, a redirected file or a closed stdin is not a terminal.
//
// win32: _isatty on the CRT's stdin descriptor (a console input handle); posix: isatty(STDIN_FILENO).
namespace kaarne::Platform
{
    [[nodiscard]] bool stdin_is_terminal();
} // namespace kaarne::Platform
