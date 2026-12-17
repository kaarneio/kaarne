// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Mcp/DaemonJobTrace.hpp"

#include "kaarne/Brand.hpp"
#include "kaarne/Platform/ProcessTable.hpp"

#include <cstdio>
#include <cstdlib>

namespace kaarne
{
    namespace
    {
        [[nodiscard]] std::string basename_of(const std::string& path)
        {
            const auto slash = path.find_last_of("/\\");
            return slash == std::string::npos ? path : path.substr(slash + 1);
        }

        // One log token: no whitespace (the startup line is `key=value` pairs separated by spaces).
        [[nodiscard]] std::string token_safe(std::string text)
        {
            for (char& c : text)
            {
                if (c == ' ' || c == '\t' || c == '\r' || c == '\n')
                {
                    c = '_';
                }
            }
            return text;
        }

        [[nodiscard]] std::string hex_flags(unsigned long long flags)
        {
            char buffer[32]{};
            std::snprintf(buffer, sizeof(buffer), "0x%llx", flags);
            return buffer;
        }
    } // namespace

    std::string job_breakaway_word(const DaemonJobFacts& facts)
    {
        if (!facts.probed)
        {
            return "unknown";
        }
        if (!facts.in_job)
        {
            return "ok";
        }
        if (!facts.limit_flags)
        {
            return "unknown";
        }
        return (*facts.limit_flags & (kJobLimitBreakawayOk | kJobLimitSilentBreakawayOk)) != 0 ? "ok" : "refused";
    }

    std::string format_job_fields(const DaemonJobFacts& facts)
    {
        std::string job;
        if (!facts.probed)
        {
            job = "unknown";
        }
        else if (!facts.in_job)
        {
            job = "<none>";
        }
        else
        {
            job = "in-job limits=" + (facts.limit_flags ? hex_flags(*facts.limit_flags) : std::string("unknown"));
        }
        return "job=" + job + " parentPid=" + (facts.parent_pid ? std::to_string(*facts.parent_pid) : std::string("unknown")) +
            " parentImage=" + (facts.parent_image.empty() ? std::string("unknown") : token_safe(facts.parent_image)) +
            " breakaway=" + job_breakaway_word(facts) + (facts.detach_mode.empty() ? std::string() : " detachMode=" + token_safe(facts.detach_mode)) +
            (facts.parent_pinned ? " " + format_parent_pin(*facts.parent_pinned, facts.parent_pin_reason) : std::string());
    }

    DaemonJobFacts probe_this_process_job()
    {
        DaemonJobFacts facts;
        const Platform::JobMembership membership = Platform::query_job_membership(0);
        facts.probed = membership.queried;
        facts.in_job = membership.in_job;
        facts.limit_flags = membership.limit_flags;
        if (const auto mode = brand_env("DETACH_MODE"))
        {
            facts.detach_mode = *mode;
        }
        // Taken here at the latest (main.cpp takes it first thing in the daemon), so
        // every process that writes a startup line reports what it holds.
        const ParentPin& pin = pin_parent_process();
        facts.parent_pinned = pin.pinned;
        facts.parent_pin_reason = pin.reason;
        facts.parent_pid = pin.parent_pid ? pin.parent_pid : Platform::current_parent_pid();
        if (facts.parent_pid && *facts.parent_pid > 0)
        {
            if (const auto parent = Platform::query_process(*facts.parent_pid, false))
            {
                facts.parent_image = basename_of(parent->image);
            }
        }
        return facts;
    }

    const DaemonJobFacts& this_process_job_facts()
    {
        static const DaemonJobFacts facts = probe_this_process_job();
        return facts;
    }

    std::string startup_job_fields(const DaemonJobProbe& probe)
    {
        return format_job_fields(probe ? probe() : this_process_job_facts());
    }

    nlohmann::json daemon_job_json(const DaemonJobFacts& facts)
    {
        return nlohmann::json{
            {"probed", facts.probed},
            {"inJob", facts.in_job},
            {"limits", facts.limit_flags ? nlohmann::json(hex_flags(*facts.limit_flags)) : nlohmann::json(nullptr)},
            {"breakaway", job_breakaway_word(facts)},
            {"parentPid", facts.parent_pid ? nlohmann::json(*facts.parent_pid) : nlohmann::json(nullptr)},
            {"parentImage", facts.parent_image},
            {"detachMode", facts.detach_mode.empty() ? nlohmann::json(nullptr) : nlohmann::json(facts.detach_mode)},
            {"parentPinned", facts.parent_pinned ? nlohmann::json(*facts.parent_pinned) : nlohmann::json(nullptr)},
            {"parentPinReason", facts.parent_pinned && !*facts.parent_pinned ? nlohmann::json(facts.parent_pin_reason) : nlohmann::json(nullptr)},
        };
    }

    std::optional<DaemonJobFacts> daemon_job_from_json(const nlohmann::json& value)
    {
        if (!value.is_object() || !value.contains("inJob") || !value.at("inJob").is_boolean())
        {
            return std::nullopt;
        }
        DaemonJobFacts facts;
        facts.probed = !value.contains("probed") || !value.at("probed").is_boolean() || value.at("probed").get<bool>();
        facts.in_job = value.at("inJob").get<bool>();
        if (value.contains("limits") && value.at("limits").is_string())
        {
            facts.limit_flags = std::strtoull(value.at("limits").get<std::string>().c_str(), nullptr, 16);
        }
        if (value.contains("parentPid") && value.at("parentPid").is_number_integer())
        {
            facts.parent_pid = value.at("parentPid").get<long long>();
        }
        if (value.contains("detachMode") && value.at("detachMode").is_string())
        {
            facts.detach_mode = value.at("detachMode").get<std::string>();
        }
        if (value.contains("parentImage") && value.at("parentImage").is_string())
        {
            facts.parent_image = value.at("parentImage").get<std::string>();
        }
        if (value.contains("parentPinned") && value.at("parentPinned").is_boolean())
        {
            facts.parent_pinned = value.at("parentPinned").get<bool>();
            if (value.contains("parentPinReason") && value.at("parentPinReason").is_string())
            {
                facts.parent_pin_reason = value.at("parentPinReason").get<std::string>();
            }
        }
        return facts;
    }

    // ---- See DaemonJobTrace.hpp ----
    namespace
    {
        // The handle the pin keeps. Deliberately never destroyed: it must stay open until the kernel tears this
        // process down, not until some static destructor runs.
        Platform::ProcessWatch* g_kept_parent = nullptr;

        [[nodiscard]] ParentPinOs platform_parent_pin_os()
        {
            ParentPinOs os;
            os.parent_pid = [] { return Platform::current_parent_pid(); };
            os.self_created = [] { return Platform::current_start_token(); };
            os.created_of = [](long long pid) { return Platform::start_token_of_any(pid); };
            os.exists = [](long long pid) { return Platform::process_liveness(pid) != Platform::Liveness::gone; };
            os.open_and_keep = [](long long pid, unsigned long long created) -> std::string {
                // SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, and only for the process whose creation time was
                // just judged: the handle that is kept is on exactly that process object.
                auto watch = Platform::ProcessWatch::open(pid, created);
                if (!watch)
                {
                    switch (watch.error().kind)
                    {
                    case Platform::ProcessWatch::OpenError::Kind::unsupported:
                        return kParentPinPosix;
                    case Platform::ProcessWatch::OpenError::Kind::mismatch:
                        return kParentPinChanged;
                    case Platform::ProcessWatch::OpenError::Kind::open_failed:
                        break;
                    }
                    return "open-failed-" + std::to_string(watch.error().os_error);
                }
                g_kept_parent = new Platform::ProcessWatch(std::move(*watch));
                return {};
            };
            return os;
        }

        [[nodiscard]] std::string token_time(unsigned long long token)
        {
            const std::string text = Platform::format_start_token_ms(token);
            return text.empty() ? std::to_string(token) : text;
        }

        [[nodiscard]] std::string holder_text(const PidHolder& holder, long long pid)
        {
            return (holder.image.empty() ? std::string("an unnamed process") : holder.image) + " pid " + std::to_string(pid) + " created " +
                token_time(holder.created) + (holder.exited ? " (exited, kept by open handles)" : "");
        }
    } // namespace

    std::string format_parent_pin(bool pinned, const std::string& reason)
    {
        return pinned ? std::string("parentPinned=yes") : "parentPinned=no reason=" + (reason.empty() ? std::string("unknown") : token_safe(reason));
    }

    std::string format_parent_pin(const ParentPin& pin)
    {
        return format_parent_pin(pin.pinned, pin.reason);
    }

    ParentPin take_parent_pin(const ParentPinOs& os)
    {
        ParentPin pin;
        pin.parent_pid = os.parent_pid ? os.parent_pid() : std::nullopt;
        if (!pin.parent_pid || *pin.parent_pid <= 0)
        {
            pin.parent_pid.reset();
            pin.reason = kParentPinNoParentPid;
            return pin;
        }
        const auto created = os.created_of(*pin.parent_pid);
        if (!created)
        {
            pin.reason = os.exists(*pin.parent_pid) ? kParentPinUnreadable : kParentPinParentGone;
            return pin;
        }
        pin.parent_created = *created;
        // A parent is created before its child. A later creation time means the number was already handed to a
        // stranger: holding THAT process would pin the wrong one. An unreadable own time (0) proves nothing, so it
        // is refused the same way.
        const unsigned long long self_created = os.self_created();
        if (self_created == 0 || *created > self_created)
        {
            pin.reason = kParentPinYounger;
            return pin;
        }
        pin.reason = os.open_and_keep(*pin.parent_pid, *created);
        pin.pinned = pin.reason.empty();
        return pin;
    }

    const ParentPin& pin_parent_process()
    {
        static const ParentPin pin = take_parent_pin(platform_parent_pin_os());
        return pin;
    }

    PidHolder read_pid_holder(long long pid)
    {
        PidHolder holder;
        if (pid <= 0)
        {
            return holder;
        }
        if (const auto created = Platform::start_token_of_any(pid))
        {
            holder.state = PidHolder::State::process;
            holder.created = *created;
            holder.exited = Platform::process_liveness(pid) == Platform::Liveness::exited;
            holder.image = basename_of(Platform::process_image_path(pid));
            return holder;
        }
        if (Platform::process_liveness(pid) == Platform::Liveness::gone)
        {
            return holder;
        }
        holder.state = PidHolder::State::unreadable;
        // The short name a process-table snapshot gives without opening the process.
        for (const auto& row : Platform::snapshot_processes(false))
        {
            if (row.pid == pid)
            {
                holder.image = basename_of(row.image);
                break;
            }
        }
        return holder;
    }

    ParentPinVerdict parent_pin_verdict(const DaemonJobFacts& facts, long long daemon_pid, unsigned long long daemon_created, const PidHolder& holder)
    {
        ParentPinVerdict verdict;
        const bool pinned = facts.parent_pinned.value_or(false);
        const std::string reported = facts.parent_pinned ? format_parent_pin(*facts.parent_pinned, facts.parent_pin_reason)
                                                         : format_parent_pin(false, kParentPinNotReported);
        const std::string daemon = "daemon pid " + std::to_string(daemon_pid);
        if (facts.parent_pinned && !*facts.parent_pinned && facts.parent_pin_reason == kParentPinPosix)
        {
            verdict.detail = daemon + ": " + reported + " -- an orphan is re-parented here, so no stale parent pid exists";
            return verdict;
        }
        if (!facts.parent_pid || *facts.parent_pid <= 0)
        {
            verdict.detail = daemon + ": " + reported + " -- no parent pid is known, so nothing can be judged";
            return verdict;
        }
        const long long parent = *facts.parent_pid;
        const std::string number = "pid " + std::to_string(parent);
        const std::string reach = "a tree kill that follows parent pid numbers from it ends the daemon and every agent under it";
        const std::string restart = "restart the daemon with this binary: a daemon it starts keeps its parent's pid number reserved";
        switch (holder.state)
        {
        case PidHolder::State::process:
            if (daemon_created == 0)
            {
                verdict.detail = daemon + ": " + reported + " -- parent " + number + " names " + holder_text(holder, parent) +
                    "; the daemon's own creation time cannot be read, so the two cannot be compared";
                return verdict;
            }
            if (holder.created > daemon_created)
            {
                verdict.ok = false;
                verdict.detail = "the daemon's parent " + number + " is held by a younger process: " + holder_text(holder, parent) + " (the " + daemon +
                    " was created " + token_time(daemon_created) + ") -- the process table shows the daemon as that process's child, and " + reach +
                    " (" + reported + ")";
                verdict.fix = restart + "; until then do not end " + (holder.image.empty() ? std::string("the process with ") : holder.image + " ") + number +
                    " with a tree kill (Git Bash timeout / kill)";
                return verdict;
            }
            verdict.detail = pinned ? daemon + ": " + reported + " -- parent " + number + " is reserved: it names the process that started the daemon, " +
                                          holder_text(holder, parent)
                                    : daemon + ": " + reported + " -- parent " + number + " still names a process older than the daemon, " +
                                          holder_text(holder, parent) + ", so nothing younger holds the number now; the daemon does not reserve it";
            return verdict;
        case PidHolder::State::none:
            verdict.ok = false;
            verdict.detail = pinned ? "the " + daemon + " reports " + reported + ", but its parent " + number +
                                          " names no process: the number is free, and once another process is given it, " + reach
                                    : "the " + daemon + " does not hold its parent's pid number (" + reported + ") and " + number +
                                          " is free: the next process that is given it becomes the daemon's parent in the process table, and " + reach;
            verdict.fix = restart;
            return verdict;
        case PidHolder::State::unreadable:
            break;
        }
        verdict.detail = daemon + ": " + reported + " -- parent " + number + " is held by a process this user cannot read" +
            (holder.image.empty() ? std::string() : " (" + holder.image + ")") + ", so its age cannot be compared with the daemon's";
        return verdict;
    }
} // namespace kaarne

namespace kaarne
{
    std::optional<std::string> job_escape_warning(const DaemonJobFacts& facts)
    {
        if (!facts.probed || !facts.in_job || job_breakaway_word(facts) != "refused")
        {
            return std::nullopt;
        }
        const bool kills = facts.limit_flags && (*facts.limit_flags & kJobLimitKillOnJobClose) != 0;
        return std::string("warning -- the daemon sits in a job object that refuses breakaway") +
            (kills ? " and kills its members on close" : "") + ", so it may end when whatever owns the job closes it (detachMode=" +
            (facts.detach_mode.empty() ? std::string("unknown") : facts.detach_mode) +
            "); restart it with `" + Brand::brand_command("--restart` from a shell where the relay can run, or start it from a normal console");
    }
} // namespace kaarne
