// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include <string>

namespace kaarne
{
    // The `E` in every `std::expected<T, Error>` used across Kaarne's own
    // fallible operations. Deliberately generic and protocol-agnostic —
    // Parsing/, Storage/, Mcp/, and future modules all produce this same
    // shape; `code` is only interpreted meaningfully within whichever module
    // produced it (e.g. Mcp/Error.hpp's JSON-RPC reserved codes).
    //
    // Error-handling convention: prefer expected over exceptions/throw for routine,
    // expected-to-happen failures. Exceptions from the standard library or
    // third-party dependencies get caught and translated into this type at
    // controlled boundaries, not propagated through our own call chains.
    //
    // Deliberately free of any JSON dependency, by the
    // project's include policy. This header is reached by nearly every
    // other header in the project, so whatever it includes, everything pays
    // for. A `std::optional<nlohmann::json> data` member mirroring JSON-RPC's
    // `error.data` field would need a complete type (std::optional requires
    // one), so that one member would drag the full <nlohmann/json.hpp> into
    // every translation unit that never touches JSON at all. The field's only
    // real use would be carrying an sqlite return code, which reads better in
    // the message anyway.
    //
    // If a structured payload is genuinely needed later, add it as a plain
    // `std::optional<std::string>` rendered at the throw site, or hold the
    // JSON behind a pointer (std::shared_ptr works with an incomplete type,
    // std::optional does not). Do not reintroduce a by-value JSON member.
    struct Error
    {
        int code{};
        std::string message;
    };
} // namespace kaarne
