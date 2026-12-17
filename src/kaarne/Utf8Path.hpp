// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include <filesystem>
#include <string>
#include <string_view>

namespace kaarne
{
    // On Windows, std::filesystem::path's narrow
    // constructor and path::string() both go through the native/ANSI
    // codepage, not UTF-8 — so a plain `std::filesystem::path(some_string)`
    // or `.string()` silently mangles anything outside that codepage
    // (mojibake DB paths, stored paths inconsistent with git's own UTF-8
    // output). The char8_t-based path constructor and path::u8string() are
    // both defined by the standard to always mean UTF-8, on every
    // platform, which is what actually closes the loop. On POSIX, UTF-8
    // already *is* the native encoding, so these are lossless passthroughs
    // there — safe to use unconditionally rather than #ifdef _WIN32-gating
    // every call site.
    //
    // Originally private to Discovery/GitDiscovery.cpp (item 3's own
    // narrow fix); promoted here so Mcp/ProjectRoot.cpp's
    // resolve_database_path (and its callers reconstructing a path from
    // that already-UTF-8 string) can share the same conversion instead of
    // re-mangling it a second time.
    [[nodiscard]] std::filesystem::path path_from_utf8(std::string_view utf8_bytes);
    [[nodiscard]] std::string utf8_string(const std::filesystem::path& p);
} // namespace kaarne
