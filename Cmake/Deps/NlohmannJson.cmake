# SPDX-License-Identifier: AGPL-3.0-or-later
# nlohmann::json — kaarne's one JSON dependency, linked at two different
# strengths depending on the consumer: kaarne_mcp's JsonRpc.hpp includes the
# full header in a header (PUBLIC, unavoidable), while kaarne_embedding only
# touches it inside a .cpp file (PRIVATE, per the include policy in project
# memory: heavy third-party headers stay in .cpp). Each per-domain target's
# own CMakeLists.txt section decides its own PUBLIC/PRIVATE link; this file
# only fetches the package and sets the one deliberately-global compile
# definition below.

CPMAddPackage(
    NAME nlohmann_json
    GITHUB_REPOSITORY nlohmann/json
    VERSION 3.11.3
)

# Disallows nlohmann::json's implicit operator ValueType() (bare
# `std::string s = some_json;`, a json value passed directly where a
# concrete T is expected) — an explicit `.get<T>()` or `static_cast<T>()`
# is required instead either way. A verified zero-diff hardening: every
# extraction site in kaarne already goes through Json.hpp's
# require_field/optional_field or a direct `.at(...).get<T>()`, so this
# flag formalizes an existing convention rather than changing behavior.
# Set globally (not per-target) so every translation unit that includes
# <nlohmann/json.hpp> agrees on it — the macro changes whether
# operator ValueType() is `explicit`, so a mismatch across TUs sharing the
# same header would be a real ODR risk, not just an inconsistency. Kept
# here, next to the dependency it configures, rather than at the root
# CMakeLists.txt.
add_compile_definitions(JSON_USE_IMPLICIT_CONVERSIONS=0)
