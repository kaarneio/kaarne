// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Orchestrator/CacheBackendProbe.hpp"

// Same MSVC /W4 C4127 workaround as every other httplib.h consumer in this
// codebase (Embedding/HttpProvider.cpp, Mcp/HttpServer.cpp,
// RegistryProxyClient.cpp, KaarneIndexRemote.cpp) — httplib's own
// `if (SOME_TIMEOUT_MACRO > 0)` pattern, not something a vendored header
// can be edited to avoid.
#pragma warning(push)
#pragma warning(disable : 4127)
#include <httplib.h>
#pragma warning(pop)

#include <chrono>
#include <mutex>
#include <unordered_map>

namespace kaarne::Orchestrator
{
    namespace
    {
        // `endpoint` is exactly what an operator passes to
        // `--set-cache-backend s3 --endpoint` -- accept it verbatim when it
        // already carries a scheme (the common case: "http://127.0.0.1:9101"
        // for a local MinIO, "https://minio.internal:9000" for a real
        // deployment), otherwise apply `use_ssl` to pick one. Mirrors
        // sccache's own SCCACHE_ENDPOINT/SCCACHE_S3_USE_SSL split (S3.md).
        [[nodiscard]] std::string build_probe_url(const std::string& endpoint, bool use_ssl)
        {
            if (endpoint.rfind("http://", 0) == 0 || endpoint.rfind("https://", 0) == 0)
            {
                return endpoint;
            }
            return (use_ssl ? "https://" : "http://") + endpoint;
        }

        [[nodiscard]] bool probe_s3_endpoint_reachable_uncached(const std::string& endpoint, bool use_ssl)
        {
            const std::string probe_url = build_probe_url(endpoint, use_ssl);
            httplib::Client client(probe_url);
            // httplib::Client(url) leaves its impl null for a URL
            // it cannot use (port 0 / out of range / non-numeric); the setters
            // below would dereference it (SIGSEGV). The endpoint is operator
            // config, and an unusable URL is by definition unreachable.
            if (!client.is_valid())
            {
                return false;
            }
            // Deliberately short -- this runs synchronously during worktree
            // provisioning (Worktree.cpp's sccache_environment()), which
            // must never make an agent's launch hang on a dead cache
            // endpoint.
            client.set_connection_timeout(2, 0);
            client.set_read_timeout(3, 0);
            client.set_write_timeout(3, 0);

            // A bare GET "/" against an S3-compatible server's root
            // normally answers 403 (SignatureDoesNotMatch/AccessDenied, no
            // credentials sent) or 404/200 for a plain HTTP file server
            // used as a stand-in in tests -- ANY of those, or any other
            // status code, proves the TCP connect + (if https) TLS
            // handshake + one HTTP round-trip all succeeded, which is
            // everything this probe claims to check. Only a
            // transport-level failure (connection refused, DNS failure,
            // timeout, TLS handshake failure) leaves `response` empty.
            const auto response = client.Get("/");
            return static_cast<bool>(response);
        }

        struct ProbeCacheEntry
        {
            bool reachable = false;
            std::chrono::steady_clock::time_point checked_at;
        };

        // One provision_worktree() pass calls sccache_
        // environment() from several independent sites -- the CMake
        // preset writer (once per preset variant), both generated
        // launchers (.bat/.sh), and the Cargo secondary detector -- each
        // of which would otherwise re-probe the SAME endpoint over the
        // network for the SAME provisioning pass. A short,
        // thread-safe, in-process memo (keyed by scheme+endpoint) collapses
        // that back to effectively one real round-trip per pass, while a
        // short TTL keeps it from ever masking a real recovery/outage for
        // more than a few seconds on the NEXT provisioning call. kaarned
        // provisions worktrees from multiple sessions concurrently, hence
        // the mutex.
        std::mutex g_probe_cache_mutex;
        std::unordered_map<std::string, ProbeCacheEntry> g_probe_cache;
        constexpr std::chrono::seconds kProbeCacheTtl{5};
    } // namespace

    bool probe_s3_endpoint_reachable(const std::string& endpoint, bool use_ssl)
    {
        if (endpoint.empty())
        {
            return false;
        }

        const std::string cache_key = (use_ssl ? "ssl:" : "plain:") + endpoint;
        const auto now = std::chrono::steady_clock::now();

        {
            std::lock_guard<std::mutex> lock(g_probe_cache_mutex);
            if (auto it = g_probe_cache.find(cache_key); it != g_probe_cache.end() && (now - it->second.checked_at) < kProbeCacheTtl)
            {
                return it->second.reachable;
            }
        }

        const bool reachable = probe_s3_endpoint_reachable_uncached(endpoint, use_ssl);

        {
            std::lock_guard<std::mutex> lock(g_probe_cache_mutex);
            g_probe_cache[cache_key] = ProbeCacheEntry{reachable, now};
        }
        return reachable;
    }
} // namespace kaarne::Orchestrator
