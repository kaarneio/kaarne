// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Orchestrator/ToolResultReceipt.hpp"
// Ported from kaarne/codex-harness;
// see ToolResultReceipt.hpp for the wire contract.
#include "kaarne/Hash.hpp"
#include <algorithm>
#include <nlohmann/json.hpp>
#include <set>

namespace kaarne::Orchestrator
{
    namespace
    {
        using Json = nlohmann::json;

        Error malformed()
        {
            // Neither parser exception text nor receipt values belong in logs.
            return Error{0, "Malformed Kaarne tool-result delivery receipt"};
        }

        bool valid(const DeliveryReceipt& receipt)
        {
            return !receipt.message_id.empty() && receipt.message_id.size() <= 128 && receipt.token.size() == 67 &&
                   receipt.token.starts_with("tr_") &&
                   std::all_of(receipt.token.begin() + 3, receipt.token.end(),
                               [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
        }

        bool digest_valid(std::string_view digest)
        {
            return digest.size() == 64 && std::all_of(digest.begin(), digest.end(), [](char c) {
                       return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
                   });
        }

        std::expected<std::string, Error> digest(const Json& result)
        {
            if (!result.is_object() || !result.contains("content") || !result.at("content").is_array())
                return std::unexpected(malformed());
            if (result.contains("isError") && result.at("isError") != false)
                return std::unexpected(malformed());
            Json payload{{"content", result.at("content")}};
            // Codex versions may materialize an omitted optional field as null.
            if (result.contains("structuredContent") && !result.at("structuredContent").is_null())
                payload["structuredContent"] = result.at("structuredContent");
            return sha256_hex(payload.dump());
        }

        std::expected<std::optional<ToolResultReceiptBatch>, Error> decode(const Json& meta)
        {
            if (!meta.is_object() || !meta.contains(kToolResultReceiptMetaKey))
                return std::optional<ToolResultReceiptBatch>{};
            const auto& marker = meta.at(kToolResultReceiptMetaKey);
            if (!marker.is_object() || marker.size() != 3 || !marker.contains("version") ||
                !marker.at("version").is_number_integer() || marker.at("version") != 1 ||
                !marker.contains("receipts") || !marker.at("receipts").is_array())
                return std::unexpected(malformed());
            ToolResultReceiptBatch result{marker.at("payloadSha256").get<std::string>(), {}};
            if (!digest_valid(result.payload_sha256))
                return std::unexpected(malformed());
            const auto& receipts = marker.at("receipts");
            if (receipts.empty() || receipts.size() > kMaxToolResultReceipts)
                return std::unexpected(malformed());
            std::set<std::string> ids;
            std::set<std::string> tokens;
            for (const auto& entry : receipts)
            {
                if (!entry.is_object() || entry.size() != 2)
                    return std::unexpected(malformed());
                DeliveryReceipt receipt{entry.at("id").get<std::string>(), entry.at("token").get<std::string>()};
                if (!valid(receipt) || !ids.insert(receipt.message_id).second || !tokens.insert(receipt.token).second)
                    return std::unexpected(malformed());
                result.receipts.push_back(std::move(receipt));
            }
            return std::optional<ToolResultReceiptBatch>{std::move(result)};
        }

        // An identifier from a child's frame, safe as one
        // server.log token. Never throws: a wrong-typed field reads as empty,
        // so diagnostics cannot change what the receipt checks decide.
        std::string frame_token(const Json& object, const char* key)
        {
            constexpr std::size_t kMaxTokenBytes = 128;
            const auto found = object.find(key);
            if (found == object.end() || !found->is_string())
                return {};
            std::string text = found->get_ref<const std::string&>().substr(0, kMaxTokenBytes);
            for (auto& c : text)
            {
                const bool keep = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '-' || c == '_' || c == '.' ||
                                  c == ':' || c == '/';
                if (!keep)
                    c = '_';
            }
            return text;
        }

        void read_frame_facts(const Json& frame, ToolResultFrameFacts& facts)
        {
            const auto params = frame.find("params");
            if (params == frame.end() || !params->is_object())
                return;
            facts.thread_id = frame_token(*params, "threadId");
            facts.turn_id = frame_token(*params, "turnId");
            const auto item = params->find("item");
            if (item == params->end() || !item->is_object())
                return;
            facts.item_id = frame_token(*item, "id");
            facts.type = frame_token(*item, "type");
            facts.tool = frame_token(*item, "tool");
            facts.status = frame_token(*item, "status");
            if (const auto arguments = item->find("arguments"); arguments != item->end() && arguments->is_object())
                facts.action = frame_token(*arguments, "action");
            if (const auto outcome = item->find("result"); outcome != item->end() && outcome->is_object())
            {
                const auto meta = outcome->find("_meta");
                facts.has_receipt_marker = meta != outcome->end() && meta->is_object() && meta->contains(kToolResultReceiptMetaKey);
            }
        }
    } // namespace

    void note_tool_result_frame(ToolResultReceiptDiagnostics& diagnostics, ToolResultFrameFacts facts, std::string_view owned_thread,
        std::chrono::steady_clock::time_point now)
    {
        if (facts.ignored)
        {
            switch (*facts.ignored)
            {
            case ToolResultFrameIgnored::NotCompleted:
                ++diagnostics.ignored.not_completed;
                break;
            case ToolResultFrameIgnored::Error:
                ++diagnostics.ignored.error;
                break;
            case ToolResultFrameIgnored::MissingMeta:
                ++diagnostics.ignored.missing_meta;
                break;
            case ToolResultFrameIgnored::NotWait:
                ++diagnostics.ignored.not_wait;
                break;
            }
        }
        if (!facts.thread_id.empty() && facts.thread_id == owned_thread)
        {
            diagnostics.last_item_completed = std::move(facts);
            diagnostics.last_item_completed_at = now;
        }
    }

    std::expected<std::string, Error> tool_result_payload_digest(std::string_view result)
    {
        try
        {
            return digest(Json::parse(result));
        }
        catch (const Json::exception&)
        {
            return std::unexpected(malformed());
        }
    }

    std::expected<std::string, Error> encode_tool_result_receipts(const ToolResultReceiptBatch& batch)
    {
        if (batch.receipts.empty())
            return "{}";
        if (batch.receipts.size() > kMaxToolResultReceipts)
            return std::unexpected(malformed());
        Json entries = Json::array();
        for (const auto& receipt : batch.receipts)
            entries.push_back({{"id", receipt.message_id}, {"token", receipt.token}});
        try
        {
            Json meta{{kToolResultReceiptMetaKey,
                       {{"version", 1}, {"payloadSha256", batch.payload_sha256}, {"receipts", std::move(entries)}}}};
            if (auto checked = decode(meta); !checked)
                return std::unexpected(checked.error());
            return meta.dump();
        }
        catch (const Json::exception&)
        {
            return std::unexpected(malformed());
        }
    }

    std::expected<std::optional<ToolResultReceiptBatch>, Error> decode_tool_result_receipts(std::string_view meta)
    {
        try
        {
            return decode(Json::parse(meta));
        }
        catch (const Json::exception&)
        {
            return std::unexpected(malformed());
        }
    }

    std::expected<std::vector<ToolResultReceiptEvent>, Error> observe_tool_result_receipts(
        std::string_view notification, std::string_view kaarne_server, std::string_view owned_thread, ToolResultFrameFacts* facts)
    {
        std::vector<ToolResultReceiptEvent> result;
        if (kaarne_server.empty() || owned_thread.empty())
            return result;
        try
        {
            const auto frame = Json::parse(notification);
            if (frame.contains("id") || frame.value("method", "") != "item/completed")
                return result;
            ToolResultFrameFacts local_facts;
            auto& seen = facts ? *facts : local_facts;
            read_frame_facts(frame, seen);
            const auto& params = frame.at("params");
            const auto& item = params.at("item");
            if (item.value("type", "") != "mcpToolCall" || item.value("server", "") != kaarne_server)
                return result;
            // Only the reason is new: every check keeps its order, so a
            // malformed field fails closed exactly where it always did.
            const auto tool = item.value("tool", "");
            const bool is_wait = (tool == "orchestrator" || tool == "build") && seen.action == "wait";
            const auto ignored = [&](ToolResultFrameIgnored reason) {
                seen.ignored = is_wait ? reason : ToolResultFrameIgnored::NotWait;
                return result;
            };
            if (tool != "orchestrator" && tool != "build")
                return ignored(ToolResultFrameIgnored::NotWait);
            if (item.value("status", "") != "completed")
                return ignored(ToolResultFrameIgnored::NotCompleted);
            if (item.contains("error") && !item.at("error").is_null())
                return ignored(ToolResultFrameIgnored::Error);
            if (!item.contains("result") || !item.at("result").is_object() || !item.at("result").contains("_meta"))
                return ignored(ToolResultFrameIgnored::MissingMeta);
            // An orchestrator send/get result is not a wait-result receipt.
            if (tool == "orchestrator" &&
                (!item.contains("arguments") || !item.at("arguments").is_object() ||
                 item.at("arguments").value("action", "") != "wait"))
                return ignored(ToolResultFrameIgnored::NotWait);
            auto receipts = decode(item.at("result").at("_meta"));
            if (!receipts)
                return std::unexpected(receipts.error());
            if (!*receipts)
                return ignored(ToolResultFrameIgnored::MissingMeta); // _meta without Kaarne's marker
            auto observed_digest = digest(item.at("result"));
            if (!observed_digest || *observed_digest != (**receipts).payload_sha256)
                return std::unexpected(malformed()); // changed/truncated payload is not receipt of the original input
            const auto thread = params.at("threadId").get<std::string>();
            const auto turn = params.at("turnId").get<std::string>();
            const auto id = item.at("id").get<std::string>();
            if (thread != owned_thread || turn.empty() || turn.size() > 256 || id.empty() || id.size() > 256 ||
                !item.at("result").contains("content") || !item.at("result").at("content").is_array())
                return std::unexpected(malformed());
            result.push_back({thread, turn, id, std::move(**receipts)});
            return result;
        }
        catch (const Json::exception&)
        {
            return std::unexpected(malformed());
        }
    }
} // namespace kaarne::Orchestrator
