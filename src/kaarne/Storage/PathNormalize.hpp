// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include <optional>
#include <string>
#include <string_view>

namespace kaarne::Storage
{
    // Normalizes a path's own spelling before it reaches storage — used by
    // index_file (IndexFile.cpp) for every new write, and by the schema v9
    // migration (Schema.cpp) to rewrite existing rows the same way. See
    // PathNormalize.cpp for the full reasoning: why
    // lexically_normal + generic_string, not weakly_canonical or
    // make_preferred; why this must never be applied to a repo_root_path.
    [[nodiscard]] std::string normalize_path(std::string_view raw_path);

    // `path` relative to `local_root`, both normalized first —
    // the one primitive every absolute→repo mapping goes through (the
    // directory pipeline's stored paths, the dirty hook's inference,
    // nudge's probe). nullopt when `path` is not strictly under
    // `local_root` (equality is nullopt too: the root itself is not a
    // file). Comparison is case-insensitive on Windows drive-letter
    // spelling via normalize_path; beyond that, the caller's spelling
    // discipline is the same one file identity already relies on (the
    // v9 lesson).
    [[nodiscard]] std::optional<std::string> repo_relative_path(std::string_view local_root, std::string_view path);
} // namespace kaarne::Storage
