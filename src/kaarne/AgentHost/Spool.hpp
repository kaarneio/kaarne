// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// The on-disk spool of one output stream of the harness child: raw bytes, never interpreted.
//
//   <dir>/<sessionId>.<base>.<ext>   segment: bytes [base, base+size), append-only, size <= segment_bytes;
//                                    <base> = 16 zero-padded hex digits, so a directory sort is offset order
//   <dir>/<index file>               SpoolIndex: LE u64 offsets just after each delimiter hit
//
// Offsets are absolute and never reused: `end()` only grows. ACK(n) moves `acked()` (clamped to end) and
// deletes every segment whose end <= acked -- the active one too, in which case the next append starts a fresh
// segment at the current end -- then drops index entries below the new base. Truncation therefore happens at
// segment granularity, never inside a segment.
//
// Not thread-safe: the host's single server lock serialises every call.

#include "kaarne/AgentHost/SpoolIndex.hpp"

#include <cstdint>
#include <expected>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace kaarne::AgentHost
{
    inline constexpr std::uint64_t kSpoolSegmentBytes = 16ull * 1024 * 1024;
    inline constexpr std::uint64_t kDefaultSpoolCapBytes = 256ull * 1024 * 1024;

    struct SpoolOptions
    {
        std::filesystem::path dir;
        std::string session_id;
        std::string segment_ext = "out";     // "out" (stdout) or "err" (separate stderr)
        std::string index_file_name;         // e.g. "<sessionId>.idx"
        std::uint64_t segment_bytes = kSpoolSegmentBytes;
        std::string delimiter = "\n";
    };

    class Spool
    {
    public:
        // A new, empty spool. Fails when any file of this spool (a segment with this session id and extension,
        // or the index file) already exists -- a spool is never overwritten and never silently dropped.
        [[nodiscard]] static std::expected<std::unique_ptr<Spool>, std::string> create(SpoolOptions options);

        ~Spool();
        Spool(const Spool&) = delete;
        Spool& operator=(const Spool&) = delete;

        // Appends raw bytes (any content), rolling segments at segment_bytes, and indexes delimiter hits.
        [[nodiscard]] std::expected<void, std::string> append(std::string_view bytes);

        [[nodiscard]] std::uint64_t base() const;     // offset of the oldest retained byte (== end when empty)
        [[nodiscard]] std::uint64_t end() const { return end_; }
        [[nodiscard]] std::uint64_t acked() const { return acked_; }
        [[nodiscard]] std::uint64_t unacked() const { return end_ - acked_; }

        // A READ may start at 0 (only while nothing has been truncated), at an index entry >= base, or at end.
        [[nodiscard]] bool valid_read_offset(std::uint64_t offset) const;

        // Up to `max_bytes` bytes starting at `offset` (base <= offset <= end); empty at end.
        [[nodiscard]] std::expected<std::string, std::string> read(std::uint64_t offset, std::size_t max_bytes) const;

        struct AckResult
        {
            std::uint64_t acked = 0;
            std::size_t segments_deleted = 0;
            std::size_t index_entries_dropped = 0;
            std::string warning; // a file that could not be removed / an index rewrite problem; empty when clean
        };
        // Retention hint: bytes below `offset` are safe elsewhere. Never moves acked backwards.
        [[nodiscard]] AckResult ack(std::uint64_t offset);

        // Deletes every file of this spool (segments + index). Returns false when something could not be removed.
        bool remove_all();

        [[nodiscard]] std::vector<std::filesystem::path> segment_paths() const;
        [[nodiscard]] const std::vector<std::uint64_t>& index_entries() const { return index_.entries(); }
        [[nodiscard]] const std::filesystem::path& index_path() const { return index_.path(); }
        [[nodiscard]] const SpoolOptions& options() const { return options_; }

        [[nodiscard]] static std::string segment_file_name(std::string_view session_id, std::uint64_t base, std::string_view ext);

    private:
        Spool() = default;
        struct Segment
        {
            std::uint64_t base = 0;
            std::uint64_t size = 0;
            std::filesystem::path path;
        };
        [[nodiscard]] std::expected<void, std::string> open_new_segment();
        void retry_pending_deletes();

        SpoolOptions options_;
        std::vector<Segment> segments_; // ascending; the last one is the active (open) segment when active_ is open
        std::ofstream active_;
        std::uint64_t end_ = 0;
        std::uint64_t acked_ = 0;
        SpoolIndex index_;
        std::unique_ptr<DelimiterScanner> scanner_;
        std::vector<std::filesystem::path> pending_deletes_; // removal failed (a transient sharing violation): retried
    };
} // namespace kaarne::AgentHost
