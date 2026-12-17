// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// The six INSTANCE settings of the
// daemon's auto-resume after a model API error. Six more kaarne_meta rows
// (no schema change), written only on demand: an absent row reads as the
// default, so the feature's defaults apply with no seed
// step. Read at EVERY pass of the auto-resume pass, so a Settings edit
// applies to the next pass with no restart (the same rule as
// max_running_sessions, InstanceHarnessSettings.hpp).
//
//   auto_resume_enabled                  true   (on by default)
//   auto_resume_delays_minutes           "5,10,15"  the gaps between attempts; the count is the cap
//   auto_resume_roles                    all | leads   (every role; leads = chief + overseer)
//   auto_resume_max_per_session_per_day  6   flap guard
//   auto_resume_usage_cap                notify_only | resume_at_reset   (resume_at_reset)
//   auto_resume_children_notice          never | on_gave_up | on_first_error   (on_gave_up)
//
// A hand-edited stored value that no longer validates reads as that setting's
// default (never fails the pass). A PUT is validated whole before anything is
// written: a refusal writes nothing and names the setting.
//
// The ASK AI role card is internal and must never auto-resume; that
// exclusion is the pass's job (per role / per profile), not a value here. Nothing
// in this file keys on a profile name, so such an exclusion stays possible.

#include "kaarne/Error.hpp"
#include "kaarne/Storage/Database.hpp"

#include <expected>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace kaarne::Storage
{
    inline constexpr bool kDefaultAutoResumeEnabled = true;
    inline constexpr std::string_view kDefaultAutoResumeDelaysMinutes = "5,10,15";
    inline constexpr std::string_view kDefaultAutoResumeRoles = "all";
    inline constexpr int kDefaultAutoResumeMaxPerSessionPerDay = 6;
    inline constexpr std::string_view kDefaultAutoResumeUsageCap = "resume_at_reset";
    inline constexpr std::string_view kDefaultAutoResumeChildrenNotice = "on_gave_up";

    inline constexpr int kMinAutoResumeDelayMinutes = 1;
    inline constexpr int kMaxAutoResumeDelayMinutes = 1440; // one day
    inline constexpr std::size_t kMaxAutoResumeAttempts = 10;
    inline constexpr int kMinAutoResumeMaxPerDay = 1;
    inline constexpr int kMaxAutoResumeMaxPerDay = 100;

    struct AutoResumeSettings
    {
        bool enabled = kDefaultAutoResumeEnabled;
        // The gap before attempt n, in minutes; the count is the cap on attempts per episode.
        std::vector<int> delays_minutes{5, 10, 15};
        std::string roles = std::string(kDefaultAutoResumeRoles);                     // all | leads
        int max_per_session_per_day = kDefaultAutoResumeMaxPerSessionPerDay;
        std::string usage_cap = std::string(kDefaultAutoResumeUsageCap);              // notify_only | resume_at_reset
        std::string children_notice = std::string(kDefaultAutoResumeChildrenNotice);  // never | on_gave_up | on_first_error
    };

    // "5,10,15" -> {5,10,15}. Whitespace around an item is ignored. Refuses (message names the setting and the
    // offending item) an empty list, an empty item, a non-number ("abc"), a value outside
    // [kMinAutoResumeDelayMinutes, kMaxAutoResumeDelayMinutes] ("0"), or more than kMaxAutoResumeAttempts items.
    [[nodiscard]] std::expected<std::vector<int>, Error> parse_auto_resume_delays(std::string_view text);
    // {5,10,15} -> "5,10,15" (the stored and shown form).
    [[nodiscard]] std::string format_auto_resume_delays(const std::vector<int>& delays_minutes);

    // The settings as stored, defaults for an absent or invalid row. Cheap (six one-row reads).
    [[nodiscard]] std::expected<AutoResumeSettings, Error> get_instance_auto_resume_settings(Database& db);

    // Does the pass resume a session of this role policy key ("chief", "overseer", "implementer" ...)? Always false
    // while the feature is off; "leads" admits "chief" and "overseer" only. An empty key (no policy) is a worker.
    // Never keys on a profile name: a per-profile exclusion (ASK AI) belongs to the pass.
    [[nodiscard]] bool auto_resume_role_allowed(const AutoResumeSettings& settings, std::string_view policy_key);

    // ---- turning the feature off ------------------------------------------------------------------------------
    //
    // "Turning the feature off cancels every scheduled row, with the reason recorded." The scheduled rows live in
    // the api_resume_* columns of agent_session. `cancel_scheduled_api_resumes(db, reason)` is the
    // function a save of enabled=false calls: in one transaction it sets
    // api_resume_state = 'cancelled' on every 'scheduled' / 'resuming' row (the reason into api_resume_last_error,
    // api_resume_next_at cleared), appends the transcript note `auto_resume_cancelled` to each, and returns the
    // number of rows cancelled. Runs on the writer connection (the PUT's write job). A caller (the tests) may pass
    // its own function to set_instance_auto_resume_settings.
    inline constexpr std::string_view kAutoResumeTurnedOffReason = "auto-resume turned off in Settings";
    using AutoResumeCancelFn = std::function<std::expected<int, Error>(Database&, std::string_view reason)>;
    [[nodiscard]] std::expected<int, Error> cancel_scheduled_api_resumes(Database& db, std::string_view reason);

    // Sparse update (nullopt = leave untouched). `delays_minutes` is the typed text ("5, 10 ,15").
    struct AutoResumeSettingsUpdate
    {
        std::optional<bool> enabled;
        std::optional<std::string> delays_minutes;
        std::optional<std::string> roles;
        std::optional<int> max_per_session_per_day;
        std::optional<std::string> usage_cap;
        std::optional<std::string> children_notice;
    };

    struct AutoResumeSaveResult
    {
        AutoResumeSettings settings;
        // Rows the cancel function cancelled because this save set enabled=false; 0 for any other save.
        int cancelled_scheduled = 0;
    };

    // Validates EVERY given field first and writes nothing on a refusal (the message names the setting, e.g.
    // "auto_resume_delays_minutes must ..."). Stores the normalized form. When the update carries enabled=false the
    // value is written FIRST (so the pass that re-reads it stops scheduling) and then `cancel` (default:
    // cancel_scheduled_api_resumes) runs with kAutoResumeTurnedOffReason; if it fails the error is returned although
    // the setting is already off.
    [[nodiscard]] std::expected<AutoResumeSaveResult, Error> set_instance_auto_resume_settings(
        Database& db, const AutoResumeSettingsUpdate& update, const AutoResumeCancelFn& cancel = {});
} // namespace kaarne::Storage
