// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Mcp/PushPublisher.hpp"

#include "kaarne/Env.hpp"

// httplib.h's own `if (SOME_TIMEOUT_MACRO > 0)` pattern trips MSVC's "conditional expression is constant" warning
// under /W4 -- same accommodation as every other httplib includer, scoped to this include only.
#pragma warning(push)
#pragma warning(disable : 4127)
#include <httplib.h>
#pragma warning(pop)

#include <algorithm>
#include <utility>

namespace kaarne::Mcp
{
    namespace
    {
        constexpr std::size_t kPushedKeysCap = 4096; // de-duplication memory; the oldest half is forgotten past this
        constexpr std::size_t kTopicSlugMax = 48;
        constexpr std::string_view kScheme = "http://";

        [[nodiscard]] std::string kind_label(std::string_view kind)
        {
            if (kind == "question")
            {
                return "question";
            }
            if (kind == "feed")
            {
                return "notification";
            }
            if (kind == "channel")
            {
                return "mention"; // A channel post that @mentions the member
            }
            return "message"; // "inbox": a new Inbox thread, or an @mention invite into one
        }

        struct RelayTarget
        {
            std::string origin; // "http://host[:port]"
            std::string path; // "/prefix/topic"
        };

        // "http://host[:port][/prefix]" + topic -> origin and request path. nullopt for anything that is not plain http.
        [[nodiscard]] std::optional<RelayTarget> parse_relay(std::string_view base, std::string_view topic)
        {
            if (!base.starts_with(kScheme))
            {
                return std::nullopt;
            }
            const std::string_view rest = base.substr(kScheme.size());
            const std::size_t slash = rest.find('/');
            const std::string_view authority = rest.substr(0, slash);
            if (authority.empty())
            {
                return std::nullopt;
            }
            std::string prefix = slash == std::string_view::npos ? std::string{} : std::string(rest.substr(slash));
            while (!prefix.empty() && prefix.back() == '/')
            {
                prefix.pop_back();
            }
            return RelayTarget{std::string(kScheme) + std::string(authority), prefix + "/" + std::string(topic)};
        }
    } // namespace

    PushPublisher::PushPublisher(Options options) : options_(std::move(options))
    {
        if (!options_.url_source)
        {
            options_.url_source = [] { return getenv_string(kUrlEnvName); };
        }
        if (!options_.clock)
        {
            options_.clock = [] { return std::chrono::steady_clock::now(); };
        }
    }

    bool PushPublisher::enabled() const
    {
        const std::optional<std::string> base = options_.url_source();
        return base && !base->empty();
    }

    std::string PushPublisher::topic_for(std::string_view member_slug)
    {
        std::string topic = "kaarne-";
        for (const char c : member_slug.substr(0, kTopicSlugMax))
        {
            const bool plain = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-';
            topic += plain ? c : '_';
        }
        return topic;
    }

    std::string PushPublisher::message_text(std::string_view kind, std::size_t count)
    {
        std::string text = "Kaarne: something needs you - " + kind_label(kind);
        if (count > 1)
        {
            text += " (" + std::to_string(count) + ")";
        }
        return text;
    }

    int PushPublisher::publish(std::int64_t member_id, std::string_view member_slug, std::span<const PushCandidate> candidates, const LogFn& log)
    {
        const auto emit = [&log](const std::string& line) {
            if (log)
            {
                log(line);
            }
        };
        if (!std::any_of(candidates.begin(), candidates.end(), [](const PushCandidate& c) { return c.needs_you; }))
        {
            return 0;
        }
        const std::optional<std::string> base = options_.url_source();
        if (!base || base->empty())
        {
            return 0; // off: nothing is recorded, nothing is called
        }

        std::size_t fresh = 0;
        std::string first_kind;
        {
            const std::lock_guard<std::mutex> lock(mutex_);
            for (const PushCandidate& candidate : candidates)
            {
                if (!candidate.needs_you)
                {
                    continue;
                }
                std::string key = std::to_string(member_id) + ":" + candidate.kind + ":" + candidate.id;
                if (!pushed_keys_.insert(key).second)
                {
                    continue; // already announced to this member (another stream, or a since= replay)
                }
                pushed_order_.push_back(std::move(key));
                if (fresh++ == 0)
                {
                    first_kind = candidate.kind;
                }
            }
            while (pushed_order_.size() > kPushedKeysCap)
            {
                pushed_keys_.erase(pushed_order_.front());
                pushed_order_.pop_front();
            }
            if (fresh == 0)
            {
                return 0;
            }
            MemberState& state = members_[member_id];
            const auto now = options_.clock();
            if (state.sent && now - state.last < options_.window)
            {
                return 0; // coalesced: the person was told inside the window
            }
            state.sent = true;
            state.last = now;
        }

        const std::string topic = topic_for(member_slug);
        const std::string label = kind_label(first_kind);
        const auto target = parse_relay(*base, topic);
        if (!target)
        {
            emit("push-publisher skipped topic=" + topic + " kind=" + label + " reason=unsupported-scheme");
            return 0;
        }
        httplib::Client client(target->origin);
        if (!client.is_valid())
        {
            emit("push-publisher skipped topic=" + topic + " kind=" + label + " reason=invalid-url");
            return 0;
        }
        client.set_connection_timeout(2, 0);
        client.set_read_timeout(3, 0);
        client.set_write_timeout(3, 0);
        const auto response = client.Put(target->path, message_text(first_kind, fresh), "text/plain; charset=utf-8");
        if (!response)
        {
            emit("push-publisher failed topic=" + topic + " kind=" + label + " error=" + httplib::to_string(response.error()));
        }
        else
        {
            emit(
                "push-publisher " + std::string(response->status >= 200 && response->status < 300 ? "pushed" : "rejected") +
                " topic=" + topic + " kind=" + label + " events=" + std::to_string(fresh) + " status=" + std::to_string(response->status));
        }
        return 1;
    }
} // namespace kaarne::Mcp
