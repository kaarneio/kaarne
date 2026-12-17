// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// Kill attribution: this is the "was it sitting in a job object,
// who spawned it, could it break away" record -- written on the `startup pid=...` line of server.log, served on
// GET /api/version as `job`, and read back by `kaarne doctor`'s daemon_job check.
//
// Facts come from Platform::query_job_membership (IsProcessInJob + QueryInformationJobObject on the daemon's own
// handle) and Platform::query_process (the parent). Everything below the probe is pure formatting, so a test
// drives it with a fake DaemonJobFacts.
//
// breakaway is DERIVED from the job's LimitFlags (BREAKAWAY_OK | SILENT_BREAKAWAY_OK => ok; in a job without
// either => refused; not in a job => ok), never probed by spawning. A process killed with TerminateProcess can
// never log its own death.

#include <functional>
#include <optional>
#include <string>

#include <nlohmann/json.hpp>

namespace kaarne
{
    inline constexpr unsigned long long kJobLimitBreakawayOk = 0x00000800ULL;       // JOB_OBJECT_LIMIT_BREAKAWAY_OK
    inline constexpr unsigned long long kJobLimitSilentBreakawayOk = 0x00001000ULL; // JOB_OBJECT_LIMIT_SILENT_BREAKAWAY_OK
    inline constexpr unsigned long long kJobLimitKillOnJobClose = 0x00002000ULL;    // JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE

    struct DaemonJobFacts
    {
        bool probed = false; // false: the OS would not say
        bool in_job = false;
        std::optional<unsigned long long> limit_flags; // known only when the process measured itself
        std::optional<long long> parent_pid;
        std::string parent_image; // basename only
        // How `kaarne --detach` started this daemon -- none | breakaway | wmi-relay | in-job
        // (DaemonControl.hpp kDetachMode*); empty for a foreground daemon or one started by an older build.
        std::string detach_mode;
        // Parent-pid pin (below): whether this process holds its parent's pid number. nullopt = not
        // reported (a fake, or an older daemon); the reason is one token, empty when pinned.
        std::optional<bool> parent_pinned;
        std::string parent_pin_reason;
    };

    // ---------------------------------------------------------------
    // Parent-pid pin.
    //
    // Windows never clears a process's parent pid when the parent exits, and hands a free pid number out again. A
    // detached daemon's parent (the `--detach` launcher, or the `--detach-relay` process in wmi-relay mode) exits
    // within seconds, so sooner or later a stranger holds the daemon's parent pid number -- and a tree kill that
    // follows parent pid NUMBERS from that stranger, without comparing creation times, ends the daemon and every
    // agent under it.
    //
    // A pid number is not handed out again while any handle on its process object is open. So:
    //   * the process (daemon, witness) opens its parent by pid with SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION
    //     (Platform::ProcessWatch: wait and read, nothing that signals), requires that the parent was created no
    //     later than itself, and keeps the handle until it ends. The parent's number then names that (possibly
    //     exited) process object and nothing younger; an exited process is not in a process-table snapshot, so no
    //     tree walk finds a parent for this process at all;
    //   * the creator closes the race itself: right after CreateProcessW it puts a handle on ITS OWN process into
    //     the child's handle table (DaemonControl.cpp launch_detached_child, Platform DetachedChild::launch for
    //     agent hosts). The creator's object therefore outlives its exit even when it ends before the child has
    //     reached main, and the child's own open above always finds it. An agent host is pinned by that handle alone.
    // A handle-held exited process still opens by pid with its creation time, is absent from Toolhelp, and its
    // number is not reissued; once the handle is released the number can come back.
    //
    // Reported on the startup line (` parentPinned=yes` / ` parentPinned=no reason=<token>`, after detachMode), on
    // GET /api/version (`job.parentPinned`, `job.parentPinReason`), on the witness's `daemon-witness-started` line,
    // and judged by `kaarne doctor` (parent_pin_verdict). One formatter and one verdict, so all of them agree.
    // POSIX: an orphan is re-parented by the kernel, so there is no stale parent pid; the reading is
    // `parentPinned=no reason=not-needed-on-posix` and the verdict is ok.
    // ---------------------------------------------------------------
    inline constexpr const char* kParentPinNoParentPid = "no-parent-pid";      // the OS named no parent
    inline constexpr const char* kParentPinParentGone = "parent-gone";         // the parent exited and nothing held its number
    inline constexpr const char* kParentPinUnreadable = "parent-unreadable";   // the number names a process this user cannot read
    inline constexpr const char* kParentPinYounger = "parent-younger";         // the number already names a younger process
    inline constexpr const char* kParentPinChanged = "parent-changed";         // the number changed hands between read and open
    inline constexpr const char* kParentPinPosix = "not-needed-on-posix";      // POSIX re-parents an orphan
    inline constexpr const char* kParentPinNotReported = "not-reported";       // a daemon too old to report this

    struct ParentPin
    {
        bool pinned = false;
        std::string reason; // empty when pinned, else one token: kParentPin* or `open-failed-<os error>`
        std::optional<long long> parent_pid;
        unsigned long long parent_created = 0; // the parent's start token, when it was read
    };

    // "parentPinned=yes" | "parentPinned=no reason=<token>" -- the one wording every surface uses.
    [[nodiscard]] std::string format_parent_pin(bool pinned, const std::string& reason);
    [[nodiscard]] std::string format_parent_pin(const ParentPin& pin);

    // The OS reads the pin needs, injectable so a test drives every outcome without a process.
    struct ParentPinOs
    {
        std::function<std::optional<long long>()> parent_pid;
        std::function<unsigned long long()> self_created;
        // The start token of whatever process object has that pid now (an exited, handle-held one too); nullopt = unreadable.
        std::function<std::optional<unsigned long long>(long long pid)> created_of;
        // false only when NO process object has that pid.
        std::function<bool(long long pid)> exists;
        // Opens (pid, created) and KEEPS the handle until this process ends. Empty = kept, else a reason token.
        std::function<std::string(long long pid, unsigned long long created)> open_and_keep;
    };
    [[nodiscard]] ParentPin take_parent_pin(const ParentPinOs& os);

    // Takes the pin for THIS process on the first call (Platform reads); every later call returns that same reading.
    // The handle is never closed. Call it first thing in a process that must outlive its parent.
    const ParentPin& pin_parent_process();

    // What an outside reader (kaarne doctor) sees of a pid number right now.
    struct PidHolder
    {
        enum class State
        {
            none,       // no process object has the number: it is free
            unreadable, // something has it that this user cannot read
            process,    // `created` is its start token
        };
        State state = State::none;
        unsigned long long created = 0;
        bool exited = false;  // an exited process object that open handles keep (never in a process-table snapshot)
        std::string image;    // basename; empty when it could not be read
    };
    [[nodiscard]] PidHolder read_pid_holder(long long pid);

    // The doctor's judgement of one daemon: `facts` as the daemon reported them (parent_pid, parent_pinned),
    // `daemon_created` its start token (0 = unreadable) and `holder` what has its parent pid number now.
    //   red  the number is held by a process younger than the daemon (named: image, pid, creation time)
    //   red  not pinned and the number is free; or pinned by its own word while the number is free
    //   ok   the number names a process no younger than the daemon (pinned, or the parent is still alive)
    //   ok   nothing can be judged (no parent pid, an unreadable holder), said in the detail
    struct ParentPinVerdict
    {
        bool ok = true;
        std::string detail;
        std::string fix; // set when !ok
    };
    [[nodiscard]] ParentPinVerdict parent_pin_verdict(
        const DaemonJobFacts& facts, long long daemon_pid, unsigned long long daemon_created, const PidHolder& holder);

    // "ok" | "refused" | "unknown" -- see the header comment for the rule.
    [[nodiscard]] std::string job_breakaway_word(const DaemonJobFacts& facts);

    // `job=<none|in-job limits=0x...> parentPid=N parentImage=name breakaway=ok|refused` -- the exact text appended to
    // the startup line. Unknown parts read `unknown`; no part ever contains a space. ` detachMode=...` and then
    // ` parentPinned=...` (format_parent_pin) follow when the facts carry them.
    [[nodiscard]] std::string format_job_fields(const DaemonJobFacts& facts);

    // Measures THIS process (Platform queries).
    [[nodiscard]] DaemonJobFacts probe_this_process_job();
    // Measured once per process, then cached (the answer cannot change for a running process).
    [[nodiscard]] const DaemonJobFacts& this_process_job_facts();

    using DaemonJobProbe = std::function<DaemonJobFacts()>;
    // format_job_fields(probe()); an empty probe means this_process_job_facts().
    [[nodiscard]] std::string startup_job_fields(const DaemonJobProbe& probe = {});

    // {"probed":bool,"inJob":bool,"limits":"0x2000"|null,"breakaway":"ok","parentPid":N|null,"parentImage":"x",
    //  "detachMode":"..."|null,"parentPinned":bool|null,"parentPinReason":"..."|null} -- GET /api/version `job`.
    [[nodiscard]] nlohmann::json daemon_job_json(const DaemonJobFacts& facts);
    [[nodiscard]] std::optional<DaemonJobFacts> daemon_job_from_json(const nlohmann::json& value);

    // The one-line warning `kaarne --detach` prints and a doctor line can reuse -- present
    // exactly when the daemon is in a job (probed) whose limits refuse breakaway. nullopt otherwise (incl. unknown).
    [[nodiscard]] std::optional<std::string> job_escape_warning(const DaemonJobFacts& facts);
} // namespace kaarne
