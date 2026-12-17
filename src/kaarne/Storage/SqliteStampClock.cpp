// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Storage/SqliteStampClock.hpp"

#include <sqlite3.h>

#include <atomic>
#include <ctime>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <utility>

namespace kaarne::Storage
{
    namespace
    {
        constexpr std::int64_t kUnixEpochAsJulianMs = 210866760000000LL;

        std::atomic<bool> g_active{false};
        std::mutex g_mutex;                                      // guards g_clock and g_orig
        std::shared_ptr<const std::function<std::int64_t()>> g_clock;
        sqlite3_vfs* g_orig = nullptr;                           // the default VFS when the (current or last) guard was built

        [[nodiscard]] sqlite3_vfs* orig()
        {
            const std::lock_guard lock(g_mutex);
            return g_orig;
        }

        // ---- delegating methods: every one hands the call to the stock VFS, passing the stock VFS as `self` -----
        int w_open(sqlite3_vfs*, sqlite3_filename name, sqlite3_file* file, int flags, int* out_flags)
        {
            auto* o = orig();
            return o->xOpen(o, name, file, flags, out_flags);
        }
        int w_delete(sqlite3_vfs*, const char* name, int sync_dir)
        {
            auto* o = orig();
            return o->xDelete(o, name, sync_dir);
        }
        int w_access(sqlite3_vfs*, const char* name, int flags, int* out)
        {
            auto* o = orig();
            return o->xAccess(o, name, flags, out);
        }
        int w_full_pathname(sqlite3_vfs*, const char* name, int n, char* out)
        {
            auto* o = orig();
            return o->xFullPathname(o, name, n, out);
        }
        void* w_dl_open(sqlite3_vfs*, const char* name)
        {
            auto* o = orig();
            return o->xDlOpen(o, name);
        }
        void w_dl_error(sqlite3_vfs*, int n, char* msg)
        {
            auto* o = orig();
            o->xDlError(o, n, msg);
        }
        void (*w_dl_sym(sqlite3_vfs*, void* handle, const char* symbol))(void)
        {
            auto* o = orig();
            return o->xDlSym(o, handle, symbol);
        }
        void w_dl_close(sqlite3_vfs*, void* handle)
        {
            auto* o = orig();
            o->xDlClose(o, handle);
        }
        int w_randomness(sqlite3_vfs*, int n, char* out)
        {
            auto* o = orig();
            return o->xRandomness(o, n, out);
        }
        int w_sleep(sqlite3_vfs*, int micro)
        {
            auto* o = orig();
            return o->xSleep(o, micro);
        }
        int w_get_last_error(sqlite3_vfs*, int n, char* msg)
        {
            auto* o = orig();
            return o->xGetLastError(o, n, msg);
        }
        int w_set_system_call(sqlite3_vfs*, const char* name, sqlite3_syscall_ptr fn)
        {
            auto* o = orig();
            return o->xSetSystemCall ? o->xSetSystemCall(o, name, fn) : SQLITE_NOTFOUND;
        }
        sqlite3_syscall_ptr w_get_system_call(sqlite3_vfs*, const char* name)
        {
            auto* o = orig();
            return o->xGetSystemCall ? o->xGetSystemCall(o, name) : nullptr;
        }
        const char* w_next_system_call(sqlite3_vfs*, const char* name)
        {
            auto* o = orig();
            return o->xNextSystemCall ? o->xNextSystemCall(o, name) : nullptr;
        }

        // ---- the one override: the injected clock while a guard lives, the stock VFS's own clock otherwise ------
        int w_current_time_int64(sqlite3_vfs*, sqlite3_int64* out)
        {
            std::shared_ptr<const std::function<std::int64_t()>> clock;
            sqlite3_vfs* o = nullptr;
            {
                const std::lock_guard lock(g_mutex);
                clock = g_clock;
                o = g_orig;
            }
            if (clock)
            {
                *out = (*clock)() * 1000 + kUnixEpochAsJulianMs;
                return SQLITE_OK;
            }
            if (o->iVersion >= 2 && o->xCurrentTimeInt64 != nullptr)
            {
                return o->xCurrentTimeInt64(o, out);
            }
            double days = 0;
            const int rc = o->xCurrentTime(o, &days);
            *out = static_cast<sqlite3_int64>(days * 86400000.0);
            return rc;
        }
        int w_current_time(sqlite3_vfs*, double* out)
        {
            sqlite3_int64 ms = 0;
            const int rc = w_current_time_int64(nullptr, &ms);
            *out = static_cast<double>(ms) / 86400000.0;
            return rc;
        }

        sqlite3_vfs g_wrapper = {
            3,                 // iVersion
            0,                 // szOsFile (set from the stock VFS at registration)
            0,                 // mxPathname (ditto)
            nullptr,           // pNext
            kStampClockVfsName,
            nullptr,           // pAppData
            &w_open,
            &w_delete,
            &w_access,
            &w_full_pathname,
            &w_dl_open,
            &w_dl_error,
            &w_dl_sym,
            &w_dl_close,
            &w_randomness,
            &w_sleep,
            &w_current_time,
            &w_get_last_error,
            &w_current_time_int64,
            &w_set_system_call,
            &w_get_system_call,
            &w_next_system_call,
        };
    } // namespace

    ScopedStampClock::ScopedStampClock(std::function<std::int64_t()> unix_now)
    {
        bool expected = false;
        if (!g_active.compare_exchange_strong(expected, true))
        {
            throw std::logic_error("ScopedStampClock: a stamp clock is already active (the VFS swap is process-wide; one guard at a time)");
        }
        sqlite3_vfs* stock = sqlite3_vfs_find(nullptr);
        if (stock == nullptr || stock == &g_wrapper)
        {
            g_active.store(false);
            throw std::logic_error("ScopedStampClock: no stock default VFS to wrap");
        }
        {
            const std::lock_guard lock(g_mutex);
            g_orig = stock;
            g_clock = std::make_shared<const std::function<std::int64_t()>>(std::move(unix_now));
        }
        g_wrapper.szOsFile = stock->szOsFile;
        g_wrapper.mxPathname = stock->mxPathname;
        if (sqlite3_vfs_register(&g_wrapper, /*makeDflt=*/1) != SQLITE_OK)
        {
            {
                const std::lock_guard lock(g_mutex);
                g_clock.reset();
            }
            g_active.store(false);
            throw std::logic_error("ScopedStampClock: sqlite3_vfs_register failed");
        }
    }

    ScopedStampClock::ScopedStampClock(std::int64_t fixed_unix_seconds)
        : ScopedStampClock(std::function<std::int64_t()>([fixed_unix_seconds] { return fixed_unix_seconds; }))
    {
    }

    ScopedStampClock::~ScopedStampClock()
    {
        sqlite3_vfs* stock = nullptr;
        {
            const std::lock_guard lock(g_mutex);
            g_clock.reset(); // connections still bound to the wrapper now read the real clock
            stock = g_orig;
        }
        // Put the stock VFS back as the default (re-registering it moves it to the front of the list). The wrapper
        // stays registered: an open connection may still point at it.
        if (stock != nullptr && sqlite3_vfs_find(nullptr) == &g_wrapper)
        {
            (void)sqlite3_vfs_register(stock, /*makeDflt=*/1);
        }
        g_active.store(false);
    }

    std::int64_t stamp_unix_now()
    {
        std::shared_ptr<const std::function<std::int64_t()>> clock;
        {
            const std::lock_guard lock(g_mutex);
            clock = g_clock;
        }
        return clock ? (*clock)() : static_cast<std::int64_t>(std::time(nullptr));
    }

    bool ScopedStampClock::active()
    {
        return g_active.load();
    }
} // namespace kaarne::Storage
