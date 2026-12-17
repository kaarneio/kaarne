// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// A lightweight seam over "is the
// configured S3-compatible cache endpoint reachable right now", kept in
// its own tiny .cpp so <httplib.h> (a heavy vendored header -- see the
// include-policy note atop Mcp/HttpServer.cpp) is paid for by exactly one
// more translation unit, not by Worktree.cpp (which already includes a
// lot and is on the hot path for every worktree provision).
//
// WHY this exists at all: sccache's own remote storage is NOT tiered with
// its local disk cache -- see docs/S3.md ("sccache does not currently
// support a fallback cache"). A configured-but-unreachable S3 backend
// does not silently degrade to the local disk cache inside sccache
// itself; every single compile would instead hit a hard
// `SCCACHE_ERROR: failed to read cache: ...` (or, worse, a slow timeout
// per translation unit) with no forward progress. Kaarne therefore owns
// the fallback decision itself, ONCE, at provisioning time, before any
// SCCACHE_BUCKET/SCCACHE_ENDPOINT is ever written into a preset/launcher
// -- see Worktree.cpp's sccache_environment().

#include <string>

namespace kaarne::Orchestrator
{
    // A short-timeout TCP+TLS reachability check against `endpoint`
    // (scheme://host[:port], the exact value operators pass to
    // `--set-cache-backend s3 --endpoint`). Treats ANY HTTP response
    // (including a 403/404 a real S3-compatible server returns for an
    // unauthenticated/unrecognized request at "/") as "reachable" -- this
    // is a connectivity probe, not a credentials/bucket-existence check;
    // sccache itself is what discovers an auth/bucket problem, per
    // compile, and this probe only exists to avoid handing every compile
    // a doomed endpoint when the network path itself is down (wrong host,
    // MinIO not started, a firewalled port). Returns false on any
    // connect/TLS failure or on a timeout. Never throws.
    //
    // Memoized internally (a few seconds, per endpoint+scheme, thread-safe)
    // -- one provision_worktree() pass calls sccache_environment() from
    // several independent sites, which would otherwise each re-probe the
    // same endpoint; see CacheBackendProbe.cpp's own comment. Callers never
    // need to worry about this — it only ever makes repeated calls for the
    // same endpoint cheaper, never staler than a few seconds.
    [[nodiscard]] bool probe_s3_endpoint_reachable(const std::string& endpoint, bool use_ssl);
} // namespace kaarne::Orchestrator
