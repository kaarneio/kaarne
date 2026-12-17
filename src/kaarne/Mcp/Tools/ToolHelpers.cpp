// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Mcp/Tools/ToolHelpers.hpp"

#include <nlohmann/json.hpp>

#include <string>

namespace kaarne::Mcp::Tools
{
    nlohmann::json tool_result(std::string text)
    {
        return nlohmann::json{
            {"content", nlohmann::json::array({nlohmann::json{{"type", "text"}, {"text", std::move(text)}}})},
            {"isError", false},
        };
    }

    nlohmann::json tool_result(std::string text, nlohmann::json structured)
    {
        return nlohmann::json{
            {"content", nlohmann::json::array({nlohmann::json{{"type", "text"}, {"text", std::move(text)}}})},
            {"structuredContent", std::move(structured)},
            {"isError", false},
        };
    }

    std::string note_size_warning(std::string_view label, std::string_view text)
    {
        if (text.size() <= kNoteSizeWarnBytes)
        {
            return {};
        }
        return std::string(label) + " is " + std::to_string(text.size()) +
            " bytes (> 2 KB): write the delta since the last note, evidence by path";
    }

    void append_result_warning(nlohmann::json& result, const std::string& warning)
    {
        if (warning.empty() || !result.is_object())
        {
            return;
        }
        if (!result.contains("structuredContent") || !result.at("structuredContent").is_object())
        {
            result["structuredContent"] = nlohmann::json::object();
        }
        auto& structured = result["structuredContent"];
        if (!structured.contains("warnings") || !structured.at("warnings").is_array())
        {
            structured["warnings"] = nlohmann::json::array();
        }
        structured["warnings"].push_back(warning);
        if (result.contains("content") && result.at("content").is_array() && !result.at("content").empty() &&
            result.at("content")[0].contains("text") && result.at("content")[0].at("text").is_string())
        {
            auto& text = result["content"][0]["text"].get_ref<std::string&>();
            if (!text.empty() && text.back() != '\n')
            {
                text += '\n';
            }
            text += "warning: " + warning + "\n";
        }
    }
} // namespace kaarne::Mcp::Tools
