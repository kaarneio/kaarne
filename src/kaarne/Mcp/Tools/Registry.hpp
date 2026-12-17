// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include "kaarne/Mcp/Server.hpp"

#include <vector>

// Server.cpp calls exactly this one function
// and knows nothing else about how the tool surface is composed. Its
// definition (Registry.cpp) is CMake-generated (configure_file) from the
// list of enabled tool groups — the CMake list is the single source of
// both composition and ordering, so KAARNE_ENABLE_STORAGE/_EMBEDDINGS
// dropping a tool group out of the build drops it from this manifest in
// the same place, and the tool surface honestly tracks what's linked.
// Self-registering globals were rejected for a concrete reason (not just
// taste): kaarne_mcp is a static library, and
// linkers dead-strip unreferenced TUs from archives — a tool file whose
// only entry point is its own static registrar object would silently
// vanish from the binary unless every consumer added per-platform
// whole-archive flags. See Cmake's own manifest-generation comment for
// the mechanics.
namespace kaarne::Mcp::Tools
{
    void register_all(std::vector<Server::Tool>& tools);
} // namespace kaarne::Mcp::Tools
