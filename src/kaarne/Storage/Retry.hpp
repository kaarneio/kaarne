// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include "kaarne/Storage/Database.hpp"

#include <chrono>
#include <random>
#include <thread>

namespace kaarne::Storage
{
    // A single bounded
    // retry-with-jitter helper for any write call site that might
    // transiently fail with SQLITE_BUSY/SQLITE_LOCKED under cross-
    // connection or cross-process contention (kaarned + kaarne-index, or
    // several dashboard processes, all touching the same on-disk file).
    // Deliberately its OWN header, not folded into Database.hpp — that
    // header is pulled in by nearly every Storage/*.cpp translation unit
    // (is_busy() alone lives there for exactly that reason), and this
    // template drags in <random>/<thread>/<chrono> that only the handful
    // of call sites that actually retry need to pay for (same
    // include-hygiene reasoning Error.hpp's own header comment gives for
    // keeping heavy dependencies out of a widely-included header).
    //
    // Generic over `Fn`'s return type via `decltype(fn())` so it works at
    // every call site's own std::expected<T, Error> shape completely
    // unchanged — append_transcript_event returns
    // std::expected<int64_t, Error>, most status-update sites return
    // std::expected<void, Error>, etc. `Fn` is taken by value (not a
    // forwarding reference) — every real caller is a small lambda closing
    // over its own arguments by reference, and lambdas are cheap to move,
    // so there is no reason to take on forwarding-reference plus
    // std::invoke_result_t's extra complexity for this.
    //
    // Retries ONLY when is_busy(result.error()) is true. Every other
    // failure (constraint violation, disk full, corrupt db, an unrelated
    // caller bug like an empty session_id) is returned to the caller on
    // the FIRST attempt, completely unchanged — retrying a real error
    // would just waste up to ~(max_attempts-1)*250ms confirming the same
    // failure again. transaction_test.cpp's own "is_busy: ... doesn't
    // false-positive on a constraint violation" case is what makes
    // trusting is_busy() here safe.
    //
    // Bounded at `max_attempts` (default 3: one initial call plus up to 2
    // retries) with a jittered 50-250ms sleep between attempts — long
    // enough to give another short-lived writer (a single
    // append_transcript_event, a single status UPDATE — everything this
    // helper is meant for is one or two statements wrapped in at most one
    // transaction, not a bulk import) a real chance to commit and release
    // the lock.
    //
    // IMPORTANT, honestly stated (the lock-boundary reasoning is not
    // glossed over):
    // every real connection in this codebase already runs with
    // `PRAGMA busy_timeout=5000` (Schema.cpp), which is SQLite's OWN
    // internal wait-and-retry — a single `fn()` call that hits contention
    // can therefore already block internally for up to 5000ms BEFORE ever
    // returning the SQLITE_BUSY this helper reacts to. This helper's own
    // retry is layered ON TOP of that, not a replacement for it, so the
    // true worst case when every attempt is still contended is closer to
    // `max_attempts * 5000ms` (~15s at the default) than the ~500ms this
    // helper's own sleeps alone would suggest — and every call site listed
    // in this task's own commit runs its whole request handler under
    // Server's single global dispatch_mutex_ (ApiRoutes.cpp's `authed`
    // wrapper, Server::dispatch for tool calls), so that worst case blocks
    // every OTHER concurrent request too, not just this one. This is a
    // deliberate, bounded (never unbounded/never a livelock) trade against
    // the alternative this whole task exists to fix — a write silently
    // vanishing on the very first BUSY with no retry at all — but it is a
    // real cost, only justified because genuine SQLITE_BUSY reaching this
    // helper at all means busy_timeout's own 5s already wasn't enough,
    // i.e. contention already severe/pathological, not the ordinary case.
    // The "Measure: server.log transcript-append-failed -> 0"
    // check is what confirms in practice whether this trade is
    // paying off; if it isn't, the fix is a SHORTER busy_timeout at the
    // connection level (so more contention surfaces here, where a bounded
    // 3x retry is cheap) rather than a shorter max_attempts here.
    //
    // Deliberately does NOT touch any transaction/lock boundary itself —
    // it only decides whether to call `fn` again; `fn` owns its own
    // Transaction::begin()/commit() (or plain Database::execute) exactly
    // as it would without this helper. That separation is why this is
    // safe where moving code across a lock boundary is not: each retry
    // attempt is a fresh, fully independent BEGIN...COMMIT (or single
    // statement), with no state shared between attempts other than the
    // arguments `fn` already closed over — unlike WorkStore.cpp's
    // update_goal (whose retry was reverted), there is nothing here whose
    // correctness depends on running atomically with something outside
    // this function.
    template <typename Fn>
    [[nodiscard]] auto retry_on_busy(Fn fn, int max_attempts = 3) -> decltype(fn())
    {
        auto result = fn();
        for (int attempt = 1; attempt < max_attempts && !result.has_value() && is_busy(result.error()); ++attempt)
        {
            // thread_local, not a fresh std::random_device-seeded engine
            // per call: std::random_device itself can be a slow syscall on
            // some platforms, and this path is only ever a handful of
            // calls per retry, not a hot loop — but no reason to pay that
            // cost every single retry attempt when one engine per thread
            // is just as good a jitter source.
            thread_local std::mt19937 rng{std::random_device{}()};
            std::uniform_int_distribution<int> jitter_ms(50, 250);
            std::this_thread::sleep_for(std::chrono::milliseconds(jitter_ms(rng)));
            result = fn();
        }
        return result;
    }
} // namespace kaarne::Storage
