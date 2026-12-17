// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// The delimiter-offset index of a spool. The host is FORMAT-AGNOSTIC: it never looks at
// what lies between two delimiters; the per-harness delimiter from the launch spec is the only knob. The index
// is the list of absolute offsets just AFTER each delimiter hit (= where the next record starts), so a client
// can only resume (READ) at a record boundary.
//
// File: <sessionId>.idx, little-endian u64 entries, appended as bytes arrive; rewritten (tmp + rename, never
// truncated in place) when an ACK drops entries below the spool's new base.

#include <cstdint>
#include <expected>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <vector>

namespace kaarne::AgentHost
{
    // Streaming scan for one delimiter (any byte string, length >= 1) across arbitrarily split chunks.
    // Hits are leftmost and non-overlapping ("aa" in "aaaa" hits twice, at 2 and 4); the d-1 byte tail of
    // each chunk is carried so a delimiter split across two chunks is found exactly once.
    class DelimiterScanner
    {
    public:
        explicit DelimiterScanner(std::string delimiter);
        // `chunk` starts at absolute offset `chunk_offset` (chunks must be fed contiguously). Appends the
        // absolute end offset of every hit to `hits`.
        void scan(std::string_view chunk, std::uint64_t chunk_offset, std::vector<std::uint64_t>& hits);
        [[nodiscard]] const std::string& delimiter() const { return delimiter_; }

    private:
        std::string delimiter_;
        std::string carry_;
        std::uint64_t next_allowed_ = 0; // a hit may not START before the end of the previous one
    };

    class SpoolIndex
    {
    public:
        // Creates a new, empty index file at `path`; fails when the file already exists.
        [[nodiscard]] static std::expected<SpoolIndex, std::string> create(const std::filesystem::path& path);

        SpoolIndex() = default;
        SpoolIndex(SpoolIndex&&) noexcept = default;
        SpoolIndex& operator=(SpoolIndex&&) noexcept = default;
        SpoolIndex(const SpoolIndex&) = delete;
        SpoolIndex& operator=(const SpoolIndex&) = delete;

        // Appends entries (each >= the last one) to memory and the file.
        [[nodiscard]] std::expected<void, std::string> append(const std::vector<std::uint64_t>& offsets);
        [[nodiscard]] bool contains(std::uint64_t offset) const;
        // Drops every entry < `base` and rewrites the file when anything was dropped. Returns the count dropped.
        [[nodiscard]] std::expected<std::size_t, std::string> drop_below(std::uint64_t base);
        [[nodiscard]] const std::vector<std::uint64_t>& entries() const { return entries_; }
        [[nodiscard]] const std::filesystem::path& path() const { return path_; }
        // Closes and deletes the file (best effort; false when it could not be removed).
        bool remove();
        void close();

        // The entries stored in an index file (tests, and the daemon's dead-host ingest later).
        [[nodiscard]] static std::expected<std::vector<std::uint64_t>, std::string> read_file(const std::filesystem::path& path);

    private:
        std::filesystem::path path_;
        std::ofstream file_;
        std::vector<std::uint64_t> entries_;
    };
} // namespace kaarne::AgentHost
