// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Mcp/FlowEngine.hpp"

#include "kaarne/Mcp/MergeAdmission.hpp"
#include "kaarne/Mcp/RoleBinding.hpp"
#include "kaarne/Mcp/ToolDeps.hpp"
#include "kaarne/Orchestrator/AgentSessionRegistry.hpp"
#include "kaarne/Orchestrator/PolicyGates.hpp"
#include "kaarne/Storage/AgentSessionStore.hpp"
#include "kaarne/Storage/BuildJobStore.hpp"
#include "kaarne/Storage/ChangeStore.hpp"
#include "kaarne/Storage/Database.hpp"
#include "kaarne/Storage/GateAttestationStore.hpp"
#include "kaarne/Storage/InstanceHarnessSettings.hpp"
#include "kaarne/Storage/OrgChartStore.hpp"
#include "kaarne/Storage/SessionReportStore.hpp"
#include "kaarne/Storage/WakeEventStore.hpp"
#include "kaarne/Storage/WorkStore.hpp"
#include "kaarne/Storage/WriteQueue.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <iostream>
#include <map>
#include <set>
#include <utility>

// See FlowEngine.hpp. The decision half (decide_flow and its helpers, the first
// namespace below) reads nothing but its argument. The live half (after the
// "live" marker) is the only code here that touches the database, git or the
// registry, and git only through read_only_lane_git.

namespace kaarne::Mcp::Flow
{
    namespace
    {
        constexpr std::array<std::string_view, 6> kStepNames = {"implement", "verify", "lane_merge", "sweep", "merge", "landed"};

        [[nodiscard]] std::string sha12(std::string_view sha)
        {
            return std::string(sha.substr(0, std::min<std::size_t>(12, sha.size())));
        }

        [[nodiscard]] std::string short_id(std::string_view id)
        {
            return std::string(id.substr(0, std::min<std::size_t>(8, id.size())));
        }

        // The key part of a stored flow_exception ("<reason>:<step>:<sha> -- sentence").
        [[nodiscard]] std::string exception_key(std::string_view stored)
        {
            const auto cut = stored.find(" -- ");
            return std::string(cut == std::string_view::npos ? stored : stored.substr(0, cut));
        }

        [[nodiscard]] std::int64_t timeout_for(const Timeouts& t, Step step)
        {
            switch (step)
            {
            case Step::Verify:
                return t.verify;
            case Step::LaneMerge:
                return t.lane_merge;
            case Step::Sweep:
                return t.sweep;
            case Step::Merge:
                return t.merge;
            default:
                return 0;
            }
        }

        [[nodiscard]] bool is_lane_level(Step step)
        {
            return step == Step::Sweep || step == Step::Merge;
        }

        // One exception, as the item (or lane) evaluation found it.
        struct Exception
        {
            std::string reason; // "" = none
            std::string sha;
            std::string sentence;
            [[nodiscard]] bool any() const { return !reason.empty(); }
        };

        struct ItemEval
        {
            Step step = Step::Implement;
            std::string sha; // the sha this step is about (report sha, or the lane tip at sweep/merge)
            Exception exception;
            bool merged = false; // past lane_merge: the lane-level steps apply
        };

        [[nodiscard]] bool gate_scope(std::string_view scope)
        {
            return scope == "lane" || scope == "full";
        }

        [[nodiscard]] ItemEval evaluate_item(const LaneFacts& lane, const ItemFacts& item)
        {
            ItemEval e;
            if (item.primary_contains || (item.lane_merged && lane.primary_contains_tip))
            {
                e.step = Step::Landed;
                e.sha = item.primary_contains ? item.report_sha : lane.tip;
                return e;
            }
            if (!item.report_done || item.report_sha.empty())
            {
                e.step = Step::Implement;
                return e;
            }
            e.sha = item.report_sha;
            const AttestationFact* exact = nullptr;
            const AttestationFact* other = nullptr;
            for (const auto& att : item.attestations)
            {
                if (!att.by_verifier || !gate_scope(att.scope))
                {
                    continue;
                }
                if (att.sha == item.report_sha)
                {
                    exact = exact != nullptr ? exact : &att;
                }
                else if (other == nullptr)
                {
                    other = &att;
                }
            }
            if (exact == nullptr)
            {
                e.step = Step::Verify;
                if (!item.red_gates.empty())
                {
                    e.exception = {std::string(kReasonRedGate), item.report_sha,
                        "red gate (job " + item.red_gates.front().job_id + ") on " + sha12(item.report_sha)};
                }
                else if (other != nullptr)
                {
                    e.exception = {std::string(kReasonOtherSha), other->sha,
                        "attestation " + other->attestation_id + " is on " + sha12(other->sha) + ", the report named " + sha12(item.report_sha)};
                }
                else if (!item.verifier_session_id.empty() && !item.verifier_live)
                {
                    e.exception = {std::string(kReasonVerifierGone), item.report_sha,
                        "Verifier " + short_id(item.verifier_session_id) + " is gone with no attestation on " + sha12(item.report_sha)};
                }
                return e;
            }
            if (!item.lane_merged)
            {
                e.step = Step::LaneMerge;
                if (exact->scope == "lane" && !exact->base_sha.empty() && !lane.tip.empty() && exact->base_sha != lane.tip)
                {
                    e.exception = {std::string(kReasonCasLost), item.report_sha,
                        "lane " + lane.lane + " moved (" + sha12(exact->base_sha) + " -> " + sha12(lane.tip) + "); rebase and re-gate"};
                }
                return e;
            }
            e.step = Step::LaneMerge;
            e.merged = true;
            return e;
        }

        struct LaneEval
        {
            std::optional<Step> step; // the lane-level step of its merged items; nullopt = none merged yet
            Exception exception;
            std::string hold; // why the merged items still wait at lane_merge ("" = they do not)
            std::int64_t queue_since = 0;
            bool ok_sent_for_tip = false;
            std::vector<ItemEval> items;
        };

        [[nodiscard]] LaneEval evaluate_lane(const Facts& facts, const LaneFacts& lane)
        {
            LaneEval out;
            bool any_merged = false;
            std::string held_by;
            for (const auto& item : lane.items)
            {
                auto e = evaluate_item(lane, item);
                if (e.merged)
                {
                    any_merged = true;
                }
                else if (e.step != Step::Landed && held_by.empty())
                {
                    held_by = item.task_id;
                }
                if (!item.stored_ok_sent_sha.empty() && item.stored_ok_sent_sha == lane.tip)
                {
                    out.ok_sent_for_tip = true;
                }
                out.items.push_back(std::move(e));
            }
            if (!any_merged)
            {
                return out;
            }
            if (!held_by.empty())
            {
                out.hold = "task " + short_id(held_by) + " is not on the lane yet";
                return out;
            }
            if (!lane.due)
            {
                out.hold = "lane not due (<= 5 tasks / <= 1 day)";
                return out;
            }
            if (!lane.tip_full)
            {
                out.step = Step::Sweep;
                if (!lane.tip_red.empty())
                {
                    out.exception = {std::string(kReasonRedSweep), lane.tip,
                        "red sweep (job " + lane.tip_red.front().job_id + ") on lane tip " + sha12(lane.tip) + "; the bisect is the owner's"};
                }
            }
            else
            {
                out.step = Step::Merge;
                if (lane.behind_main > 0)
                {
                    out.exception = {std::string(kReasonTipMoved), lane.tip,
                        "main moved past the base: lane tip " + sha12(lane.tip) + " lacks " + std::to_string(lane.behind_main) +
                            " main commit(s); rebase and re-sweep"};
                }
                else if (!lane.sweep_verifier_live)
                {
                    out.exception = {std::string(kReasonVerifierGone), lane.tip,
                        "sweep Verifier " + short_id(lane.tip_full->session_id) + " is gone; nobody to send OK to merge " + sha12(lane.tip)};
                }
            }
            // The queue clock: the oldest step_at of an item already recorded at
            // sweep/merge; a lane entering the queue on this pass is "now".
            out.queue_since = facts.now_unix;
            for (const auto& item : lane.items)
            {
                const auto stored = parse_step(item.stored_step);
                if (stored && is_lane_level(*stored) && item.stored_step_at_unix > 0)
                {
                    out.queue_since = std::min(out.queue_since, item.stored_step_at_unix);
                }
            }
            for (auto& e : out.items)
            {
                if (e.merged)
                {
                    e.step = *out.step;
                    e.sha = lane.tip;
                    e.exception = out.exception;
                }
            }
            return out;
        }

        [[nodiscard]] std::string clip_payload(std::string text)
        {
            for (char& c : text)
            {
                if (c == '\n' || c == '\r')
                {
                    c = ' ';
                }
            }
            if (text.size() > Storage::kWakeEventPayloadMaxBytes)
            {
                text.resize(Storage::kWakeEventPayloadMaxBytes);
                // never cut a UTF-8 sequence in half
                while (!text.empty() && (static_cast<unsigned char>(text.back()) & 0xC0) == 0x80)
                {
                    text.pop_back();
                }
                if (!text.empty() && (static_cast<unsigned char>(text.back()) & 0x80) != 0)
                {
                    text.pop_back();
                }
            }
            return text;
        }

        [[nodiscard]] Wake make_wake(const LaneFacts& lane, const ItemFacts& item, Step step, const Exception& ex, const Target& target)
        {
            Wake w;
            w.target = target;
            w.step = step;
            w.sha = ex.sha;
            w.reason = ex.reason;
            w.lane = lane.lane;
            w.change_id = item.change_id;
            const std::string who = is_lane_level(step) ? "lane:" + lane.lane
                : !item.change_id.empty()               ? item.change_id
                                                        : "task:" + item.task_id;
            w.subject = "flow:" + who + ":" + std::string(step_name(step)) + ":" + ex.reason + ":" + sha12(ex.sha);
            w.payload = clip_payload("flow " + std::string(step_name(step)) + ": " + ex.reason + " sha=" + ex.sha + " lane=" + lane.lane +
                " task=" + short_id(item.task_id) + (item.change_id.empty() ? std::string{} : " change=" + item.change_id));
            return w;
        }
    } // namespace

    std::string_view step_name(Step step)
    {
        return kStepNames[static_cast<std::size_t>(step)];
    }

    std::optional<Step> parse_step(std::string_view name)
    {
        for (std::size_t i = 0; i < kStepNames.size(); ++i)
        {
            if (kStepNames[i] == name)
            {
                return static_cast<Step>(i);
            }
        }
        return std::nullopt;
    }

    std::string Target::label() const
    {
        if (!session_id.empty())
        {
            return "session " + session_id;
        }
        if (!node.empty())
        {
            return "node " + std::to_string(chart_id) + "/" + node;
        }
        return user ? "user" : "nobody";
    }

    Decision decide_flow(const Facts& facts)
    {
        Decision out;
        std::vector<LaneEval> evals;
        evals.reserve(facts.lanes.size());
        for (const auto& lane : facts.lanes)
        {
            evals.push_back(evaluate_lane(facts, lane));
        }

        // ---- the queue rule, per repository --------------------------------
        // ok_marks[i] = lane i gets its OK on this pass.
        std::vector<bool> send_ok(facts.lanes.size(), false);
        std::map<std::string, std::vector<std::size_t>> queues;
        for (std::size_t i = 0; i < facts.lanes.size(); ++i)
        {
            if (evals[i].step && (*evals[i].step == Step::Sweep || *evals[i].step == Step::Merge))
            {
                queues[facts.lanes[i].repo_key].push_back(i);
            }
        }
        for (auto& [repo, queue] : queues)
        {
            std::sort(queue.begin(), queue.end(), [&](std::size_t a, std::size_t b) {
                if (evals[a].queue_since != evals[b].queue_since)
                {
                    return evals[a].queue_since < evals[b].queue_since;
                }
                return facts.lanes[a].lane < facts.lanes[b].lane;
            });
            const std::size_t head = queue.front();
            // One CLEAR at a time: an un-landed OK on any other lane holds the head.
            std::string cleared_elsewhere;
            for (std::size_t q = 1; q < queue.size(); ++q)
            {
                if (evals[queue[q]].ok_sent_for_tip)
                {
                    cleared_elsewhere = facts.lanes[queue[q]].lane;
                }
            }
            const auto& h = evals[head];
            if (*h.step == Step::Merge && !h.exception.any() && !h.ok_sent_for_tip && cleared_elsewhere.empty())
            {
                send_ok[head] = true;
            }
            else if (!cleared_elsewhere.empty())
            {
                out.notes.push_back("lane " + facts.lanes[head].lane + ": waits, " + cleared_elsewhere + " holds the OK (one CLEAR at a time)");
            }
            for (std::size_t q = 1; q < queue.size(); ++q)
            {
                const auto& lane = facts.lanes[queue[q]];
                out.notes.push_back("lane " + lane.lane + ": queue position " + std::to_string(q + 1) + " behind " + facts.lanes[head].lane +
                    (*h.step == Step::Sweep ? " (merge freeze: position 1 sweeps)" : ""));
            }
        }

        // ---- per item: step writes, wakes ----------------------------------
        std::set<std::string> woken; // subjects already emitted on this pass
        for (std::size_t li = 0; li < facts.lanes.size(); ++li)
        {
            const auto& lane = facts.lanes[li];
            const auto& le = evals[li];
            const bool advances = lane.binding.daemon_advances;
            if (!le.hold.empty())
            {
                out.notes.push_back("lane " + lane.lane + ": " + le.hold);
            }
            const bool sending = send_ok[li] && advances;
            Send send;
            if (sending)
            {
                send.session_id = lane.tip_full->session_id;
                send.sha = lane.tip;
                send.lane = lane.lane;
                send.text = "OK to merge " + lane.tip + " -- lane " + lane.lane + " swept green (attestation " + lane.tip_full->attestation_id +
                    "). Sent by the flow engine (daemon); MergeAdmission and the guard hooks still decide. Merge exactly this sha, then report.";
            }
            for (std::size_t ii = 0; ii < lane.items.size(); ++ii)
            {
                const auto& item = lane.items[ii];
                const auto& e = le.items[ii];
                Exception ex = e.exception;
                // Step timeout: the step has not moved since flow_step_at.
                const auto stored = parse_step(item.stored_step);
                if (!ex.any() && stored && *stored == e.step && item.stored_step_at_unix > 0)
                {
                    const std::int64_t limit = timeout_for(facts.timeouts, e.step);
                    if (limit > 0 && facts.now_unix - item.stored_step_at_unix > limit)
                    {
                        ex = {std::string(kReasonTimeout), e.sha.empty() ? item.report_sha : e.sha,
                            std::string(step_name(e.step)) + " has not moved for " + std::to_string((facts.now_unix - item.stored_step_at_unix) / 60) +
                                " min (limit " + std::to_string(limit / 60) + ")"};
                    }
                }
                // daemonAdvances:false -- record "would advance" and wake the lead instead.
                bool would = false;
                if (!advances && !ex.any())
                {
                    const bool moves = stored ? *stored != e.step : e.step != Step::Implement;
                    const bool would_send = send_ok[li] && e.merged;
                    if (moves || would_send)
                    {
                        would = true;
                        ex = {std::string(kReasonWouldAdvance), e.sha,
                            would_send ? "would send OK to merge " + sha12(e.sha) + " to " + short_id(lane.tip_full->session_id)
                                       : "would advance " + (item.stored_step.empty() ? std::string("(none)") : item.stored_step) + " -> " +
                                    std::string(step_name(e.step))};
                    }
                }
                std::string new_exception;
                std::string key;
                if (ex.any())
                {
                    key = ex.reason + ":" + std::string(step_name(e.step)) + ":" + ex.sha;
                    new_exception = key + " -- " + ex.sentence;
                }
                const bool step_moves = advances && (!stored || *stored != e.step);
                const bool exception_moves = exception_key(item.stored_exception) != key;
                const bool marks_ok = sending && e.merged && item.stored_ok_sent_sha != lane.tip;
                if (!item.change_id.empty() && (step_moves || exception_moves || marks_ok))
                {
                    StepWrite w;
                    w.change_id = item.change_id;
                    w.task_id = item.task_id;
                    w.lane = lane.lane;
                    if (step_moves)
                    {
                        w.step = e.step;
                    }
                    w.exception = exception_moves ? new_exception : item.stored_exception;
                    if (marks_ok)
                    {
                        w.ok_sent_sha = lane.tip;
                    }
                    w.at_unix = facts.now_unix;
                    out.writes.push_back(std::move(w));
                }
                if (sending && e.merged && !item.change_id.empty())
                {
                    send.change_ids.push_back(item.change_id);
                }
                // Wake only for a NEW key (the stored one was already woken about).
                if (ex.any() && (exception_moves || item.change_id.empty()))
                {
                    const bool merge_exception = !would && e.step == Step::Merge;
                    const Target& target =
                        merge_exception && !lane.binding.merge_exceptions.empty() ? lane.binding.merge_exceptions : lane.binding.owner;
                    auto wake = make_wake(lane, item, e.step, ex, target);
                    if (woken.insert(wake.subject + "|" + target.label()).second)
                    {
                        out.wakes.push_back(std::move(wake));
                    }
                }
            }
            if (sending)
            {
                out.sends.push_back(std::move(send));
            }
        }
        return out;
    }

    PassReport run_flow_pass(bool enabled, std::int64_t now_unix, FlowFactsProvider& provider, FlowSink& sink)
    {
        PassReport report;
        report.enabled = enabled;
        if (!enabled)
        {
            return report; // dark: nothing read, nothing written, nothing sent
        }
        auto facts = provider.collect(now_unix);
        if (!facts)
        {
            report.errors.push_back("collect: " + facts.error().message);
            return report;
        }
        report.collected = true;
        report.decision = decide_flow(*facts);
        auto& d = report.decision;
        if (!d.writes.empty())
        {
            if (auto w = sink.write_steps(d.writes); !w)
            {
                // The OK marks did not land: no OK may go out on this pass.
                report.errors.push_back("write_steps: " + w.error().message);
                return report;
            }
        }
        std::vector<Wake> wakes = d.wakes;
        std::vector<StepWrite> failed_marks;
        for (const auto& send : d.sends)
        {
            if (auto s = sink.send_ok(send); s)
            {
                ++report.sent;
                continue;
            }
            else
            {
                report.errors.push_back("send_ok " + send.lane + ": " + s.error().message);
                // The mark stays (at most once); the merge-exception target is told.
                const LaneFacts* lane = nullptr;
                for (const auto& l : facts->lanes)
                {
                    if (l.lane == send.lane)
                    {
                        lane = &l;
                    }
                }
                if (lane == nullptr)
                {
                    continue;
                }
                const Exception ex{std::string(kReasonSendFailed), send.sha, "the OK to merge could not be queued: " + s.error().message};
                const std::string text = std::string(kReasonSendFailed) + ":merge:" + send.sha + " -- " + ex.sentence;
                for (const auto& id : send.change_ids)
                {
                    failed_marks.push_back(StepWrite{.change_id = id, .lane = send.lane, .exception = text, .at_unix = now_unix});
                }
                const Target& target = lane->binding.merge_exceptions.empty() ? lane->binding.owner : lane->binding.merge_exceptions;
                const ItemFacts& first = lane->items.front();
                wakes.push_back(make_wake(*lane, first, Step::Merge, ex, target));
            }
        }
        if (!failed_marks.empty())
        {
            if (auto w = sink.write_steps(failed_marks); !w)
            {
                report.errors.push_back("write_steps (send failure): " + w.error().message);
            }
        }
        if (!wakes.empty())
        {
            if (auto w = sink.record_wakes(wakes); !w)
            {
                report.errors.push_back("record_wakes: " + w.error().message);
            }
        }
        d.wakes = std::move(wakes);
        return report;
    }

    // =====================================================================
    // live -- everything below touches the database, git (read-only) or the
    // registry. Nothing below moves a ref.
    // =====================================================================

    bool is_read_only_git_verb(std::string_view verb)
    {
        static constexpr std::array<std::string_view, 9> kRead = {
            "rev-parse", "reflog", "for-each-ref", "merge-base", "rev-list", "log", "show-ref", "cat-file", "status"};
        return std::find(kRead.begin(), kRead.end(), verb) != kRead.end();
    }

    LaneGitRunner read_only_lane_git(LaneGitRunner inner)
    {
        return [inner = std::move(inner)](const std::vector<std::string>& args) -> std::expected<std::pair<int, std::string>, std::string> {
            // The verb is the first argument that is not an option (nor the value
            // of a `-c key=value` pair).
            std::string verb;
            for (std::size_t i = 0; i < args.size(); ++i)
            {
                const std::string& a = args[i];
                if (a == "-c" || a == "-C")
                {
                    ++i;
                    continue;
                }
                if (!a.empty() && a.front() == '-')
                {
                    continue;
                }
                verb = a;
                break;
            }
            if (!is_read_only_git_verb(verb))
            {
                return std::unexpected("flow engine: git '" + verb + "' refused -- the flow engine only reads git");
            }
            // `reflog` reads only in its show/list form (`reflog expire|delete` write).
            if (verb == "reflog")
            {
                for (const auto& a : args)
                {
                    if (a == "expire" || a == "delete")
                    {
                        return std::unexpected("flow engine: git reflog " + a + " refused -- the flow engine only reads git");
                    }
                }
            }
            return inner(args);
        };
    }

    std::int64_t parse_utc_seconds(std::string_view text)
    {
        // YYYY-MM-DD?HH:MM:SS, digits checked one by one.
        if (text.size() < 19 || text[4] != '-' || text[7] != '-' || text[13] != ':' || text[16] != ':')
        {
            return 0;
        }
        const auto num = [&](std::size_t at, std::size_t len, int& out) {
            out = 0;
            for (std::size_t i = at; i < at + len; ++i)
            {
                if (std::isdigit(static_cast<unsigned char>(text[i])) == 0)
                {
                    return false;
                }
                out = out * 10 + (text[i] - '0');
            }
            return true;
        };
        int y = 0, mo = 0, d = 0, h = 0, mi = 0, s = 0;
        if (!num(0, 4, y) || !num(5, 2, mo) || !num(8, 2, d) || !num(11, 2, h) || !num(14, 2, mi) || !num(17, 2, s) || mo < 1 || mo > 12)
        {
            return 0;
        }
        // days_from_civil (Howard Hinnant).
        y -= mo <= 2 ? 1 : 0;
        const int era = (y >= 0 ? y : y - 399) / 400;
        const unsigned yoe = static_cast<unsigned>(y - era * 400);
        const unsigned doy = (153u * static_cast<unsigned>(mo + (mo > 2 ? -3 : 9)) + 2u) / 5u + static_cast<unsigned>(d) - 1u;
        const unsigned doe = yoe * 365u + yoe / 4u - yoe / 100u + doy;
        const std::int64_t days = static_cast<std::int64_t>(era) * 146097 + static_cast<std::int64_t>(doe) - 719468;
        return days * 86400 + h * 3600 + mi * 60 + s;
    }

    std::string format_utc_iso(std::int64_t unix_seconds)
    {
        // civil_from_days (Howard Hinnant): pure arithmetic, no OS time call.
        std::int64_t days = unix_seconds / 86400;
        std::int64_t rem = unix_seconds % 86400;
        if (rem < 0)
        {
            rem += 86400;
            --days;
        }
        days += 719468;
        const std::int64_t era = (days >= 0 ? days : days - 146096) / 146097;
        const std::int64_t doe = days - era * 146097;
        const std::int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
        const std::int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
        const std::int64_t mp = (5 * doy + 2) / 153;
        const std::int64_t d = doy - (153 * mp + 2) / 5 + 1;
        const std::int64_t m = mp < 10 ? mp + 3 : mp - 9;
        const std::int64_t y = yoe + era * 400 + (m <= 2 ? 1 : 0);
        char buf[40];
        std::snprintf(buf, sizeof buf, "%04lld-%02lld-%02lldT%02lld:%02lld:%02lld.000Z", static_cast<long long>(y), static_cast<long long>(m),
            static_cast<long long>(d), static_cast<long long>(rem / 3600), static_cast<long long>(rem % 3600 / 60), static_cast<long long>(rem % 60));
        return buf;
    }

    std::expected<void, Error> apply_flow_step_writes(Storage::Database& db, std::span<const StepWrite> writes)
    {
        std::optional<Storage::Transaction> own;
        if (!db.in_transaction())
        {
            auto begun = Storage::Transaction::begin(db);
            if (!begun)
            {
                return std::unexpected(begun.error());
            }
            own.emplace(std::move(*begun));
        }
        for (const auto& w : writes)
        {
            Storage::ChangeFlowUpdate update;
            if (w.step)
            {
                update.step = std::string(step_name(*w.step));
                update.step_at = w.at_unix > 0 ? format_utc_iso(w.at_unix) : std::string{};
            }
            update.exception = w.exception;
            update.ok_sent_sha = w.ok_sent_sha;
            auto r = Storage::set_change_flow_state(db, w.change_id, update);
            if (!r)
            {
                return std::unexpected(r.error());
            }
        }
        if (own)
        {
            return own->commit();
        }
        return {};
    }

    std::expected<void, Error> record_flow_wakes(Storage::Database& db, std::span<const Wake> wakes)
    {
        for (const auto& w : wakes)
        {
            if (w.target.user)
            {
                auto told = Storage::tell_user_once(db, w.target.workspace_id, w.target.chart_id, w.subject, "Flow engine", w.payload);
                if (!told)
                {
                    return std::unexpected(told.error());
                }
                continue;
            }
            Storage::WakeTarget target;
            if (!w.target.session_id.empty())
            {
                target = Storage::WakeTarget::session(w.target.session_id);
            }
            else if (!w.target.node.empty())
            {
                target = Storage::WakeTarget::chart_node(w.target.chart_id, w.target.node);
            }
            else
            {
                std::cerr << "Kaarne: flow-wake-dropped subject=" << w.subject << " (no target)" << std::endl;
                continue;
            }
            auto recorded = Storage::record_wake_event(db, "flow", target, w.subject, w.payload);
            if (!recorded)
            {
                return std::unexpected(recorded.error());
            }
        }
        return {};
    }

    namespace
    {
        // ---- the live facts provider ----------------------------------------

        [[nodiscard]] bool is_full_sha(std::string_view s)
        {
            return Storage::is_full_commit_sha(s);
        }

        [[nodiscard]] std::string lower(std::string s)
        {
            std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            return s;
        }

        // A done report's sha: mergedTip when it is a full sha, else the first
        // 40-hex word of the summary. "" = the report names none.
        [[nodiscard]] std::string report_sha_of(const Storage::SessionReportRow& report)
        {
            if (is_full_sha(report.merged_tip))
            {
                return lower(report.merged_tip);
            }
            const std::string& s = report.summary;
            std::size_t run = 0;
            for (std::size_t i = 0; i <= s.size(); ++i)
            {
                const bool hex = i < s.size() && std::isxdigit(static_cast<unsigned char>(s[i])) != 0;
                if (hex)
                {
                    ++run;
                    continue;
                }
                if (run == 40)
                {
                    return lower(s.substr(i - 40, 40));
                }
                run = 0;
            }
            return {};
        }

        [[nodiscard]] bool session_live(Storage::Database& db, const std::string& id)
        {
            if (id.empty())
            {
                return false;
            }
            auto row = Storage::get_agent_session(db, id);
            return row && row->has_value() && ((*row)->status == "running" || (*row)->status == "sleeping");
        }

        [[nodiscard]] bool is_verifier(Storage::Database& db, const std::string& session_id)
        {
            auto authority = session_authority(db, session_id);
            return authority && authority->resolved() &&
                (authority->gate_bits & static_cast<std::uint32_t>(Orchestrator::kRoleCapPrimaryMergeFfGated)) != 0;
        }

        // The live head of `session_id`'s rotation lineage (itself when it never rotated).
        [[nodiscard]] std::string lineage_head(Storage::Database& db, const std::string& session_id)
        {
            auto row = Storage::get_agent_session(db, session_id);
            if (!row || !row->has_value() || !(*row)->lineage_id)
            {
                return session_id;
            }
            auto members = Storage::list_lineage(db, *(*row)->lineage_id);
            if (!members || members->empty())
            {
                return session_id;
            }
            return members->back().session_id;
        }

        [[nodiscard]] std::string parent_of(Storage::Database& db, const std::string& session_id)
        {
            auto links = Storage::list_links(db, "session", session_id);
            if (links)
            {
                for (const auto& link : *links)
                {
                    if (link.relation == "spawned_by" && link.target_kind == "session")
                    {
                        return link.target_id;
                    }
                }
            }
            return {};
        }

        struct GitLane
        {
            std::string name;
            std::string tip;
            std::vector<LaneLedgerEntry> ledger;
            std::int64_t behind = 0;
            bool contained = false;
            bool due = false;
        };

        class LiveFactsProvider final : public FlowFactsProvider
        {
        public:
            explicit LiveFactsProvider(ToolDeps& deps) : deps_(deps) {}

            std::expected<Facts, Error> collect(std::int64_t now_unix) override
            {
                Facts facts;
                facts.now_unix = now_unix;
                Storage::Database& db = deps_.db;
                // Phase 1 (DB, dispatch mutex held): the candidate rows and their attestations.
                auto candidates = Storage::list_flow_candidate_changes(db, 500);
                if (!candidates)
                {
                    return std::unexpected(candidates.error());
                }
                if (candidates->empty())
                {
                    return facts;
                }
                std::map<std::string, Storage::GateAttestationRow> attestation_of; // change_id -> its row
                for (const auto& c : *candidates)
                {
                    auto rows = Storage::list_gate_attestations_for_commit(db, c.head_sha);
                    if (!rows)
                    {
                        return std::unexpected(rows.error());
                    }
                    for (const auto& r : *rows)
                    {
                        if (r.attestation_id == c.attestation_id || (c.attestation_id.empty() && r.session_id == c.session_id))
                        {
                            attestation_of.emplace(c.change_id, r);
                            break;
                        }
                    }
                }
                // Phase 2 (git, read-only, dispatch mutex released).
                std::vector<GitLane> lanes;
                std::map<std::string, bool> contained; // sha -> primary HEAD contains it
                {
                    UnlockForSlowIo unlocked(deps_.dispatch_mutex_held_by_caller, deps_.note_dispatch_unlocked_ms, deps_.dispatch_holder_for_caller);
                    const auto primary = merge_admission_primary_checkout();
                    if (!primary)
                    {
                        return std::unexpected(Error{.code = 0, .message = "no primary checkout: " + primary.error()});
                    }
                    const LaneGitRunner git = read_only_lane_git(make_bounded_lane_git_runner(*primary, 20000, "flow-engine"));
                    auto head = lane_git_head(git);
                    if (!head)
                    {
                        return std::unexpected(Error{.code = 0, .message = "primary HEAD: " + head.error()});
                    }
                    auto names = lane_git_list(git);
                    if (!names)
                    {
                        return std::unexpected(Error{.code = 0, .message = "lanes: " + names.error()});
                    }
                    for (const auto& name : *names)
                    {
                        auto tip = lane_git_tip(git, name);
                        if (!tip || !tip->has_value())
                        {
                            continue;
                        }
                        GitLane lane{.name = name, .tip = **tip};
                        auto ledger = lane_git_ledger(git, name);
                        if (ledger)
                        {
                            lane.ledger = std::move(*ledger);
                        }
                        if (auto behind = lane_git_count(git, lane.tip, *head); behind)
                        {
                            lane.behind = *behind;
                        }
                        if (auto in = lane_git_is_ancestor(git, lane.tip, *head); in)
                        {
                            lane.contained = *in;
                        }
                        lane.due = lane_due(lane.ledger, now_unix).any();
                        lanes.push_back(std::move(lane));
                    }
                    for (const auto& c : *candidates)
                    {
                        if (auto in = lane_git_is_ancestor(git, c.head_sha, *head); in)
                        {
                            contained[c.head_sha] = *in;
                        }
                    }
                }
                // Phase 3 (DB again): map rows to lanes, then the per-lane facts.
                auto jobs = Storage::list_build_jobs(db, std::nullopt, std::nullopt, 300);
                const std::vector<Storage::BuildJobRow> recent_jobs = jobs ? std::move(*jobs) : std::vector<Storage::BuildJobRow>{};
                for (const auto& gl : lanes)
                {
                    std::set<std::string> ledger_shas{gl.tip};
                    std::set<std::string> merged_shas;
                    std::string owner;
                    std::string origin_task;
                    for (const auto& entry : gl.ledger)
                    {
                        ledger_shas.insert(entry.sha);
                        if (entry.verb == "lane_merge")
                        {
                            merged_shas.insert(lower(entry.field("sha")));
                        }
                        if (entry.verb == "lane_create")
                        {
                            owner = entry.field("owner");
                            origin_task = entry.field("task");
                        }
                    }
                    LaneFacts lane;
                    lane.lane = gl.name;
                    lane.repo_key = "primary";
                    lane.tip = gl.tip;
                    lane.behind_main = gl.behind;
                    lane.due = gl.due;
                    lane.primary_contains_tip = gl.contained;
                    for (const auto& c : *candidates)
                    {
                        const auto att = attestation_of.find(c.change_id);
                        const bool on_lane = merged_shas.contains(c.head_sha) ||
                            (att != attestation_of.end() && att->second.scope == "lane" && ledger_shas.contains(att->second.base_sha));
                        if (!on_lane)
                        {
                            continue;
                        }
                        lane.items.push_back(item_facts(c, att == attestation_of.end() ? nullptr : &att->second, merged_shas, contained, recent_jobs));
                    }
                    if (lane.items.empty())
                    {
                        continue;
                    }
                    // The sweep: a full row on the tip by a Verifier, and red full jobs on it.
                    if (auto rows = Storage::list_gate_attestations_for_commit(db, gl.tip); rows)
                    {
                        for (const auto& r : *rows)
                        {
                            if (r.scope == "full" && is_verifier(db, r.session_id))
                            {
                                lane.tip_full = AttestationFact{r.attestation_id, r.session_id, r.commit_sha, r.scope, r.base_sha, true};
                                break;
                            }
                        }
                    }
                    for (const auto& job : recent_jobs)
                    {
                        if (job.head_sha == gl.tip && job.verdict == "red" && (job.action == "test" || job.action == "all") &&
                            job.targets_json.find("scope=") == std::string::npos)
                        {
                            lane.tip_red.push_back(RedGateFact{job.job_id, job.head_sha, job.session_id});
                        }
                    }
                    lane.sweep_verifier_live = !lane.tip_full || session_live(db, lane.tip_full->session_id);
                    lane.binding = binding_for(owner, origin_task.empty() ? lane.items.front().task_id : origin_task);
                    facts.lanes.push_back(std::move(lane));
                }
                return facts;
            }

        private:
            ItemFacts item_facts(const Storage::ChangeRow& c, const Storage::GateAttestationRow* att, const std::set<std::string>& merged_shas,
                const std::map<std::string, bool>& contained, const std::vector<Storage::BuildJobRow>& jobs)
            {
                Storage::Database& db = deps_.db;
                ItemFacts item;
                item.task_id = c.task_id;
                item.change_id = c.change_id;
                item.stored_step = c.flow_step;
                item.stored_exception = c.flow_exception;
                item.stored_ok_sent_sha = c.flow_ok_sent_sha;
                item.stored_step_at_unix = parse_utc_seconds(c.flow_step_at);
                // The attested row stands for the report when no implementer report names a sha.
                item.report_done = true;
                item.report_sha = c.head_sha;
                if (auto links = Storage::list_links(db, "task", c.task_id); links)
                {
                    std::string newest_at;
                    for (const auto& link : *links)
                    {
                        if (link.relation != "spawned" || link.target_kind != "session")
                        {
                            continue;
                        }
                        if (is_verifier(db, link.target_id))
                        {
                            item.verifier_session_id = link.target_id;
                            continue;
                        }
                        auto report = Storage::get_latest_session_report(db, link.target_id);
                        if (report && report->has_value() && (*report)->outcome == "done" && (*report)->created_at > newest_at)
                        {
                            const std::string sha = report_sha_of(**report);
                            if (!sha.empty())
                            {
                                newest_at = (*report)->created_at;
                                item.report_sha = sha;
                                item.implementer_session_id = link.target_id;
                            }
                        }
                    }
                }
                item.verifier_live = item.verifier_session_id.empty() || session_live(db, item.verifier_session_id);
                if (att != nullptr)
                {
                    item.attestations.push_back(
                        AttestationFact{att->attestation_id, att->session_id, att->commit_sha, att->scope, att->base_sha, is_verifier(db, att->session_id)});
                }
                for (const auto& job : jobs)
                {
                    if (job.head_sha == item.report_sha && job.verdict == "red")
                    {
                        item.red_gates.push_back(RedGateFact{job.job_id, job.head_sha, job.session_id});
                    }
                }
                item.lane_merged = merged_shas.contains(item.report_sha) || merged_shas.contains(c.head_sha);
                const auto in = contained.find(item.report_sha);
                item.primary_contains = in != contained.end() && in->second;
                return item;
            }

            Binding binding_for(const std::string& owner, const std::string& task_id)
            {
                Storage::Database& db = deps_.db;
                Binding b;
                b.source = "default";
                std::int64_t workspace_id = 0;
                if (auto task = Storage::get_task(db, task_id); task && task->has_value())
                {
                    workspace_id = (*task)->workspace_id;
                    if (auto resolved = Storage::resolve_org_chart(db, workspace_id, task_id); resolved && resolved->has_value())
                    {
                        if (auto loaded = Storage::load_newest_org_chart(db, (*resolved)->chart.chart_id); loaded && loaded->has_value())
                        {
                            const auto& chart = (*loaded)->chart;
                            const Storage::OrgChartFlow* flow = nullptr;
                            for (const auto& f : chart.flows)
                            {
                                if (flow == nullptr || f.kind == "engineering")
                                {
                                    flow = &f;
                                }
                            }
                            if (flow != nullptr)
                            {
                                const std::int64_t chart_id = (*resolved)->chart.chart_id;
                                b.source = "chart " + std::to_string(chart_id);
                                b.daemon_advances = flow->daemon_advances;
                                const std::string& wake_node = flow->exceptions_wake.empty() ? flow->at : flow->exceptions_wake;
                                if (wake_node == chart.user.id)
                                {
                                    b.owner = Target{.user = true, .workspace_id = workspace_id};
                                    b.owner.chart_id = chart_id;
                                }
                                else
                                {
                                    b.owner = Target{.node = wake_node, .chart_id = chart_id};
                                }
                                b.merge_exceptions = Target{.chart_id = chart_id, .user = true, .workspace_id = workspace_id};
                                for (const auto& node : chart.nodes)
                                {
                                    if (node.policy == "chief")
                                    {
                                        b.merge_exceptions = Target{.node = node.id, .chart_id = chart_id};
                                        break;
                                    }
                                }
                                return b;
                            }
                        }
                    }
                }
                // No chart (or a chart with no flow): the shipped default binding.
                const std::string lead = owner.empty() || owner == "operator" ? std::string{} : lineage_head(db, owner);
                if (!lead.empty())
                {
                    b.owner = Target{.session_id = lead};
                    const std::string parent = parent_of(db, lead);
                    b.merge_exceptions = parent.empty() ? Target{.user = true, .workspace_id = workspace_id} : Target{.session_id = parent};
                }
                else
                {
                    b.owner = Target{.user = true, .workspace_id = workspace_id};
                    b.merge_exceptions = b.owner;
                }
                return b;
            }

            ToolDeps& deps_;
        };

        // ---- the live sink ---------------------------------------------------

        class LiveSink final : public FlowSink
        {
        public:
            explicit LiveSink(ToolDeps& deps) : deps_(deps) {}

            std::expected<void, Error> write_steps(std::span<const StepWrite> writes) override
            {
                const std::vector<StepWrite> copy(writes.begin(), writes.end());
                UnlockForSlowIo unlocked(deps_.dispatch_mutex_held_by_caller, deps_.note_dispatch_unlocked_ms, deps_.dispatch_holder_for_caller);
                return deps_.write_queue.submit([copy](Storage::Database& db) { return apply_flow_step_writes(db, copy); }).get();
            }

            std::expected<void, Error> send_ok(const Send& send) override
            {
                if (deps_.agent_session_registry == nullptr)
                {
                    return std::unexpected(Error{.code = 0, .message = "no live agent session registry in this process"});
                }
                // Outside every write job and never under the registry's own mutex
                // (queue_message takes it itself); the dispatch mutex is released.
                UnlockForSlowIo unlocked(deps_.dispatch_mutex_held_by_caller, deps_.note_dispatch_unlocked_ms, deps_.dispatch_holder_for_caller);
                return deps_.agent_session_registry->queue_message(
                    send.session_id, send.text, {}, Orchestrator::AgentSessionRegistry::MessageOrigin{.from = std::string(kFlowSender)});
            }

            std::expected<void, Error> record_wakes(std::span<const Wake> wakes) override
            {
                const std::vector<Wake> copy(wakes.begin(), wakes.end());
                UnlockForSlowIo unlocked(deps_.dispatch_mutex_held_by_caller, deps_.note_dispatch_unlocked_ms, deps_.dispatch_holder_for_caller);
                return deps_.write_queue.submit([copy](Storage::Database& db) { return record_flow_wakes(db, copy); }).get();
            }

        private:
            ToolDeps& deps_;
        };

        std::atomic<std::int64_t> g_last_tick{0};
    } // namespace

    PassReport run_flow_engine_tick(ToolDeps& deps)
    {
        auto enabled = Storage::get_instance_flow_engine_enabled(deps.db);
        if (!enabled || !*enabled)
        {
            return PassReport{}; // dark (a read failure is dark too)
        }
        if (deps.agent_session_registry == nullptr || deps.own_agent_session_id.has_value())
        {
            return PassReport{.enabled = true}; // only the process that owns the live sessions runs the flow
        }
        const std::int64_t now =
            std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
        if (now - g_last_tick.load() < kTickSeconds)
        {
            return PassReport{.enabled = true};
        }
        g_last_tick.store(now);
        LiveFactsProvider provider(deps);
        LiveSink sink(deps);
        auto report = run_flow_pass(true, now, provider, sink);
        for (const auto& error : report.errors)
        {
            std::cerr << "Kaarne: flow-engine " << error << std::endl;
        }
        for (const auto& send : report.decision.sends)
        {
            std::cerr << "Kaarne: flow-engine ok-to-merge lane=" << send.lane << " sha=" << send.sha << " to=" << send.session_id << std::endl;
        }
        return report;
    }
} // namespace kaarne::Mcp::Flow
