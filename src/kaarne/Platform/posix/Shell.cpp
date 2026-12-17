// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Platform/Shell.hpp"

namespace kaarne::Platform
{
    std::string_view build_launcher_file_name()
    {
        return "kaarne-build.sh"; // run as `/bin/sh kaarne-build.sh ...` (CommandHost::script), so the exec bit is not needed
    }
} // namespace kaarne::Platform
