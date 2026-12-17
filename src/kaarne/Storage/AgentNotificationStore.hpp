// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// The store for session(action="notify")'s one stored notification kind.
// Follows AgentWatchStore.hpp's own precedent exactly (the "derived, not
// stored" exception): the
// notifications rail route (ApiRoutes.cpp, /api/workspaces/:slug/
// notifications) composes open questions + draft plans + fired watches
// live, with no notification table backing any of those — but a session
// saying "I'm waiting on you" has no live status column to derive that
// from (unlike a question's own `status` or a plan's own `status`), so
// this genuinely needs a real row, same reasoning agent_watch already
// established for a fired watch.
//
// Gated by agent_profile.can_notify_users (same shape as
// can_delegate) — ToolsMemory.cpp's handle_session_notify_tool checks
// that flag against the CALLING session's own resolved role before ever
// reaching create_notification below; this store itself does not
// re-check it; it trusts the caller already gated.

#include "kaarne/Error.hpp"
#include "kaarne/Storage/Database.hpp"

#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace kaarne::Storage
{
    struct AgentNotificationRow
    {
        std::string notification_id;
        std::int64_t workspace_id = 0;
        std::string session_id;
        std::string message;
        std::string status; // "active" | "dismissed"
        std::string created_at;
        std::string dismissed_at; // empty until dismissed
        std::optional<std::int64_t> author_id;
        // "user" (the default,
        // session(action="notify")'s own kind) or a system-raised kind such
        // as "git_config_drift" (Server::run_git_config_watch_pass). See
        // Schema.cpp's own comment on this column for why it's a plain
        // TEXT, not a CHECK-enforced enum.
        std::string kind = "user";
    };

    // A sleeping lead's wake could not start after every retry
    // (the wake scheduler in ToolsOrchestrator.cpp raises it once per episode and
    // dismisses it when a wake finally starts); its events stay ready.
    inline constexpr std::string_view kNotificationKindLeadNoWake = "lead_no_wake";

    // A node's day crossed warnAt. Once per node per UTC day
    // (create_notification_once).
    inline constexpr std::string_view kNotificationKindNodeBudgetWarn = "node_budget_warn";

    // The daemon's auto-resume after a model API error gave
    // up on a session, or the error is one waiting cannot heal (auth, bad request, a usage cap) -- "needs you".
    // One per session at a time (an active one is never doubled, raise_lead_no_wake's rule) and one per endpoint +
    // class for sessions failing together (the message lists them). Dismissed when the session works again.
    inline constexpr std::string_view kNotificationKindApiResumeGaveUp = "api_resume_gave_up";
    // Three or more sessions on one endpoint failing with one class within five minutes: one
    // combined notice that their resumes are staggered.
    inline constexpr std::string_view kNotificationKindApiResumeBurst = "api_resume_burst";

    struct AgentNotificationProvenance
    {
        std::optional<std::int64_t> author_id;
    };

    // Refuses (Error) an unknown session_id (same "no dangling reference
    // at write time" discipline create_watch's own target_session_id
    // check uses) or an empty `message` — a notification with nothing to
    // say defeats the point. Returns the minted notification_id. `kind`
    // defaults to "user" (session(action="notify")'s own call sites pass
    // nothing extra); a system caller (Server::run_git_config_watch_pass)
    // passes its own kind explicitly so a later read (list_active_
    // notifications_for_sessions below) can pick it out by column instead
    // of matching `message` text.
    [[nodiscard]] std::expected<std::string, Error> create_notification(
        Database& db, std::int64_t workspace_id, std::string_view session_id, std::string_view message,
        const AgentNotificationProvenance& provenance, std::string_view kind = "user");

    // create_notification for something that may only ever be raised once. The id
    // is derived from (kind, once_key), so the primary key is the rule: two raisers
    // on two connections get one row, and a row a human dismissed still counts.
    // true = this call raised it. Same refusals as create_notification.
    [[nodiscard]] std::expected<bool, Error> create_notification_once(
        Database& db, std::int64_t workspace_id, std::string_view session_id, std::string_view once_key, std::string_view message,
        std::string_view kind);

    // Every notification a human hasn't dismissed yet, whose OWNING
    // session is still `running` — the live join that lets a session
    // exiting/being killed clear its own notifications off the rail for
    // free, no sweep/cron needed (see Schema.cpp's own comment on the
    // agent_notification table for why this reads better than a stored
    // "resolved" column tied to needsInput). Newest-created first, same
    // convention list_recent_fired_watches uses, capped at `limit`.
    [[nodiscard]] std::expected<std::vector<AgentNotificationRow>, Error> list_active_notifications_for_workspace(
        Database& db, std::int64_t workspace_id, int limit = 20);

    // The Notifications rail's all-workspaces mode: same
    // set-filtered idiom as AgentSessionStore's
    // list_agent_sessions_for_workspaces: nullopt
    // = every workspace (admin), a vector = exactly those ids via SQL
    // IN(...) (non-admin membership set, Storage::workspaces_for_principal),
    // an empty vector short-circuits without touching the database. Same
    // "active + owning session still running" join and newest-created-
    // first ordering as list_active_notifications_for_workspace, merged
    // across every included workspace.
    [[nodiscard]] std::expected<std::vector<AgentNotificationRow>, Error> list_active_notifications_for_workspaces(
        Database& db, const std::optional<std::vector<std::int64_t>>& workspace_ids, int limit = 20);

    // The board-row
    // batch lookup: every ACTIVE notification of the given `kind`, across
    // the given `session_ids`, in ONE query (same "IN (...) over the whole
    // listed set" discipline AgentSessionJson.cpp's own batch_session_
    // backlinks already established for work_link — see that function's
    // own header comment) rather than a per-row query. Deliberately does
    // NOT join against agent_session.status like list_active_notifications_
    // for_workspace(s) above: the caller already knows exactly which rows
    // it's building JSON for (running or not), so this returns whatever is
    // 'active' for any of `session_ids` and lets the caller decide what to
    // do with a non-running one (same as every other board field). An
    // empty `session_ids` short-circuits without touching the database,
    // same convention list_active_notifications_for_workspaces' own empty-
    // membership-set case follows.
    [[nodiscard]] std::expected<std::vector<AgentNotificationRow>, Error> list_active_notifications_for_sessions(
        Database& db, const std::vector<std::string>& session_ids, std::string_view kind);

    // false (not an Error) for an unknown notification_id, or one that
    // belongs to a DIFFERENT workspace than named — same "not found"
    // convention every other by-id write in this codebase uses. Idempotent:
    // dismissing an already-dismissed row is a harmless no-op that still
    // returns true (it exists, it's dismissed — the caller's intent is
    // already satisfied).
    [[nodiscard]] std::expected<bool, Error> dismiss_notification(
        Database& db, std::string_view notification_id, std::int64_t workspace_id);
} // namespace kaarne::Storage
