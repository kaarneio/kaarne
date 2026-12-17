// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// The ONE parser for the resumable handle a
// harness prints on stdout, shared by the live-stream scan
// (Server::capture_external_session_id_from_chunk, ApiRoutes.cpp) and the
// persisted-transcript scan (Server::capture_pending_external_ids_from_
// persisted_rows, Server.cpp), so the two can never disagree.
//
//   * Claude: the stream-json `{"type":"system","subtype":"init",
//     "session_id":...}` event -- byte-for-byte the rule both scanners
//     applied before this header existed.
//   * Codex: the RESULT of Kaarne's own thread/start or thread/resume request
//     (CodexHarness request ids are "kaarne-codex-<n>", the only spelling read),
//     `result.thread.id`.
//     Notifications, foreign request ids and turn results never attach.
//
// Which harness a captured id belongs to is the session row's own harness
// (written once at launch); a resume reads it back through
// Orchestrator::codex_resume_thread_id, which never treats a Claude row's id
// as a Codex thread.

#include <nlohmann/json.hpp>

#include <string>
#include <string_view>

namespace kaarne::Mcp
{
    [[nodiscard]] inline std::string external_session_id_from_line(std::string_view line)
    {
        const auto parsed = nlohmann::json::parse(line, nullptr, false);
        if (!parsed.is_object())
        {
            return {};
        }

        if (parsed.value("type", nlohmann::json{}) == "system" && parsed.value("subtype", nlohmann::json{}) == "init"
            && parsed.contains("session_id") && parsed.at("session_id").is_string())
        {
            return parsed.at("session_id").get<std::string>();
        }

        if (!parsed.contains("id") || !parsed.at("id").is_string()
            || !parsed.at("id").get<std::string>().starts_with("kaarne-codex-")
            || !parsed.contains("result") || !parsed.at("result").is_object())
        {
            return {};
        }
        const auto& result = parsed.at("result");
        if (!result.contains("thread") || !result.at("thread").is_object())
        {
            return {};
        }
        const auto& thread = result.at("thread");
        if (!thread.contains("id") || !thread.at("id").is_string())
        {
            return {};
        }
        return thread.at("id").get<std::string>();
    }
} // namespace kaarne::Mcp
