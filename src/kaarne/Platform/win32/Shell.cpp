// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Platform/Shell.hpp"

namespace kaarne::Platform
{
    std::string_view build_launcher_file_name()
    {
        return "kaarne-build.bat"; // run by cmd.exe (CommandHost::script)
    }
} // namespace kaarne::Platform
