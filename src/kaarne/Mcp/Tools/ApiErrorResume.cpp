// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Mcp/Tools/ApiErrorResume.hpp"

#include "kaarne/LogPath.hpp"
#include "kaarne/Mcp/AskAiDefault.hpp"
#include "kaarne/Mcp/RoleBinding.hpp"
#include "kaarne/Mcp/Tools/ContextRotation.hpp"
#include "kaarne/Mcp/Tools/ToolsOrchestrator.hpp"
#include "kaarne/Orchestrator/AgentSessionRegistry.hpp"
#include "kaarne/Platform/Time.hpp"
#include "kaarne/Storage/AgentNotificationStore.hpp"
#include "kaarne/Storage/AgentSessionStore.hpp"
#include "kaarne/Storage/BuildJobStore.hpp"
#include "kaarne/Storage/CompactBoundary.hpp" // is_local_command_result
#include "kaarne/Storage/MessageThreadStore.hpp"
#include "kaarne/Storage/OrgChartStore.hpp"
#include "kaarne/Storage/SessionReportStore.hpp"
#include "kaarne/Storage/TranscriptStore.hpp"
#include "kaarne/Storage/WakeEventStore.hpp" // record_message_for_sleeper (the lead-is-back line to a sleeping child)
#include "kaarne/Storage/WorkStore.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <ctime>

// See the header for the state machine and the lock rules.

namespace kaarne::Mcp::Tools
{
    using Storage::TranscriptEvents::ApiErrorClass;

    namespace
    {
        constexpr std::size_t kMaxLineBytes = 262144;    // a longer stdout line is not read
        constexpr std::int64_t kScanRows = 256;          // newest rows read per pass and session
        constexpr std::int64_t kReplayRows = 64;         // first sight of a row with no record
        constexpr std::size_t kMaxChunkBytes = 1 << 20;  // a bigger transcript chunk is skipped (its carry dropped)
        // The authors of the daemon's own lines (the current spelling only).
        constexpr std::array<std::string_view, 3> kDaemonAuthors{"kaarne-daemon", "kaarne-heartbeat", "kaarne"};

        void write_log(std::string_view line)
        {
            kaarne::append_server_log_line(line);
        }

        [[nodiscard]] std::string short_id(const std::string& id)
        {
            return id.substr(0, 8);
        }

        [[nodiscard]] std::string hhmm_z(std::int64_t unix_seconds)
        {
            const std::string stamp = stamp_from_unix(unix_seconds); // "YYYY-MM-DD HH:MM:SS"
            return stamp.size() >= 16 ? stamp.substr(11, 5) + "Z" : stamp;
        }

        [[nodiscard]] std::optional<ApiErrorClass> class_from_name(std::string_view name)
        {
            for (const auto cls : {ApiErrorClass::overloaded, ApiErrorClass::server, ApiErrorClass::network, ApiErrorClass::rate_limit,
                     ApiErrorClass::usage_cap, ApiErrorClass::auth, ApiErrorClass::bad_request, ApiErrorClass::unknown})
            {
                if (Storage::TranscriptEvents::api_error_class_name(cls) == name)
                {
                    return cls;
                }
            }
            return std::nullopt;
        }

        [[nodiscard]] std::string clip(std::string_view text, std::size_t max)
        {
            if (text.size() <= max)
            {
                return std::string(text);
            }
            std::size_t cut = max;
            while (cut > 0 && (static_cast<unsigned char>(text[cut]) & 0xC0) == 0x80)
            {
                --cut; // never split a UTF-8 sequence
            }
            return std::string(text.substr(0, cut)) + "...";
        }

        [[nodiscard]] std::string one_line(std::string_view text, std::size_t max)
        {
            std::string out = clip(text, max);
            std::replace(out.begin(), out.end(), '\n', ' ');
            std::replace(out.begin(), out.end(), '\r', ' ');
            return out;
        }

        void classify_line(
            std::string_view line, std::int64_t event_id, const std::string& created_at, std::int64_t& retry_attempt, std::int64_t& retry_max,
            std::vector<ApiResumeLineEvent>& out, bool codex)
        {
            namespace TE = Storage::TranscriptEvents;
            if (line.empty() || line.size() > kMaxLineBytes)
            {
                return;
            }
            if (codex)
            {
                // A Codex row's turn ends are kaarne_event lines; Claude stream-json never appears on one.
                if (line.find(TE::kKaarneEventMarker) != std::string_view::npos)
                {
                    if (const auto error = TE::codex_api_error_of(line))
                    {
                        out.push_back(ApiResumeLineEvent{.kind = ApiResumeLineEvent::Kind::ApiError, .error = *error, .event_id = event_id, .created_at = created_at});
                        return;
                    }
                    const auto decoded = TE::decode_line(line);
                    if (decoded.format == TE::LineFormat::kaarne_event_v1)
                    {
                        for (const auto& event : decoded.events)
                        {
                            if ((event.kind == TE::Kind::turn_end && event.outcome != TE::TurnOutcome::error) || event.kind == TE::Kind::text)
                            {
                                out.push_back(ApiResumeLineEvent{.kind = ApiResumeLineEvent::Kind::RealTurn, .event_id = event_id, .created_at = created_at});
                                break;
                            }
                        }
                        return;
                    }
                }
                if (line.find("kaarne_user_message") == std::string_view::npos)
                {
                    return;
                }
            }
            else if (line.find("\"api_retry\"") != std::string_view::npos)
            {
                if (const auto retry = TE::api_retry_of(line))
                {
                    retry_attempt = retry->attempt;
                    retry_max = retry->max_retries;
                    return;
                }
            }
            if (!codex && line.find(TE::kClaudeResultTypeMarker) != std::string_view::npos)
            {
                if (const auto error = TE::api_error_of(line))
                {
                    out.push_back(ApiResumeLineEvent{.kind = ApiResumeLineEvent::Kind::ApiError, .error = *error, .harness_retries = retry_attempt,
                        .harness_max_retries = retry_max, .event_id = event_id, .created_at = created_at});
                    retry_attempt = 0;
                    retry_max = 0;
                    return;
                }
                const auto parsed = nlohmann::json::parse(line, nullptr, false);
                // A slash command's zero-turn result (the rotation pass's /compact) is the daemon's housekeeping,
                // not the session working again: it neither ends nor fails an episode.
                if (parsed.is_object() && parsed.value("type", std::string{}) == "result" && !Storage::is_local_command_result(parsed))
                {
                    out.push_back(ApiResumeLineEvent{.kind = ApiResumeLineEvent::Kind::RealTurn, .event_id = event_id, .created_at = created_at});
                    retry_attempt = 0;
                    retry_max = 0;
                }
                return;
            }
            if (!codex && line.find("\"type\":\"assistant\"") != std::string_view::npos)
            {
                // The CLI's synthetic error message is not the model working; its result line follows. The key's own
                // closing quote is unescaped only as a real key (a quoted copy inside a string reads \").
                if (line.find("\"is_api_error_message\":true") == std::string_view::npos)
                {
                    out.push_back(ApiResumeLineEvent{.kind = ApiResumeLineEvent::Kind::RealTurn, .event_id = event_id, .created_at = created_at});
                }
                return;
            }
            if (line.find("kaarne_user_message") != std::string_view::npos)
            {
                const auto parsed = nlohmann::json::parse(line, nullptr, false);
                if (!parsed.is_object() || parsed.value("type", std::string{}) != "kaarne_user_message")
                {
                    return;
                }
                const std::string author = parsed.contains("author") && parsed.at("author").is_string() ? parsed.at("author").get<std::string>() : std::string{};
                if (std::find(kDaemonAuthors.begin(), kDaemonAuthors.end(), author) != kDaemonAuthors.end())
                {
                    return; // the daemon's own lines (this pass's resume, a wake digest, a rotation instruction)
                }
                out.push_back(ApiResumeLineEvent{.kind = ApiResumeLineEvent::Kind::OtherMessage, .author = author, .event_id = event_id, .created_at = created_at});
            }
        }
    } // namespace

    // ---- the pure half ------------------------------------------------------------------------------------------

    ApiResumePolicy api_resume_policy(ApiErrorClass cls, const Storage::AutoResumeSettings& settings)
    {
        switch (cls)
        {
        case ApiErrorClass::overloaded:
        case ApiErrorClass::server:
        case ApiErrorClass::network:
        case ApiErrorClass::rate_limit:
            return ApiResumePolicy::Resume;
        case ApiErrorClass::unknown:
            return ApiResumePolicy::ResumeOnce;
        case ApiErrorClass::usage_cap:
            return settings.usage_cap == "resume_at_reset" ? ApiResumePolicy::AtReset : ApiResumePolicy::NeedsOwner;
        case ApiErrorClass::auth:
        case ApiErrorClass::bad_request:
            return ApiResumePolicy::NeedsOwner;
        }
        return ApiResumePolicy::NeedsOwner;
    }

    std::int64_t api_resume_max_attempts(ApiErrorClass cls, const Storage::AutoResumeSettings& settings)
    {
        switch (api_resume_policy(cls, settings))
        {
        case ApiResumePolicy::Resume:
            return static_cast<std::int64_t>(settings.delays_minutes.size());
        case ApiResumePolicy::ResumeOnce:
            return settings.delays_minutes.empty() ? 0 : 1;
        case ApiResumePolicy::AtReset:
            return 1;
        case ApiResumePolicy::NeedsOwner:
            return 0;
        }
        return 0;
    }

    std::optional<std::int64_t> api_resume_gap_seconds(ApiErrorClass cls, const Storage::AutoResumeSettings& settings, std::int64_t attempt)
    {
        const auto policy = api_resume_policy(cls, settings);
        if (policy != ApiResumePolicy::Resume && policy != ApiResumePolicy::ResumeOnce)
        {
            return std::nullopt;
        }
        if (attempt < 1 || attempt > api_resume_max_attempts(cls, settings))
        {
            return std::nullopt;
        }
        return static_cast<std::int64_t>(settings.delays_minutes[static_cast<std::size_t>(attempt - 1)]) * 60;
    }

    std::optional<int> usage_cap_reset_minutes(std::string_view text)
    {
        std::string lower(text);
        std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        // Claude: "It resets at 5pm." Codex (recorded): "... or try again at 10:36 PM."
        std::size_t i = lower.find("reset");
        if (i != std::string::npos)
        {
            i += 5;
        }
        else if (i = lower.find("try again at"); i != std::string::npos)
        {
            i += 12;
        }
        else
        {
            return std::nullopt;
        }
        const std::size_t limit = std::min(lower.size(), i + 16);
        while (i < limit && std::isdigit(static_cast<unsigned char>(lower[i])) == 0)
        {
            ++i;
        }
        if (i >= limit)
        {
            return std::nullopt;
        }
        int hour = 0;
        std::size_t digits = 0;
        while (i < lower.size() && std::isdigit(static_cast<unsigned char>(lower[i])) != 0 && digits < 2)
        {
            hour = hour * 10 + (lower[i] - '0');
            ++i;
            ++digits;
        }
        if (i < lower.size() && std::isdigit(static_cast<unsigned char>(lower[i])) != 0)
        {
            return std::nullopt; // three digits: a number, not a clock
        }
        int minute = 0;
        if (i + 2 < lower.size() && lower[i] == ':' && std::isdigit(static_cast<unsigned char>(lower[i + 1])) != 0 &&
            std::isdigit(static_cast<unsigned char>(lower[i + 2])) != 0)
        {
            minute = (lower[i + 1] - '0') * 10 + (lower[i + 2] - '0');
            i += 3;
        }
        while (i < lower.size() && lower[i] == ' ')
        {
            ++i;
        }
        const bool pm = lower.compare(i, 2, "pm") == 0 || lower.compare(i, 4, "p.m.") == 0;
        const bool am = lower.compare(i, 2, "am") == 0 || lower.compare(i, 4, "a.m.") == 0;
        if (minute > 59)
        {
            return std::nullopt;
        }
        if (pm || am)
        {
            if (hour < 1 || hour > 12)
            {
                return std::nullopt;
            }
            hour = hour % 12 + (pm ? 12 : 0);
        }
        else if (hour > 23)
        {
            return std::nullopt;
        }
        return hour * 60 + minute;
    }

    std::int64_t next_local_clock_after(std::int64_t t_unix, int minutes_of_day, std::int64_t utc_offset_seconds)
    {
        constexpr std::int64_t kDay = 24 * 60 * 60;
        const std::int64_t local = t_unix + utc_offset_seconds;
        std::int64_t day_start = local - (((local % kDay) + kDay) % kDay);
        std::int64_t candidate = day_start + static_cast<std::int64_t>(minutes_of_day) * 60;
        if (candidate <= local)
        {
            candidate += kDay;
        }
        return candidate - utc_offset_seconds;
    }

    std::int64_t local_utc_offset_seconds(std::int64_t t_unix)
    {
        // mktime reads a broken-down time as LOCAL: feeding it the UTC fields of t gives t - offset.
        std::tm utc{};
        if (!Platform::utc_tm(static_cast<std::time_t>(t_unix), utc))
        {
            return 0;
        }
        utc.tm_isdst = -1;
        const std::time_t as_local = std::mktime(&utc);
        if (as_local == static_cast<std::time_t>(-1))
        {
            return 0;
        }
        return t_unix - static_cast<std::int64_t>(as_local);
    }

    bool api_resume_excluded_role(std::string_view role, bool is_quick, std::string_view policy_key)
    {
        return is_quick || role == kAskAiRoleLabel || policy_key == kAskAiDefaultPolicyKey;
    }

    std::string api_resume_message_text(const ApiResumeMessageInputs& inputs)
    {
        std::string what = inputs.status > 0 ? std::to_string(inputs.status) + " " + inputs.error_class : inputs.error_class;
        if (inputs.harness_max_retries > 0)
        {
            what += ", " + std::to_string(inputs.harness_retries) + "/" + std::to_string(inputs.harness_max_retries) + " harness retries";
        }
        std::string text = std::string(kApiResumeMessagePrefix) + std::to_string(inputs.attempt) + "/" + std::to_string(inputs.max_attempts) +
            ": your last turn ended at " + hhmm_z(inputs.error_at_unix) + " after the harness gave up on a model API error (" + what +
            "). Continue where you stopped.";
        if (!inputs.meanwhile.empty())
        {
            text += "\n" + inputs.meanwhile;
        }
        return text;
    }

    std::int64_t codex_resume_blocking_attempts(const std::vector<Storage::DeliveryAttempt>& attempts)
    {
        std::int64_t blocking = 0;
        for (const auto& attempt : attempts)
        {
            const bool settled_wait_result = (attempt.state == "rejected" || attempt.state == "uncertain") &&
                std::string_view(attempt.request_id).starts_with(Storage::kToolResultRequestIdPrefix);
            if ((attempt.state == "dispatch_begun" || attempt.state == "rejected" || attempt.state == "uncertain") && !settled_wait_result)
            {
                ++blocking;
            }
        }
        return blocking;
    }

    std::string api_resume_meanwhile(const std::vector<std::string>& child_lines, const std::vector<std::string>& message_lines)
    {
        if (child_lines.empty() && message_lines.empty())
        {
            return {};
        }
        std::vector<std::string> lines;
        lines.emplace_back("What arrived meanwhile:");
        if (!child_lines.empty())
        {
            lines.emplace_back("children who reported:");
            lines.insert(lines.end(), child_lines.begin(), child_lines.end());
        }
        if (!message_lines.empty())
        {
            lines.emplace_back("messages not yet acknowledged:");
            lines.insert(lines.end(), message_lines.begin(), message_lines.end());
        }
        std::string out;
        for (std::size_t i = 0; i < lines.size(); ++i)
        {
            const std::string more = "... " + std::to_string(lines.size() - i) + " more";
            if (out.size() + lines[i].size() + 1 + more.size() + 1 > kApiResumeMeanwhileMaxBytes)
            {
                out += more;
                return out;
            }
            out += lines[i];
            if (i + 1 < lines.size())
            {
                out += "\n";
            }
        }
        return out;
    }

    std::string scan_api_resume_lines(
        std::string_view text, std::int64_t event_id, const std::string& created_at, std::int64_t& retry_attempt, std::int64_t& retry_max,
        std::vector<ApiResumeLineEvent>& out, bool codex)
    {
        std::size_t start = 0;
        for (auto newline = text.find('\n'); newline != std::string_view::npos; newline = text.find('\n', start))
        {
            std::string_view line = text.substr(start, newline - start);
            if (!line.empty() && line.back() == '\r')
            {
                line.remove_suffix(1);
            }
            classify_line(line, event_id, created_at, retry_attempt, retry_max, out, codex);
            start = newline + 1;
        }
        return std::string(text.substr(start));
    }

    // ---- the pass -------------------------------------------------------------------------------------------------

    namespace
    {
        struct Notice
        {
            std::string tag;   // needs_owner | gave_up | at_reset | burst
            std::string group; // endpoint|class
            Storage::AgentSessionRow row;
            std::string text;  // what this session adds to the combined message
        };

        struct Pass
        {
            ToolDeps& deps;
            ApiResumeState& state;
            ApiResumePassReport& report;
            Storage::AutoResumeSettings settings;
            std::int64_t now_unix = 0;
            std::int64_t now_ms = 0;
            std::vector<Notice> notices;
            std::set<std::string> burst_groups; // groups that reached a burst in this pass
            std::set<std::string> active_ids;   // 'scheduled' / 'resuming' rows at the start of the pass
            std::vector<std::string> active_order; // the same rows in api_resume_next_at order (deliver_due's list)
            std::set<std::string> ended;        // Codex sessions whose process stopped (state.protocol_ended)

            [[nodiscard]] std::expected<void, Error> write(const std::function<std::expected<void, Error>(Storage::Database&)>& job)
            {
                UnlockForSlowIo unlocked(deps.dispatch_mutex_held_by_caller, deps.note_dispatch_unlocked_ms, deps.dispatch_holder_for_caller);
                return deps.write_queue.submit([&job](Storage::Database& db) { return job(db); }).get();
            }

            // false = the row is gone (deleted while the lock was released) or the write failed (logged).
            [[nodiscard]] bool set_state(const std::string& session_id, const Storage::ApiResumeUpdate& update)
            {
                bool matched = false;
                auto written = write([&](Storage::Database& db) -> std::expected<void, Error> {
                    auto set = Storage::set_api_resume_state(db, session_id, update);
                    if (!set)
                    {
                        return std::unexpected(set.error());
                    }
                    matched = *set;
                    return {};
                });
                if (!written)
                {
                    write_log("auto-resume write-failed session=" + session_id + " message=" + written.error().message);
                    return false;
                }
                if (!matched)
                {
                    state.sessions.erase(session_id); // deleted meanwhile: nothing left to resume
                }
                return matched;
            }

            void transcript(const std::string& session_id, const std::string& line)
            {
                auto written = write([&](Storage::Database& db) -> std::expected<void, Error> {
                    auto appended = Storage::append_transcript_event(db, session_id, line);
                    if (!appended)
                    {
                        return std::unexpected(appended.error());
                    }
                    return {};
                });
                if (!written)
                {
                    write_log("auto-resume transcript-write-failed session=" + session_id + " message=" + written.error().message);
                }
            }

            void note(const Storage::AgentSessionRow& row, std::string_view phase, const std::string& text)
            {
                transcript(row.session_id, context_note_event(phase, text, row.usage.context_tokens));
            }

            [[nodiscard]] std::optional<Storage::AgentSessionRow> reread(const std::string& session_id)
            {
                auto row = Storage::get_agent_session(deps.db, session_id);
                if (!row)
                {
                    write_log("auto-resume read-failed session=" + session_id + " message=" + row.error().message);
                    return std::nullopt;
                }
                if (!row->has_value())
                {
                    state.sessions.erase(session_id);
                    return std::nullopt;
                }
                return std::move(**row);
            }

            [[nodiscard]] std::string policy_key_of(const Storage::AgentSessionRow& row)
            {
                auto authority = session_authority(deps.db, row);
                return authority && authority->resolved() ? authority->policy_key() : std::string{};
            }

            [[nodiscard]] bool is_chief(const Storage::AgentSessionRow& row)
            {
                return policy_key_of(row) == "chief" || row.role == "Chief";
            }

            [[nodiscard]] std::string group_key(const Storage::AgentSessionRow& row, std::string_view error_class) const
            {
                return (row.endpoint_id.empty() ? std::string("default") : row.endpoint_id) + "|" + std::string(error_class);
            }

            [[nodiscard]] std::string label(const Storage::AgentSessionRow& row) const
            {
                std::string out = (row.role.empty() ? std::string("session") : row.role) + " " + short_id(row.session_id);
                if (!row.title.empty())
                {
                    out += " \"" + one_line(row.title, 60) + "\"";
                }
                return out;
            }

            [[nodiscard]] std::int64_t utc_offset(std::int64_t at) const
            {
                return state.utc_offset_override ? state.utc_offset_override(at) : local_utc_offset_seconds(at);
            }

            [[nodiscard]] std::string why_not_eligible(const Storage::AgentSessionRow& row)
            {
                if (!settings.enabled)
                {
                    return "auto-resume is off";
                }
                const std::string policy_key = policy_key_of(row);
                if (api_resume_excluded_role(row.role, row.is_quick, policy_key))
                {
                    return "the Ask AI card never auto-resumes";
                }
                // A profile-less row has only its role name ("Chief", "Overseer"): the setting's keys are lower case.
                std::string role_key = policy_key.empty() ? row.role : policy_key;
                std::transform(role_key.begin(), role_key.end(), role_key.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                if (!Storage::auto_resume_role_allowed(settings, role_key))
                {
                    return "its role is not auto-resumed (auto_resume_roles=" + settings.roles + ")";
                }
                if (row.status == "sleeping")
                {
                    return "it is sleeping";
                }
                if (rotation_head_of(deps.db, row.session_id).has_value())
                {
                    return "it was rotated into a successor";
                }
                return {};
            }

            // ---- transitions ----

            void cancel(const Storage::AgentSessionRow& row, const std::string& why)
            {
                state.sessions[row.session_id].in_flight = false;
                if (!set_state(row.session_id,
                        Storage::ApiResumeUpdate{.state = std::string(Storage::kApiResumeStateCancelled), .last_error = why, .next_at = std::string()}))
                {
                    return;
                }
                note(row, "auto_resume_cancelled", "auto-resume cancelled: " + why);
                write_log("auto-resume cancelled session=" + row.session_id + " why=" + why);
                report.cancelled.emplace_back(row.session_id, why);
            }

            void recover(const Storage::AgentSessionRow& row)
            {
                const bool was_active = row.api_resume_state == Storage::kApiResumeStateResuming || row.api_resume_state == Storage::kApiResumeStateScheduled;
                state.sessions[row.session_id].in_flight = false;
                if (!set_state(row.session_id,
                        Storage::ApiResumeUpdate{.state = std::string(), .attempts = 0, .error_class = std::string(), .first_error_at = std::string(),
                            .last_error = std::string(), .next_at = std::string()}))
                {
                    return;
                }
                // The user's notice was about a session that works again.
                auto dismissed = write([&](Storage::Database& db) -> std::expected<void, Error> {
                    auto active = Storage::list_active_notifications_for_sessions(db, {row.session_id}, Storage::kNotificationKindApiResumeGaveUp);
                    if (!active)
                    {
                        return std::unexpected(active.error());
                    }
                    for (const auto& notification : *active)
                    {
                        if (auto done = Storage::dismiss_notification(db, notification.notification_id, notification.workspace_id); !done)
                        {
                            return std::unexpected(done.error());
                        }
                    }
                    return {};
                });
                if (!dismissed)
                {
                    write_log("auto-resume dismiss-failed session=" + row.session_id + " message=" + dismissed.error().message);
                }
                if (was_active)
                {
                    note(row, "auto_resume_recovered", "auto-resume: a real turn arrived after attempt " + std::to_string(row.api_resume_attempts) + "; the episode is over");
                }
                write_log("auto-resume recovered session=" + row.session_id + " attempts=" + std::to_string(row.api_resume_attempts));
                report.recovered.push_back(row.session_id);
                tell_children_back(row);
            }

            void tell_children(const Storage::AgentSessionRow& row, const ApiResumeSessionMemory& memory)
            {
                if (settings.children_notice == "never")
                {
                    return;
                }
                auto links = Storage::list_links(deps.db, "session", row.session_id);
                if (!links)
                {
                    return;
                }
                const std::string text = "[kaarne-daemon] Your lead " + label(row) + " is down since " + hhmm_z(memory.error_at_unix) +
                    " (model API error: " + memory.error_class + "); the daemon gave up resuming it. Finish your current step and report, then "
                    "sleep (orchestrator action=\"sleep\"): it costs nothing and keeps your cache warm, and the daemon wakes you with a line when "
                    "your lead is back; do not merge without your lead.";
                auto& notices = state.lead_notices[row.session_id];
                for (const auto& link : *links)
                {
                    if (link.target_kind != "session" || link.relation != "spawned_by")
                    {
                        continue;
                    }
                    // Once per down period -- a second give-up before the lead is back tells nobody again.
                    if (notices.told.contains(link.target_id) || notices.pending.contains(link.target_id))
                    {
                        continue;
                    }
                    switch (notify_child(row.session_id, link.target_id, text))
                    {
                    case ChildDelivery::Sent:
                        notices.told.insert(link.target_id);
                        report.children_told.push_back(link.target_id);
                        break;
                    case ChildDelivery::Held:
                        notices.pending[link.target_id] = ApiResumeLeadNotices::Held{.text = text};
                        report.children_held.push_back(link.target_id);
                        break;
                    case ChildDelivery::Gone:
                        break;
                    }
                }
                if (notices.told.empty() && notices.pending.empty())
                {
                    state.lead_notices.erase(row.session_id);
                }
            }

            // ---- The children's lead-down notice, delivered ----

            enum class ChildDelivery
            {
                Sent, // queued: into its open wait (the wait channel) or for its next turn boundary
                Held, // the child is mid-gate: tried again on a later pass
                Gone, // not a live running child here (or the queue refused it, logged): nothing to deliver
            };

            // One daemon line to a direct child of `lead_id`: never an interrupt, and never while the child holds
            // the gate lock, has a merge in progress or has its own build job queued or running -- a message would
            // end its build/orchestrator wait mid-gate. Runs with dispatch_mutex_ held (the gate probe may release
            // it, so liveness is read after it); queue_message under UnlockForSlowIo, as the resume send does.
            // `wake_sleeper` (the "lead is back" line): a child that went to sleep as the notice asked has no
            // process; its line is recorded for it (record_message_for_sleeper: the mailbox row and a message wake
            // event, the path orchestrator send takes for a sleeper) and the wake pass wakes it.
            [[nodiscard]] ChildDelivery notify_child(const std::string& lead_id, const std::string& child_id, const std::string& text, bool wake_sleeper = false)
            {
                if (auto jobs = Storage::list_active_build_jobs_for_session(deps.db, child_id); !jobs || !jobs->empty())
                {
                    return ChildDelivery::Held;
                }
                if (!api_resume_gate_hold(deps, child_id).empty())
                {
                    return ChildDelivery::Held;
                }
                auto child = Storage::get_agent_session(deps.db, child_id);
                if (!child || !child->has_value())
                {
                    return ChildDelivery::Gone;
                }
                if (wake_sleeper && (*child)->status == "sleeping")
                {
                    auto asleep = deps.agent_session_registry->find(child_id);
                    if (asleep == nullptr || asleep->status() != Orchestrator::ProcessStatus::Running)
                    {
                        auto recorded = write([&](Storage::Database& db) -> std::expected<void, Error> {
                            return Storage::record_message_for_sleeper(db, child_id, text, kApiResumeDaemonAuthor, {});
                        });
                        if (!recorded)
                        {
                            write_log("auto-resume child-notice-failed lead=" + lead_id + " child=" + child_id + " message=" + recorded.error().message);
                            return ChildDelivery::Gone;
                        }
                        transcript(child_id, nlohmann::json{{"type", "kaarne_user_message"}, {"text", text}, {"author", std::string(kApiResumeDaemonAuthor)}}.dump() + "\n");
                        write_log("auto-resume child-notice lead=" + lead_id + " child=" + child_id + " sleeping=1");
                        return ChildDelivery::Sent;
                    }
                }
                if ((*child)->status != "running")
                {
                    return ChildDelivery::Gone;
                }
                auto process = deps.agent_session_registry->find(child_id);
                if (process == nullptr || process->status() != Orchestrator::ProcessStatus::Running)
                {
                    return ChildDelivery::Gone;
                }
                std::expected<void, Error> queued;
                {
                    UnlockForSlowIo unlocked(deps.dispatch_mutex_held_by_caller, deps.note_dispatch_unlocked_ms, deps.dispatch_holder_for_caller);
                    queued = deps.agent_session_registry->queue_message(
                        child_id, text, {}, Orchestrator::AgentSessionRegistry::MessageOrigin{.from = std::string(kApiResumeDaemonAuthor)});
                }
                if (!queued)
                {
                    write_log("auto-resume child-notice-failed lead=" + lead_id + " child=" + child_id + " message=" + queued.error().message);
                    return ChildDelivery::Gone;
                }
                transcript(child_id, nlohmann::json{{"type", "kaarne_user_message"}, {"text", text}, {"author", std::string(kApiResumeDaemonAuthor)}}.dump() + "\n");
                write_log("auto-resume child-notice lead=" + lead_id + " child=" + child_id);
                return ChildDelivery::Sent;
            }

            [[nodiscard]] static bool lead_is_down(const Storage::AgentSessionRow& lead)
            {
                const std::string current = lead.api_resume_state.value_or(std::string{});
                return current == Storage::kApiResumeStateScheduled || current == Storage::kApiResumeStateResuming ||
                    current == Storage::kApiResumeStateGaveUp || current == Storage::kApiResumeStateNeedsOwner;
            }

            // The lead works again: "lead is back" to exactly the children told it was down; a down notice still
            // held for a mid-gate child is dropped (it never learned the lead was down).
            void tell_children_back(const Storage::AgentSessionRow& row)
            {
                const auto found = state.lead_notices.find(row.session_id);
                if (found == state.lead_notices.end())
                {
                    return;
                }
                const std::string text = "[kaarne-daemon] Your lead " + label(row) + " is back: it ran a real turn at " + hhmm_z(now_unix) +
                    " after its model API error. Carry on as before; the hold from the lead-down notice is over.";
                auto& notices = found->second;
                notices.pending.clear();
                for (const auto& child_id : notices.told)
                {
                    switch (notify_child(row.session_id, child_id, text, /*wake_sleeper=*/true))
                    {
                    case ChildDelivery::Sent:
                        report.children_told_back.push_back(child_id);
                        break;
                    case ChildDelivery::Held:
                        notices.pending[child_id] = ApiResumeLeadNotices::Held{.text = text, .back = true};
                        report.children_held.push_back(child_id);
                        break;
                    case ChildDelivery::Gone:
                        break;
                    }
                }
                notices.told.clear();
                if (notices.pending.empty())
                {
                    state.lead_notices.erase(found);
                }
            }

            // Every pass: the notices held for a mid-gate child go once its gate is over. A held down notice whose
            // lead is no longer down, or a held back line whose lead is down again, is stale and dropped (the latter
            // child still holds its earlier down notice, so it counts as told).
            void deliver_held_child_notices()
            {
                for (auto it = state.lead_notices.begin(); it != state.lead_notices.end();)
                {
                    auto& notices = it->second;
                    if (notices.pending.empty())
                    {
                        ++it;
                        continue;
                    }
                    auto lead = Storage::get_agent_session(deps.db, it->first);
                    if (!lead)
                    {
                        ++it; // a read failure: next pass
                        continue;
                    }
                    if (!lead->has_value())
                    {
                        it = state.lead_notices.erase(it);
                        continue;
                    }
                    const bool down = lead_is_down(**lead);
                    for (auto held = notices.pending.begin(); held != notices.pending.end();)
                    {
                        if (held->second.back == down)
                        {
                            if (held->second.back)
                            {
                                notices.told.insert(held->first);
                            }
                            held = notices.pending.erase(held);
                            continue;
                        }
                        const auto delivered = notify_child(it->first, held->first, held->second.text, /*wake_sleeper=*/held->second.back);
                        if (delivered == ChildDelivery::Held)
                        {
                            ++held;
                            continue;
                        }
                        if (delivered == ChildDelivery::Sent)
                        {
                            if (held->second.back)
                            {
                                report.children_told_back.push_back(held->first);
                            }
                            else
                            {
                                notices.told.insert(held->first);
                                report.children_told.push_back(held->first);
                            }
                        }
                        held = notices.pending.erase(held);
                    }
                    it = notices.told.empty() && notices.pending.empty() ? state.lead_notices.erase(it) : std::next(it);
                }
            }

            void give_up(const Storage::AgentSessionRow& row, const std::string& why)
            {
                auto& memory = state.sessions[row.session_id];
                memory.in_flight = false;
                if (!set_state(row.session_id,
                        Storage::ApiResumeUpdate{.state = std::string(Storage::kApiResumeStateGaveUp), .last_error = why, .next_at = std::string()}))
                {
                    return;
                }
                note(row, "auto_resume_gave_up", "auto-resume gave up after " + std::to_string(row.api_resume_attempts) + " attempt(s): " + why);
                write_log("auto-resume gave-up session=" + row.session_id + " attempts=" + std::to_string(row.api_resume_attempts) + " class=" +
                    memory.error_class + " why=" + why);
                report.gave_up.push_back(row.session_id);
                notices.push_back(Notice{.tag = "gave_up", .group = group_key(row, memory.error_class), .row = row,
                    .text = label(row) + " (" + memory.error_class + (memory.status > 0 ? " " + std::to_string(memory.status) : std::string()) + ", " +
                        std::to_string(row.api_resume_attempts) + " resume(s) since " + hhmm_z(memory.error_at_unix) + "): " + why});
                tell_children(row, memory);
            }

            // `detail` is added to this session's line of the notification.
            void needs_owner(const Storage::AgentSessionRow& row, const ApiResumeSessionMemory& memory, const std::string& why,
                const std::string& detail = {})
            {
                if (!set_state(row.session_id, Storage::ApiResumeUpdate{.state = std::string(Storage::kApiResumeStateNeedsOwner),
                                                   .error_class = memory.error_class, .last_error = why, .next_at = std::string()}))
                {
                    return;
                }
                write_log("auto-resume needs-owner session=" + row.session_id + " class=" + memory.error_class + " status=" + std::to_string(memory.status) + " why=" + why);
                report.needs_owner.push_back(row.session_id);
                notices.push_back(Notice{.tag = "needs_owner", .group = group_key(row, memory.error_class), .row = row,
                    .text = label(row) + " (" + memory.error_class + (memory.status > 0 ? " " + std::to_string(memory.status) : std::string()) + " at " +
                        hhmm_z(memory.error_at_unix) + ")" + (detail.empty() ? std::string() : ": " + detail)});
            }

            // Schedules attempt `next_attempt` of the episode (attempts already sent = next_attempt - 1).
            void schedule(const Storage::AgentSessionRow& row, const ApiResumeSessionMemory& memory, std::int64_t next_attempt, std::int64_t next_unix,
                bool first, const std::string& why)
            {
                const auto cls = class_from_name(memory.error_class).value_or(ApiErrorClass::unknown);
                const std::int64_t max = api_resume_max_attempts(cls, settings);
                const std::string next_at = stamp_from_unix(next_unix);
                Storage::ApiResumeUpdate update{.state = std::string(Storage::kApiResumeStateScheduled), .attempts = next_attempt - 1,
                    .error_class = memory.error_class,
                    .last_error = std::to_string(memory.status) + " " + memory.error_class + " " + std::to_string(memory.harness_retries) + "/" +
                        std::to_string(memory.harness_max_retries) + " harness retries",
                    .next_at = next_at};
                if (first)
                {
                    update.first_error_at = stamp_from_unix(memory.error_at_unix);
                }
                if (!set_state(row.session_id, update))
                {
                    return;
                }
                note(row, "auto_resume_scheduled",
                    "auto-resume " + std::to_string(next_attempt) + "/" + std::to_string(max) + " scheduled at " + next_at + "Z" + (why.empty() ? std::string() : " (" + why + ")"));
                write_log("auto-resume scheduled session=" + row.session_id + " class=" + memory.error_class + " attempt=" + std::to_string(next_attempt) + "/" +
                    std::to_string(max) + " next=" + next_at);
                report.scheduled.emplace_back(row.session_id, next_at);
            }

            void error_note(const Storage::AgentSessionRow& row, const ApiResumeLineEvent& event)
            {
                const std::string cls(Storage::TranscriptEvents::api_error_class_name(event.error.cls));
                note(row, "api_error",
                    "model API error " + (event.error.status > 0 ? std::to_string(event.error.status) + " " : std::string()) + cls +
                        ": the harness gave up after " + std::to_string(event.harness_retries) + "/" + std::to_string(event.harness_max_retries) +
                        " retries: " + one_line(event.error.text, 300));
                write_log("api-error session=" + row.session_id + " external=" + (row.external_session_id.empty() ? std::string("-") : row.external_session_id) +
                    " class=" + cls + " status=" + std::to_string(event.error.status) + " harnessRetries=" + std::to_string(event.harness_retries) + "/" +
                    std::to_string(event.harness_max_retries) + " attempt=" + std::to_string(row.api_resume_attempts));
            }

            void remember_error(ApiResumeSessionMemory& memory, const ApiResumeLineEvent& event)
            {
                memory.error_at_unix = unix_from_stamp(event.created_at).value_or(now_unix);
                memory.error_at_unix = std::min(memory.error_at_unix, now_unix);
                memory.status = event.error.status;
                memory.error_class = std::string(Storage::TranscriptEvents::api_error_class_name(event.error.cls));
                memory.harness_retries = event.harness_retries;
                memory.harness_max_retries = event.harness_max_retries;
            }

            void join_group(const Storage::AgentSessionRow& row, const std::string& error_class)
            {
                const std::string key = group_key(row, error_class);
                auto& group = state.groups[key];
                if (group.members.empty() || now_unix - group.first_unix > kApiResumeBurstWindowSeconds)
                {
                    group = ApiResumeGroup{.first_unix = now_unix};
                }
                if (std::find(group.members.begin(), group.members.end(), row.session_id) == group.members.end())
                {
                    group.members.push_back(row.session_id);
                }
                if (static_cast<std::int64_t>(group.members.size()) >= kApiResumeBurstSessions && !group.burst_notified)
                {
                    burst_groups.insert(key);
                }
            }

            void start_episode(const Storage::AgentSessionRow& row, const ApiResumeLineEvent& event)
            {
                auto& memory = state.sessions[row.session_id];
                remember_error(memory, event);
                memory.in_flight = false;
                memory.last_defer_reason.clear();
                error_note(row, event);
                const auto policy = api_resume_policy(event.error.cls, settings);
                if (policy == ApiResumePolicy::NeedsOwner || api_resume_max_attempts(event.error.cls, settings) == 0)
                {
                    const std::string why = event.error.cls == ApiErrorClass::usage_cap ? "a usage cap: auto_resume_usage_cap=notify_only"
                        : event.error.cls == ApiErrorClass::auth                     ? "an auth failure: waiting does not heal it"
                        : event.error.cls == ApiErrorClass::bad_request              ? "a bad request: waiting does not heal it"
                                                                                     : "no resume attempts are configured";
                    // The episode starts here too: first_error_at says when.
                    if (!set_state(row.session_id, Storage::ApiResumeUpdate{.attempts = 0, .first_error_at = stamp_from_unix(memory.error_at_unix)}))
                    {
                        return;
                    }
                    needs_owner(row, memory, why);
                    return;
                }
                if (policy == ApiResumePolicy::AtReset)
                {
                    const auto minutes = usage_cap_reset_minutes(event.error.text);
                    const std::int64_t next = minutes ? next_local_clock_after(memory.error_at_unix, *minutes, utc_offset(memory.error_at_unix)) + kApiResumeAfterResetSeconds
                                                      : memory.error_at_unix + kApiResumeUsageCapFallbackSeconds;
                    schedule(row, memory, 1, next, true, minutes ? "a usage cap: once, after the reset the error names" : "a usage cap: once, 60 min later");
                    notices.push_back(Notice{.tag = "at_reset", .group = group_key(row, memory.error_class), .row = row,
                        .text = label(row) + " (resumed once at " + hhmm_z(next) + ")"});
                    return;
                }
                const auto gap = api_resume_gap_seconds(event.error.cls, settings, 1).value_or(0);
                schedule(row, memory, 1, memory.error_at_unix + gap + state.jitter(), true, {});
                join_group(row, memory.error_class);
            }

            // The resume turn `row.api_resume_attempts` failed: with this error, or (no error) for `why`.
            void fail_attempt(const Storage::AgentSessionRow& row, const std::optional<ApiResumeLineEvent>& event, const std::string& why)
            {
                auto& memory = state.sessions[row.session_id];
                memory.in_flight = false;
                if (event)
                {
                    remember_error(memory, *event);
                    error_note(row, *event);
                }
                const auto cls = class_from_name(memory.error_class).value_or(ApiErrorClass::unknown);
                const std::int64_t sent = row.api_resume_attempts;
                const std::string failure = event ? "attempt " + std::to_string(sent) + " ended on the API error again" : "attempt " + std::to_string(sent) + " failed: " + why;
                if (api_resume_policy(cls, settings) == ApiResumePolicy::NeedsOwner)
                {
                    needs_owner(row, memory, failure + "; " + memory.error_class + " is not healed by waiting");
                    return;
                }
                const std::int64_t max = api_resume_max_attempts(cls, settings);
                const auto gap = api_resume_gap_seconds(cls, settings, sent + 1);
                if (sent >= max || !gap)
                {
                    give_up(row, failure + " (" + std::to_string(sent) + "/" + std::to_string(max) + " used)");
                    return;
                }
                const std::int64_t base = event ? memory.error_at_unix : now_unix;
                const std::int64_t next = base + *gap + state.jitter();
                schedule(row, memory, sent + 1, next, false, failure);
                push_back_group(row, memory.error_class, sent, next);
            }

            // In a burst, the first resumed session failing again moves the others still waiting for that same
            // attempt one step back (to this one's next step), so the endpoint is not hit by all of them meanwhile.
            void push_back_group(const Storage::AgentSessionRow& row, const std::string& error_class, std::int64_t failed_attempt, std::int64_t next_unix)
            {
                const auto found = state.groups.find(group_key(row, error_class));
                if (found == state.groups.end() || static_cast<std::int64_t>(found->second.members.size()) < kApiResumeBurstSessions)
                {
                    return;
                }
                const std::vector<std::string> members = found->second.members;
                for (const auto& id : members)
                {
                    if (id == row.session_id)
                    {
                        continue;
                    }
                    auto other = reread(id);
                    if (!other || other->api_resume_state != Storage::kApiResumeStateScheduled || other->api_resume_attempts != failed_attempt - 1)
                    {
                        continue;
                    }
                    const auto due = other->api_resume_next_at ? unix_from_stamp(*other->api_resume_next_at) : std::nullopt;
                    const std::int64_t moved = next_unix + state.jitter();
                    if (due && *due >= moved)
                    {
                        continue;
                    }
                    const std::string at = stamp_from_unix(moved);
                    if (!set_state(id, Storage::ApiResumeUpdate{.next_at = at}))
                    {
                        continue;
                    }
                    note(*other, "auto_resume_scheduled", "auto-resume moved one step back to " + at + "Z: " + short_id(row.session_id) + " on the same endpoint failed again");
                    write_log("auto-resume moved session=" + id + " next=" + at + " after=" + row.session_id);
                    report.scheduled.emplace_back(id, at);
                }
            }

            // ---- reading the transcript ----

            [[nodiscard]] std::vector<ApiResumeLineEvent> scan(const std::string& session_id, ApiResumeSessionMemory& memory, bool replay, bool codex)
            {
                std::vector<ApiResumeLineEvent> events;
                auto latest = Storage::latest_transcript_event_id(deps.db, session_id);
                if (!latest)
                {
                    write_log("auto-resume scan-failed session=" + session_id + " message=" + latest.error().message);
                    return events;
                }
                if (*latest <= memory.cursor)
                {
                    return events;
                }
                auto window = Storage::read_transcript_events_window(deps.db, session_id, 0, replay ? kReplayRows : kScanRows);
                if (!window)
                {
                    write_log("auto-resume scan-failed session=" + session_id + " message=" + window.error().message);
                    return events;
                }
                if (window->has_more && !window->rows.empty() && window->rows.front().event_id > memory.cursor && !replay)
                {
                    memory.carry.clear(); // rows between the cursor and this window were never read
                }
                for (const auto& row : window->rows)
                {
                    if (row.event_id <= memory.cursor)
                    {
                        continue;
                    }
                    if (row.body.size() > kMaxChunkBytes)
                    {
                        memory.carry.clear();
                        continue;
                    }
                    const std::string text = memory.carry + row.body;
                    memory.carry = scan_api_resume_lines(text, row.event_id, row.created_at, memory.retry_attempt, memory.retry_max, events, codex);
                    if (memory.carry.size() > kMaxLineBytes)
                    {
                        memory.carry.clear();
                    }
                }
                memory.cursor = std::max(memory.cursor, *latest);
                return events;
            }

            // A row the pass owns that this process has no memory of (a restart): the episode's details come back
            // from the transcript. Answers the error's stamp (0 = none found).
            // The newest turn end when it is an API error (nullopt: a normal turn, or none in range). A Codex row
            // reads its newest turn-outcome line; an error outcome that is no API error (the process exited mid-turn)
            // still counts as one, class unknown, so it is never taken for a real turn.
            [[nodiscard]] std::expected<std::optional<Storage::ClaudeApiErrorFacts>, Error> last_api_error(const Storage::AgentSessionRow& row)
            {
                if (row.harness != "codex")
                {
                    return Storage::find_last_claude_api_error(deps.db, row.session_id);
                }
                auto outcome = Storage::find_last_codex_turn_outcome(deps.db, row.session_id);
                if (!outcome)
                {
                    return std::unexpected(outcome.error());
                }
                if (!outcome->has_value())
                {
                    return std::optional<Storage::ClaudeApiErrorFacts>{};
                }
                const std::string& line = (*outcome)->body;
                const auto view = Storage::TranscriptEvents::turn_outcome_of(line);
                if (view && view->outcome != "error")
                {
                    return std::optional<Storage::ClaudeApiErrorFacts>{};
                }
                Storage::ClaudeApiErrorFacts facts;
                facts.created_at = (*outcome)->created_at;
                if (auto error = Storage::TranscriptEvents::codex_api_error_of(line))
                {
                    facts.error = std::move(*error);
                }
                return std::optional<Storage::ClaudeApiErrorFacts>{std::move(facts)};
            }

            std::int64_t restore(const Storage::AgentSessionRow& row, ApiResumeSessionMemory& memory)
            {
                memory.error_class = row.api_resume_class.value_or("unknown");
                memory.error_at_unix = row.api_resume_first_error_at ? unix_from_stamp(*row.api_resume_first_error_at).value_or(now_unix) : now_unix;
                auto facts = last_api_error(row);
                if (!facts || !facts->has_value())
                {
                    return 0;
                }
                const auto& found = **facts;
                memory.status = found.error.status;
                memory.error_class = std::string(Storage::TranscriptEvents::api_error_class_name(found.error.cls));
                memory.harness_retries = found.retries_attempt;
                memory.harness_max_retries = found.retries_max;
                const std::int64_t at = unix_from_stamp(found.created_at).value_or(0);
                if (at > 0)
                {
                    memory.error_at_unix = std::min(at, now_unix);
                }
                return at;
            }

            void observe(const std::string& session_id)
            {
                const bool watched_end = ended.contains(session_id); // A Codex process that stopped
                if (!active_ids.contains(session_id) && !watched_end)
                {
                    // No episode: only a live session idle between turns can have just ended on an error. Checked on
                    // the registry first, so a busy session costs no row read.
                    auto process = deps.agent_session_registry->find(session_id);
                    if (process == nullptr || process->status() != Orchestrator::ProcessStatus::Running || !deps.agent_session_registry->needs_input(session_id))
                    {
                        return;
                    }
                }
                auto read = reread(session_id);
                if (!read)
                {
                    return;
                }
                const Storage::AgentSessionRow row = std::move(*read);
                const bool codex = row.harness == "codex";
                const std::string current = row.api_resume_state.value_or(std::string{});
                const bool scheduled = current == Storage::kApiResumeStateScheduled;
                const bool resuming = current == Storage::kApiResumeStateResuming;
                const bool active = scheduled || resuming;
                if (active)
                {
                    if (row.status == "sleeping")
                    {
                        cancel(row, "it went to sleep");
                        return;
                    }
                    if (row.status == "killed")
                    {
                        cancel(row, "it was stopped");
                        return;
                    }
                    if (rotation_head_of(deps.db, row.session_id).has_value())
                    {
                        cancel(row, "it was rotated into a successor");
                        return;
                    }
                    if (!settings.enabled)
                    {
                        cancel(row, std::string(Storage::kAutoResumeTurnedOffReason));
                        return;
                    }
                }
                auto process = deps.agent_session_registry->find(session_id);
                const bool live = process != nullptr && process->status() == Orchestrator::ProcessStatus::Running;
                const bool idle = live && deps.agent_session_registry->needs_input(session_id);
                // A Codex session whose process stopped is read once more for the error that ended it.
                const bool ended_codex = watched_end && codex && !live && row.status != "killed";
                if (active || !ended_codex)
                {
                    state.protocol_ended.erase(session_id);
                }
                if (!active && !idle && !ended_codex)
                {
                    return; // busy, or gone with no episode: nothing to read now (the cursor waits)
                }

                auto& memory = state.sessions[session_id];
                bool replay = false;
                if (!memory.initialised)
                {
                    memory.initialised = true;
                    if (current.empty())
                    {
                        replay = true; // an error the pass never saw (a restart): read the recent rows
                    }
                    else
                    {
                        auto latest = Storage::latest_transcript_event_id(deps.db, session_id);
                        memory.cursor = latest ? *latest : 0;
                        if (active)
                        {
                            const std::int64_t error_at = restore(row, memory);
                            if (resuming)
                            {
                                // Judge the resume this process lost track of by its transcript.
                                const std::int64_t deadline = row.api_resume_next_at ? unix_from_stamp(*row.api_resume_next_at).value_or(now_unix) : now_unix;
                                const std::int64_t sent_at = deadline - kWakeFirstTurnDeadlineMs / 1000;
                                auto facts = last_api_error(row);
                                if (facts && !facts->has_value())
                                {
                                    recover(row); // the newest result is a normal turn
                                    return;
                                }
                                if (error_at >= sent_at && error_at > 0)
                                {
                                    fail_attempt(row, std::nullopt, "its resume turn ended on the API error again (" + memory.error_class + ")");
                                    return;
                                }
                                memory.in_flight = true;
                                memory.deadline_ms = now_ms + std::max<std::int64_t>(0, deadline - now_unix) * 1000;
                            }
                        }
                    }
                }
                const auto events = scan(session_id, memory, replay, codex);
                decide(row, events, 0, live, idle, ended_codex);
            }

            // What the scanned `events` (from `first` on) mean for `row`. A transition that ends or cancels an
            // episode (a message, a real turn) or fails an attempt is followed by the rest of the same batch, read
            // against the row as it is now -- an error after a real turn in one batch starts the next episode instead
            // of being dropped with the batch (the cursor is already past it). Depth is bounded: a cancel or a
            // recovery leaves no episode, whose reading below never recurses.
            void decide(const Storage::AgentSessionRow& row, const std::vector<ApiResumeLineEvent>& events, std::size_t first, bool live, bool idle,
                bool ended_codex)
            {
                const std::string& session_id = row.session_id;
                const std::string current = row.api_resume_state.value_or(std::string{});
                const bool resuming = current == Storage::kApiResumeStateResuming;
                const bool active = resuming || current == Storage::kApiResumeStateScheduled;
                const auto rest = [&](std::size_t next) {
                    if (next >= events.size())
                    {
                        return;
                    }
                    if (auto fresh = reread(session_id))
                    {
                        decide(*fresh, events, next, live, idle, ended_codex);
                    }
                };

                if (!active)
                {
                    if (!idle && !ended_codex)
                    {
                        return; // a new turn is already running: its own end decides
                    }
                    // The newest error or real turn decides; a message after it means a turn is coming.
                    const ApiResumeLineEvent* newest = nullptr;
                    bool message_after = false;
                    for (std::size_t i = first; i < events.size(); ++i)
                    {
                        const auto& event = events[i];
                        if (event.kind == ApiResumeLineEvent::Kind::OtherMessage)
                        {
                            message_after = newest != nullptr;
                            continue;
                        }
                        newest = &event;
                        message_after = false;
                    }
                    if (newest == nullptr)
                    {
                        return;
                    }
                    state.protocol_ended.erase(session_id); // The session's last turn end is read
                    if (newest->kind == ApiResumeLineEvent::Kind::RealTurn)
                    {
                        if (!current.empty())
                        {
                            recover(row); // gave_up / needs_owner / cancelled, and it works again
                        }
                        return;
                    }
                    if (message_after)
                    {
                        return;
                    }
                    const std::int64_t at = unix_from_stamp(newest->created_at).value_or(now_unix);
                    if (now_unix - at > kApiResumeDetectMaxAgeSeconds)
                    {
                        write_log("auto-resume skipped session=" + session_id + " why=the error is older than " +
                            std::to_string(kApiResumeDetectMaxAgeSeconds / 60) + " min (" + newest->created_at + ")");
                        return;
                    }
                    if (const std::string why = why_not_eligible(row); !why.empty())
                    {
                        error_note(row, *newest);
                        write_log("auto-resume not-eligible session=" + session_id + " why=" + why);
                        return;
                    }
                    start_episode(row, *newest);
                    return;
                }

                for (std::size_t i = first; i < events.size(); ++i)
                {
                    const auto& event = events[i];
                    switch (event.kind)
                    {
                    case ApiResumeLineEvent::Kind::OtherMessage:
                        cancel(row, "a message from " + (event.author.empty() ? std::string("its lead") : event.author) + " arrived");
                        rest(i + 1);
                        return;
                    case ApiResumeLineEvent::Kind::RealTurn:
                        recover(row);
                        rest(i + 1);
                        return;
                    case ApiResumeLineEvent::Kind::ApiError:
                        if (resuming)
                        {
                            fail_attempt(row, event, {});
                            rest(i + 1);
                            return;
                        }
                        remember_error(state.sessions[session_id], event); // scheduled: nothing was sent, keep the newest details
                        break;
                    }
                }
                if (!resuming)
                {
                    return;
                }
                auto& memory = state.sessions[session_id];
                if (!memory.in_flight)
                {
                    memory.in_flight = true;
                    memory.deadline_ms = now_ms + kWakeFirstTurnDeadlineMs;
                }
                if (!live && row.status != "running")
                {
                    fail_attempt(row, std::nullopt, "its process ended before its turn started");
                    return;
                }
                if (now_ms > memory.deadline_ms)
                {
                    fail_attempt(row, std::nullopt, "no turn started within " + std::to_string(kWakeFirstTurnDeadlineMs / 1000) + " s");
                }
            }

            // ---- delivery ----

            void defer(const Storage::AgentSessionRow& row, const std::string& why)
            {
                const std::string next = stamp_from_unix(now_unix + kApiResumeDeferSeconds);
                if (!set_state(row.session_id, Storage::ApiResumeUpdate{.next_at = next}))
                {
                    return;
                }
                auto& memory = state.sessions[row.session_id];
                if (memory.last_defer_reason != why)
                {
                    memory.last_defer_reason = why;
                    note(row, "auto_resume_scheduled", "auto-resume deferred to " + next + "Z: " + why);
                }
                write_log("auto-resume deferred session=" + row.session_id + " next=" + next + " why=" + why);
                report.deferred.emplace_back(row.session_id, why);
            }

            [[nodiscard]] std::string meanwhile_for(const Storage::AgentSessionRow& row, std::int64_t since_unix)
            {
                std::vector<std::string> children;
                const std::string since = stamp_from_unix(since_unix);
                if (auto links = Storage::list_links(deps.db, "session", row.session_id); links)
                {
                    for (const auto& link : *links)
                    {
                        if (link.target_kind != "session" || link.relation != "spawned_by")
                        {
                            continue;
                        }
                        auto child = Storage::get_agent_session(deps.db, link.target_id);
                        if (!child || !child->has_value() || !(*child)->reported_at || *(*child)->reported_at < since)
                        {
                            continue;
                        }
                        std::string line = "- " + label(**child);
                        if (auto latest = Storage::get_latest_session_report(deps.db, link.target_id); latest && latest->has_value())
                        {
                            line += ": " + (*latest)->outcome + ((*latest)->summary.empty() ? std::string() : " -- " + one_line((*latest)->summary, 200));
                        }
                        children.push_back(std::move(line));
                    }
                }
                std::vector<std::string> messages;
                if (auto inbound = Storage::list_unacked_inbound(deps.db, row.session_id); inbound)
                {
                    for (const auto& message : *inbound)
                    {
                        std::string line = "- from " + (message.from.empty() ? std::string("unknown") : message.from);
                        if (!message.thread_id.empty())
                        {
                            line += " (thread " + message.thread_id + ")";
                        }
                        line += ": " + one_line(message.text, 200);
                        messages.push_back(std::move(line));
                    }
                }
                return api_resume_meanwhile(children, messages);
            }

            void send(const Storage::AgentSessionRow& row, bool live)
            {
                auto& memory = state.sessions[row.session_id];
                if (memory.error_class.empty())
                {
                    (void)restore(row, memory);
                }
                const auto cls = class_from_name(memory.error_class).value_or(ApiErrorClass::unknown);
                const std::int64_t attempt = row.api_resume_attempts + 1;
                const std::int64_t max = api_resume_max_attempts(cls, settings);
                const std::string first_error_at = row.api_resume_first_error_at.value_or(std::string{});
                const std::int64_t since = first_error_at.empty() ? memory.error_at_unix : unix_from_stamp(first_error_at).value_or(memory.error_at_unix);
                const std::string text = api_resume_message_text(ApiResumeMessageInputs{.attempt = attempt, .max_attempts = max,
                    .error_at_unix = memory.error_at_unix, .status = memory.status, .error_class = memory.error_class,
                    .harness_retries = memory.harness_retries, .harness_max_retries = memory.harness_max_retries, .meanwhile = meanwhile_for(row, since)});
                const std::string today = stamp_from_unix(now_unix).substr(0, 10);
                const std::int64_t day_count = row.api_resume_day.value_or(std::string{}) == today ? row.api_resume_day_count : 0;

                // The attempt is spent from here: the send, or its failure, counts.
                state.sends.push_back(now_unix);
                if (!set_state(row.session_id, Storage::ApiResumeUpdate{.state = std::string(Storage::kApiResumeStateResuming), .attempts = attempt,
                                                   .day_count = day_count + 1, .day = today, .next_at = stamp_from_unix(now_unix + kWakeFirstTurnDeadlineMs / 1000)}))
                {
                    return;
                }
                auto spent = reread(row.session_id);
                if (!spent)
                {
                    return;
                }
                if (!live)
                {
                    if (!deps.resume_session_for_wake)
                    {
                        fail_attempt(*spent, std::nullopt, "no resume path is wired into this pass");
                        return;
                    }
                    if (auto resumed = deps.resume_session_for_wake(row.session_id); !resumed)
                    {
                        fail_attempt(*spent, std::nullopt, "resume refused: " + resumed.error().message);
                        return;
                    }
                    auto process = deps.agent_session_registry->find(row.session_id);
                    if (process == nullptr || process->status() != Orchestrator::ProcessStatus::Running)
                    {
                        fail_attempt(*spent, std::nullopt, "the resumed process is not running");
                        return;
                    }
                }
                std::expected<void, Error> queued;
                {
                    UnlockForSlowIo unlocked(deps.dispatch_mutex_held_by_caller, deps.note_dispatch_unlocked_ms, deps.dispatch_holder_for_caller);
                    queued = deps.agent_session_registry->queue_message(
                        row.session_id, text, {}, Orchestrator::AgentSessionRegistry::MessageOrigin{.from = std::string(kApiResumeDaemonAuthor)});
                }
                if (!queued)
                {
                    fail_attempt(*spent, std::nullopt, "delivering the resume message failed: " + queued.error().message);
                    return;
                }
                transcript(row.session_id,
                    nlohmann::json{{"type", "kaarne_user_message"}, {"text", text}, {"author", std::string(kApiResumeDaemonAuthor)}}.dump() + "\n");
                note(row, "auto_resume_sent", "auto-resume " + std::to_string(attempt) + "/" + std::to_string(max) + " sent" + (live ? "" : " (process resumed first)"));
                write_log("auto-resume sent session=" + row.session_id + " attempt=" + std::to_string(attempt) + "/" + std::to_string(max) +
                    " class=" + memory.error_class + (live ? "" : " resumed=1"));
                memory.in_flight = true;
                memory.deadline_ms = now_ms + kWakeFirstTurnDeadlineMs;
                memory.last_defer_reason.clear();
                report.sent.emplace_back(row.session_id, attempt);
            }

            // The restart gate: a Codex row with a delivery attempt the gate would still refuse is
            // not resumed; it needs its owner's retry/discard decision. A LIVE session's dispatch_begun attempt is a
            // delivery still settling (its worker persists the outcome a tick later): deferred, not the owner's.
            // false = not resumed (needs_owner, or deferred).
            [[nodiscard]] bool delivery_attempts_allow_resume(const Storage::AgentSessionRow& row, bool live)
            {
                auto attempts = Storage::list_delivery_attempts(deps.db, row.session_id + ":delivery", 1000);
                if (!attempts)
                {
                    defer(row, "its delivery attempts could not be read (" + attempts.error().message + ")");
                    return false;
                }
                if (live && std::any_of(attempts->begin(), attempts->end(), [](const auto& attempt) { return attempt.state == "dispatch_begun"; }))
                {
                    defer(row, "a delivery to it is still settling");
                    return false;
                }
                const std::int64_t blocking = codex_resume_blocking_attempts(*attempts);
                if (blocking == 0)
                {
                    return true;
                }
                auto& memory = state.sessions[row.session_id];
                if (memory.error_class.empty())
                {
                    (void)restore(row, memory);
                }
                const std::string count = std::to_string(blocking) + " unresolved delivery attempt" + (blocking == 1 ? "" : "s");
                needs_owner(row, memory, count + (blocking == 1 ? " blocks" : " block") + " the resume: an earlier message may or may not have reached the model",
                    count + "; retry or discard each with orchestrator(action=\"delivery_attempts\", sessionId=\"" + row.session_id +
                        "\", attemptId, resolution=retry|discard) or the session page's Delivery attempts panel, then resume it");
                return false;
            }

            // The process half of the due-time guards: "" = it may be resumed now (`live` says whether it has a live
            // process here, else its row is resumable), otherwise why it is deferred.
            [[nodiscard]] std::string turn_guard(const Storage::AgentSessionRow& row, bool& live)
            {
                auto process = deps.agent_session_registry->find(row.session_id);
                live = process != nullptr && process->status() == Orchestrator::ProcessStatus::Running;
                if (live)
                {
                    if (!deps.agent_session_registry->needs_input(row.session_id))
                    {
                        return "it is mid-turn";
                    }
                    if (!deps.agent_session_registry->peek_queue(row.session_id).value_or(std::vector<std::string>{}).empty())
                    {
                        return "a queued follow-up will start its next turn";
                    }
                    return {};
                }
                if (row.status != "exited")
                {
                    return "no live process in this daemon and the row is not resumable (" + row.status + ")";
                }
                return {};
            }

            // One scan of agent_session per pass (no index on api_resume_state, schema unchanged): the active
            // rows read at the start of the pass, in api_resume_next_at order, plus the rows this pass scheduled --
            // this pass is the only writer of 'scheduled', and every row is read again below before it is acted on.
            void deliver_due()
            {
                std::vector<std::string> ids = active_order;
                for (const auto& [id, next_at] : report.scheduled)
                {
                    if (std::find(ids.begin(), ids.end(), id) == ids.end())
                    {
                        ids.push_back(id);
                    }
                }
                for (const auto& id : ids)
                {
                    auto read = reread(id);
                    if (!read || read->api_resume_state != Storage::kApiResumeStateScheduled)
                    {
                        continue;
                    }
                    const Storage::AgentSessionRow row = std::move(*read);
                    const auto due = row.api_resume_next_at ? unix_from_stamp(*row.api_resume_next_at) : std::optional<std::int64_t>(now_unix);
                    if (!due || *due > now_unix)
                    {
                        continue;
                    }
                    if (const std::string why = why_not_eligible(row); !why.empty())
                    {
                        cancel(row, why);
                        continue;
                    }
                    const std::string today = stamp_from_unix(now_unix).substr(0, 10);
                    const std::int64_t day_count = row.api_resume_day.value_or(std::string{}) == today ? row.api_resume_day_count : 0;
                    if (day_count >= settings.max_per_session_per_day)
                    {
                        auto& memory = state.sessions[id];
                        if (memory.error_class.empty())
                        {
                            (void)restore(row, memory);
                        }
                        give_up(row, "its daily cap of " + std::to_string(settings.max_per_session_per_day) + " auto-resumes is reached");
                        continue;
                    }
                    bool live = false;
                    if (const std::string why = turn_guard(row, live); !why.empty())
                    {
                        defer(row, why);
                        continue;
                    }
                    if (auto jobs = Storage::list_active_build_jobs_for_session(deps.db, id); !jobs || !jobs->empty())
                    {
                        defer(row, "its own build job is queued or running");
                        continue;
                    }
                    if (const std::string hold = api_resume_gate_hold(deps, id); !hold.empty())
                    {
                        defer(row, "it " + hold);
                        continue;
                    }
                    if (state.after_gate_probe_for_test)
                    {
                        UnlockForSlowIo unlocked(deps.dispatch_mutex_held_by_caller, deps.note_dispatch_unlocked_ms, deps.dispatch_holder_for_caller);
                        state.after_gate_probe_for_test(id);
                    }
                    while (!state.sends.empty() && state.sends.front() <= now_unix - 60)
                    {
                        state.sends.pop_front();
                    }
                    if (static_cast<std::int64_t>(state.sends.size()) >= kApiResumeMaxPerMinute)
                    {
                        report.rate_limited.push_back(id);
                        continue; // due on the next pass; no write
                    }
                    auto fresh = reread(id); // the gate probe released the lock
                    if (!fresh || fresh->api_resume_state != Storage::kApiResumeStateScheduled)
                    {
                        continue;
                    }
                    // and so may a message have started a turn, or been queued, or the process have changed.
                    if (const std::string why = turn_guard(*fresh, live); !why.empty())
                    {
                        defer(*fresh, why);
                        continue;
                    }
                    if (fresh->harness == "codex" && !delivery_attempts_allow_resume(*fresh, live))
                    {
                        continue;
                    }
                    send(*fresh, live);
                }
            }

            // ---- telling the user ----

            void flush_notices()
            {
                // Burst notices: one per endpoint + class.
                for (const auto& key : burst_groups)
                {
                    auto& group = state.groups[key];
                    if (group.burst_notified || group.members.empty())
                    {
                        continue;
                    }
                    std::vector<std::string> labels;
                    std::optional<Storage::AgentSessionRow> owner;
                    for (const auto& id : group.members)
                    {
                        if (auto member = reread(id))
                        {
                            labels.push_back(label(*member));
                            if (!owner)
                            {
                                owner = *member;
                            }
                        }
                    }
                    if (!owner)
                    {
                        continue;
                    }
                    const auto bar = key.find('|');
                    std::string message = "Model API errors on endpoint " + key.substr(0, bar) + " (" + key.substr(bar + 1) + "): " +
                        std::to_string(labels.size()) + " sessions within " + std::to_string(kApiResumeBurstWindowSeconds / 60) +
                        " min. Their auto-resumes are staggered (at most " + std::to_string(kApiResumeMaxPerMinute) + " a minute): ";
                    for (std::size_t i = 0; i < labels.size(); ++i)
                    {
                        message += (i == 0 ? "" : "; ") + labels[i];
                    }
                    if (raise(*owner, message, Storage::kNotificationKindApiResumeBurst))
                    {
                        group.burst_notified = true;
                        write_log("auto-resume burst endpoint=" + key + " sessions=" + std::to_string(labels.size()));
                    }
                }

                // needs_owner / gave_up / at_reset: one per endpoint + class + kind, listing every session.
                std::map<std::string, std::vector<const Notice*>> grouped;
                for (const auto& notice : notices)
                {
                    grouped[notice.tag + "|" + notice.group].push_back(&notice);
                }
                for (const auto& [key, members] : grouped)
                {
                    std::vector<const Notice*> fresh;
                    for (const Notice* notice : members)
                    {
                        auto active = Storage::list_active_notifications_for_sessions(deps.db, {notice->row.session_id}, Storage::kNotificationKindApiResumeGaveUp);
                        if (active && !active->empty())
                        {
                            continue; // this session's notice is still up (raise_lead_no_wake's dedup)
                        }
                        fresh.push_back(notice);
                    }
                    if (fresh.empty())
                    {
                        continue;
                    }
                    const std::string& tag = fresh.front()->tag;
                    // A notice for this endpoint + class + kind still up covers these sessions too (one per endpoint).
                    if (const auto open = state.owner_notices.find(key); open != state.owner_notices.end() && tag != "gave_up")
                    {
                        auto active = Storage::list_active_notifications_for_sessions(deps.db, {open->second}, Storage::kNotificationKindApiResumeGaveUp);
                        if (active && !active->empty())
                        {
                            for (const Notice* notice : fresh)
                            {
                                write_log("auto-resume notice-joined session=" + notice->row.session_id + " carrier=" + open->second + " key=" + key);
                            }
                            continue;
                        }
                    }
                    const auto bar = fresh.front()->group.find('|');
                    const std::string endpoint = fresh.front()->group.substr(0, bar);
                    const std::string cls = fresh.front()->group.substr(bar + 1);
                    std::string message;
                    if (tag == "needs_owner")
                    {
                        message = "Model API error (" + cls + ") on endpoint " + endpoint + ": not retried, it needs you" +
                            (cls == "auth" ? " (log in again)" : cls == "usage_cap" ? " (a usage cap)" : "") + ". Affected: ";
                    }
                    else if (tag == "at_reset")
                    {
                        message = "Usage cap reached on endpoint " + endpoint + ": each session is resumed once after the reset, then left for you. Affected: ";
                    }
                    else
                    {
                        message = "Auto-resume gave up (model API error " + cls + " on endpoint " + endpoint +
                            "); each process is kept: send it a message or resume it by hand. ";
                    }
                    for (std::size_t i = 0; i < fresh.size(); ++i)
                    {
                        message += (i == 0 ? "" : "; ") + fresh[i]->text;
                    }
                    if (raise(fresh.front()->row, message, Storage::kNotificationKindApiResumeGaveUp))
                    {
                        state.owner_notices[key] = fresh.front()->row.session_id;
                    }
                    // The Chief is also told in the Inbox, once per episode.
                    for (const Notice* notice : fresh)
                    {
                        if (notice->tag == "at_reset" || !is_chief(notice->row))
                        {
                            continue;
                        }
                        const std::string once_key = "api-resume:" + notice->row.session_id + ":" + notice->tag + ":" +
                            notice->row.api_resume_first_error_at.value_or(stamp_from_unix(now_unix));
                        auto told = write([&](Storage::Database& db) -> std::expected<void, Error> {
                            auto once = Storage::tell_user_once(db, notice->row.workspace_id, 0, once_key, "Auto-resume", "The Chief needs you. " + message);
                            if (!once)
                            {
                                return std::unexpected(once.error());
                            }
                            return {};
                        });
                        if (!told)
                        {
                            write_log("auto-resume inbox-failed session=" + notice->row.session_id + " message=" + told.error().message);
                        }
                    }
                }
            }

            [[nodiscard]] bool raise(const Storage::AgentSessionRow& owner, const std::string& message, std::string_view kind)
            {
                auto raised = write([&](Storage::Database& db) -> std::expected<void, Error> {
                    auto created = Storage::create_notification(db, owner.workspace_id, owner.session_id, message,
                        Storage::AgentNotificationProvenance{.author_id = std::nullopt}, kind);
                    if (!created)
                    {
                        return std::unexpected(created.error());
                    }
                    return {};
                });
                if (!raised)
                {
                    write_log("auto-resume notification-failed session=" + owner.session_id + " message=" + raised.error().message);
                    return false;
                }
                report.notified.push_back(owner.session_id);
                return true;
            }
        };
    } // namespace

    ApiResumePassReport run_api_resume_pass(ToolDeps& deps, ApiResumeState& state)
    {
        ApiResumePassReport report;
        if (deps.agent_session_registry == nullptr || deps.own_agent_session_id.has_value())
        {
            return report; // only the process that owns the live sessions resumes anyone
        }
        auto settings = Storage::get_instance_auto_resume_settings(deps.db);
        if (!settings)
        {
            write_log("auto-resume settings-read-failed message=" + settings.error().message);
            return report;
        }
        Pass pass{.deps = deps, .state = state, .report = report, .settings = std::move(*settings), .now_unix = state.now_unix(), .now_ms = state.now_ms()};

        std::set<std::string> ids;
        std::set<std::string> live_protocol;
        std::map<std::string, bool> kinds;
        for (const auto& id : deps.agent_session_registry->list_session_ids())
        {
            ids.insert(id);
            // Which live sessions pump a protocol (Codex) -- asked once per id, no row read.
            const auto known = state.protocol_kind.find(id);
            bool pumps = false;
            if (known != state.protocol_kind.end())
            {
                pumps = known->second;
            }
            else if (const auto harness = deps.agent_session_registry->session_harness(id))
            {
                pumps = harness->pumps_protocol();
            }
            kinds[id] = pumps;
            auto process = pumps ? deps.agent_session_registry->find(id) : nullptr;
            if (process != nullptr && process->status() == Orchestrator::ProcessStatus::Running)
            {
                live_protocol.insert(id);
            }
        }
        for (const auto& id : state.protocol_live)
        {
            if (!live_protocol.contains(id))
            {
                state.protocol_ended[id] = pass.now_ms + kApiResumeEndedWatchMs; // it stopped since the last pass
            }
        }
        state.protocol_kind = std::move(kinds);
        state.protocol_live = std::move(live_protocol);
        for (auto it = state.protocol_ended.begin(); it != state.protocol_ended.end();)
        {
            if (pass.now_ms > it->second || state.protocol_live.contains(it->first))
            {
                it = state.protocol_ended.erase(it);
                continue;
            }
            ids.insert(it->first);
            pass.ended.insert(it->first);
            ++it;
        }
        if (auto active = Storage::list_active_api_resume_session_ids(deps.db); active)
        {
            ids.insert(active->begin(), active->end());
            pass.active_ids.insert(active->begin(), active->end());
            pass.active_order = std::move(*active);
        }
        else
        {
            write_log("auto-resume list-failed message=" + active.error().message);
        }
        for (auto it = state.sessions.begin(); it != state.sessions.end();)
        {
            it = ids.contains(it->first) ? std::next(it) : state.sessions.erase(it);
        }
        for (const auto& id : ids)
        {
            pass.observe(id);
        }
        pass.deliver_held_child_notices();
        pass.deliver_due();
        pass.flush_notices();
        return report;
    }
} // namespace kaarne::Mcp::Tools
