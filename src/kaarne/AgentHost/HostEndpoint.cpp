// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/AgentHost/HostEndpoint.hpp"

#include "kaarne/Brand.hpp"

#include "kaarne/Platform/LocalPipe.hpp"

#include <cstdint>

namespace kaarne::AgentHost
{
    namespace
    {
        // The Windows pipe namespace prefix (built from char codes so no backslash literal lives in the source).
        [[nodiscard]] const std::string& pipe_prefix()
        {
            static const std::string prefix = [] {
                constexpr char bs = 92;
                return std::string{bs, bs, '.', bs, 'p', 'i', 'p', 'e', bs};
            }();
            return prefix;
        }

        [[nodiscard]] std::uint64_t fnv1a(std::string_view text, std::uint64_t seed)
        {
            std::uint64_t hash = seed;
            for (const char c : text)
            {
                hash ^= static_cast<unsigned char>(c);
                hash *= 0x100000001b3ULL;
            }
            return hash;
        }

        [[nodiscard]] std::string hex16(std::uint64_t value)
        {
            constexpr std::string_view digits = "0123456789abcdef";
            std::string out(16, '0');
            for (int i = 15; i >= 0; --i)
            {
                out[static_cast<std::size_t>(i)] = digits[value & 0xF];
                value >>= 4;
            }
            return out;
        }

        // Two independent 64-bit FNV-1a passes over "<sid>\0<nonce>": 128 bits, fixed 32-character name.
        [[nodiscard]] std::string hashed_name(std::string_view session_id, std::string_view nonce)
        {
            std::string material(session_id);
            material.push_back('\0');
            material.append(nonce);
            return hex16(fnv1a(material, 0xcbf29ce484222325ULL)) + hex16(fnv1a(material, 0x84222325cbf29ce4ULL));
        }
    } // namespace

    EndpointKind native_endpoint_kind()
    {
        // The Windows backend ignores the directory and answers in the pipe namespace.
        const std::string probe = Platform::local_pipe_endpoint(std::filesystem::path("probe"), "x");
        return probe.rfind(pipe_prefix(), 0) == 0 ? EndpointKind::windows_pipe : EndpointKind::posix_socket;
    }

    std::expected<std::string, std::string> compute_host_endpoint(EndpointKind kind, const std::filesystem::path& spool_dir,
        const std::filesystem::path& short_dir, std::string_view session_id, std::string_view nonce)
    {
        if (kind == EndpointKind::windows_pipe)
        {
            // Computed once at launch and stored in the host row (host_pipe); every later
            // connection uses the stored string, so a host an older build started keeps its old-named pipe.
            return pipe_prefix() + std::string(Brand::kAgentHostBinaryName) + "-" + std::string(session_id) + "-" + std::string(nonce);
        }
        const std::string readable = (spool_dir / (std::string(session_id) + "-" + std::string(nonce) + ".sock")).string();
        if (readable.size() <= kMaxSocketPathBytes)
        {
            return readable;
        }
        if (short_dir.empty())
        {
            return std::unexpected("host socket path too long (" + std::to_string(readable.size()) + " bytes, max "
                + std::to_string(kMaxSocketPathBytes) + ") and no short runtime directory: " + readable);
        }
        const std::string shortened = (short_dir / (hashed_name(session_id, nonce) + ".sock")).string();
        if (shortened.size() > kMaxSocketPathBytes)
        {
            return std::unexpected("host socket path too long even under the short runtime directory ("
                + std::to_string(shortened.size()) + " bytes, max " + std::to_string(kMaxSocketPathBytes) + "): " + shortened);
        }
        return shortened;
    }

    std::expected<std::string, std::string> compute_host_endpoint(const std::filesystem::path& spool_dir,
        const std::filesystem::path& short_dir, std::string_view session_id, std::string_view nonce)
    {
        return compute_host_endpoint(native_endpoint_kind(), spool_dir, short_dir, session_id, nonce);
    }
} // namespace kaarne::AgentHost
