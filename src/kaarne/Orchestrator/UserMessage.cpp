// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Orchestrator/UserMessage.hpp"

#include <nlohmann/json.hpp>

#include <utility>

// See UserMessage.hpp for the storage rule this reader serves.

namespace kaarne::Orchestrator
{
    namespace
    {
        using Json = nlohmann::json;

        // The one version key, written and read.
        constexpr std::string_view kVersionKey = "kaarneMessageVersion";
        // A top-level key ending in this is an envelope's version key in some spelling. Only kVersionKey is
        // read; an envelope whose version key has another spelling is refused (never raw, never a legacy line).
        constexpr std::string_view kVersionKeySuffix = "MessageVersion";
        constexpr std::string_view kQuotedVersionKeySuffix = "MessageVersion\"";

        // The version member of a parsed envelope (kVersionKey), or nullptr.
        [[nodiscard]] const Json* find_version(const Json& value)
        {
            if (!value.is_object())
            {
                return nullptr;
            }
            const auto it = value.find(kVersionKey);
            return it != value.end() ? &*it : nullptr;
        }

        // True when a top-level key other than kVersionKey ends in kVersionKeySuffix.
        [[nodiscard]] bool has_other_version_key(const Json& value)
        {
            if (!value.is_object())
            {
                return false;
            }
            for (auto it = value.begin(); it != value.end(); ++it)
            {
                if (it.key() != kVersionKey && it.key().ends_with(kVersionKeySuffix))
                {
                    return true;
                }
            }
            return false;
        }

        [[nodiscard]] Error message_error(std::string message)
        {
            return Error{.code = 0, .message = std::move(message)};
        }
    } // namespace

    std::string store_user_message(std::string_view text, const std::vector<UserImageAttachment>& images)
    {
        Json attachments = Json::array();
        for (const auto& image : images)
        {
            attachments.push_back(Json{{"media_type", image.media_type}, {"data", image.data}, {"name", image.name}});
        }
        return Json{{std::string(kVersionKey), kUserMessageVersion}, {"text", text}, {"images", std::move(attachments)}}.dump();
    }

    bool is_user_message_envelope(std::string_view stored)
    {
        // Every version key spelling ends in kQuotedVersionKeySuffix when it is a JSON key; inside a JSON string
        // the quote is escaped, so only a string that ENDS in the suffix gets past here, and the parse below sorts it out.
        if (stored.find(kQuotedVersionKeySuffix) == std::string_view::npos)
        {
            return false;
        }
        const auto value = Json::parse(stored, /*callback*/ nullptr, /*allow_exceptions*/ false);
        if (value.is_discarded())
        {
            return true; // claims to be an envelope but is not valid JSON: fail closed, never raw bytes
        }
        return find_version(value) != nullptr || has_other_version_key(value);
    }

    std::expected<UserMessage, Error> read_user_message(std::string_view stored)
    {
        try
        {
            const auto value = Json::parse(stored);
            if (!value.is_object())
            {
                return std::unexpected(message_error("Not a stored user message"));
            }
            UserMessage message;
            if (const auto* version_member = find_version(value))
            {
                const auto& version = *version_member;
                if (!version.is_number_integer() || version.get<long long>() != kUserMessageVersion)
                {
                    return std::unexpected(message_error("Unsupported Kaarne user-message version"));
                }
                message.text = value.at("text").get<std::string>();
                const auto& images = value.at("images");
                if (!images.is_array())
                {
                    return std::unexpected(message_error("Invalid Kaarne user-message attachments"));
                }
                for (const auto& image : images)
                {
                    message.images.push_back(UserImageAttachment{
                        .media_type = image.at("media_type").get<std::string>(),
                        .data = image.at("data").get<std::string>(),
                        .name = image.at("name").get<std::string>(),
                    });
                }
                return message;
            }
            if (has_other_version_key(value))
            {
                return std::unexpected(
                    message_error("Unsupported Kaarne user-message envelope: its version key is not \"" + std::string(kVersionKey) + "\""));
            }

            // Compatibility reader: the legacy Claude stream-json user line
            // (ClaudeHarness.cpp's encode_stream_json_user_message), which is
            // also what the Claude adapter still stores today.
            if (value.at("type") != "user" || value.at("message").at("role") != "user")
            {
                return std::unexpected(message_error("Not a stored user message"));
            }
            const auto& content = value.at("message").at("content");
            if (content.is_string())
            {
                message.text = content.get<std::string>();
                return message;
            }
            if (!content.is_array())
            {
                return std::unexpected(message_error("Invalid legacy user-message content"));
            }
            for (const auto& block : content)
            {
                const auto type = block.at("type").get<std::string>();
                if (type == "text")
                {
                    message.text += block.at("text").get<std::string>();
                }
                else if (type == "image" && block.at("source").at("type") == "base64")
                {
                    message.images.push_back(UserImageAttachment{
                        .media_type = block.at("source").at("media_type").get<std::string>(),
                        .data = block.at("source").at("data").get<std::string>(),
                        .name = {},
                    });
                }
                else
                {
                    return std::unexpected(message_error("Unsupported legacy user-message block"));
                }
            }
            return message;
        }
        catch (const Json::exception&)
        {
            // Never quote stored text or base64 in a diagnostic.
            return std::unexpected(message_error("Malformed stored user message"));
        }
    }

    std::optional<std::string> stored_text_only_message(std::string_view stored)
    {
        if (is_user_message_envelope(stored))
        {
            auto message = read_user_message(stored);
            if (!message || !message->images.empty())
            {
                return std::nullopt;
            }
            return std::move(message->text);
        }
        // Legacy line: exactly the tip's former decode_text_only_body rule
        // (FollowUpQueue.cpp) -- a string `message.content` is text-only; an
        // array (images) or anything malformed stays queued.
        const auto value = Json::parse(stored, /*callback*/ nullptr, /*allow_exceptions*/ false);
        if (!value.is_object())
        {
            return std::nullopt;
        }
        const auto message = value.find("message");
        if (message == value.end() || !message->is_object())
        {
            return std::nullopt;
        }
        const auto content = message->find("content");
        if (content == message->end() || !content->is_string())
        {
            return std::nullopt;
        }
        return content->get<std::string>();
    }

    std::string with_stored_origin(std::string stored, const StoredMessageOrigin& origin)
    {
        if (origin.empty() || !is_user_message_envelope(stored))
        {
            return stored;
        }
        auto value = Json::parse(stored, /*callback*/ nullptr, /*allow_exceptions*/ false);
        if (!value.is_object())
        {
            return stored;
        }
        if (!origin.from.empty())
        {
            value["from"] = origin.from;
        }
        if (!origin.thread_id.empty())
        {
            value["threadId"] = origin.thread_id;
        }
        return value.dump();
    }

    StoredMessageOrigin stored_message_origin(std::string_view stored)
    {
        if (!is_user_message_envelope(stored))
        {
            return {};
        }
        const auto value = Json::parse(stored, /*callback*/ nullptr, /*allow_exceptions*/ false);
        if (!value.is_object())
        {
            return {};
        }
        const auto text_field = [&](const char* key) {
            const auto field = value.find(key);
            return field != value.end() && field->is_string() ? field->get<std::string>() : std::string{};
        };
        return StoredMessageOrigin{.from = text_field("from"), .thread_id = text_field("threadId")};
    }
} // namespace kaarne::Orchestrator
