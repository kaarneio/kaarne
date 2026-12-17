// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include "kaarne/Error.hpp"
#include "kaarne/Storage/Database.hpp"

#include <cstdint>
#include <expected>
#include <string_view>

namespace kaarne::Storage
{
    // Rebuilds `file_line_fts` for one file from its
    // current content — clears any existing rows for `file_id`, then
    // writes one row per non-empty line (1-indexed, matching the
    // start_line/end_line convention symbol_current already uses). Used
    // by index_file (IndexFile.cpp, at ingest time, for a text-mode file
    // only — see Schema.cpp's file_line_fts DDL comment for why parseable
    // files are deliberately not duplicated here) and by the schema v10
    // migration's backfill of files indexed before this table existed.
    [[nodiscard]] std::expected<void, Error> index_file_lines(Database& db, std::int64_t file_id, std::string_view content);

    // Removes file_id's rows entirely — the forget_file/
    // forget_deleted_file counterpart, and also called by index_file
    // itself when a file that used to be text-mode becomes parseable (a
    // grammar was added, or the file's extension/language was
    // reclassified), so no stale line rows outlive the file's own
    // analysis_mode.
    [[nodiscard]] std::expected<void, Error> forget_file_lines(Database& db, std::int64_t file_id);
} // namespace kaarne::Storage
