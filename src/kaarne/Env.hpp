// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include "kaarne/Brand.hpp"

#include <optional>
#include <string>

namespace kaarne
{
    // std::getenv wrapped in an optional — nullopt for "unset," never an
    // empty-string ambiguity. Used anywhere Kaarne reads an env var rather
    // than a CLI flag (KAARNE_PROJECT_ROOT, KAARNE_EMBEDDING_*, etc.) — one
    // shared home, not the two near-identical private copies Server.cpp
    // and main.cpp each carried before this helper.
    //
    // A name carrying KAARNE_ goes through the brand seam (Brand.hpp). Spell a literal read as brand_env("X"); this
    // routing is what keeps a name that arrives in a variable from bypassing the seam.
    [[nodiscard]] std::optional<std::string> getenv_string(const char* name);
} // namespace kaarne
