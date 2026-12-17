// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// The two harness lines a `/compact` slash command produces that Kaarne has to
// recognise, pinned against the real claude-code 2.1.282 probe
// (probe-B.jsonl):
//
// 1. The compaction boundary. stream-json stdout (what agent_transcript_event
//    stores) carries it snake_case:
//      {"type":"system","subtype":"compact_boundary",
//       "compact_metadata":{"trigger":"manual","pre_tokens":36437,"post_tokens":10907,...}}
//    and the harness's own on-disk .jsonl carries the camelCase twin:
//      {"type":"system","subtype":"compact_boundary",
//       "compactMetadata":{"trigger":"manual","preTokens":36437,"postTokens":10907,...}}
//    Both parse here. post_tokens is the context size right after the
//    compaction -- UsageIngest resets agent_session.usage_context_tokens to
//    it, so the rotation pass sees the drop without waiting for the next
//    assistant turn.
//
// 2. The zero-turn result that closes every slash command:
//      {"type":"result","subtype":"success","num_turns":0,"result":"",
//       "local_command":"compact",...}
//    It is a real "type":"result" line (FollowUpQueue correctly reads it as
//    "idle again"), but it is not a model turn: turn counters skip it.
//
// Header-only and dependency-free beyond nlohmann::json so Storage
// (UsageIngest), Mcp (TranscriptParsing) and the unit tests share one reading.

#include <nlohmann/json.hpp>

#include <cstdint>
#include <optional>
#include <string>

namespace kaarne::Storage
{
    struct CompactBoundary
    {
        std::string trigger; // "manual" | "auto" | "" when absent
        std::int64_t pre_tokens = -1;  // -1 = absent
        std::int64_t post_tokens = -1; // -1 = absent
    };

    namespace compact_boundary_detail
    {
        [[nodiscard]] inline std::int64_t int_field(const nlohmann::json& object, const char* key)
        {
            if (!object.contains(key))
            {
                return -1;
            }
            const auto& value = object.at(key);
            if (value.is_number_integer())
            {
                return value.get<std::int64_t>();
            }
            if (value.is_number())
            {
                return static_cast<std::int64_t>(value.get<double>());
            }
            return -1;
        }
    } // namespace compact_boundary_detail

    // nullopt unless `parsed` is a system/compact_boundary line (either
    // casing). A boundary with no metadata object still returns a value
    // (both token counts -1): the marker is real even if the numbers are not.
    [[nodiscard]] inline std::optional<CompactBoundary> parse_compact_boundary(const nlohmann::json& parsed)
    {
        if (!parsed.is_object() || !parsed.contains("type") || !parsed.at("type").is_string() ||
            parsed.at("type").get<std::string>() != "system" || !parsed.contains("subtype") || !parsed.at("subtype").is_string() ||
            parsed.at("subtype").get<std::string>() != "compact_boundary")
        {
            return std::nullopt;
        }
        CompactBoundary out;
        if (parsed.contains("compact_metadata") && parsed.at("compact_metadata").is_object())
        {
            const auto& meta = parsed.at("compact_metadata");
            out.pre_tokens = compact_boundary_detail::int_field(meta, "pre_tokens");
            out.post_tokens = compact_boundary_detail::int_field(meta, "post_tokens");
            if (meta.contains("trigger") && meta.at("trigger").is_string())
            {
                out.trigger = meta.at("trigger").get<std::string>();
            }
        }
        else if (parsed.contains("compactMetadata") && parsed.at("compactMetadata").is_object())
        {
            const auto& meta = parsed.at("compactMetadata");
            out.pre_tokens = compact_boundary_detail::int_field(meta, "preTokens");
            out.post_tokens = compact_boundary_detail::int_field(meta, "postTokens");
            if (meta.contains("trigger") && meta.at("trigger").is_string())
            {
                out.trigger = meta.at("trigger").get<std::string>();
            }
        }
        return out;
    }

    // True for the zero-turn result a slash command (/compact, /clear, ...)
    // closes with -- see (2) above. Keyed on `local_command` (present only
    // on those), not on num_turns == 0 alone: an ordinary turn the harness
    // aborted before any model call could also report 0 turns and is still a
    // real user turn.
    [[nodiscard]] inline bool is_local_command_result(const nlohmann::json& parsed)
    {
        return parsed.is_object() && parsed.contains("type") && parsed.at("type").is_string() &&
            parsed.at("type").get<std::string>() == "result" && parsed.contains("local_command") &&
            parsed.at("local_command").is_string();
    }
} // namespace kaarne::Storage
