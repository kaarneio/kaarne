// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include "kaarne/Error.hpp"

#include <cstddef>
#include <expected>
#include <span>
#include <string_view>
#include <vector>

namespace kaarne::Embedding
{
    // Interface for turning text into embedding vectors. Storage/ depends on
    // this interface only, never on a specific provider — Decision E in the
    // Storage Layer plan makes embeddings optional throughout Kaarne, so "no
    // provider configured" must just mean "no Provider* passed in," not a
    // special-cased code path threaded through every caller.
    class Provider
    {
    public:
        virtual ~Provider() = default;

        // Returns one vector per input, in the same order as `texts`. A
        // partial failure (some texts embed, some don't) is not modeled —
        // either the whole batch succeeds or the call fails, matching the
        // underlying request being one HTTP call.
        [[nodiscard]] virtual std::expected<std::vector<std::vector<float>>, Error>
        embed(std::span<const std::string_view> texts) const = 0;

        [[nodiscard]] virtual std::string_view model() const = 0;
        [[nodiscard]] virtual std::size_t dimensions() const = 0;
    };
} // namespace kaarne::Embedding
