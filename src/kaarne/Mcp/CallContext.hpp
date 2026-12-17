// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include "kaarne/Storage/PrincipalStore.hpp"

#include <optional>

namespace kaarne::Mcp
{
    // Carries "who is calling" through dispatch() to every tool handler —
    // a parameter, not member state and not thread_local
    // (both alternatives lose once dispatch is concurrent, which the HTTP
    // transport already made it true before this type even existed). No JSON, no httplib in this header —
    // safe for any handler, in any module, to see regardless of
    // transport.
    struct CallContext
    {
        enum class Transport
        {
            Stdio,
            Http,
        };

        // nullopt = the server operator: the stdio transport, or the
        // offline `kaarne --add-principal` CLI path. A present principal
        // came from a verified bearer token, never from a tool argument
        // (nothing upstream of
        // authentication is allowed to hand this a principal it didn't
        // itself verify). Deliberately no synthetic all-access principal
        // for stdio: a fabricated
        // row would flow into memory.author_id and forge attribution.
        // Absence is the honest representation of "the person at the
        // keyboard of the machine that owns the database," not a gap to
        // paper over. Left generic over principal *kind* on purpose:
        // delegated agents' credentials are expected to be ordinary principals flowing through this same
        // parameter one day — nothing here may assume "principal implies
        // human."
        std::optional<Storage::AuthenticatedPrincipal> principal;
        Transport transport = Transport::Stdio;
    };
} // namespace kaarne::Mcp
