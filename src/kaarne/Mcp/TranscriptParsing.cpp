// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Mcp/TranscriptParsing.hpp"

#include "kaarne/Storage/TranscriptEvents.hpp"
#include "kaarne/TextUtils.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>

namespace kaarne::Mcp
{
    namespace TE = Storage::TranscriptEvents;

    bool tool_writes_file(std::string_view tool)
    {
        return tool == "Write" || tool == "Edit" || tool == "MultiEdit" || tool == "NotebookEdit";
    }

    std::vector<std::string> tool_call_paths(const ToolCallInfo& call)
    {
        std::vector<std::string> out;
        if (!call.file_path.empty())
        {
            out.push_back(call.file_path);
        }
        for (const auto& path : call.paths)
        {
            if (!path.empty() && std::find(out.begin(), out.end(), path) == out.end())
            {
                out.push_back(path);
            }
        }
        return out;
    }

    ParsedWindow parse_turns_from_window(const std::vector<Storage::TranscriptEventRow>& rows)
    {
        std::vector<ParsedTurn> turns;
        std::vector<std::string> touched_files;
        ParsedTurn current;
        bool current_started = false; // has `current` captured its start_event_id yet

        // Marks `current`'s start_event_id the first time THIS turn gains
        // any content (a line or a tool_call) — called from every append
        // site below, a no-op on the second and later call for the same
        // turn.
        auto mark_start = [&](std::int64_t event_id) {
            if (!current_started)
            {
                current.start_event_id = event_id;
                current_started = true;
            }
        };

        auto flush_turn = [&](std::int64_t closing_event_id, const std::string& closing_created_at) {
            if (!current.lines.empty())
            {
                current.end_event_id = closing_event_id;
                current.end_time = closing_created_at;
                turns.push_back(std::move(current));
            }
            current = ParsedTurn{};
            current_started = false;
        };

        // lines come from the shared reader
        // (Storage/TranscriptEvents). Each Claude-shape rule below is the
        // pre-module walk verbatim, including where it used to throw out of
        // a line (now an explicit `return` from consume_line): a mark_start
        // before a throw stays, a line pushed before a throw stays.
        auto consume_line = [&](const TE::DecodedLine& decoded, const Storage::TranscriptEventRow& row) {
            for (const auto& event : decoded.events)
            {
                switch (event.kind)
                {
                case TE::Kind::user_message:
                    if (event.text.ok() && !event.text.value.empty())
                    {
                        mark_start(row.event_id);
                        current.lines.emplace_back("user", event.text.value);
                    }
                    break;
                case TE::Kind::text:
                    if (event.text.ok() && !event.text.value.empty())
                    {
                        mark_start(row.event_id);
                        current.lines.emplace_back("assistant", event.text.value);
                    }
                    break;
                case TE::Kind::tool_call:
                {
                    mark_start(row.event_id);
                    std::string preview = event.input_json.value_or("{}");
                    if (preview.size() > kToolInputPreviewChars)
                    {
                        preview = kaarne::truncate_utf8_safe(preview, kToolInputPreviewChars);
                        preview += "…";
                    }
                    if (event.name.wrong_type())
                    {
                        return; // value("name", "?") threw before the line was pushed
                    }
                    current.lines.emplace_back("tool_use", event.name.value_or("?") + " " + preview);

                    if (event.file_path.wrong_type())
                    {
                        return; // input.value("file_path", "") threw after the line was pushed
                    }
                    std::string file_path = event.file_path.value_or("");
                    const std::string tool_name = event.name.value_or("?");
                    if (file_path.empty() && tool_name == "NotebookEdit" && event.input_json)
                    {
                        // NotebookEdit names its file notebook_path, not file_path.
                        const auto input = nlohmann::json::parse(*event.input_json, nullptr, false);
                        if (input.is_object() && input.contains("notebook_path") && input.at("notebook_path").is_string())
                        {
                            file_path = input.at("notebook_path").get<std::string>();
                        }
                    }
                    if (!file_path.empty() && std::find(touched_files.begin(), touched_files.end(), file_path) == touched_files.end())
                    {
                        touched_files.push_back(file_path);
                    }
                    current.tool_calls.push_back(ToolCallInfo{.tool = tool_name, .file_path = file_path, .paths = event.paths});
                    break;
                }
                case TE::Kind::malformed_block:
                    return; // block.value("type", "") threw: the rest of the line was abandoned
                case TE::Kind::turn_end:
                    if (!event.from_kaarne_event && event.local_command)
                    {
                        // The zero-turn
                        // result a slash command (/compact, /clear) closes
                        // with is not a model turn -- counting it would
                        // bump turn_count once per compaction. Only the
                        // slash command's own echoed "user" line is dropped
                        // (a real message queued behind it stays in the
                        // turn it will start); the turn is NOT flushed.
                        std::erase_if(current.lines, [](const auto& entry) {
                            return entry.first == "user" && !entry.second.empty() && entry.second.front() == '/';
                        });
                        if (current.lines.empty() && current.tool_calls.empty())
                        {
                            current = ParsedTurn{};
                            current_started = false;
                        }
                    }
                    else if (TE::turn_end_closes_turn(event))
                    {
                        flush_turn(row.event_id, row.created_at);
                    }
                    break;
                default:
                    break; // usage, notes, errors, compaction, unrecognized: not part of a turn's lines
                }
            }
        };

        TE::LineAssembler assembler;
        for (const auto& row : rows)
        {
            for (const auto& line : assembler.feed(row.body))
            {
                consume_line(TE::decode_line(line), row);
            }
        }
        flush_turn(0, ""); // an in-flight (not yet "result"-terminated) turn still counts as the tail, end_event_id/end_time left unset

        return ParsedWindow{.turns = std::move(turns), .touched_files = std::move(touched_files)};
    }

    std::expected<std::vector<std::string>, Error> read_session_touched_files(Storage::Database& db, std::string_view session_id)
    {
        auto window = Storage::read_transcript_events_window(db, session_id, 0, kMaxTouchedFilesRawRows);
        if (!window)
        {
            return std::unexpected(std::move(window).error());
        }
        return parse_turns_from_window(window->rows).touched_files;
    }
} // namespace kaarne::Mcp
