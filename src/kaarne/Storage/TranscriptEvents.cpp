// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Storage/TranscriptEvents.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <utility>

namespace kaarne::Storage::TranscriptEvents
{
    namespace
    {
        using nlohmann::json;

        // A string field, in the tri-state the readers' value()/is_string
        // checks distinguish.
        [[nodiscard]] TextField text_field(const json& object, const char* key)
        {
            TextField out;
            if (!object.is_object() || !object.contains(key))
            {
                return out;
            }
            const auto& value = object.at(key);
            if (value.is_string())
            {
                out.state = FieldState::ok;
                out.value = value.get<std::string>();
            }
            else
            {
                out.state = FieldState::wrong_type;
            }
            return out;
        }

        // kaarne_event optional strings: anything but a string reads as absent.
        [[nodiscard]] std::string string_or_empty(const json& object, const char* key)
        {
            if (object.is_object() && object.contains(key) && object.at(key).is_string())
            {
                return object.at(key).get<std::string>();
            }
            return {};
        }

        // UsageIngest's usage_field: integer, or a truncated number, else `missing`.
        [[nodiscard]] std::int64_t int_field(const json& object, const char* key, std::int64_t missing)
        {
            if (!object.is_object() || !object.contains(key))
            {
                return missing;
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
            return missing;
        }

        [[nodiscard]] Event make(Kind kind, bool kaarne, std::string type)
        {
            Event event;
            event.kind = kind;
            event.from_kaarne_event = kaarne;
            event.type = std::move(type);
            return event;
        }

        // A Claude content block's own `type`: false (and a malformed_block
        // event appended) when the block is not an object or its `type` is
        // not a string -- both threw out of `block.value("type", "")` in
        // every reader, abandoning the rest of the line.
        [[nodiscard]] bool block_type(const json& block, std::string& type, std::vector<Event>& events, const std::string& line_type)
        {
            if (!block.is_object() || (block.contains("type") && !block.at("type").is_string()))
            {
                events.push_back(make(Kind::malformed_block, false, line_type));
                return false;
            }
            type = block.contains("type") ? block.at("type").get<std::string>() : std::string{};
            return true;
        }

        void decode_claude_assistant(const json& parsed, std::vector<Event>& events)
        {
            const bool has_message = parsed.contains("message");
            if (has_message && parsed.at("message").contains("content") && parsed.at("message").at("content").is_array())
            {
                for (const auto& block : parsed.at("message").at("content"))
                {
                    std::string type;
                    if (!block_type(block, type, events, "assistant"))
                    {
                        break;
                    }
                    if (type == "text")
                    {
                        Event event = make(Kind::text, false, "assistant");
                        event.role = "assistant";
                        event.text = text_field(block, "text");
                        events.push_back(std::move(event));
                    }
                    else if (type == "tool_use")
                    {
                        Event event = make(Kind::tool_call, false, "assistant");
                        event.id = text_field(block, "id");
                        event.name = text_field(block, "name");
                        if (block.contains("input"))
                        {
                            const auto& input = block.at("input");
                            event.input_json = input.dump();
                            event.input_is_object = input.is_object();
                            if (event.input_is_object)
                            {
                                event.file_path = text_field(input, "file_path");
                            }
                        }
                        events.push_back(std::move(event));
                    }
                    // Other block types (thinking, ...) carry nothing a reader consumes.
                }
            }

            // Usage is read independently of the content blocks (UsageIngest
            // never looked at them), so it survives a malformed block.
            if (has_message)
            {
                const auto& message = parsed.at("message");
                if (message.is_object() && message.contains("usage") && message.at("usage").is_object())
                {
                    const auto& usage = message.at("usage");
                    Event event = make(Kind::usage, false, "assistant");
                    event.usage.call_id = message.contains("id") && message.at("id").is_string() ? message.at("id").get<std::string>() : std::string{};
                    event.usage.input_uncached = int_field(usage, "input_tokens", 0);
                    event.usage.cache_write = int_field(usage, "cache_creation_input_tokens", 0);
                    event.usage.cache_read = int_field(usage, "cache_read_input_tokens", 0);
                    event.usage.output = int_field(usage, "output_tokens", 0);
                    event.usage.main_thread = !parsed.contains("parent_tool_use_id") || parsed.at("parent_tool_use_id").is_null();
                    events.push_back(std::move(event));
                }
            }
        }

        void decode_claude_user(const json& parsed, std::vector<Event>& events)
        {
            Event echo = make(Kind::user_echo, false, "user");
            echo.has_content_array =
                parsed.contains("message") && parsed.at("message").contains("content") && parsed.at("message").at("content").is_array();
            events.push_back(std::move(echo));
            if (!events.back().has_content_array)
            {
                return;
            }
            for (const auto& block : parsed.at("message").at("content"))
            {
                std::string type;
                if (!block_type(block, type, events, "user"))
                {
                    break;
                }
                if (type != "tool_result")
                {
                    continue;
                }
                Event event = make(Kind::tool_result, false, "user");
                event.id = text_field(block, "tool_use_id");
                if (block.contains("is_error"))
                {
                    const auto& flag = block.at("is_error");
                    if (flag.is_boolean())
                    {
                        event.is_error_state = FieldState::ok;
                        event.is_error = flag.get<bool>();
                    }
                    else
                    {
                        event.is_error_state = FieldState::wrong_type;
                    }
                }
                if (block.contains("content"))
                {
                    event.content_json = block.at("content").dump();
                }
                events.push_back(std::move(event));
            }
        }

        void decode_claude(const json& parsed, DecodedLine& out)
        {
            out.format = LineFormat::claude_stream_json;
            if (parsed.contains("type") && !parsed.at("type").is_string())
            {
                out.claude_type_wrong = true; // value("type", "") threw in every reader: the line was skipped
                return;
            }
            out.claude_type = parsed.contains("type") ? parsed.at("type").get<std::string>() : std::string{};
            const auto& type = out.claude_type;
            auto& events = out.events;

            if (type == "kaarne_user_message")
            {
                Event event = make(Kind::user_message, false, type);
                event.role = "user";
                event.text = text_field(parsed, "text");
                events.push_back(std::move(event));
            }
            else if (type == "assistant")
            {
                decode_claude_assistant(parsed, events);
            }
            else if (type == "user")
            {
                decode_claude_user(parsed, events);
            }
            else if (type == "result")
            {
                Event event = make(Kind::turn_end, false, type);
                event.local_command = is_local_command_result(parsed);
                if (parsed.contains("usage") && parsed.at("usage").is_object())
                {
                    event.output_tokens_total = int_field(parsed.at("usage"), "output_tokens", 0);
                }
                event.subtype = string_or_empty(parsed, "subtype");
                if (event.subtype == "interrupted")
                {
                    event.outcome = TurnOutcome::interrupted;
                }
                else if (parsed.contains("is_error") && parsed.at("is_error").is_boolean() && parsed.at("is_error").get<bool>())
                {
                    event.outcome = TurnOutcome::error;
                }
                event.answer = string_or_empty(parsed, "result");
                event.turn_id = text_field(parsed, "turnId");
                events.push_back(std::move(event));
            }
            else if (auto boundary = parse_compact_boundary(parsed); boundary)
            {
                Event event = make(Kind::compact_boundary, false, type);
                event.compact = *boundary;
                events.push_back(std::move(event));
            }
            // Every other type (system/init, rate_limit_event, kaarne_context_note, ...) yields no event.
        }

        [[nodiscard]] Event unrecognized(std::string_view line, std::string reason, std::string type)
        {
            Event event = make(Kind::unrecognized, true, std::move(type));
            event.reason = std::move(reason);
            event.raw = std::string(line);
            return event;
        }

        void decode_kaarne_event_v1(const json& parsed, std::string_view line, DecodedLine& out)
        {
            auto& events = out.events;
            if (!parsed.contains("kind") || !parsed.at("kind").is_string())
            {
                events.push_back(unrecognized(line, "missing_field", ""));
                return;
            }
            const auto kind = parsed.at("kind").get<std::string>();
            auto required = [&](const char* key) { return parsed.contains(key) && parsed.at(key).is_string(); };

            Event event;
            if (kind == "text")
            {
                if (!required("text"))
                {
                    events.push_back(unrecognized(line, "missing_field", kind));
                    return;
                }
                const auto role = string_or_empty(parsed, "role");
                event = make(role == "user" ? Kind::user_message : Kind::text, true, kind);
                event.role = role.empty() ? std::string("assistant") : role;
                event.text = text_field(parsed, "text");
                event.phase = string_or_empty(parsed, "phase");
            }
            else if (kind == "tool_call")
            {
                if (!required("id") || !required("name"))
                {
                    events.push_back(unrecognized(line, "missing_field", kind));
                    return;
                }
                event = make(Kind::tool_call, true, kind);
                event.id = text_field(parsed, "id");
                event.name = text_field(parsed, "name");
                if (parsed.contains("input"))
                {
                    const auto& input = parsed.at("input");
                    event.input_json = input.dump();
                    event.input_is_object = input.is_object();
                    if (event.input_is_object && input.contains("file_path") && input.at("file_path").is_string())
                    {
                        event.file_path = text_field(input, "file_path");
                    }
                }
                if (parsed.contains("paths") && parsed.at("paths").is_array())
                {
                    for (const auto& path : parsed.at("paths"))
                    {
                        if (path.is_string())
                        {
                            event.paths.push_back(path.get<std::string>());
                        }
                    }
                }
                // No input.file_path: the first changed path names the file.
                if (!event.file_path.ok() && !event.paths.empty())
                {
                    event.file_path.state = FieldState::ok;
                    event.file_path.value = event.paths.front();
                }
            }
            else if (kind == "tool_result")
            {
                if (!required("id"))
                {
                    events.push_back(unrecognized(line, "missing_field", kind));
                    return;
                }
                event = make(Kind::tool_result, true, kind);
                event.id = text_field(parsed, "id");
                if (parsed.contains("is_error") && parsed.at("is_error").is_boolean())
                {
                    event.is_error_state = FieldState::ok;
                    event.is_error = parsed.at("is_error").get<bool>();
                }
                if (required("text"))
                {
                    // Stored as a text content array: the same shape the
                    // Claude-shaped Codex projection gives a tool_call row.
                    event.content_json =
                        json::array({json{{"type", "text"}, {"text", parsed.at("text").get<std::string>()}}}).dump();
                }
            }
            else if (kind == "usage")
            {
                event = make(Kind::usage, true, kind);
                event.usage.call_id = string_or_empty(parsed, "call");
                event.usage.input_uncached = int_field(parsed, "input_uncached", 0);
                event.usage.cache_write = int_field(parsed, "cache_write", 0);
                event.usage.cache_read = int_field(parsed, "cache_read", 0);
                event.usage.output = int_field(parsed, "output", 0);
                event.usage.reasoning_output = int_field(parsed, "reasoning_output", 0);
                event.usage.cumulative_total = int_field(parsed, "cumulative_total", -1);
                event.usage.context_window = int_field(parsed, "context_window", -1);
            }
            else if (kind == "turn_end")
            {
                if (!required("outcome"))
                {
                    events.push_back(unrecognized(line, "missing_field", kind));
                    return;
                }
                const auto outcome = parsed.at("outcome").get<std::string>();
                event = make(Kind::turn_end, true, kind);
                if (outcome == "success")
                {
                    event.outcome = TurnOutcome::success;
                }
                else if (outcome == "error")
                {
                    event.outcome = TurnOutcome::error;
                }
                else if (outcome == "interrupted")
                {
                    event.outcome = TurnOutcome::interrupted;
                }
                else
                {
                    events.push_back(unrecognized(line, "unknown_outcome", kind));
                    return;
                }
                event.subtype = outcome;
                event.requested_by = string_or_empty(parsed, "requested_by");
                event.answer = string_or_empty(parsed, "answer");
                if (parsed.contains("error") && parsed.at("error").is_object())
                {
                    event.text = text_field(parsed.at("error"), "message");
                    event.error_code = string_or_empty(parsed.at("error"), "code");
                }
            }
            else if (kind == "error")
            {
                event = make(Kind::error, true, kind);
                event.scope = string_or_empty(parsed, "scope");
                event.subtype = string_or_empty(parsed, "subtype");
                event.text = text_field(parsed, "message");
            }
            else if (kind == "note")
            {
                event = make(Kind::note, true, kind);
                event.subtype = string_or_empty(parsed, "subtype");
                event.item_type = string_or_empty(parsed, "item_type");
                event.text = text_field(parsed, "message");
            }
            else
            {
                events.push_back(unrecognized(line, "unknown_kind", kind));
                return;
            }
            event.turn_id = text_field(parsed, "turn");
            if (event.turn_id.wrong_type())
            {
                event.turn_id = TextField{};
            }
            events.push_back(std::move(event));
        }
    } // namespace

    DecodedLine decode_line(std::string_view line)
    {
        DecodedLine out;
        if (line.empty())
        {
            return out;
        }
        const auto parsed = json::parse(line, nullptr, false);
        if (parsed.is_discarded() || !parsed.is_object())
        {
            return out;
        }
        try
        {
            if (!parsed.contains("kaarne_event"))
            {
                decode_claude(parsed, out);
                return out;
            }
            const auto& version = parsed.at("kaarne_event");
            out.version = version.is_number_integer() ? version.get<std::int64_t>() : 0;
            if (out.version != kKaarneEventVersion)
            {
                out.format = LineFormat::kaarne_event_other;
                out.events.push_back(unrecognized(line, "unknown_version", string_or_empty(parsed, "kind")));
                return out;
            }
            out.format = LineFormat::kaarne_event_v1;
            decode_kaarne_event_v1(parsed, line, out);
        }
        catch (const json::exception&)
        {
            // Every access above is type-checked first; this is belt and
            // braces so a decoder bug degrades to "no events", never a throw.
            out.events.clear();
        }
        return out;
    }

    std::vector<std::string> LineAssembler::feed(std::string_view chunk)
    {
        std::vector<std::string> lines;
        buffer_.append(chunk);
        std::size_t pos = 0;
        while (true)
        {
            const auto newline = buffer_.find('\n', pos);
            if (newline == std::string::npos)
            {
                break;
            }
            if (newline > pos)
            {
                lines.push_back(buffer_.substr(pos, newline - pos));
            }
            pos = newline + 1;
        }
        buffer_.erase(0, pos);
        return lines;
    }

    void DecodeStats::add(const DecodedLine& line)
    {
        ++lines;
        if (line.format == LineFormat::claude_stream_json)
        {
            ++claude_lines;
        }
        else if (line.format == LineFormat::kaarne_event_v1 || line.format == LineFormat::kaarne_event_other)
        {
            ++kaarne_event_lines;
        }
        for (const auto& event : line.events)
        {
            if (event.kind == Kind::unrecognized)
            {
                ++unrecognized;
            }
        }
    }

    bool turn_end_closes_turn(const Event& event)
    {
        if (event.kind != Kind::turn_end)
        {
            return false;
        }
        // A Claude `result` always ends a turn; so does every kaarne_event
        // turn_end (an error outcome
        // counts too, the outcome itself is kept on the event).
        return true;
    }

    bool line_is_harness_error(std::string_view line)
    {
        if (line.find(kKaarneEventMarker) == std::string_view::npos)
        {
            return false;
        }
        const auto decoded = decode_line(line);
        if (decoded.format != LineFormat::kaarne_event_v1)
        {
            return false;
        }
        for (const auto& event : decoded.events)
        {
            if (event.kind == Kind::error || (event.kind == Kind::turn_end && event.outcome == TurnOutcome::error))
            {
                return true;
            }
        }
        return false;
    }

    bool line_clears_harness_error(std::string_view line)
    {
        if (line.find(kClaudeResultTypeMarker) != std::string_view::npos)
        {
            return true;
        }
        if (line.find(kKaarneEventMarker) == std::string_view::npos)
        {
            return false;
        }
        const auto decoded = decode_line(line);
        if (decoded.format != LineFormat::kaarne_event_v1)
        {
            return false;
        }
        for (const auto& event : decoded.events)
        {
            if (event.kind == Kind::turn_end && event.outcome != TurnOutcome::error)
            {
                return true;
            }
        }
        return false;
    }
    std::optional<HarnessErrorView> harness_error_of(std::string_view line)
    {
        const auto decoded = decode_line(line);
        for (const auto& event : decoded.events)
        {
            if (decoded.format == LineFormat::kaarne_event_v1)
            {
                // The error a kaarne_event line carries: an `error` event's
                // message, or a failed turn_end's error.message.
                const bool error_line = event.kind == Kind::error || (event.kind == Kind::turn_end && event.outcome == TurnOutcome::error);
                if (error_line && event.text.ok())
                {
                    return HarnessErrorView{.message = event.text.value, .turn_id = event.turn_id.value_or("")};
                }
            }
        }
        return std::nullopt;
    }

    std::optional<TurnOutcomeView> turn_outcome_of(std::string_view line)
    {
        const auto decoded = decode_line(line);
        if (decoded.format != LineFormat::claude_stream_json && decoded.format != LineFormat::kaarne_event_v1)
        {
            return std::nullopt;
        }
        const bool kaarne = decoded.format == LineFormat::kaarne_event_v1;
        for (const auto& event : decoded.events)
        {
            const auto turn = event.turn_id.ok() ? std::optional<std::string>(event.turn_id.value) : std::nullopt;
            if (event.kind == Kind::turn_end)
            {
                const auto outcome = event.outcome == TurnOutcome::interrupted ? std::string("interrupted")
                    : event.outcome == TurnOutcome::error                      ? std::string("error")
                                                                               : std::string("success");
                // Claude: the result line's own subtype. kaarne_event: the
                // outcome's own subtype (turn_failed for an error).
                const auto subtype = !kaarne ? event.subtype : outcome == "error" ? std::string("turn_failed") : outcome;
                return TurnOutcomeView{.outcome = outcome, .subtype = subtype, .turn_id = turn};
            }
            if (event.kind == Kind::error) // only a kaarne_event line decodes to an error event
            {
                const bool lost_mid_turn =
                    (event.subtype == "process_exited" || event.subtype == "transport_failed") && turn && !turn->empty();
                if (lost_mid_turn)
                {
                    return TurnOutcomeView{.outcome = "error", .subtype = event.subtype, .turn_id = turn};
                }
            }
        }
        return std::nullopt;
    }

    bool line_is_turn_outcome(std::string_view line)
    {
        // Cheap prefilter, then a real decode: a raw JSON-RPC frame persisted
        // verbatim can carry the same text nested inside a payload.
        if (line.find(kClaudeResultTypeMarker) == std::string_view::npos &&
            line.find(kKaarneEventMarker) == std::string_view::npos)
        {
            return false;
        }
        return turn_outcome_of(line).has_value();
    }
    // ---- Model API errors ----

    namespace
    {
        [[nodiscard]] std::string lower_text(std::string_view text)
        {
            std::string out(text);
            // A typographic apostrophe reads as the ASCII one ("You<U+2019>ve reached your ...").
            constexpr std::string_view kCurly = "\xE2\x80\x99";
            for (auto pos = out.find(kCurly); pos != std::string::npos; pos = out.find(kCurly, pos + 1))
            {
                out.replace(pos, kCurly.size(), "'");
            }
            std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            return out;
        }

        [[nodiscard]] bool has(const std::string& lower, std::string_view needle)
        {
            return lower.find(needle) != std::string::npos;
        }

        [[nodiscard]] std::string cut_text(std::string text)
        {
            if (text.size() <= kApiErrorTextMax)
            {
                return text;
            }
            auto end = kApiErrorTextMax;
            // Never end inside a UTF-8 sequence: step back off continuation bytes.
            while (end > 0 && (static_cast<unsigned char>(text[end]) & 0xC0) == 0x80)
            {
                --end;
            }
            text.resize(end);
            return text;
        }

        [[nodiscard]] bool three_digits_at(std::string_view text, std::size_t i)
        {
            return i + 3 <= text.size() && std::isdigit(static_cast<unsigned char>(text[i])) &&
                std::isdigit(static_cast<unsigned char>(text[i + 1])) && std::isdigit(static_cast<unsigned char>(text[i + 2])) &&
                (i + 3 == text.size() || !std::isdigit(static_cast<unsigned char>(text[i + 3])));
        }

        // The status an error text names: "API Error: 529 ..." (older CLI lines carry no api_error_status) or
        // "Request rejected (429) ...". 0 when none.
        [[nodiscard]] std::int64_t status_in_text(std::string_view text)
        {
            const auto pos = text.find("API Error");
            if (pos != std::string_view::npos)
            {
                auto i = pos + 9;
                while (i < text.size() && (text[i] == ':' || text[i] == ' '))
                {
                    ++i;
                }
                if (three_digits_at(text, i))
                {
                    return std::stoll(std::string(text.substr(i, 3)));
                }
            }
            const auto head = text.substr(0, 120);
            for (auto open = head.find('('); open != std::string_view::npos; open = head.find('(', open + 1))
            {
                if (three_digits_at(head, open + 1) && open + 4 < head.size() && head[open + 4] == ')')
                {
                    return std::stoll(std::string(head.substr(open + 1, 3)));
                }
            }
            return 0;
        }

        [[nodiscard]] bool is_usage_cap_text(const std::string& lower)
        {
            return (has(lower, "reached your") && has(lower, "limit")) || (has(lower, "hit your") && has(lower, "limit")) ||
                has(lower, "usage limit");
        }

        [[nodiscard]] ApiErrorClass class_of_label(std::string_view label)
        {
            if (label == "overloaded")
            {
                return ApiErrorClass::overloaded;
            }
            if (label == "rate_limit")
            {
                return ApiErrorClass::rate_limit;
            }
            if (label == "authentication_failed")
            {
                return ApiErrorClass::auth;
            }
            if (label == "server_error")
            {
                return ApiErrorClass::server;
            }
            if (label == "invalid_request")
            {
                return ApiErrorClass::bad_request;
            }
            return ApiErrorClass::unknown;
        }

        // Class order: usage-cap text (before 429: the CLI labels a usage cap rate_limit), the status, the text, the
        // CLI's own label.
        [[nodiscard]] ApiErrorClass classify(std::int64_t status, const std::string& lower, std::string_view label)
        {
            if ((status == 0 || status == 429) && is_usage_cap_text(lower))
            {
                return ApiErrorClass::usage_cap;
            }
            if (status == 529)
            {
                return ApiErrorClass::overloaded;
            }
            if (status == 429)
            {
                return ApiErrorClass::rate_limit;
            }
            if (status == 401 || status == 403)
            {
                return ApiErrorClass::auth;
            }
            if (status == 400 || status == 404 || status == 413 || status == 422)
            {
                return ApiErrorClass::bad_request;
            }
            if (status == 408 || status >= 500)
            {
                return ApiErrorClass::server;
            }
            if (has(lower, "overloaded"))
            {
                return ApiErrorClass::overloaded;
            }
            if (has(lower, "prompt is too long") || has(lower, "issue with the selected model"))
            {
                return ApiErrorClass::bad_request;
            }
            if (has(lower, "not logged in") || has(lower, "oauth") || has(lower, "/login") || has(lower, "invalid api key") ||
                has(lower, "failed to authenticate"))
            {
                return ApiErrorClass::auth;
            }
            if (has(lower, "connection error") || has(lower, "timed out") || has(lower, "unable to connect") ||
                has(lower, "econnreset") || has(lower, "econnrefused") || has(lower, "fetch failed") || has(lower, "network error"))
            {
                return ApiErrorClass::network;
            }
            return class_of_label(label);
        }

        [[nodiscard]] std::optional<json> parse_claude_object(std::string_view line)
        {
            auto parsed = json::parse(line, nullptr, false);
            if (!parsed.is_object() || parsed.contains("kaarne_event"))
            {
                return std::nullopt;
            }
            return parsed;
        }

        [[nodiscard]] std::string assistant_text(const json& parsed)
        {
            std::string text;
            if (!parsed.contains("message") || !parsed.at("message").is_object() || !parsed.at("message").contains("content"))
            {
                return text;
            }
            const auto& content = parsed.at("message").at("content");
            if (content.is_string())
            {
                return content.get<std::string>();
            }
            if (!content.is_array())
            {
                return text;
            }
            for (const auto& block : content)
            {
                if (block.is_object() && block.contains("text") && block.at("text").is_string())
                {
                    text += block.at("text").get<std::string>();
                }
            }
            return text;
        }

        [[nodiscard]] ApiError make_api_error(std::int64_t status, std::string text, std::string_view label)
        {
            if (status == 0)
            {
                status = status_in_text(text);
            }
            ApiError error;
            error.status = status;
            error.cls = classify(status, lower_text(text), label);
            error.text = cut_text(std::move(text));
            return error;
        }
    } // namespace

    std::string_view api_error_class_name(ApiErrorClass cls)
    {
        switch (cls)
        {
        case ApiErrorClass::overloaded:
            return "overloaded";
        case ApiErrorClass::server:
            return "server";
        case ApiErrorClass::network:
            return "network";
        case ApiErrorClass::rate_limit:
            return "rate_limit";
        case ApiErrorClass::usage_cap:
            return "usage_cap";
        case ApiErrorClass::auth:
            return "auth";
        case ApiErrorClass::bad_request:
            return "bad_request";
        case ApiErrorClass::unknown:
            break;
        }
        return "unknown";
    }

    std::optional<ApiError> api_error_of(std::string_view line)
    {
        const auto parsed = parse_claude_object(line);
        if (!parsed || string_or_empty(*parsed, "type").empty())
        {
            return std::nullopt;
        }
        const auto type = string_or_empty(*parsed, "type");
        const auto status = int_field(*parsed, "api_error_status", 0);
        if (type == "assistant")
        {
            if (!parsed->contains("is_api_error_message") || parsed->at("is_api_error_message") != true)
            {
                return std::nullopt;
            }
            return make_api_error(status, assistant_text(*parsed), string_or_empty(*parsed, "error"));
        }
        if (type != "result")
        {
            return std::nullopt;
        }
        if (parsed->contains("is_error") && parsed->at("is_error") == false)
        {
            return std::nullopt;
        }
        auto text = string_or_empty(*parsed, "result");
        const bool api_like = status > 0 || text.find("API Error") < 40;
        auto error = make_api_error(status, std::move(text), string_or_empty(*parsed, "api_error"));
        if (!api_like)
        {
            // No status and no "API Error" prefix: only a failed turn (is_error true) whose text is a known
            // API-failure text counts; error_max_turns and the like are not API errors.
            const bool failed_turn = parsed->contains("is_error") && parsed->at("is_error") == true;
            if (!failed_turn || error.cls == ApiErrorClass::unknown)
            {
                return std::nullopt;
            }
        }
        return error;
    }

    namespace
    {
        // The codexErrorInfo label of the app-server's TurnError (a bare string, or an object with one key such as
        // {"httpConnectionFailed":{"httpStatusCode":503}}), as a class; unknown for "other" and anything new.
        [[nodiscard]] ApiErrorClass class_of_codex_label(std::string_view label)
        {
            if (label == "usageLimitExceeded")
            {
                return ApiErrorClass::usage_cap;
            }
            if (label == "unauthorized")
            {
                return ApiErrorClass::auth;
            }
            if (label == "badRequest" || label == "contextWindowExceeded")
            {
                return ApiErrorClass::bad_request;
            }
            if (label == "internalServerError")
            {
                return ApiErrorClass::server;
            }
            if (label == "serverOverloaded")
            {
                return ApiErrorClass::overloaded;
            }
            if (label == "httpConnectionFailed" || label == "responseStreamConnectionFailed" || label == "responseStreamDisconnected")
            {
                return ApiErrorClass::network;
            }
            return ApiErrorClass::unknown;
        }

        [[nodiscard]] ApiErrorClass classify_codex(std::int64_t status, const std::string& lower, std::string_view label)
        {
            if (has(lower, "quota"))
            {
                return ApiErrorClass::usage_cap;
            }
            if (has(lower, "not supported"))
            {
                return ApiErrorClass::bad_request;
            }
            if (has(lower, "at capacity"))
            {
                return ApiErrorClass::overloaded;
            }
            const auto shared = classify(status, lower, {});
            return shared != ApiErrorClass::unknown ? shared : class_of_codex_label(label);
        }
    } // namespace

    std::optional<ApiError> codex_api_error_of(std::string_view line)
    {
        if (line.find(kKaarneEventMarker) == std::string_view::npos)
        {
            return std::nullopt;
        }
        const auto parsed = json::parse(line, nullptr, false);
        if (!parsed.is_object() || !parsed.contains("kaarne_event") || parsed.at("kaarne_event") != kKaarneEventVersion)
        {
            return std::nullopt;
        }
        const auto kind = string_or_empty(parsed, "kind");
        if (kind == "turn_end" && string_or_empty(parsed, "outcome") == "error")
        {
            std::string text;
            std::string label;
            std::int64_t status = 0;
            if (parsed.contains("error") && parsed.at("error").is_object())
            {
                const auto& error = parsed.at("error");
                text = string_or_empty(error, "message");
                label = string_or_empty(error, "code");
                status = int_field(error, "http_status", 0);
            }
            if (status == 0)
            {
                status = status_in_text(text);
            }
            ApiError error;
            error.status = status;
            error.cls = classify_codex(status, lower_text(text), label);
            error.text = cut_text(std::move(text));
            return error;
        }
        if (kind == "error" && string_or_empty(parsed, "subtype") == "transport_failed" && !string_or_empty(parsed, "turn").empty())
        {
            ApiError error;
            error.cls = ApiErrorClass::network;
            error.text = cut_text(string_or_empty(parsed, "message"));
            return error;
        }
        return std::nullopt;
    }

    std::optional<ApiRetry> api_retry_of(std::string_view line)
    {
        const auto parsed = parse_claude_object(line);
        if (!parsed || string_or_empty(*parsed, "type") != "system" || string_or_empty(*parsed, "subtype") != "api_retry")
        {
            return std::nullopt;
        }
        ApiRetry retry;
        retry.attempt = int_field(*parsed, "attempt", 0);
        retry.max_retries = int_field(*parsed, "max_retries", 0);
        retry.retry_delay_ms = int_field(*parsed, "retry_delay_ms", 0);
        retry.status = int_field(*parsed, "error_status", 0);
        retry.error = string_or_empty(*parsed, "error");
        retry.cls = classify(retry.status, {}, retry.error);
        return retry;
    }
} // namespace kaarne::Storage::TranscriptEvents
