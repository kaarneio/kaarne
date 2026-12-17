// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Storage/AutoResumeSettings.hpp"

#include "kaarne/Storage/AgentSessionStore.hpp" // The api_resume_* rows the turn-off cancels
#include "kaarne/Storage/MetaStore.hpp"
#include "kaarne/Storage/TranscriptStore.hpp"   // The auto_resume_cancelled note

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <charconv>
#include <system_error>

// See the header.

namespace kaarne::Storage
{
    namespace
    {
        constexpr std::string_view kEnabledKey = "instance.auto_resume_enabled";
        constexpr std::string_view kDelaysKey = "instance.auto_resume_delays_minutes";
        constexpr std::string_view kRolesKey = "instance.auto_resume_roles";
        constexpr std::string_view kMaxPerDayKey = "instance.auto_resume_max_per_session_per_day";
        constexpr std::string_view kUsageCapKey = "instance.auto_resume_usage_cap";
        constexpr std::string_view kChildrenNoticeKey = "instance.auto_resume_children_notice";

        constexpr std::array<std::string_view, 2> kRoleChoices{"all", "leads"};
        constexpr std::array<std::string_view, 2> kUsageCapChoices{"notify_only", "resume_at_reset"};
        constexpr std::array<std::string_view, 3> kChildrenNoticeChoices{"never", "on_gave_up", "on_first_error"};

        [[nodiscard]] Error refusal(std::string message)
        {
            return Error{.code = 0, .message = std::move(message)};
        }

        template <std::size_t N>
        [[nodiscard]] bool is_one_of(std::string_view value, const std::array<std::string_view, N>& choices)
        {
            return std::ranges::find(choices, value) != choices.end();
        }

        template <std::size_t N>
        [[nodiscard]] std::string choices_text(const std::array<std::string_view, N>& choices)
        {
            std::string out;
            for (std::size_t i = 0; i < N; ++i)
            {
                out += (i == 0 ? "" : (i + 1 == N ? " or " : ", "));
                out += choices[i];
            }
            return out;
        }

        template <std::size_t N>
        [[nodiscard]] std::expected<void, Error> check_choice(
            std::string_view setting, const std::string& value, const std::array<std::string_view, N>& choices)
        {
            if (!is_one_of(value, choices))
            {
                return std::unexpected(
                    refusal(std::string(setting) + " must be " + choices_text(choices) + ", got \"" + value + "\""));
            }
            return {};
        }

        [[nodiscard]] std::string_view trim(std::string_view text)
        {
            while (!text.empty() && (text.front() == ' ' || text.front() == '\t'))
            {
                text.remove_prefix(1);
            }
            while (!text.empty() && (text.back() == ' ' || text.back() == '\t'))
            {
                text.remove_suffix(1);
            }
            return text;
        }

        // A stored whole number in [lo, hi], else `fallback` (absent, empty, hand-edited).
        [[nodiscard]] int int_or(const std::optional<std::string>& stored, int lo, int hi, int fallback)
        {
            if (!stored || stored->empty())
            {
                return fallback;
            }
            int value = 0;
            const auto* first = stored->data();
            const auto* last = first + stored->size();
            const auto parsed = std::from_chars(first, last, value);
            if (parsed.ec != std::errc{} || parsed.ptr != last || value < lo || value > hi)
            {
                return fallback;
            }
            return value;
        }

        template <std::size_t N>
        [[nodiscard]] std::string choice_or(
            const std::optional<std::string>& stored, const std::array<std::string_view, N>& choices, std::string_view fallback)
        {
            if (stored && is_one_of(*stored, choices))
            {
                return *stored;
            }
            return std::string(fallback);
        }
    } // namespace

    std::expected<std::vector<int>, Error> parse_auto_resume_delays(std::string_view text)
    {
        const std::string setting = "auto_resume_delays_minutes";
        const std::string example = "a comma-separated list of whole minutes between " + std::to_string(kMinAutoResumeDelayMinutes) + " and " +
                                    std::to_string(kMaxAutoResumeDelayMinutes) + ", like \"5,10,15\"";
        std::vector<int> delays;
        std::size_t begin = 0;
        while (true)
        {
            const auto comma = text.find(',', begin);
            const auto item = trim(text.substr(begin, comma == std::string_view::npos ? std::string_view::npos : comma - begin));
            if (item.empty())
            {
                return std::unexpected(refusal(setting + " must be " + example + "; it has an empty item"));
            }
            int value = 0;
            const auto parsed = std::from_chars(item.data(), item.data() + item.size(), value);
            if (parsed.ec == std::errc::result_out_of_range)
            {
                return std::unexpected(refusal(setting + " item \"" + std::string(item) + "\" is out of range; it must be " + example));
            }
            if (parsed.ec != std::errc{} || parsed.ptr != item.data() + item.size())
            {
                return std::unexpected(refusal(setting + " item \"" + std::string(item) + "\" is not a whole number of minutes; it must be " + example));
            }
            if (value < kMinAutoResumeDelayMinutes || value > kMaxAutoResumeDelayMinutes)
            {
                return std::unexpected(refusal(setting + " item \"" + std::string(item) + "\" is out of range; it must be " + example));
            }
            delays.push_back(value);
            if (comma == std::string_view::npos)
            {
                break;
            }
            begin = comma + 1;
        }
        if (delays.size() > kMaxAutoResumeAttempts)
        {
            return std::unexpected(refusal(setting + " lists " + std::to_string(delays.size()) + " attempts; at most " +
                                           std::to_string(kMaxAutoResumeAttempts) + " (the count is the cap)"));
        }
        return delays;
    }

    std::string format_auto_resume_delays(const std::vector<int>& delays_minutes)
    {
        std::string out;
        for (std::size_t i = 0; i < delays_minutes.size(); ++i)
        {
            out += (i == 0 ? "" : ",");
            out += std::to_string(delays_minutes[i]);
        }
        return out;
    }

    std::expected<AutoResumeSettings, Error> get_instance_auto_resume_settings(Database& db)
    {
        AutoResumeSettings settings;
        const auto read = [&](std::string_view key) { return get_meta(db, key); };

        auto enabled = read(kEnabledKey);
        if (!enabled)
        {
            return std::unexpected(enabled.error());
        }
        if (enabled->has_value() && (**enabled == "1" || **enabled == "0"))
        {
            settings.enabled = **enabled == "1";
        }
        auto delays = read(kDelaysKey);
        if (!delays)
        {
            return std::unexpected(delays.error());
        }
        if (delays->has_value())
        {
            if (auto parsed = parse_auto_resume_delays(**delays))
            {
                settings.delays_minutes = std::move(*parsed);
            }
        }
        auto roles = read(kRolesKey);
        if (!roles)
        {
            return std::unexpected(roles.error());
        }
        settings.roles = choice_or(*roles, kRoleChoices, kDefaultAutoResumeRoles);
        auto max_per_day = read(kMaxPerDayKey);
        if (!max_per_day)
        {
            return std::unexpected(max_per_day.error());
        }
        settings.max_per_session_per_day =
            int_or(*max_per_day, kMinAutoResumeMaxPerDay, kMaxAutoResumeMaxPerDay, kDefaultAutoResumeMaxPerSessionPerDay);
        auto usage_cap = read(kUsageCapKey);
        if (!usage_cap)
        {
            return std::unexpected(usage_cap.error());
        }
        settings.usage_cap = choice_or(*usage_cap, kUsageCapChoices, kDefaultAutoResumeUsageCap);
        auto children_notice = read(kChildrenNoticeKey);
        if (!children_notice)
        {
            return std::unexpected(children_notice.error());
        }
        settings.children_notice = choice_or(*children_notice, kChildrenNoticeChoices, kDefaultAutoResumeChildrenNotice);
        return settings;
    }

    bool auto_resume_role_allowed(const AutoResumeSettings& settings, std::string_view policy_key)
    {
        if (!settings.enabled)
        {
            return false;
        }
        if (settings.roles == "leads")
        {
            return policy_key == "chief" || policy_key == "overseer";
        }
        return true;
    }

    std::expected<int, Error> cancel_scheduled_api_resumes(Database& db, std::string_view reason)
    {
        // Every row the auto-resume pass still owns ('scheduled', or 'resuming'
        // while its resume turn is being verified) becomes 'cancelled' with the reason, and its transcript gets the
        // auto_resume_cancelled context note (the kaarne_context_note shape ContextRotation.cpp writes). One
        // transaction (the caller's when it has one), so a failure cancels nothing. The pass, re-reading the row on
        // its next tick, drops whatever it held in memory for a cancelled row.
        std::optional<Transaction> own_transaction;
        if (!db.in_transaction())
        {
            auto begun = Transaction::begin(db);
            if (!begun)
            {
                return std::unexpected(begun.error());
            }
            own_transaction.emplace(std::move(*begun));
        }
        auto ids = list_active_api_resume_session_ids(db);
        if (!ids)
        {
            return std::unexpected(ids.error());
        }
        int cancelled = 0;
        for (const auto& id : *ids)
        {
            auto written = set_api_resume_state(db, id,
                ApiResumeUpdate{.state = std::string(kApiResumeStateCancelled), .last_error = std::string(reason), .next_at = std::string()});
            if (!written)
            {
                return std::unexpected(written.error());
            }
            if (!*written)
            {
                continue;
            }
            ++cancelled;
            const std::string note = nlohmann::json{
                {"type", "kaarne_context_note"},
                {"phase", "auto_resume_cancelled"},
                {"contextTokens", 0},
                {"text", "auto-resume cancelled: " + std::string(reason)},
            }.dump() + "\n";
            if (auto appended = append_transcript_event(db, id, note); !appended)
            {
                return std::unexpected(appended.error());
            }
        }
        if (own_transaction)
        {
            if (auto committed = own_transaction->commit(); !committed)
            {
                return std::unexpected(committed.error());
            }
        }
        return cancelled;
    }

    std::expected<AutoResumeSaveResult, Error> set_instance_auto_resume_settings(
        Database& db, const AutoResumeSettingsUpdate& update, const AutoResumeCancelFn& cancel)
    {
        // 1. Validate everything first: a refusal writes nothing.
        std::optional<std::string> delays_text;
        if (update.delays_minutes)
        {
            auto parsed = parse_auto_resume_delays(*update.delays_minutes);
            if (!parsed)
            {
                return std::unexpected(parsed.error());
            }
            delays_text = format_auto_resume_delays(*parsed);
        }
        if (update.roles)
        {
            if (auto r = check_choice("auto_resume_roles", *update.roles, kRoleChoices); !r)
            {
                return std::unexpected(r.error());
            }
        }
        if (update.usage_cap)
        {
            if (auto r = check_choice("auto_resume_usage_cap", *update.usage_cap, kUsageCapChoices); !r)
            {
                return std::unexpected(r.error());
            }
        }
        if (update.children_notice)
        {
            if (auto r = check_choice("auto_resume_children_notice", *update.children_notice, kChildrenNoticeChoices); !r)
            {
                return std::unexpected(r.error());
            }
        }
        if (update.max_per_session_per_day &&
            (*update.max_per_session_per_day < kMinAutoResumeMaxPerDay || *update.max_per_session_per_day > kMaxAutoResumeMaxPerDay))
        {
            return std::unexpected(refusal("auto_resume_max_per_session_per_day must be a whole number " + std::to_string(kMinAutoResumeMaxPerDay) +
                                           "-" + std::to_string(kMaxAutoResumeMaxPerDay)));
        }

        // 2. Write.
        const auto write = [&](std::string_view key, std::string_view value) -> std::expected<void, Error> { return set_meta(db, key, value); };
        if (update.enabled)
        {
            if (auto r = write(kEnabledKey, *update.enabled ? "1" : "0"); !r)
            {
                return std::unexpected(r.error());
            }
        }
        if (delays_text)
        {
            if (auto r = write(kDelaysKey, *delays_text); !r)
            {
                return std::unexpected(r.error());
            }
        }
        if (update.roles)
        {
            if (auto r = write(kRolesKey, *update.roles); !r)
            {
                return std::unexpected(r.error());
            }
        }
        if (update.max_per_session_per_day)
        {
            if (auto r = write(kMaxPerDayKey, std::to_string(*update.max_per_session_per_day)); !r)
            {
                return std::unexpected(r.error());
            }
        }
        if (update.usage_cap)
        {
            if (auto r = write(kUsageCapKey, *update.usage_cap); !r)
            {
                return std::unexpected(r.error());
            }
        }
        if (update.children_notice)
        {
            if (auto r = write(kChildrenNoticeKey, *update.children_notice); !r)
            {
                return std::unexpected(r.error());
            }
        }

        // 3. Off cancels every scheduled row (the flag is already stored, so the pass stops scheduling first).
        AutoResumeSaveResult result;
        if (update.enabled && !*update.enabled)
        {
            const auto cancelled = cancel ? cancel(db, kAutoResumeTurnedOffReason) : cancel_scheduled_api_resumes(db, kAutoResumeTurnedOffReason);
            if (!cancelled)
            {
                return std::unexpected(refusal("auto-resume is off, but cancelling the scheduled resumes failed: " + cancelled.error().message));
            }
            result.cancelled_scheduled = *cancelled;
        }
        auto settings = get_instance_auto_resume_settings(db);
        if (!settings)
        {
            return std::unexpected(settings.error());
        }
        result.settings = std::move(*settings);
        return result;
    }
} // namespace kaarne::Storage
