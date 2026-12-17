// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Mcp/LeadStallWarning.hpp"

#include "kaarne/Env.hpp"
#include "kaarne/Mcp/Tools/ContextRotation.hpp"
#include "kaarne/Storage/AgentNotificationStore.hpp"
#include "kaarne/Storage/AgentSessionStore.hpp"
#include "kaarne/Storage/LockTrace.hpp"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <set>

namespace kaarne::Mcp
{
    namespace
    {
        long long env_ms(const char* name, long long fallback)
        {
            const auto value = getenv_string(name);
            if (!value || value->empty())
            {
                return fallback;
            }
            long long parsed = 0;
            const auto result = std::from_chars(value->data(), value->data() + value->size(), parsed);
            if (result.ec != std::errc{} || parsed < 0)
            {
                return fallback;
            }
            return parsed;
        }

        long long steady_now_ms()
        {
            return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
        }

        std::string short_id(const std::string& id)
        {
            return id.substr(0, 8);
        }
    } // namespace

    long long lead_no_successor_threshold_ms()
    {
        return env_ms("KAARNE_LEAD_NO_SUCCESSOR_MS", 30LL * 60 * 1000);
    }

    long long lead_stall_check_interval_ms()
    {
        return env_ms("KAARNE_LEAD_STALL_CHECK_MS", 60LL * 1000);
    }

    LeadStallEvaluation LeadStallTracker::evaluate(
        const std::vector<LeadStallCandidate>& candidates, long long now_ms, long long threshold_ms)
    {
        LeadStallEvaluation out;
        std::set<std::string> present;
        for (const auto& candidate : candidates)
        {
            if (!candidate.observer)
            {
                continue; // a worker over its threshold is the rotation pass's business, not an operator alarm
            }
            present.insert(candidate.session_id);
            auto [it, inserted] = entries_.try_emplace(candidate.session_id, Entry{.first_seen_ms = now_ms, .warned = false});
            Entry& entry = it->second;
            const long long age_ms = std::max<long long>(0, now_ms - entry.first_seen_ms);
            if (age_ms < threshold_ms)
            {
                continue;
            }
            if (!entry.warned)
            {
                entry.warned = true;
                out.to_warn.push_back(candidate.session_id);
            }
            out.leads.push_back(Storage::LeadStall{
                .session_id = candidate.session_id,
                .role = candidate.role,
                .context_tokens = candidate.context_tokens,
                .age_ms = age_ms,
                .warned = true,
            });
        }
        // An episode ends when the session leaves the set (rotated, exited, or back under its threshold).
        std::erase_if(entries_, [&](const auto& entry) { return !present.contains(entry.first); });
        return out;
    }

    void LeadStallTracker::unmark_warned(const std::string& session_id)
    {
        if (const auto it = entries_.find(session_id); it != entries_.end())
        {
            it->second.warned = false;
        }
    }

    std::vector<std::string> run_lead_stall_check_on(
        Storage::Database& db, LeadStallTracker& tracker, long long now_ms, long long threshold_ms)
    {
        std::vector<std::string> raised;
        auto rows = Storage::list_context_rotation_candidates(db);
        if (!rows)
        {
            return raised; // no tables / transient error: nothing to say this round
        }
        std::vector<LeadStallCandidate> candidates;
        candidates.reserve(rows->size());
        for (const auto& row : *rows)
        {
            const auto policy = Tools::context_policy_from_fields(row.context_mode, row.context_threshold_tokens, row.capability_flags);
            candidates.push_back(LeadStallCandidate{
                .session_id = row.session_id,
                .workspace_id = row.workspace_id,
                .role = row.role,
                .context_tokens = row.context_tokens,
                .threshold_tokens = row.context_threshold_tokens,
                .observer = policy.observer,
            });
        }

        const LeadStallEvaluation evaluation = tracker.evaluate(candidates, now_ms, threshold_ms);
        Storage::hang_health().set_leads(evaluation.leads);

        for (const auto& session_id : evaluation.to_warn)
        {
            const auto it = std::find_if(candidates.begin(), candidates.end(), [&](const auto& c) { return c.session_id == session_id; });
            if (it == candidates.end())
            {
                continue;
            }
            const auto lead = std::find_if(evaluation.leads.begin(), evaluation.leads.end(), [&](const auto& l) { return l.session_id == session_id; });
            const long long minutes = (lead != evaluation.leads.end() ? lead->age_ms : threshold_ms) / 60000;
            // One row per session, not
            // one per episode per tracker: a daemon restart starts a new tracker,
            // and the row an operator has not dismissed yet already says it.
            auto already = Storage::list_active_notifications_for_sessions(db, {session_id}, "lead_no_successor");
            if (already && !already->empty())
            {
                continue;
            }
            // The row knows why when the pass could not begin an attempt.
            std::string why = "its context rotation has not happened.";
            if (auto row = Storage::get_agent_session(db, session_id); row && row->has_value() && (*row)->rotation_state
                && *(*row)->rotation_state == Storage::kRotationStateDeferred && (*row)->rotation_last_error)
            {
                why = "its context rotation is deferred: " + *(*row)->rotation_last_error + ".";
            }
            const std::string message = "Lead " + it->role + " (" + short_id(session_id) + ") has been over its context threshold ("
                + std::to_string(it->context_tokens) + " > " + std::to_string(it->threshold_tokens) + " tokens) for " + std::to_string(minutes)
                + " min with no successor: " + why + " Force it with Rotate now here, or /rotate on the session page. Check the daemon "
                  "health banner and server.log (a stalled periodic thread blocks rotation for every session).";
            auto created = Storage::create_notification(
                db, it->workspace_id, session_id, message, Storage::AgentNotificationProvenance{.author_id = std::nullopt},
                "lead_no_successor");
            if (!created)
            {
                tracker.unmark_warned(session_id); // retry next round
                Storage::append_lock_trace_log(
                    "lead-no-successor notification failed session=" + session_id + ": " + created.error().message);
                continue;
            }
            Storage::append_lock_trace_log(
                "lead-no-successor session=" + session_id + " role=\"" + it->role + "\" contextTokens=" + std::to_string(it->context_tokens)
                + " overForMs=" + std::to_string(lead != evaluation.leads.end() ? lead->age_ms : threshold_ms));
            raised.push_back(session_id);
        }
        return raised;
    }

    void post_lead_stall_check(
        Storage::WriteQueue& write_queue, const std::shared_ptr<LeadStallCheckState>& state, long long threshold_ms)
    {
        bool expected = false;
        if (!state->in_flight.compare_exchange_strong(expected, true))
        {
            return; // the previous check has not run yet (a wedged writer must not collect a pile of them)
        }
        write_queue.post(
            [state, threshold_ms](Storage::Database& db) -> std::expected<void, Error> {
                if (!state->stopped.load())
                {
                    (void)run_lead_stall_check_on(db, state->tracker, steady_now_ms(), threshold_ms);
                    if (state->stopped.load())
                    {
                        Storage::hang_health().set_leads({}); // the watchdog exited mid-check
                    }
                }
                state->in_flight.store(false);
                return {};
            },
            [state](const Error&) { state->in_flight.store(false); });
    }
} // namespace kaarne::Mcp
