// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Mcp/StaleSessions.hpp"

#include "kaarne/Brand.hpp"
#include "kaarne/Hash.hpp"
#include "kaarne/Orchestrator/RootsConfig.hpp"
#include "kaarne/Orchestrator/Worktree.hpp"
#include "kaarne/Storage/LockTrace.hpp"
#include "kaarne/Storage/WorkStore.hpp"
#include "kaarne/Utf8Path.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <cmath>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <stop_token>
#include <system_error>
#include <thread>

namespace kaarne::Mcp::Stale
{
    namespace
    {
        constexpr std::chrono::seconds kRepoSnapshotTtl{30};
        constexpr std::chrono::seconds kGroupResolvedTtl{600};
        constexpr std::chrono::seconds kGroupUnresolvedTtl{60};
        constexpr std::chrono::seconds kSizeTtl{600};
        constexpr int kGitTimeoutMs = 20000;
        constexpr int kMaxGroupProbes = 3;
        constexpr std::size_t kMaxIdsPerQuery = 500;

        [[nodiscard]] bool is_finished(std::string_view status)
        {
            return status == "exited" || status == "killed";
        }

        [[nodiscard]] std::string iso_utc(std::string stored)
        {
            if (stored.size() >= 19 && stored[10] == ' ')
            {
                stored[10] = 'T';
            }
            if (!stored.empty() && stored.back() != 'Z')
            {
                stored += 'Z';
            }
            return stored;
        }

        [[nodiscard]] std::string iso_from_epoch(std::int64_t epoch)
        {
            const auto tp = std::chrono::sys_seconds{std::chrono::seconds{epoch}};
            const auto day = std::chrono::floor<std::chrono::days>(tp);
            const std::chrono::year_month_day ymd{day};
            const std::chrono::hh_mm_ss hms{tp - day};
            char buffer[32];
            std::snprintf(
                buffer, sizeof(buffer), "%04d-%02u-%02uT%02d:%02d:%02dZ", static_cast<int>(ymd.year()),
                static_cast<unsigned>(ymd.month()), static_cast<unsigned>(ymd.day()), static_cast<int>(hms.hours().count()),
                static_cast<int>(hms.minutes().count()), static_cast<int>(hms.seconds().count()));
            return buffer;
        }

        [[nodiscard]] std::string age_words(std::int64_t age_seconds)
        {
            const std::int64_t hours = age_seconds / 3600;
            if (hours < 72)
            {
                return std::to_string(hours) + "h";
            }
            return std::to_string(hours / 24) + "d";
        }

        // ---- git-backed held-branch caches ----------------------------------
        // The old shape -- one g_git_mutex held by a REQUEST thread around the
        // whole path loop, the snapshot stamped BEFORE its git ran and a
        // failure cached with that same stamp -- let a slow git expire the
        // snapshot inside one pass, so every later path and every queued
        // poll ran git again, and GET /api/agent-sessions handlers stuck for
        // minutes. Now ONE Refresher: a LEAF state mutex (held only to read
        // or update the maps and queues below -- never across git, the
        // filesystem or another lock), a condition variable callers wait on
        // with a deadline, and ONE worker thread that runs every git call of
        // this module, one item at a time (single-flight per group and per
        // repo: the queued / in_flight flags). Request threads never run git.
        constexpr std::chrono::milliseconds kDefaultSnapshotTtl{std::chrono::duration_cast<std::chrono::milliseconds>(kRepoSnapshotTtl)};
        constexpr std::chrono::milliseconds kDefaultFailureTtl{30000}; // a failed round is not retried for this long
        // The worker's own slow-io budgets: list_worktrees (run_git's 30 s
        // default) + for-each-ref (kGitTimeoutMs), and up to 1 + kMaxGroupProbes
        // rev-parse calls (30 s each) for a group -- plus slack.
        constexpr std::chrono::milliseconds kRepoRoundBudget{30000 + kGitTimeoutMs + 5000};
        constexpr std::chrono::milliseconds kGroupProbeBudget{30000 * (1 + kMaxGroupProbes) + 5000};

        struct RepoData
        {
            std::unordered_map<std::string, std::string> branch_by_path; // worktree_key -> branch ("" = detached)
            std::unordered_set<std::string> unmerged;                    // branch names not merged into HEAD
        };
        struct RepoState
        {
            std::filesystem::path root;
            std::optional<RepoData> good;                                   // the newest round that succeeded
            std::chrono::steady_clock::time_point good_at;                  // when that round's git had FINISHED
            std::optional<std::chrono::steady_clock::time_point> failed_at; // the newest failed round's end (a good one clears it)
            bool queued = false;
            bool in_flight = false;
        };
        struct GroupState
        {
            std::filesystem::path probe; // a worktree path of the group, the resolution starts there
            std::optional<std::filesystem::path> repo_root;
            std::chrono::steady_clock::time_point at;
            bool known = false; // resolved at least once (repo_root may still be nullopt: unresolvable)
            bool queued = false;
        };
        struct SizeEntry
        {
            Orchestrator::WorktreeDiskUsage usage;
            std::chrono::steady_clock::time_point at;
        };

        std::mutex g_size_mutex;
        std::unordered_map<std::string, SizeEntry> g_sizes;

        [[nodiscard]] std::optional<std::filesystem::path> try_repo_of(const std::filesystem::path& existing_dir)
        {
            const Orchestrator::ScopedGitLogLabel label("stale-sessions");
            const auto root = Orchestrator::resolve_canonical_repo_root(existing_dir);
            if (root.empty() || worktree_key(root) == worktree_key(existing_dir))
            {
                return std::nullopt; // not inside a linked worktree of some primary
            }
            return root;
        }

        // Refresher thread only (git): the primary checkout of the group
        // `worktree_path` lives in -- from the path itself, or else from up
        // to kMaxGroupProbes of its sibling directories.
        [[nodiscard]] std::optional<std::filesystem::path> resolve_group_repo(const std::filesystem::path& worktree_path)
        {
            const auto group = worktree_path.parent_path();
            const Storage::ScopedSlowIoSpan span(
                "stale-sessions refresher runs git (repo resolution) group=" + worktree_key(group), kGroupProbeBudget);
            std::optional<std::filesystem::path> resolved;
            std::error_code ec;
            if (std::filesystem::is_directory(worktree_path, ec))
            {
                resolved = try_repo_of(worktree_path);
            }
            if (!resolved)
            {
                int probes = 0;
                for (std::filesystem::directory_iterator it(group, ec), end; !ec && it != end && probes < kMaxGroupProbes; it.increment(ec))
                {
                    std::error_code entry_ec;
                    if (!it->is_directory(entry_ec) || Orchestrator::is_reparse_point(it->path()))
                    {
                        continue;
                    }
                    ++probes;
                    if ((resolved = try_repo_of(it->path())))
                    {
                        break;
                    }
                }
            }
            return resolved;
        }

        // Refresher thread only (git): one repo round, `worktree list` then
        // `for-each-ref --no-merged=HEAD`. nullopt = the round failed.
        [[nodiscard]] std::optional<RepoData> fetch_repo_data(const std::filesystem::path& repo_root)
        {
            const Storage::ScopedSlowIoSpan span(
                "stale-sessions refresher runs git (worktree list + for-each-ref) repo=" + worktree_key(repo_root), kRepoRoundBudget);
            const Orchestrator::ScopedGitLogLabel label("stale-sessions");
            auto listed = Orchestrator::list_worktrees(repo_root);
            if (!listed)
            {
                return std::nullopt;
            }
            auto unmerged = Orchestrator::run_git_bounded(
                repo_root, {"for-each-ref", "--no-merged=HEAD", "--format=%(refname:short)", "refs/heads/"}, kGitTimeoutMs);
            if (!unmerged || unmerged->first != 0)
            {
                return std::nullopt;
            }
            RepoData data;
            for (const auto& entry : *listed)
            {
                data.branch_by_path[worktree_key(entry.path)] = entry.branch;
            }
            std::string_view text = unmerged->second;
            while (!text.empty())
            {
                const auto eol = text.find('\n');
                std::string_view line = text.substr(0, eol);
                while (!line.empty() && (line.back() == '\r' || line.back() == ' '))
                {
                    line.remove_suffix(1);
                }
                if (!line.empty())
                {
                    data.unmerged.insert(std::string(line));
                }
                if (eol == std::string_view::npos)
                {
                    break;
                }
                text.remove_prefix(eol + 1);
            }
            return data;
        }

        class Refresher
        {
        public:
            Refresher()
            {
                // Function-local statics run_git and the span registry use are
                // completed BEFORE this one, so they are destroyed after
                // ~Refresher has joined the worker (reverse order at exit).
                (void)Orchestrator::git_spawn_counts();
                (void)Storage::slow_io_spans().snapshot();
            }
            ~Refresher()
            {
                stop_and_join();
            }
            Refresher(const Refresher&) = delete;
            Refresher& operator=(const Refresher&) = delete;

            // Everything below is guarded by `mutex` (a leaf).
            std::mutex mutex;
            std::condition_variable changed; // notified after every finished item (generation moves)
            std::uint64_t generation = 0;
            std::unordered_map<std::string, GroupState> groups; // keyed by worktree_key(group dir)
            std::unordered_map<std::string, RepoState> repos;   // keyed by worktree_key(repo root)
            std::deque<std::string> group_queue;
            std::deque<std::string> repo_queue;
            std::chrono::milliseconds snapshot_ttl = kDefaultSnapshotTtl;
            std::chrono::milliseconds failure_ttl = kDefaultFailureTtl;
            int owners = 0;

            [[nodiscard]] bool repo_needs_round(const RepoState& repo, std::chrono::steady_clock::time_point now) const
            {
                if (repo.queued || repo.in_flight)
                {
                    return false; // single-flight: already on its way
                }
                if (repo.failed_at && now - *repo.failed_at < failure_ttl)
                {
                    return false; // a failure is held, not retried at once
                }
                return !repo.good || now - repo.good_at >= snapshot_ttl;
            }

            // `mutex` held. Starts the worker when there is queued work and
            // none runs (and no stop is in progress).
            void ensure_worker()
            {
                if (worker_active_ || stopping_ || (group_queue.empty() && repo_queue.empty()))
                {
                    return;
                }
                if (worker_.joinable())
                {
                    // The previous worker's last step under `mutex` was
                    // worker_active_ = false; it only returns after that.
                    worker_.join();
                }
                worker_active_ = true;
                try
                {
                    worker_ = std::jthread([this](std::stop_token stop) { run(std::move(stop)); });
                }
                catch (const std::system_error&)
                {
                    worker_active_ = false;
                    unqueue_all(); // nobody would take them; a later caller queues them again
                }
            }

            // Stops the worker between two items and joins it. Safe to call
            // with no worker; a later caller may start a new one.
            void stop_and_join()
            {
                std::jthread worker;
                {
                    const std::lock_guard lock(mutex);
                    stopping_ = true;
                    worker = std::move(worker_);
                }
                if (worker.joinable())
                {
                    worker.request_stop();
                    worker.join();
                }
                {
                    const std::lock_guard lock(mutex);
                    stopping_ = false;
                    ++generation;
                }
                changed.notify_all();
            }

        private:
            void unqueue_all()
            {
                for (const auto& key : group_queue)
                {
                    groups[key].queued = false;
                }
                for (const auto& key : repo_queue)
                {
                    repos[key].queued = false;
                }
                group_queue.clear();
                repo_queue.clear();
            }

            void run(std::stop_token stop)
            {
                std::unique_lock lock(mutex);
                while (!stop.stop_requested())
                {
                    if (!group_queue.empty())
                    {
                        const std::string key = std::move(group_queue.front());
                        group_queue.pop_front();
                        const std::filesystem::path probe = groups[key].probe;
                        lock.unlock();
                        auto resolved = resolve_group_repo(probe);
                        const auto done = std::chrono::steady_clock::now();
                        lock.lock();
                        auto& group = groups[key];
                        group.repo_root = resolved;
                        group.at = done;
                        group.known = true;
                        group.queued = false;
                        if (resolved)
                        {
                            const auto repo_key = worktree_key(*resolved);
                            auto& repo = repos[repo_key];
                            if (repo.root.empty())
                            {
                                repo.root = *resolved;
                            }
                            if (repo_needs_round(repo, done))
                            {
                                repo.queued = true;
                                repo_queue.push_back(repo_key);
                            }
                        }
                    }
                    else if (!repo_queue.empty())
                    {
                        const std::string key = std::move(repo_queue.front());
                        repo_queue.pop_front();
                        std::filesystem::path root;
                        {
                            auto& repo = repos[key];
                            repo.queued = false;
                            repo.in_flight = true;
                            root = repo.root;
                        }
                        lock.unlock();
                        auto data = fetch_repo_data(root);
                        const auto done = std::chrono::steady_clock::now(); // the stamp is taken when git has finished
                        lock.lock();
                        auto& repo = repos[key];
                        repo.in_flight = false;
                        if (data)
                        {
                            repo.good = std::move(*data);
                            repo.good_at = done;
                            repo.failed_at.reset();
                        }
                        else
                        {
                            repo.failed_at = done; // the last good snapshot (if any) is kept
                        }
                    }
                    else
                    {
                        break; // idle: the thread ends; the next queued item starts a new one
                    }
                    ++generation;
                    changed.notify_all();
                }
                unqueue_all(); // what a stop left behind
                worker_active_ = false;
                ++generation;
                changed.notify_all();
            }

            std::jthread worker_;
            bool worker_active_ = false;
            bool stopping_ = false;
        };

        [[nodiscard]] Refresher& refresher()
        {
            static Refresher instance;
            return instance;
        }

        [[nodiscard]] Orchestrator::WorktreeDiskUsage measured_size(const std::filesystem::path& path, bool& measured, bool allow_walk)
        {
            const auto key = worktree_key(path);
            const auto now = std::chrono::steady_clock::now();
            {
                std::lock_guard lock(g_size_mutex);
                if (auto found = g_sizes.find(key); found != g_sizes.end() && now - found->second.at < kSizeTtl)
                {
                    measured = true;
                    return found->second.usage;
                }
            }
            if (!allow_walk)
            {
                measured = false;
                return {};
            }
            const auto usage = Orchestrator::worktree_disk_usage_split(path);
            {
                std::lock_guard lock(g_size_mutex);
                g_sizes[key] = SizeEntry{.usage = usage, .at = std::chrono::steady_clock::now()};
            }
            measured = true;
            return usage;
        }

        // Lexical: the root is resolved ONCE per call (central_worktrees_root()
        // reads env/config), never per row, and no per-row filesystem
        // canonicalisation on a board poll. The delete path re-checks with
        // resolves_under before it touches anything, and reap_one_worktree
        // (force=false) keeps any worktree whose HEAD is not merged anyway.
        struct ManagedCheck
        {
            std::string root_prefix = worktree_key(Orchestrator::central_worktrees_root()) + "/";

            [[nodiscard]] bool operator()(const std::string& working_dir) const
            {
                if (working_dir.empty())
                {
                    return false;
                }
                const auto path = path_from_utf8(working_dir);
                const auto key = worktree_key(path);
                return key.size() > root_prefix.size() && key.starts_with(root_prefix) &&
                    !Orchestrator::is_hardcoded_protected_build_dir_slug(utf8_string(path.filename()));
            }
        };

        [[nodiscard]] bool row_live_successor(const Storage::AgentSessionRow& row, const DbFacts& facts, const LiveSessions& live)
        {
            const auto found = facts.successor_of.find(row.session_id);
            return found != facts.successor_of.end() && (facts.running.contains(found->second) || live.contains(found->second));
        }

        [[nodiscard]] Verdict verdict_for(
            const Storage::AgentSessionRow& row, const DbFacts& facts, const LiveSessions& live, std::int64_t now, int hours,
            bool held_branch)
        {
            return evaluate_session_staleness(RuleInput{
                .status = row.status,
                .closed_at = row.closed_at,
                .now_epoch_seconds = now,
                .older_than_hours = hours,
                .held_branch = held_branch,
                .live_process = live.contains(row.session_id),
                .live_successor = row_live_successor(row, facts, live),
                .live_descendant = facts.has_running_below.contains(row.session_id),
            });
        }

    } // namespace

    std::string_view exclusion_key(Exclusion exclusion)
    {
        switch (exclusion)
        {
        case Exclusion::None:
            return "";
        case Exclusion::NotFinished:
            return "notFinished";
        case Exclusion::NoClosedAt:
            return "noClosedAt";
        case Exclusion::TooRecent:
            return "tooRecent";
        case Exclusion::HeldBranch:
            return "heldBranch";
        case Exclusion::LiveProcess:
            return "liveProcess";
        case Exclusion::LiveSuccessor:
            return "liveSuccessor";
        case Exclusion::LiveDescendant:
            return "liveDescendant";
        }
        return "";
    }

    std::optional<std::int64_t> parse_utc_timestamp(std::string_view text)
    {
        // YYYY-MM-DD[ T]HH:MM:SS[.fff][Z]
        if (text.size() < 19 || text[4] != '-' || text[7] != '-' || (text[10] != ' ' && text[10] != 'T') || text[13] != ':' ||
            text[16] != ':')
        {
            return std::nullopt;
        }
        const auto number = [&](std::size_t offset, std::size_t length) -> std::optional<int> {
            int value = 0;
            const auto* first = text.data() + offset;
            const auto result = std::from_chars(first, first + length, value);
            if (result.ec != std::errc{} || result.ptr != first + length)
            {
                return std::nullopt;
            }
            return value;
        };
        const auto year = number(0, 4);
        const auto month = number(5, 2);
        const auto day = number(8, 2);
        const auto hour = number(11, 2);
        const auto minute = number(14, 2);
        const auto second = number(17, 2);
        if (!year || !month || !day || !hour || !minute || !second || *hour > 23 || *minute > 59 || *second > 60)
        {
            return std::nullopt;
        }
        const std::chrono::year_month_day ymd{
            std::chrono::year{*year}, std::chrono::month{static_cast<unsigned>(*month)}, std::chrono::day{static_cast<unsigned>(*day)}};
        if (!ymd.ok())
        {
            return std::nullopt;
        }
        const auto tp = std::chrono::sys_days{ymd} + std::chrono::hours{*hour} + std::chrono::minutes{*minute} + std::chrono::seconds{*second};
        return std::chrono::duration_cast<std::chrono::seconds>(tp.time_since_epoch()).count();
    }

    Verdict evaluate_session_staleness(const RuleInput& input)
    {
        Verdict verdict;
        if (!is_finished(input.status))
        {
            verdict.exclusion = Exclusion::NotFinished;
            return verdict;
        }
        const auto closed = parse_utc_timestamp(input.closed_at);
        if (!closed)
        {
            verdict.exclusion = Exclusion::NoClosedAt;
            return verdict;
        }
        verdict.age_seconds = std::max<std::int64_t>(0, input.now_epoch_seconds - *closed);
        const std::int64_t threshold = static_cast<std::int64_t>(std::max(0, input.older_than_hours)) * 3600;
        if (verdict.age_seconds < threshold)
        {
            verdict.exclusion = Exclusion::TooRecent;
            return verdict;
        }
        if (input.held_branch)
        {
            verdict.exclusion = Exclusion::HeldBranch;
            return verdict;
        }
        if (input.live_process)
        {
            verdict.exclusion = Exclusion::LiveProcess;
            return verdict;
        }
        if (input.live_successor)
        {
            verdict.exclusion = Exclusion::LiveSuccessor;
            return verdict;
        }
        if (input.live_descendant)
        {
            verdict.exclusion = Exclusion::LiveDescendant;
            return verdict;
        }
        verdict.stale = true;
        verdict.exclusion = Exclusion::None;
        verdict.reason = std::string(input.status) + " " + age_words(verdict.age_seconds) + " ago";
        return verdict;
    }

    int default_stale_after_hours()
    {
        static const int hours = [] {
            const auto setting = Orchestrator::resolve_session_reap_after_hours();
            return setting.hours > 0 ? setting.hours : Orchestrator::kDefaultSessionReapAfterHours;
        }();
        return hours;
    }

    std::int64_t now_epoch_seconds()
    {
        return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    }

    std::expected<DbFacts, Error> load_stale_db_facts(Storage::Database& db)
    {
        // The three queries moved
        // unchanged into Storage::load_stale_session_facts (AgentSessionStore).
        auto loaded = Storage::load_stale_session_facts(db);
        if (!loaded)
        {
            return std::unexpected(loaded.error());
        }
        DbFacts facts;
        facts.running = std::move(loaded->running);
        facts.has_running_below = std::move(loaded->has_running_below);
        facts.successor_of = std::move(loaded->successor_of);
        return facts;
    }

    std::string worktree_key(const std::filesystem::path& path)
    {
        std::string text = utf8_string(path.lexically_normal());
        std::replace(text.begin(), text.end(), '\\', '/');
        while (text.size() > 1 && text.back() == '/')
        {
            text.pop_back();
        }
#ifdef _WIN32
        for (char& c : text)
        {
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        }
#endif
        return text;
    }

    bool is_managed_worktree(const std::string& working_dir)
    {
        return ManagedCheck{}(working_dir);
    }

    WorktreeFactsMap resolve_stale_worktree_facts(const std::vector<std::filesystem::path>& worktree_paths, const ResolveOptions& options)
    {
        WorktreeFactsMap out;
        if (worktree_paths.empty())
        {
            return out;
        }
        // The per-path facts that need no git, once, before any lock.
        struct Item
        {
            std::filesystem::path path;
            std::string key;
            std::string group_key;
            bool exists = false;
            std::string derived_branch;
            std::string candidate_branch; // the leaf under the branch prefix
        };
        std::vector<Item> items;
        items.reserve(worktree_paths.size());
        {
            std::unordered_set<std::string> seen;
            for (const auto& path : worktree_paths)
            {
                auto key = worktree_key(path);
                if (!seen.insert(key).second)
                {
                    continue;
                }
                std::error_code ec;
                const bool exists = std::filesystem::is_directory(path, ec);
                const std::string leaf = utf8_string(path.filename());
                items.push_back(Item{
                    .path = path,
                    .key = std::move(key),
                    .group_key = worktree_key(path.parent_path()),
                    .exists = exists,
                    .derived_branch = Orchestrator::worktree_branch_name(leaf),
                    .candidate_branch = std::string(Brand::kBranchPrefix) + leaf,
                });
            }
        }

        auto& state = refresher();
        const auto deadline = std::chrono::steady_clock::now() + options.wait;
        // Declared before the lock, so it ends after the lock is released.
        std::optional<Storage::ScopedSlowIoSpan> wait_span;
        std::unique_lock lock(state.mutex);
        for (;;)
        {
            // ONE read of the cache for the whole list: every path of a repo
            // sees the same snapshot, and a repo is queued at most once.
            const auto now = std::chrono::steady_clock::now();
            bool waiting_for_refresher = false;
            out.clear();
            for (const auto& item : items)
            {
                auto& group = state.groups[item.group_key];
                const auto group_ttl = group.repo_root ? kGroupResolvedTtl : kGroupUnresolvedTtl;
                if (!group.queued && (!group.known || now - group.at >= group_ttl))
                {
                    group.queued = true;
                    group.probe = item.path;
                    state.group_queue.push_back(item.group_key);
                }
                const RepoData* data = nullptr;
                if (!group.known)
                {
                    waiting_for_refresher = true;
                }
                else if (group.repo_root)
                {
                    const auto repo_key = worktree_key(*group.repo_root);
                    auto& repo = state.repos[repo_key];
                    if (repo.root.empty())
                    {
                        repo.root = *group.repo_root;
                    }
                    if (state.repo_needs_round(repo, now))
                    {
                        repo.queued = true;
                        state.repo_queue.push_back(repo_key);
                    }
                    const bool fresh = repo.good && now - repo.good_at < state.snapshot_ttl;
                    if (repo.good && (fresh || options.freshness == Freshness::Poll))
                    {
                        data = &*repo.good;
                    }
                    else if (repo.queued || repo.in_flight)
                    {
                        waiting_for_refresher = true;
                    }
                }
                WorktreeFacts facts;
                facts.path = item.path;
                facts.exists = item.exists;
                facts.branch = item.derived_branch;
                if (data == nullptr)
                {
                    facts.held = facts.exists; // unknown / unverifiable but on disk: keep it
                }
                else
                {
                    if (auto listed = data->branch_by_path.find(item.key); listed != data->branch_by_path.end())
                    {
                        facts.branch = listed->second;
                    }
                    else
                    {
                        // Not listed (the checkout is gone): the leaf's branch under the branch prefix counts when it holds
                        // unmerged work.
                        if (data->unmerged.contains(item.candidate_branch))
                        {
                            facts.branch = item.candidate_branch;
                        }
                    }
                    // An empty branch is a detached HEAD on disk: its commits cannot be checked cheaply.
                    facts.held = facts.branch.empty() ? facts.exists : data->unmerged.contains(facts.branch);
                }
                out.emplace(item.key, std::move(facts));
            }
            state.ensure_worker();
            if (!waiting_for_refresher || now >= deadline)
            {
                break;
            }
            if (!wait_span)
            {
                // The slow-io label says what this thread
                // does -- it waits (bounded) for the refresher; git runs on
                // the refresher's own span.
                lock.unlock();
                wait_span.emplace(
                    "stale-sessions waits for the refresher (no git, no git mutex on this thread) paths=" + std::to_string(items.size()),
                    options.wait);
                lock.lock();
                continue; // re-read: the refresher may have moved meanwhile
            }
            const auto seen_generation = state.generation;
            state.changed.wait_until(lock, deadline, [&] { return state.generation != seen_generation; });
        }
        return out;
    }

    RefresherOwner::RefresherOwner()
    {
        auto& state = refresher();
        const std::lock_guard lock(state.mutex);
        ++state.owners;
    }

    RefresherOwner::~RefresherOwner()
    {
        auto& state = refresher();
        bool last = false;
        {
            const std::lock_guard lock(state.mutex);
            last = --state.owners == 0;
        }
        if (last)
        {
            state.stop_and_join();
        }
    }

    void clear_stale_caches_for_test()
    {
        auto& state = refresher();
        state.stop_and_join();
        {
            const std::lock_guard lock(state.mutex);
            state.groups.clear();
            state.repos.clear();
            state.group_queue.clear();
            state.repo_queue.clear();
            state.snapshot_ttl = kDefaultSnapshotTtl;
            state.failure_ttl = kDefaultFailureTtl;
            ++state.generation;
        }
        std::lock_guard lock(g_size_mutex);
        g_sizes.clear();
    }

    void set_stale_ttls_for_test(std::chrono::milliseconds snapshot_ttl, std::chrono::milliseconds failure_ttl)
    {
        auto& state = refresher();
        const std::lock_guard lock(state.mutex);
        state.snapshot_ttl = snapshot_ttl;
        state.failure_ttl = failure_ttl;
    }

    std::vector<std::filesystem::path> held_check_paths(
        const std::vector<Storage::AgentSessionRow>& rows, const DbFacts& facts, const LiveSessions& live, std::int64_t now,
        int older_than_hours)
    {
        std::vector<std::filesystem::path> paths;
        std::unordered_set<std::string> seen;
        const ManagedCheck managed;
        for (const auto& row : rows)
        {
            if (!is_finished(row.status) || !verdict_for(row, facts, live, now, older_than_hours, false).stale ||
                !managed(row.working_dir))
            {
                continue;
            }
            auto path = path_from_utf8(row.working_dir);
            if (seen.insert(worktree_key(path)).second)
            {
                paths.push_back(std::move(path));
            }
        }
        return paths;
    }

    VerdictMap evaluate_rows(
        const std::vector<Storage::AgentSessionRow>& rows, const DbFacts& facts, const LiveSessions& live, std::int64_t now,
        int older_than_hours, const WorktreeFactsMap& worktrees)
    {
        VerdictMap out;
        out.reserve(rows.size());
        const ManagedCheck managed;
        for (const auto& row : rows)
        {
            // Every other check first: a row that is not stale for another
            // reason keeps THAT reason (git was never asked about it).
            auto verdict = verdict_for(row, facts, live, now, older_than_hours, false);
            if (verdict.stale && managed(row.working_dir))
            {
                const auto found = worktrees.find(worktree_key(path_from_utf8(row.working_dir)));
                if (found == worktrees.end() || found->second.held)
                {
                    verdict = verdict_for(row, facts, live, now, older_than_hours, true);
                }
            }
            out.emplace(row.session_id, std::move(verdict));
        }
        return out;
    }

    std::expected<VerdictMap, Error> compute_verdicts(
        Storage::Database& db, const std::vector<Storage::AgentSessionRow>& rows, const LiveSessions& live, std::int64_t now,
        int older_than_hours, const GitPhase& run_git_unlocked)
    {
        auto facts = load_stale_db_facts(db);
        if (!facts)
        {
            return std::unexpected(facts.error());
        }
        const auto paths = held_check_paths(rows, *facts, live, now, older_than_hours);
        WorktreeFactsMap worktrees;
        if (!paths.empty())
        {
            worktrees = run_git_unlocked ? run_git_unlocked(paths) : resolve_stale_worktree_facts(paths);
        }
        return evaluate_rows(rows, *facts, live, now, older_than_hours, worktrees);
    }

    void apply_stale_fields(nlohmann::json& row_json, const VerdictMap& verdicts, const std::string& session_id, bool always)
    {
        const auto found = verdicts.find(session_id);
        const bool stale = found != verdicts.end() && found->second.stale;
        if (!stale && !always)
        {
            return;
        }
        row_json["stale"] = stale;
        row_json["staleReason"] = stale ? nlohmann::json(found->second.reason) : nlohmann::json(nullptr);
    }

    std::expected<StaleScan, Error> scan_for_stale(
        Storage::Database& db, const std::optional<std::vector<std::int64_t>>& workspace_ids,
        const std::optional<std::vector<std::string>>& only_ids)
    {
        StaleScan scan;
        auto rows = Storage::list_agent_sessions_for_workspaces(db, std::nullopt, Storage::AgentSessionFilter{.include_quick = true});
        if (!rows)
        {
            return std::unexpected(rows.error());
        }
        scan.all_rows = std::move(*rows);
        std::unordered_map<std::string, std::size_t> index_of;
        index_of.reserve(scan.all_rows.size());
        for (std::size_t i = 0; i < scan.all_rows.size(); ++i)
        {
            index_of.emplace(scan.all_rows[i].session_id, i);
        }
        const auto in_workspaces = [&](const Storage::AgentSessionRow& row) {
            return !workspace_ids ||
                std::find(workspace_ids->begin(), workspace_ids->end(), row.workspace_id) != workspace_ids->end();
        };
        if (only_ids)
        {
            scan.ids_mode = true;
            std::unordered_set<std::string> seen;
            for (const auto& id : *only_ids)
            {
                if (!seen.insert(id).second)
                {
                    continue;
                }
                const auto found = index_of.find(id);
                if (found == index_of.end() || !in_workspaces(scan.all_rows[found->second]))
                {
                    scan.missing_ids.push_back(id);
                    continue;
                }
                scan.in_scope.push_back(found->second);
            }
        }
        else
        {
            for (std::size_t i = 0; i < scan.all_rows.size(); ++i)
            {
                if (in_workspaces(scan.all_rows[i]))
                {
                    scan.in_scope.push_back(i);
                }
            }
        }

        auto facts = load_stale_db_facts(db);
        if (!facts)
        {
            return std::unexpected(facts.error());
        }
        scan.facts = std::move(*facts);

        // origin {kind,id} and spawnedBy of the in-scope finished rows --
        // one query per kMaxIdsPerQuery chunk, never one per row.
        std::vector<std::string> ids;
        for (const auto index : scan.in_scope)
        {
            if (is_finished(scan.all_rows[index].status))
            {
                ids.push_back(scan.all_rows[index].session_id);
            }
        }
        for (std::size_t offset = 0; offset < ids.size(); offset += kMaxIdsPerQuery)
        {
            const std::size_t end = std::min(offset + kMaxIdsPerQuery, ids.size());
            // The chunk's work_link
            // read lives in WorkStore; rows come back in its ORDER BY rowid.
            auto spawn_links = Storage::list_session_spawn_links(db, std::span<const std::string>(ids).subspan(offset, end - offset));
            if (!spawn_links)
            {
                return std::unexpected(spawn_links.error());
            }
            for (const auto& row : *spawn_links)
            {
                auto& links = scan.links[row.target_id];
                const std::string owner_kind = row.owner_kind;
                const std::string owner_id = row.owner_id;
                const std::string relation = row.relation;
                if (relation == "spawned" && !links.origin_kind)
                {
                    links.origin_kind = owner_kind;
                    links.origin_id = owner_id;
                }
                else if (relation == "spawned_by" && owner_kind == "session" && !links.spawned_by)
                {
                    links.spawned_by = owner_id;
                }
            }
        }
        return scan;
    }

    bool is_evidence_path(const std::filesystem::path& path)
    {
        return Orchestrator::resolves_under(Orchestrator::build_root() / "evidence", path) ||
            worktree_key(path) == worktree_key(Orchestrator::build_root() / "evidence");
    }

    StalePlan plan_stale(const StaleScan& scan, const LiveSessions& live, const PlanOptions& options)
    {
        StalePlan plan;
        plan.older_than_hours = options.older_than_hours;
        const ManagedCheck managed;
        std::vector<Storage::AgentSessionRow> scoped;
        scoped.reserve(scan.in_scope.size());
        for (const auto index : scan.in_scope)
        {
            scoped.push_back(scan.all_rows[index]);
        }
        const auto paths = held_check_paths(scoped, scan.facts, live, options.now, options.older_than_hours);
        // A purge / its listing decides on a snapshot within the 30 s TTL (or unknown = held).
        const auto worktrees = resolve_stale_worktree_facts(paths, fresh_resolve_options());
        const auto verdicts = evaluate_rows(scoped, scan.facts, live, options.now, options.older_than_hours, worktrees);

        for (const auto& id : scan.missing_ids)
        {
            plan.refused.emplace_back(id, "not-found");
        }
        std::unordered_set<std::string> purge_ids;
        for (const auto index : scan.in_scope)
        {
            const auto& row = scan.all_rows[index];
            const auto& verdict = verdicts.at(row.session_id);
            if (!verdict.stale)
            {
                if (scan.ids_mode)
                {
                    plan.refused.emplace_back(row.session_id, std::string(exclusion_key(verdict.exclusion)));
                }
                switch (verdict.exclusion)
                {
                case Exclusion::HeldBranch:
                case Exclusion::LiveProcess:
                case Exclusion::LiveSuccessor:
                case Exclusion::LiveDescendant:
                    plan.excluded_ids[std::string(exclusion_key(verdict.exclusion))].push_back(row.session_id);
                    break;
                default:
                    break;
                }
                continue;
            }
            PlanItem item;
            item.row = &row;
            item.verdict = verdict;
            if (managed(row.working_dir))
            {
                const auto found = worktrees.find(worktree_key(path_from_utf8(row.working_dir)));
                if (found != worktrees.end())
                {
                    item.worktree = found->second;
                }
            }
            purge_ids.insert(row.session_id);
            plan.stale.push_back(std::move(item));
        }
        std::sort(plan.stale.begin(), plan.stale.end(), [](const PlanItem& a, const PlanItem& b) {
            if (a.row->closed_at != b.row->closed_at)
            {
                return a.row->closed_at < b.row->closed_at;
            }
            return a.row->session_id < b.row->session_id;
        });

        // Which worktrees the delete path would actually reap: the same two
        // blockers purge_one_session applies -- a RUNNING row sharing the
        // directory, or a surviving (not purged) member of a purged row's
        // own rotation lineage sharing it.
        std::unordered_map<std::string, std::vector<const Storage::AgentSessionRow*>> rows_by_dir;
        for (const auto& row : scan.all_rows)
        {
            if (!row.working_dir.empty())
            {
                rows_by_dir[worktree_key(path_from_utf8(row.working_dir))].push_back(&row);
            }
        }
        const auto started = std::chrono::steady_clock::now();
        std::unordered_set<std::string> listed;
        for (auto& item : plan.stale)
        {
            if (!item.worktree)
            {
                continue;
            }
            const auto key = worktree_key(item.worktree->path);
            if (item.worktree->exists && options.measure_sizes)
            {
                bool measured = false;
                const bool allow_walk = std::chrono::steady_clock::now() - started < options.size_budget;
                const auto usage = measured_size(item.worktree->path, measured, allow_walk);
                if (measured)
                {
                    item.checkout_bytes = usage.checkout_bytes;
                    item.build_bytes = usage.build_bytes;
                }
                else
                {
                    plan.sizes_complete = false;
                }
            }
            else if (item.worktree->exists)
            {
                plan.sizes_complete = false;
            }
            {
                std::error_code ec;
                const auto build_dir = Orchestrator::worktree_build_dir(item.worktree->path);
                if (std::filesystem::is_directory(build_dir, ec) && !is_evidence_path(build_dir))
                {
                    item.build_dir = build_dir;
                }
            }
            if (listed.contains(key))
            {
                continue;
            }
            bool blocked = false;
            std::unordered_set<std::string> purged_lineages;
            for (const auto* sibling : rows_by_dir[key])
            {
                if (purge_ids.contains(sibling->session_id) && sibling->lineage_id)
                {
                    purged_lineages.insert(*sibling->lineage_id);
                }
            }
            for (const auto* sibling : rows_by_dir[key])
            {
                if (purge_ids.contains(sibling->session_id))
                {
                    continue;
                }
                if (Storage::agent_session_status_is_open(sibling->status) || (sibling->lineage_id && purged_lineages.contains(*sibling->lineage_id)))
                {
                    blocked = true;
                    break;
                }
            }
            if (blocked || is_evidence_path(item.worktree->path))
            {
                continue;
            }
            listed.insert(key);
            if (item.worktree->exists)
            {
                plan.worktrees.push_back(item.worktree->path);
                plan.checkout_bytes += item.checkout_bytes.value_or(0);
            }
            if (item.build_dir)
            {
                plan.build_dirs.push_back(*item.build_dir);
                plan.build_bytes += item.build_bytes.value_or(0);
            }
        }
        plan.fingerprint = stale_fingerprint(plan.stale, options.older_than_hours);
        return plan;
    }

    std::string stale_fingerprint(const std::vector<PlanItem>& items, int older_than_hours)
    {
        std::vector<const PlanItem*> sorted;
        sorted.reserve(items.size());
        for (const auto& item : items)
        {
            sorted.push_back(&item);
        }
        std::sort(sorted.begin(), sorted.end(), [](const PlanItem* a, const PlanItem* b) { return a->row->session_id < b->row->session_id; });
        std::string material = "stale-v1|" + std::to_string(older_than_hours) + "\n";
        for (const auto* item : sorted)
        {
            material += item->row->session_id + "|" + item->row->status + "|" + item->row->closed_at + "|" + item->row->working_dir + "|" +
                (item->worktree ? (std::string(item->worktree->exists ? "exists" : "gone") + (item->worktree->held ? ":held" : ":free"))
                                : std::string("none")) +
                "\n";
        }
        return sha256_hex(material);
    }

    nlohmann::json plan_item_json(const PlanItem& item, const StaleScan& scan)
    {
        const auto& row = *item.row;
        nlohmann::json out = nlohmann::json::object();
        out["sessionId"] = row.session_id;
        out["title"] = row.title.empty() ? nlohmann::json(nullptr) : nlohmann::json(row.title);
        out["role"] = row.role.empty() ? nlohmann::json(nullptr) : nlohmann::json(row.role);
        out["status"] = row.status;
        out["origin"] = nullptr;
        out["spawnedBy"] = nullptr;
        if (auto links = scan.links.find(row.session_id); links != scan.links.end())
        {
            if (links->second.origin_kind)
            {
                out["origin"] = nlohmann::json{{"kind", *links->second.origin_kind}, {"id", *links->second.origin_id}};
            }
            if (links->second.spawned_by)
            {
                out["spawnedBy"] = *links->second.spawned_by;
            }
        }
        out["lineageId"] = row.lineage_id ? nlohmann::json(*row.lineage_id) : nlohmann::json(nullptr);
        out["closedAt"] = row.closed_at.empty() ? nlohmann::json(nullptr) : nlohmann::json(iso_utc(row.closed_at));
        out["ageHours"] = item.verdict.age_seconds < 0 ? nlohmann::json(nullptr)
                                                       : nlohmann::json(std::round(static_cast<double>(item.verdict.age_seconds) / 360.0) / 10.0);
        out["staleReason"] = item.verdict.stale ? nlohmann::json(item.verdict.reason) : nlohmann::json(nullptr);
        if (item.worktree)
        {
            out["worktree"] = nlohmann::json{
                {"path", utf8_string(item.worktree->path)},
                {"branch", item.worktree->branch.empty() ? nlohmann::json(nullptr) : nlohmann::json(item.worktree->branch)},
                {"exists", item.worktree->exists},
                {"checkoutBytes", item.checkout_bytes ? nlohmann::json(*item.checkout_bytes) : nlohmann::json(nullptr)},
            };
        }
        else
        {
            out["worktree"] = nullptr;
        }
        if (item.build_dir)
        {
            out["buildDir"] = nlohmann::json{
                {"path", utf8_string(*item.build_dir)},
                {"bytes", item.build_bytes ? nlohmann::json(*item.build_bytes) : nlohmann::json(nullptr)},
            };
        }
        else
        {
            out["buildDir"] = nullptr;
        }
        return out;
    }

    nlohmann::json stale_listing_json(const StalePlan& plan, const StaleScan& scan, std::int64_t now)
    {
        nlohmann::json sessions = nlohmann::json::array();
        for (const auto& item : plan.stale)
        {
            sessions.push_back(plan_item_json(item, scan));
        }
        nlohmann::json excluded = nlohmann::json::object();
        nlohmann::json excluded_ids = nlohmann::json::object();
        for (const auto exclusion : {Exclusion::HeldBranch, Exclusion::LiveProcess, Exclusion::LiveSuccessor, Exclusion::LiveDescendant})
        {
            const std::string key(exclusion_key(exclusion));
            const auto found = plan.excluded_ids.find(key);
            const auto ids = found == plan.excluded_ids.end() ? std::vector<std::string>{} : found->second;
            excluded[key] = ids.size();
            excluded_ids[key] = ids;
        }
        return nlohmann::json{
            {"olderThanHours", plan.older_than_hours},
            {"generatedAt", iso_from_epoch(now)},
            {"count", plan.stale.size()},
            {"totals",
             {{"rows", plan.stale.size()},
              {"worktrees", plan.worktrees.size()},
              {"buildDirs", plan.build_dirs.size()},
              {"buildBytes", plan.build_bytes},
              {"checkoutBytes", plan.checkout_bytes},
              {"sizesComplete", plan.sizes_complete}}},
            {"sessions", std::move(sessions)},
            {"excluded", std::move(excluded)},
            {"excludedIds", std::move(excluded_ids)},
        };
    }
} // namespace kaarne::Mcp::Stale
