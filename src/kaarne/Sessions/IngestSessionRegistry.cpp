// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Sessions/IngestSessionRegistry.hpp"

#include <array>
#include <iomanip>
#include <random>
#include <sstream>

namespace kaarne::Sessions
{
    namespace
    {
        // Same pattern as PrincipalStore's generate_token (32 bytes of
        // std::random_device entropy, hex-encoded) — a sessionId
        // authorizes writes into a workspace for its whole lifetime, so it
        // needs the same unguessability a bearer token does, not
        // TaskRegistry's mt19937-from-one-seed task-id pattern (fine for
        // avoiding collisions, not for resisting guessing).
        [[nodiscard]] std::string generate_session_id()
        {
            std::random_device rd;
            std::array<unsigned char, 32> bytes{};
            for (auto& byte : bytes)
            {
                byte = static_cast<unsigned char>(rd() & 0xFFu);
            }
            std::ostringstream oss;
            for (const auto byte : bytes)
            {
                oss << std::hex << std::setw(2) << std::setfill('0') << static_cast<int>(byte);
            }
            return oss.str();
        }
    } // namespace

    IngestSessionRegistry::IngestSessionRegistry(std::chrono::milliseconds ttl) : ttl_(ttl)
    {
    }

    void IngestSessionRegistry::sweep_expired_locked()
    {
        const auto now = std::chrono::steady_clock::now();
        std::erase_if(sessions_, [now](const auto& entry) { return entry.second.deadline <= now; });
    }

    std::string IngestSessionRegistry::create(IngestSession session)
    {
        std::lock_guard lock(mutex_);
        sweep_expired_locked();

        std::string id = generate_session_id();
        session.deadline = std::chrono::steady_clock::now() + ttl_;
        sessions_.emplace(id, std::move(session));
        return id;
    }

    std::optional<IngestSession> IngestSessionRegistry::touch(const std::string& session_id)
    {
        std::lock_guard lock(mutex_);
        sweep_expired_locked();

        auto it = sessions_.find(session_id);
        if (it == sessions_.end())
        {
            return std::nullopt;
        }
        it->second.deadline = std::chrono::steady_clock::now() + ttl_;
        return it->second;
    }

    bool IngestSessionRegistry::record_blob_received(const std::string& session_id, std::string blob_id)
    {
        std::lock_guard lock(mutex_);
        auto it = sessions_.find(session_id);
        if (it == sessions_.end() || it->second.deadline <= std::chrono::steady_clock::now())
        {
            return false;
        }
        it->second.received_blob_ids.insert(std::move(blob_id));
        return true;
    }

    void IngestSessionRegistry::erase(const std::string& session_id)
    {
        std::lock_guard lock(mutex_);
        sessions_.erase(session_id);
    }
} // namespace kaarne::Sessions
