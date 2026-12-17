// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/ModelHost/TopLevelRoute.hpp"

#include "kaarne/ModelHost/Cli.hpp"

#include <algorithm>

namespace kaarne
{
    const std::vector<std::string_view>& known_command_words()
    {
        static const std::vector<std::string_view> kWords = {"help", "setup", "claudemd", "gate", "storage", "doctor", "remote-access", "desktop"};
        return kWords;
    }

    TopLevelRoute classify_top_level(const std::vector<std::string>& args)
    {
        if (args.empty())
        {
            return TopLevelRoute::StartDaemon;
        }
        const std::string& first = args.front();
        if (!first.empty() && first.front() == '-')
        {
            return TopLevelRoute::Flag;
        }
        if (first == ModelHost::kCommandWord)
        {
            return TopLevelRoute::ModelHost;
        }
        const auto& words = known_command_words();
        if (std::find(words.begin(), words.end(), std::string_view(first)) != words.end())
        {
            return TopLevelRoute::KnownCommand;
        }
        return TopLevelRoute::UnknownCommand;
    }
} // namespace kaarne
