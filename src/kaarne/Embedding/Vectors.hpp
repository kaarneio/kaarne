// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include <cstddef>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace kaarne::Embedding
{
    // Little-endian float32 bytes, matching the schema comment on
    // `embedding.vec` ("dim × float32, little-endian"). The machines this
    // runs on today are all little-endian (x86-64/ARM64); this is a
    // documented assumption, not a portability guarantee.
    [[nodiscard]] std::string vector_to_blob(std::span<const float> vec);
    [[nodiscard]] std::vector<float> blob_to_vector(std::string_view blob);

    // L2-normalizes in place. A zero vector (norm == 0) is left unchanged
    // rather than dividing by zero — cosine() against a zero vector already
    // returns 0 regardless, so this can't silently produce NaNs downstream.
    void normalize(std::vector<float>& vec);

    // Cosine similarity, computed directly from the dot product and both
    // vectors' own norms — correct whether or not the inputs were
    // pre-normalized. Returns 0 (not NaN) if either vector is zero-length or
    // has zero norm. `a`/`b` must be the same length; mismatched lengths
    // return 0 rather than reading out of bounds.
    [[nodiscard]] float cosine(std::span<const float> a, std::span<const float> b);

    struct TopKHit
    {
        std::string owner_id;
        float score{};
    };

    // Brute-force top-k by cosine similarity against `query`. `corpus` is
    // (owner_id, vector) pairs — the caller (Storage/) owns fetching them
    // from the `embedding` table; this function is storage-agnostic and
    // trivially unit-testable on its own. Results are sorted descending by
    // score; ties broken by corpus order (stable).
    [[nodiscard]] std::vector<TopKHit> top_k(
        std::span<const float> query,
        const std::vector<std::pair<std::string, std::vector<float>>>& corpus,
        std::size_t k);
} // namespace kaarne::Embedding
