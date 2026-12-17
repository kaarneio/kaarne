// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Platform/Environment.hpp"
#include "kaarne/Platform/win32/Environment.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>

#include <mutex>
#include <string_view>
#include <utility>

// Windows backend of Platform::Environment. This file OWNS the process's one environment
// snapshot; the code below moved here unchanged from Orchestrator/EnvironmentSnapshot.cpp
// which now forwards to it, so every child block AgentProcess::spawn builds and every name list
// Platform::startup_environment_names() returns come from the same single GetEnvironmentStringsW call.
//
// Why exactly once: GitDiscovery.cpp, Terminal.cpp and ProcessSupervisor.cpp each used to call
// SetEnvironmentVariableW right before their own spawn, and spawn() separately called GetEnvironmentStringsW --
// two threads doing that concurrently could interleave a SetEnvironmentVariableW-forced reallocation with a
// GetEnvironmentStringsW read of the SAME block and bake a torn PATH into a child's whole descendant tree. With
// the variable set once and the snapshot taken once, no second live GetEnvironmentStringsW call exists to race.

namespace kaarne::Platform
{
    namespace
    {
        // Process-wide, file-scope (not only a function-local static behind the once_flag): readers take the
        // same mutex to copy, so a reader never observes the vector mid-populate.
        std::mutex g_snapshot_mutex;
        std::vector<std::wstring> g_snapshot_entries;
        std::once_flag g_init_once;

        // Order matters: the NoDefaultCurrentDirectoryInExePath set happens FIRST, then the snapshot -- so the
        // snapshot carries that variable, exactly as every spawn observed it before the snapshot existed.
        void perform_one_time_initialization()
        {
            // With lpApplicationName == nullptr, CreateProcessW's legacy search for a bare
            // command name looks in lpCurrentDirectory BEFORE PATH, so a hostile working directory could shadow
            // the real executable. Checked by CreateProcessW in the CALLING process; idempotent.
            SetEnvironmentVariableW(L"NoDefaultCurrentDirectoryInExePath", L"1");

            LPWCH raw = GetEnvironmentStringsW();
            if (raw == nullptr)
            {
                // Never observed in practice: the snapshot stays empty and spawn() falls back to plain inheritance.
                return;
            }

            std::vector<std::wstring> entries;
            for (const wchar_t* entry = raw; *entry != L'\0';)
            {
                const std::size_t entry_len = wcslen(entry);
                entries.emplace_back(entry, entry_len);
                entry += entry_len + 1;
            }
            FreeEnvironmentStringsW(raw);

            std::lock_guard<std::mutex> lock(g_snapshot_mutex);
            g_snapshot_entries = std::move(entries);
        }

        [[nodiscard]] std::string to_utf8(std::wstring_view wide)
        {
            if (wide.empty())
            {
                return {};
            }
            const int bytes = WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), nullptr, 0, nullptr, nullptr);
            if (bytes <= 0)
            {
                return {};
            }
            std::string out(static_cast<std::size_t>(bytes), '\0');
            WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), out.data(), bytes, nullptr, nullptr);
            return out;
        }
    } // namespace

    EnvNameCase native_env_name_case()
    {
        return EnvNameCase::insensitive;
    }

    void ensure_startup_environment()
    {
        std::call_once(g_init_once, perform_one_time_initialization);
    }

    std::vector<EnvEntry> startup_environment()
    {
        std::vector<EnvEntry> entries;
        for (const std::wstring& raw : win32::startup_environment_wide())
        {
            // Split in UTF-16 at the first '=' after index 0 (parse_env_entry's rule), then convert each half.
            const std::size_t eq = raw.size() > 1 ? raw.find(L'=', 1) : std::wstring::npos;
            if (eq == std::wstring::npos)
            {
                continue;
            }
            const std::wstring_view view(raw);
            entries.push_back(EnvEntry{to_utf8(view.substr(0, eq)), to_utf8(view.substr(eq + 1))});
        }
        return entries;
    }

    namespace win32
    {
        std::vector<std::wstring> startup_environment_wide()
        {
            ensure_startup_environment();
            std::lock_guard<std::mutex> lock(g_snapshot_mutex);
            return g_snapshot_entries;
        }
    } // namespace win32
} // namespace kaarne::Platform
