// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Mcp/ReportGate.hpp"

#include "kaarne/Env.hpp"
#include "kaarne/Mcp/LaneRefs.hpp"
#include "kaarne/Mcp/RoleBinding.hpp"
#include "kaarne/Orchestrator/Worktree.hpp"
#include "kaarne/Utf8Path.hpp"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <regex>
#include <system_error>

namespace kaarne::Mcp
{
    namespace
    {
        // The lane-tip lookup's whole git budget (for-each-ref plus one
        // merge-base per lane), well inside a report call.
        constexpr int kReportGateLaneBudgetMs = 10000;

        [[nodiscard]] std::string to_lower(std::string value)
        {
            std::transform(value.begin(), value.end(), value.begin(), [](unsigned char c) { return std::tolower(c); });
            return value;
        }

        [[nodiscard]] bool looks_like_sha(const std::string& value)
        {
            return value.size() == 40 &&
                std::all_of(value.begin(), value.end(), [](unsigned char c) { return std::isxdigit(c) != 0; });
        }

        // The doctest summary shape this project's own GATE PROTOCOL greps
        // for by hand — "[doctest] test cases:   1682 |   1682 passed | 0
        // failed | 5 skipped". Same pattern .kaarne/build.json's own
        // gate.summaryRegex ships (ToolsBuild.cpp's parse_gate_summary),
        // anchored on the "[doctest]" prefix so an unrelated "test cases:"
        // mention can't be mistaken for a summary.
        [[nodiscard]] std::optional<DoctestGateSummary> parse_doctest_summary_line(std::string line)
        {
            // The file reader opens in binary mode (no CRLF translation),
            // so a trailing '\r' has to be stripped by hand here —
            // otherwise it rides along into the stored/surfaced gateCases
            // string.
            while (!line.empty() && (line.back() == '\r' || line.back() == '\n'))
            {
                line.pop_back();
            }
            if (line.find("[doctest] test cases:") == std::string::npos)
            {
                return std::nullopt;
            }
            static const std::regex kSummary(
                R"(test cases:\s*(\d+)\s*\|\s*(\d+)\s+passed\s*\|\s*(\d+)\s+failed\s*\|\s*(\d+)\s+skipped)");
            std::smatch match;
            if (!std::regex_search(line, match, kSummary))
            {
                return std::nullopt;
            }
            try
            {
                DoctestGateSummary summary;
                summary.total = std::stoll(match[1].str());
                summary.passed = std::stoll(match[2].str());
                summary.failed = std::stoll(match[3].str());
                summary.skipped = std::stoll(match[4].str());
                summary.line = std::move(line);
                return summary;
            }
            catch (const std::exception&)
            {
                return std::nullopt;
            }
        }
    } // namespace

    std::optional<DoctestGateSummary> find_doctest_summary_in_text(std::string_view text)
    {
        std::optional<DoctestGateSummary> last;
        std::size_t pos = 0;
        while (pos <= text.size())
        {
            const std::size_t nl = text.find('\n', pos);
            const std::size_t end = nl == std::string_view::npos ? text.size() : nl;
            if (auto parsed = parse_doctest_summary_line(std::string(text.substr(pos, end - pos))); parsed)
            {
                last = std::move(parsed);
            }
            if (nl == std::string_view::npos)
            {
                break;
            }
            pos = nl + 1;
        }
        return last;
    }

    std::optional<DoctestGateSummary> read_doctest_summary_file(const std::filesystem::path& path)
    {
        std::ifstream in(path, std::ios::binary);
        if (!in)
        {
            return std::nullopt;
        }
        std::string line;
        std::optional<DoctestGateSummary> last;
        while (std::getline(in, line))
        {
            if (auto parsed = parse_doctest_summary_line(line); parsed)
            {
                last = std::move(parsed);
            }
        }
        return last;
    }

    std::optional<std::string> read_gate_log_summary_line(const std::string& gate_log_path)
    {
        if (gate_log_path.empty())
        {
            return std::nullopt;
        }
        auto summary = read_doctest_summary_file(gate_log_path);
        if (!summary)
        {
            return std::nullopt;
        }
        return summary->line;
    }

    ReportGateApplicability report_gate_applicability(Storage::Database& db, std::string_view session_id)
    {
        // A report for a session id with no agent_session row at all keeps
        // today's passthrough (the launch writes its row only after spawn;
        // there is no binding to be wrong about). Every row that exists is
        // judged by its binding.
        auto row = Storage::get_agent_session(db, session_id);
        if (!row)
        {
            return ReportGateApplicability{.refuse_done = "REPORT-GATE: the reporting session could not be read (" + row.error().message + ")"};
        }
        if (!row->has_value())
        {
            return ReportGateApplicability{};
        }
        auto authority = session_authority(db, **row);
        if (!authority)
        {
            return ReportGateApplicability{.refuse_done = "REPORT-GATE: the reporting session's role binding could not be read (" +
                                               authority.error().message + ")"};
        }
        if (authority->unresolved())
        {
            return ReportGateApplicability{.refuse_done = "REPORT-GATE: " + authority->reason +
                                               " -- a session whose binding cannot be resolved is refused"};
        }
        return ReportGateApplicability{.applies = authority->report_gate_applies()};
    }

    ReportGateResult apply_report_gate(const ReportGateApplicability& gate, const std::string& outcome,
        const std::optional<std::string>& merged_tip_arg, const std::optional<std::string>& gate_log_arg,
        const GateAttestationLookup& attestation_for, const ReportGateLaneClaim& lane_claim)
    {
        ReportGateResult result{.outcome = outcome};
        const bool has_merged_tip = merged_tip_arg && !merged_tip_arg->empty();
        const bool has_lane_claim = lane_claim.lane_merged_sha && !lane_claim.lane_merged_sha->empty();
        // The audit-trail evidence a downgraded row keeps: mergedTip when
        // given, else the laneMergedSha -- whatever was submitted.
        const auto record_submitted = [&] {
            if (has_merged_tip)
            {
                result.merged_tip = *merged_tip_arg;
            }
            else if (has_lane_claim)
            {
                result.merged_tip = *lane_claim.lane_merged_sha;
            }
            if (gate_log_arg && !gate_log_arg->empty())
            {
                result.gate_log = *gate_log_arg;
            }
        };
        if (outcome == "done" && !gate.refuse_done.empty())
        {
            result.outcome = "progress";
            result.reason_downgraded = gate.refuse_done;
            record_submitted();
            return result;
        }
        if (!gate.applies || outcome != "done")
        {
            return result;
        }

        // Downgrades `result` in place and returns it — every failure exit
        // from here on goes through this one spot so "stored with
        // outcome=progress and a reasonDowngraded string" is the only way this function ever fails a check, never
        // a silent pass-through. Evidence submitted (whatever the caller
        // gave, even malformed) is still recorded on the row per the
        // header comment on ReportGateResult::merged_tip/gate_log — a
        // downgraded report is still an audit trail, not a discarded one.
        const auto downgrade = [&](std::string reason) {
            result.outcome = "progress";
            result.reason_downgraded = std::move(reason);
            record_submitted();
            return result;
        };

        if (!has_merged_tip && !has_lane_claim)
        {
            return downgrade(
                "REPORT-GATE: a Verifier's outcome=\"done\" report requires `mergedTip` (a 40-char sha) — missing (a task landed "
                "in a lane with git lane_merge reports `laneMergedSha` = the lane_merge reply's head instead)");
        }
        if (has_merged_tip && !looks_like_sha(*merged_tip_arg))
        {
            return downgrade("REPORT-GATE: `mergedTip` \"" + *merged_tip_arg + "\" is not a 40-character hex sha");
        }
        if (has_lane_claim && !looks_like_sha(*lane_claim.lane_merged_sha))
        {
            return downgrade("REPORT-GATE: `laneMergedSha` \"" + *lane_claim.lane_merged_sha + "\" is not a 40-character hex sha");
        }
        if (has_merged_tip && has_lane_claim && to_lower(*merged_tip_arg) != to_lower(*lane_claim.lane_merged_sha))
        {
            return downgrade("REPORT-GATE: `mergedTip` \"" + *merged_tip_arg + "\" and `laneMergedSha` \"" + *lane_claim.lane_merged_sha +
                "\" name different commits — a lane task reports only `laneMergedSha`");
        }
        // The one sha every check below is about.
        const std::string claimed = to_lower(has_lane_claim ? *lane_claim.lane_merged_sha : *merged_tip_arg);

        auto primary_root = kaarne::brand_env("PROJECT_ROOT");
        if (!primary_root || primary_root->empty())
        {
            return downgrade(
                "REPORT-GATE: KAARNE_PROJECT_ROOT is not set on this process — cannot resolve the workspace repo's "
                "primary checkout to verify mergedTip against");
        }
        auto actual_tip = Orchestrator::resolve_commit(*primary_root, "HEAD");
        if (!actual_tip)
        {
            return downgrade(
                "REPORT-GATE: `git -C \"" + *primary_root + "\" rev-parse HEAD` failed: " + actual_tip.error().message);
        }
        if (has_lane_claim)
        {
            // The sha must
            // be held by a lane and off main (the lane-tip lookup), and that lane's
            // ledger must carry the lane_merge THIS session ran for exactly
            // it. One bounded runner (the lane git budget) for every git read.
            const std::string prefix = "REPORT-GATE: laneMergedSha \"" + claimed + "\"";
            const LaneGitRunner git = make_bounded_lane_git_runner(
                kaarne::path_from_utf8(*primary_root), kReportGateLaneBudgetMs, "report-gate lane-merged " + claimed.substr(0, 12));
            auto lane = lane_holding_commit(git, claimed, to_lower(*actual_tip));
            if (!lane)
            {
                return downgrade(prefix + ": the lane lookup could not run (" + lane.error() + ")");
            }
            if (lane->empty())
            {
                return downgrade(prefix + " is not on any lane (no refs/heads/kaarne/lane-* tip is it or descends from it, off main; " +
                    "the primary checkout's HEAD is \"" + *actual_tip + "\") — a main merge reports `mergedTip`");
            }
            if (lane_claim.session_id.empty())
            {
                return downgrade(prefix + ": no reporting session to match the lane ledger's lane_merge entry against");
            }
            auto ledger = lane_git_ledger(git, *lane);
            if (!ledger)
            {
                return downgrade(prefix + ": the ledger of " + *lane + " could not be read (" + ledger.error() + ")");
            }
            const bool merged_here = std::any_of(ledger->begin(), ledger->end(), [&](const LaneLedgerEntry& entry) {
                return entry.verb == "lane_merge" && to_lower(entry.field("sha")) == claimed && to_lower(entry.sha) == claimed &&
                    entry.field("session") == lane_claim.session_id;
            });
            if (!merged_here)
            {
                return downgrade(prefix + " is on " + *lane + ", but its ledger has no `lane_merge sha=" + claimed + " session=" +
                    lane_claim.session_id + "` entry — only the session that ran the lane_merge reports it done");
            }
        }
        else if (to_lower(*actual_tip) != claimed)
        {
            // A task landed in a lane is done -- a mergedTip that is a lane
            // tip (equal to or an ancestor of a lane tip, under either prefix,
            // and not already on main) goes on to the attestation check,
            // whose check_report_gate_attestation judges a scope=lane row
            // against the same lane tips. Read-only git in the primary
            // checkout, one bounded budget. Anything else: today's refusal.
            const std::string mismatch = "REPORT-GATE: mergedTip \"" + *merged_tip_arg +
                "\" does not match the primary checkout's own HEAD \"" + *actual_tip + "\" (\"" + *primary_root + "\")";
            const LaneGitRunner git = make_bounded_lane_git_runner(
                kaarne::path_from_utf8(*primary_root), kReportGateLaneBudgetMs, "report-gate lane " + to_lower(*merged_tip_arg).substr(0, 12));
            auto lane = lane_holding_commit(git, to_lower(*merged_tip_arg), to_lower(*actual_tip));
            if (!lane)
            {
                return downgrade(mismatch + ", and the lane-tip check could not run (" + lane.error() + ")");
            }
            if (lane->empty())
            {
                return downgrade(mismatch + " and is not a lane tip (no refs/heads/kaarne/lane-* tip is it or descends from it, "
                                            "off main)");
            }
        }

        // The gate itself is judged by the attestation
        // table — the same record the merge hook already required — never
        // by re-reading the text of whatever log path was submitted.
        if (!attestation_for)
        {
            return downgrade("REPORT-GATE: no gate-attestation lookup available on this path — cannot verify the gate");
        }
        auto verdict = attestation_for(claimed);
        if (!verdict)
        {
            return downgrade("REPORT-GATE: gate attestation lookup failed: " + verdict.error().message);
        }
        if (!verdict->allowed || !verdict->matching)
        {
            return downgrade("REPORT-GATE: " + verdict->reason);
        }

        // Every check passed — outcome stays "done". merged_tip is the
        // verified sha (the lane sha for a LANE-DONE claim); gate_log is the
        // attestation's OWN log (the evidence that was actually checked,
        // which orchestrator(get)/(summary) re-read for gateCases), not
        // whatever path was typed.
        result.merged_tip = has_lane_claim ? *lane_claim.lane_merged_sha : *merged_tip_arg;
        result.gate_log = verdict->matching->log_path;
        return result;
    }
} // namespace kaarne::Mcp
