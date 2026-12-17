// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/RemoteAccess/Wizard.hpp"

#include <algorithm>
#include <cctype>
#include <random>

namespace kaarne::RemoteAccess
{
    namespace
    {
        [[nodiscard]] bool iequals(std::string_view a, std::string_view b)
        {
            return a.size() == b.size()
                && std::equal(a.begin(), a.end(), b.begin(), [](char x, char y) {
                       return std::tolower(static_cast<unsigned char>(x)) == std::tolower(static_cast<unsigned char>(y));
                   });
        }
    } // namespace

    std::string new_wizard_session_id()
    {
        static constexpr char kHex[] = "0123456789abcdef";
        std::random_device device;
        std::string id;
        id.reserve(32);
        for (int i = 0; i < 4; ++i)
        {
            std::uint32_t word = device();
            for (int nibble = 0; nibble < 8; ++nibble)
            {
                id.push_back(kHex[word & 0xF]);
                word >>= 4;
            }
        }
        return id;
    }

    WizardStore::WizardStore() : WizardStore(Options{}) {}

    WizardStore::WizardStore(Options options) : options_(std::move(options)) {}

    WizardStore::~WizardStore()
    {
        std::lock_guard lock(mutex_);
        for (auto& [id, session] : sessions_)
        {
            (void)id;
            wipe(*session);
        }
        sessions_.clear();
    }

    WizardTimePoint WizardStore::now() const
    {
        return options_.now ? options_.now() : std::chrono::steady_clock::now();
    }

    void WizardStore::wipe(Session& session)
    {
        session.pc.private_key.wipe();
        if (options_.on_wiped)
        {
            options_.on_wiped(session.pc.private_key);
        }
        for (auto& phone : session.phones)
        {
            phone.private_key.wipe();
            if (options_.on_wiped)
            {
                options_.on_wiped(phone.private_key);
            }
        }
    }

    void WizardStore::sweep_locked()
    {
        const auto at = now();
        for (auto it = sessions_.begin(); it != sessions_.end();)
        {
            if (at - it->second->created >= options_.lifetime)
            {
                wipe(*it->second);
                it = sessions_.erase(it);
            }
            else
            {
                ++it;
            }
        }
    }

    WizardStore::Session* WizardStore::find_locked(std::string_view session_id)
    {
        sweep_locked();
        const auto it = sessions_.find(session_id);
        return it == sessions_.end() ? nullptr : it->second.get();
    }

    WizardSummary WizardStore::summary_locked(const Session& session) const
    {
        WizardSummary summary;
        summary.session_id = session.id;
        summary.pc_public_key = session.pc.public_key;
        summary.plan = session.plan;
        for (std::size_t i = 0; i < session.plan.peers.size(); ++i)
        {
            summary.peers.push_back({session.plan.peers[i].label, session.plan.peers[i].address, session.phones[i].public_key});
        }
        const auto left = options_.lifetime - std::chrono::duration_cast<std::chrono::seconds>(now() - session.created);
        summary.expires_in_sec = std::max<long long>(0, left.count());
        return summary;
    }

    std::expected<WizardSummary, WizardError> WizardStore::create(const WizardRequest& request, const KeyPairFn& generate)
    {
        auto plan = plan_tunnel(request.phones, request.subnet, request.port, request.endpoint_host);
        if (!plan)
        {
            return std::unexpected(WizardError{400, "invalid_request", plan.error()});
        }
        if (!generate)
        {
            return std::unexpected(WizardError{502, "key_generation_failed", "no key generator configured"});
        }

        // Outside the lock: up to 2 * (1 + phones) child processes.
        auto session = std::make_unique<Session>();
        session->id = new_wizard_session_id();
        session->plan = std::move(*plan);
        const auto fail = [&](const std::string& who, const std::string& why) {
            wipe(*session);
            return std::unexpected(WizardError{502, "key_generation_failed", "key pair for " + who + ": " + why});
        };
        auto pc = generate();
        if (!pc)
        {
            return fail("the PC", pc.error());
        }
        session->pc = std::move(*pc);
        for (const auto& peer : session->plan.peers)
        {
            auto pair = generate();
            if (!pair)
            {
                return fail(peer.label, pair.error());
            }
            session->phones.push_back(std::move(*pair));
        }

        std::lock_guard lock(mutex_);
        sweep_locked();
        while (!sessions_.empty() && sessions_.size() >= std::max<std::size_t>(1, options_.max_sessions))
        {
            auto oldest = std::min_element(sessions_.begin(), sessions_.end(), [](const auto& a, const auto& b) { return a.second->created < b.second->created; });
            wipe(*oldest->second);
            sessions_.erase(oldest);
        }
        session->created = now();
        const std::string id = session->id;
        Session& stored = *session;
        sessions_.emplace(id, std::move(session));
        return summary_locked(stored);
    }

    std::optional<std::string> WizardStore::phone_config(std::string_view session_id, std::string_view label)
    {
        std::lock_guard lock(mutex_);
        Session* session = find_locked(session_id);
        if (session == nullptr)
        {
            return std::nullopt;
        }
        for (std::size_t i = 0; i < session->plan.peers.size(); ++i)
        {
            if (iequals(session->plan.peers[i].label, label))
            {
                return render_phone_config(session->plan, i, session->phones[i].private_key.view(), session->pc.public_key);
            }
        }
        return std::nullopt;
    }

    std::optional<std::string> WizardStore::pc_config_masked(std::string_view session_id)
    {
        std::lock_guard lock(mutex_);
        Session* session = find_locked(session_id);
        if (session == nullptr)
        {
            return std::nullopt;
        }
        std::vector<std::string> public_keys;
        for (const auto& phone : session->phones)
        {
            public_keys.push_back(phone.public_key);
        }
        return render_pc_config(session->plan, kMaskedKey, public_keys);
    }

    std::optional<std::string> WizardStore::pc_config_unmasked(std::string_view session_id)
    {
        std::lock_guard lock(mutex_);
        Session* session = find_locked(session_id);
        if (session == nullptr)
        {
            return std::nullopt;
        }
        std::vector<std::string> public_keys;
        for (const auto& phone : session->phones)
        {
            public_keys.push_back(phone.public_key);
        }
        return render_pc_config(session->plan, session->pc.private_key.view(), public_keys);
    }

    std::optional<WizardSummary> WizardStore::summary(std::string_view session_id)
    {
        std::lock_guard lock(mutex_);
        Session* session = find_locked(session_id);
        if (session == nullptr)
        {
            return std::nullopt;
        }
        return summary_locked(*session);
    }

    bool WizardStore::discard(std::string_view session_id)
    {
        std::lock_guard lock(mutex_);
        sweep_locked();
        const auto it = sessions_.find(session_id);
        if (it == sessions_.end())
        {
            return false;
        }
        wipe(*it->second);
        sessions_.erase(it);
        return true;
    }

    std::size_t WizardStore::size()
    {
        std::lock_guard lock(mutex_);
        sweep_locked();
        return sessions_.size();
    }

    WizardStore& wizard_store()
    {
        static WizardStore store;
        return store;
    }
} // namespace kaarne::RemoteAccess
