// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/ModelHost/OllamaAdmin.hpp"

#include "kaarne/ModelHost/ServerRecipe.hpp"

// Same MSVC /W4 C4127 workaround as every other httplib.h consumer in this
// codebase (ModelHostClient.cpp, Embedding/HttpProvider.cpp).
#pragma warning(push)
#pragma warning(disable : 4127)
#include <httplib.h>
#pragma warning(pop)

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <charconv>
#include <cmath>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <set>
#include <thread>
#include <utility>

// See OllamaAdmin.hpp.
namespace kaarne::ModelHost
{
    namespace
    {
        using nlohmann::json;

        // Which runtime{} key an Ollama /api/show parameter and a llama-server
        // /props default_generation_settings.params entry report. The Ollama
        // names are the Modelfile PARAMETER names of Runtime.cpp's kKnobs
        // (a test renders every key through ollama_modelfile_parameters and
        // checks they agree); the llama-server names are verify-in-L-1.
        struct ReadBack
        {
            std::string_view key;          // runtime{} key
            std::string_view ollama_param; // /api/show parameters name
            std::string_view llama_param;  // /props default_generation_settings.params name ("" = not reported)
            bool integer;
        };
        constexpr std::array<ReadBack, 8> kReadBack{{
            {"temperature", "temperature", "temperature", false},
            {"topP", "top_p", "top_p", false},
            {"topK", "top_k", "top_k", true},
            {"minP", "min_p", "min_p", false},
            {"repeatPenalty", "repeat_penalty", "repeat_penalty", false},
            {"numPredict", "num_predict", "n_predict", true},
            {"gpuLayers", "num_gpu", "", true},
            {"threads", "num_thread", "", true},
        }};
        constexpr std::string_view kNumCtx = "num_ctx";

        [[nodiscard]] bool known_ollama_param(std::string_view name)
        {
            return name == kNumCtx
                || std::any_of(kReadBack.begin(), kReadBack.end(), [&](const ReadBack& r) { return r.ollama_param == name; });
        }

        [[nodiscard]] std::string trim(std::string_view text)
        {
            std::size_t begin = 0;
            std::size_t end = text.size();
            while (begin < end && std::isspace(static_cast<unsigned char>(text[begin])))
            {
                ++begin;
            }
            while (end > begin && std::isspace(static_cast<unsigned char>(text[end - 1])))
            {
                --end;
            }
            return std::string(text.substr(begin, end - begin));
        }

        // A value as JSON text: an integer knob as an integer, a real rounded
        // to 1e-6 (llama-server reports float32 values: 0.800000011920929).
        [[nodiscard]] std::string value_text(double value, bool integer)
        {
            if (integer && std::abs(value) < 9.0e15)
            {
                return json(static_cast<long long>(std::llround(value))).dump();
            }
            return json(std::round(value * 1.0e6) / 1.0e6).dump();
        }

        // The first 300 bytes of a body, one line, for an error message.
        [[nodiscard]] std::string snippet(const std::string& body)
        {
            const json doc = json::parse(body, nullptr, false);
            if (doc.is_object() && doc.contains("error") && doc["error"].is_string())
            {
                return doc["error"].get<std::string>();
            }
            std::string out = body.substr(0, 300);
            std::replace_if(out.begin(), out.end(), [](char c) { return c == '\n' || c == '\r'; }, ' ');
            return out;
        }

        [[nodiscard]] std::string millis(std::chrono::milliseconds ms)
        {
            return std::to_string(ms.count()) + " ms";
        }

        struct Reply
        {
            int status = 0;
            std::string body;
            std::string error; // transport / cap; empty = an HTTP answer arrived
        };

        // One bounded request: connect + read timeouts, a byte cap on the
        // body, an optional line cap and a total deadline (real time: this is
        // real network I/O, not a supervisor schedule). No log, no retry.
        // `abandoned` (may be null): set once nobody waits for the answer any
        // more -- the body is not read further.
        [[nodiscard]] Reply perform(bool post, const std::string& base_url, const std::string& path, const std::string& body, const std::string& token,
            const AdminLimits& limits, std::optional<std::chrono::milliseconds> deadline, std::size_t max_lines, const std::atomic<bool>* abandoned)
        {
            Reply reply;
            const std::string label = std::string(post ? "POST " : "GET ") + path;
            try
            {
                httplib::Client client(base_url);
                if (!client.is_valid())
                {
                    reply.error = label + ": the server URL cannot be used";
                    return reply;
                }
                const auto split = [](std::chrono::milliseconds ms) {
                    const auto sec = std::chrono::duration_cast<std::chrono::seconds>(ms);
                    return std::pair<time_t, time_t>(static_cast<time_t>(sec.count()),
                        static_cast<time_t>(std::chrono::duration_cast<std::chrono::microseconds>(ms - sec).count()));
                };
                const auto [connect_s, connect_us] = split(limits.connect_timeout);
                const auto [read_s, read_us] = split(limits.read_timeout);
                client.set_connection_timeout(connect_s, connect_us);
                client.set_read_timeout(read_s, read_us);
                client.set_write_timeout(read_s, read_us);
                httplib::Headers headers;
                if (!token.empty())
                {
                    headers.emplace("Authorization", "Bearer " + token);
                }
                std::string received;
                std::size_t lines = 0;
                bool too_big = false;
                bool too_many_lines = false;
                bool too_late = false;
                const auto started = std::chrono::steady_clock::now();
                const auto receiver = [&](const char* data, std::size_t length) {
                    if (abandoned != nullptr && abandoned->load(std::memory_order_relaxed))
                    {
                        return false;
                    }
                    if (received.size() + length > limits.max_body_bytes)
                    {
                        too_big = true;
                        return false;
                    }
                    received.append(data, length);
                    lines += static_cast<std::size_t>(std::count(data, data + length, '\n'));
                    if (max_lines != 0 && lines > max_lines)
                    {
                        too_many_lines = true;
                        return false;
                    }
                    if (deadline && std::chrono::steady_clock::now() - started > *deadline)
                    {
                        too_late = true;
                        return false;
                    }
                    return true;
                };
                const auto result = post ? client.Post(path, headers, body, "application/json", receiver) : client.Get(path, headers, receiver);
                if (too_big)
                {
                    reply.error = label + ": the answer is larger than " + std::to_string(limits.max_body_bytes) + " bytes; abandoned";
                    return reply;
                }
                if (too_many_lines)
                {
                    reply.error = label + ": more than " + std::to_string(max_lines) + " status lines; abandoned";
                    return reply;
                }
                if (too_late)
                {
                    reply.error = label + ": did not finish within " + millis(*deadline) + "; abandoned";
                    return reply;
                }
                if (!result)
                {
                    reply.error = label + ": " + httplib::to_string(result.error());
                    return reply;
                }
                reply.status = result->status;
                reply.body = received.empty() ? result->body : std::move(received);
            }
            catch (const std::exception& e)
            {
                reply.error = label + ": " + e.what();
            }
            return reply;
        }

        // R-2b: perform() made cancellable. With a token that can stop, the
        // call runs on an I/O thread of its own (detached; it owns copies of
        // everything it reads) and this waits for its answer OR the stop: on
        // the stop it returns "cancelled" at once and nothing waits for that
        // thread -- it ends on its own connect/read timeouts (bounded by
        // `limits`). Not httplib's Client::stop(): measured on Windows, a
        // shutdown() of the socket does not wake the WSAPoll a blocked read
        // sits in, so the call only ended at its read timeout. A default
        // token: perform() on this thread, exactly as before.
        [[nodiscard]] Reply request(bool post, const std::string& base_url, const std::string& path, const std::string& body, const std::string& token,
            const AdminLimits& limits, std::optional<std::chrono::milliseconds> deadline, std::size_t max_lines, const std::stop_token& stop)
        {
            const std::string label = std::string(post ? "POST " : "GET ") + path;
            const auto cancelled = [&label] { return Reply{.status = 0, .body = {}, .error = label + ": cancelled (the model host no longer needs the answer)"}; };
            if (stop.stop_requested())
            {
                return cancelled();
            }
            if (!stop.stop_possible())
            {
                return perform(post, base_url, path, body, token, limits, deadline, max_lines, nullptr);
            }
            struct Call
            {
                std::mutex mutex;
                std::condition_variable_any done_cv;
                bool done = false;
                std::atomic<bool> abandoned{false};
                Reply reply;
            };
            auto call = std::make_shared<Call>();
            try
            {
                std::thread([call, post, base_url, path, body, token, limits, deadline, max_lines] {
                    Reply reply;
                    try
                    {
                        reply = perform(post, base_url, path, body, token, limits, deadline, max_lines, &call->abandoned);
                    }
                    catch (...)
                    {
                        // perform() turns std::exception into an error; anything else must not end the process from a detached thread.
                        reply.error = std::string(post ? "POST " : "GET ") + path + ": the request failed";
                    }
                    {
                        std::lock_guard<std::mutex> lock(call->mutex);
                        call->reply = std::move(reply);
                        call->done = true;
                    }
                    call->done_cv.notify_all();
                }).detach();
            }
            catch (const std::exception& e)
            {
                return Reply{.status = 0, .body = {}, .error = label + ": no I/O thread (" + e.what() + ")"};
            }
            std::unique_lock<std::mutex> lock(call->mutex);
            if (!call->done_cv.wait(lock, stop, [&call] { return call->done; }))
            {
                call->abandoned.store(true, std::memory_order_relaxed);
                return cancelled();
            }
            return std::move(call->reply);
        }

        // The /api/create stream: one JSON object per line; an "error" line
        // fails it; success = the last status is "success".
        [[nodiscard]] std::expected<void, std::string> check_create_stream(const std::string& body)
        {
            std::string last_status;
            std::size_t start = 0;
            while (start <= body.size())
            {
                const std::size_t end = std::min(body.find('\n', start), body.size());
                const std::string line = trim(std::string_view(body).substr(start, end - start));
                start = end + 1;
                if (line.empty())
                {
                    continue;
                }
                const json doc = json::parse(line, nullptr, false);
                if (!doc.is_object())
                {
                    return std::unexpected("an unreadable status line: " + line.substr(0, 120));
                }
                if (const auto error = doc.find("error"); error != doc.end())
                {
                    return std::unexpected(error->is_string() ? error->get<std::string>() : error->dump());
                }
                if (const auto status = doc.find("status"); status != doc.end() && status->is_string())
                {
                    last_status = status->get<std::string>();
                }
            }
            if (last_status != "success")
            {
                return std::unexpected(last_status.empty() ? std::string("the stream ended without a status")
                                                           : "the stream ended at status \"" + last_status + "\", not \"success\"");
            }
            return {};
        }

        [[nodiscard]] std::expected<void, std::string> post_create(
            const std::string& base_url, const json& body, const AdminLimits& limits, const std::stop_token& stop)
        {
            const Reply reply = request(true, base_url, "/api/create", body.dump(), {}, limits, limits.create_deadline, limits.max_status_lines, stop);
            if (!reply.error.empty())
            {
                return std::unexpected(reply.error);
            }
            if (reply.status != 200)
            {
                return std::unexpected("HTTP " + std::to_string(reply.status) + ": " + snippet(reply.body));
            }
            return check_create_stream(reply.body);
        }

        [[nodiscard]] std::set<std::string> set_keys(const RuntimeSettings& runtime)
        {
            std::set<std::string> keys;
            // Named local: items() keeps only a pointer to its json, so a temporary here would dangle.
            const json settings = to_json(runtime);
            for (const auto& [key, ignored] : settings.items())
            {
                (void)ignored;
                keys.insert(key);
            }
            return keys;
        }
    } // namespace

    std::string derived_model_name(std::string_view model)
    {
        return std::string(model) + std::string(kDerivedModelSuffix);
    }

    json render_create_parameters(int num_ctx, const RuntimeSettings& runtime)
    {
        json out = json::object();
        out[std::string(kNumCtx)] = num_ctx;
        for (const auto& [name, text] : ollama_modelfile_parameters(runtime))
        {
            out[name] = json::parse(text); // the table renders numbers only
        }
        return out;
    }

    std::expected<std::string, std::string> render_create_modelfile(std::string_view model, int num_ctx, const RuntimeSettings& runtime)
    {
        auto text = render_modelfile(model, runtime);
        if (!text)
        {
            return std::unexpected(text.error().message);
        }
        return *text + "PARAMETER " + std::string(kNumCtx) + " " + std::to_string(num_ctx) + "\n";
    }

    std::expected<OllamaParameters, std::string> parse_show_parameters(std::string_view text)
    {
        OllamaParameters out;
        std::size_t start = 0;
        int line_number = 0;
        while (start <= text.size())
        {
            const std::size_t end = std::min(text.find('\n', start), text.size());
            const std::string line = trim(text.substr(start, end - start));
            start = end + 1;
            ++line_number;
            if (line.empty())
            {
                continue;
            }
            const auto gap = std::find_if(line.begin(), line.end(), [](unsigned char c) { return std::isspace(c) != 0; });
            const std::string name(line.begin(), gap);
            const std::string value = trim(std::string_view(line).substr(name.size()));
            const std::string where = "parameters line " + std::to_string(line_number);
            if (!known_ollama_param(name))
            {
                continue; // stop, mirostat, ...: not ours
            }
            if (value.empty())
            {
                return std::unexpected(where + ": " + name + " has no value");
            }
            double number = 0.0;
            const char* first = value.data();
            const char* last = value.data() + value.size();
            const auto parsed = std::from_chars(first, last, number);
            if (parsed.ec != std::errc{} || parsed.ptr != last || !std::isfinite(number))
            {
                return std::unexpected(where + ": " + name + " \"" + value + "\" is not a number");
            }
            if (!out.emplace(name, number).second)
            {
                return std::unexpected(where + ": " + name + " appears twice");
            }
        }
        return out;
    }

    bool same_parameters(const OllamaParameters& a, const OllamaParameters& b)
    {
        if (a.size() != b.size())
        {
            return false;
        }
        for (const auto& [name, value] : a)
        {
            const auto it = b.find(name);
            if (it == b.end())
            {
                return false;
            }
            const double scale = std::max({1.0, std::abs(value), std::abs(it->second)});
            if (std::abs(value - it->second) > 1.0e-6 * scale)
            {
                return false;
            }
        }
        return true;
    }

    OllamaParameters expected_derived_parameters(const OllamaParameters& base, const json& rendered)
    {
        OllamaParameters out;
        for (const auto& [name, value] : base)
        {
            if (known_ollama_param(name))
            {
                out[name] = value;
            }
        }
        if (rendered.is_object())
        {
            for (const auto& [name, value] : rendered.items())
            {
                if (value.is_number())
                {
                    out[name] = value.get<double>();
                }
            }
        }
        return out;
    }

    std::expected<std::optional<OllamaParameters>, std::string> show(
        const std::string& base_url, const std::string& name, const AdminLimits& limits, std::stop_token stop)
    {
        const Reply reply = request(true, base_url, "/api/show", json{{"model", name}}.dump(), {}, limits, std::nullopt, 0, stop);
        const std::string label = "ollama /api/show \"" + name + "\"";
        if (!reply.error.empty())
        {
            return std::unexpected(label + ": " + reply.error);
        }
        if (reply.status == 404)
        {
            return std::optional<OllamaParameters>{};
        }
        if (reply.status != 200)
        {
            return std::unexpected(label + ": HTTP " + std::to_string(reply.status) + ": " + snippet(reply.body));
        }
        const json doc = json::parse(reply.body, nullptr, false);
        if (!doc.is_object())
        {
            return std::unexpected(label + ": the answer is not a JSON object");
        }
        const auto parameters = doc.find("parameters");
        if (parameters == doc.end() || parameters->is_null())
        {
            return std::optional<OllamaParameters>(OllamaParameters{});
        }
        if (!parameters->is_string())
        {
            return std::unexpected(label + ": \"parameters\" is not a string");
        }
        auto parsed = parse_show_parameters(parameters->get<std::string>());
        if (!parsed)
        {
            return std::unexpected(label + ": " + parsed.error());
        }
        return std::optional<OllamaParameters>(std::move(*parsed));
    }

    std::expected<void, std::string> create_derived(const std::string& base_url, const std::string& model, int num_ctx, const RuntimeSettings& runtime,
        const AdminLimits& limits, std::stop_token stop)
    {
        const std::string derived = derived_model_name(model);
        const std::string label = "ollama /api/create \"" + derived + "\"";
        const json json_form{{"model", derived}, {"from", model}, {"parameters", render_create_parameters(num_ctx, runtime)}, {"stream", true}};
        auto first = post_create(base_url, json_form, limits, stop);
        if (first)
        {
            return {};
        }
        if (first.error().rfind("HTTP 400:", 0) != 0)
        {
            return std::unexpected(label + ": " + first.error());
        }
        // 10.1: a server that does not take the JSON `parameters` form gets
        // the Modelfile text the same table renders -- once.
        const auto modelfile = render_create_modelfile(model, num_ctx, runtime);
        if (!modelfile)
        {
            return std::unexpected(label + ": " + first.error() + "; the Modelfile form cannot be rendered: " + modelfile.error());
        }
        const json text_form{{"model", derived}, {"name", derived}, {"modelfile", *modelfile}, {"stream", true}};
        auto second = post_create(base_url, text_form, limits, stop);
        if (second)
        {
            return {};
        }
        return std::unexpected(label + ": " + first.error() + "; Modelfile form: " + second.error());
    }

    std::map<std::string, std::string> ollama_effective(const RuntimeSettings& runtime, const OllamaParameters& derived)
    {
        std::map<std::string, std::string> out;
        const auto keys = set_keys(runtime);
        for (const ReadBack& row : kReadBack)
        {
            const auto it = derived.find(std::string(row.ollama_param));
            if (keys.contains(std::string(row.key)) && it != derived.end())
            {
                out[std::string(row.key)] = value_text(it->second, row.integer);
            }
        }
        return out;
    }

    std::map<std::string, std::string> llama_effective_from_props(const json& props, const RuntimeSettings& runtime)
    {
        std::map<std::string, std::string> out;
        if (!props.is_object())
        {
            return out;
        }
        const auto settings = props.find("default_generation_settings");
        if (settings == props.end() || !settings->is_object())
        {
            return out;
        }
        const auto params = settings->find("params");
        if (params == settings->end() || !params->is_object())
        {
            return out;
        }
        const auto keys = set_keys(runtime);
        for (const ReadBack& row : kReadBack)
        {
            if (row.llama_param.empty() || !keys.contains(std::string(row.key)))
            {
                continue;
            }
            const auto it = params->find(std::string(row.llama_param));
            if (it != params->end() && it->is_number() && std::isfinite(it->get<double>()))
            {
                out[std::string(row.key)] = value_text(it->get<double>(), row.integer);
            }
        }
        return out;
    }

    PostReadyResult ensure_ollama_derived_model(const PostReadyContext& context, const AdminLimits& limits)
    {
        PostReadyResult result;
        const auto& desired = context.entry.desired;
        const std::string& model = desired.model;
        const std::string derived = derived_model_name(model);
        const auto fail = [&](std::string why) {
            result.error = redact_secret(why, context.api_key);
            return result;
        };
        const auto base = show(context.base_url, model, limits, context.stop);
        if (!base)
        {
            return fail(base.error());
        }
        if (!*base)
        {
            return fail("the base model \"" + model + "\" is not in this Ollama (pull it first); \"" + derived + "\" not created");
        }
        const json rendered = render_create_parameters(desired.context_tokens, desired.runtime);
        const OllamaParameters wanted = expected_derived_parameters(**base, rendered);
        auto current = show(context.base_url, derived, limits, context.stop);
        if (!current)
        {
            return fail(current.error());
        }
        if (!*current || !same_parameters(**current, wanted))
        {
            if (const auto created = create_derived(context.base_url, model, desired.context_tokens, desired.runtime, limits, context.stop); !created)
            {
                return fail(created.error());
            }
            current = show(context.base_url, derived, limits, context.stop);
            if (!current)
            {
                return fail(current.error());
            }
            if (!*current)
            {
                return fail("ollama /api/create \"" + derived + "\" said success but /api/show does not find it");
            }
        }
        // What the server reports is the effective value -- even where it
        // differs from what was asked (shown side by side in the status).
        result.derived_model = derived;
        result.effective = ollama_effective(desired.runtime, **current);
        return result;
    }

    PostReadyResult read_llama_generation_settings(const PostReadyContext& context, const AdminLimits& limits)
    {
        PostReadyResult result;
        const auto& runtime = context.entry.desired.runtime;
        const auto keys = set_keys(runtime);
        const bool any_readable = std::any_of(kReadBack.begin(), kReadBack.end(),
            [&](const ReadBack& row) { return !row.llama_param.empty() && keys.contains(std::string(row.key)); });
        if (!any_readable)
        {
            return result; // nothing /props could report: every knob is "as set"
        }
        const Reply reply = request(false, context.base_url, "/props", {}, context.api_key, limits, std::nullopt, 0, context.stop);
        if (!reply.error.empty())
        {
            result.error = redact_secret("llama-server " + reply.error, context.api_key);
            return result;
        }
        if (reply.status != 200)
        {
            result.error = redact_secret("llama-server GET /props: HTTP " + std::to_string(reply.status) + ": " + snippet(reply.body), context.api_key);
            return result;
        }
        result.effective = llama_effective_from_props(json::parse(reply.body, nullptr, false), runtime);
        return result;
    }

    PostReadyHook make_post_ready_hook(AdminLimits limits)
    {
        return [limits](const PostReadyContext& context) -> PostReadyResult {
            if (context.entry.desired.runtime.empty())
            {
                return {}; // no runtime block: nothing to apply or read
            }
            if (context.entry.desired.kind == ServerKind::ollama)
            {
                return ensure_ollama_derived_model(context, limits);
            }
            return read_llama_generation_settings(context, limits);
        };
    }
} // namespace kaarne::ModelHost
