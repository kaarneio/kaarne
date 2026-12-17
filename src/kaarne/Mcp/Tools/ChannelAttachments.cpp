// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Mcp/Tools/ChannelAttachments.hpp"

namespace kaarne::Mcp::Tools::channel_attachments
{
    namespace
    {
        // type "/" subtype, RFC 6838 token characters, no parameters.
        [[nodiscard]] bool is_plain_media_type(const std::string& media_type)
        {
            if (media_type.empty() || media_type.size() > 127)
            {
                return false;
            }
            const auto slash = media_type.find('/');
            if (slash == std::string::npos || slash == 0 || slash + 1 == media_type.size() ||
                media_type.find('/', slash + 1) != std::string::npos)
            {
                return false;
            }
            for (const char c : media_type)
            {
                if (c == '/')
                {
                    continue;
                }
                const bool token = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '!' ||
                                   c == '#' || c == '$' || c == '&' || c == '^' || c == '_' || c == '.' || c == '+' || c == '-';
                if (!token)
                {
                    return false;
                }
            }
            return true;
        }
    } // namespace

    std::expected<ChannelAttachmentBatch, std::string> parse_channel_attachments(const nlohmann::json& items)
    {
        ChannelAttachmentBatch batch;
        if (items.is_null())
        {
            return batch;
        }
        if (!items.is_array() || items.size() > kChannelAttachmentsMax)
        {
            return std::unexpected(
                "`attachments` must be an array of at most " + std::to_string(kChannelAttachmentsMax) +
                " items, each {mediaType, data (base64), name?}");
        }
        for (const auto& item : items)
        {
            const auto string_field = [&item](const char* key) {
                return item.is_object() && item.contains(key) && item.at(key).is_string() ? item.at(key).get<std::string>()
                                                                                         : std::string{};
            };
            const std::string media_type = string_field("mediaType");
            const std::string name = string_field("name");
            const std::string data = string_field("data");
            if (media_type.empty() || data.empty())
            {
                return std::unexpected("Each attachment needs a string mediaType and non-empty base64 data.");
            }
            if (!is_plain_media_type(media_type))
            {
                return std::unexpected("An attachment's mediaType must be a plain type/subtype (no parameters).");
            }
            if (data.size() > kChannelAttachmentBase64Max)
            {
                batch.dropped.push_back({.name = name, .media_type = media_type, .reason = "too large"});
                continue;
            }
            auto decoded = Storage::decode_attachment_base64(data);
            if (!decoded)
            {
                batch.dropped.push_back({.name = name, .media_type = media_type, .reason = "not valid base64"});
                continue;
            }
            batch.accepted.push_back({.name = name, .media_type = media_type, .content = std::move(*decoded)});
        }
        return batch;
    }

    std::string fold_dropped_markers(std::string text, const std::vector<DroppedChannelAttachment>& dropped)
    {
        for (const auto& attachment : dropped)
        {
            if (!text.empty())
            {
                text += "\n";
            }
            text += "[attachment not delivered: " + (attachment.name.empty() ? attachment.media_type : attachment.name) + " (" +
                    attachment.reason + ")]";
        }
        return text;
    }

    nlohmann::json dropped_json(const std::vector<DroppedChannelAttachment>& dropped)
    {
        nlohmann::json out = nlohmann::json::array();
        for (const auto& attachment : dropped)
        {
            out.push_back({{"name", attachment.name}, {"mediaType", attachment.media_type}, {"reason", attachment.reason}});
        }
        return out;
    }

    nlohmann::json attachments_json(const Storage::ChannelPostRecord& post)
    {
        nlohmann::json out = nlohmann::json::array();
        for (const auto& attachment : post.attachments)
        {
            out.push_back({
                {"n", attachment.index},
                {"name", attachment.name},
                {"mediaType", attachment.media_type},
                {"bytes", attachment.bytes},
                {"url", "/api/channels/" + post.channel_id + "/posts/" + std::to_string(post.post_id) + "/attachments/" +
                            std::to_string(attachment.index)},
            });
        }
        return out;
    }
} // namespace kaarne::Mcp::Tools::channel_attachments
