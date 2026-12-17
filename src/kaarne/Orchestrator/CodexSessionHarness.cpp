// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Orchestrator/CodexSessionHarness.hpp"
#include "kaarne/Orchestrator/MemoryContextInjection.hpp" // kMaxMemoryContextBytes

#include "kaarne/Orchestrator/SecretRedaction.hpp"
#include "kaarne/Orchestrator/ToolResultReceipt.hpp"
#include "kaarne/Orchestrator/UserMessage.hpp"
#include "kaarne/Storage/TranscriptEvents.hpp" // kKaarneEventVersion
#include "kaarne/LogPath.hpp"
#include "kaarne/TextUtils.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <ctime>
#include <random>
#include <regex>
#include <utility>

// See CodexSessionHarness.hpp for the thread
// map and the provenance of each piece.

namespace kaarne::Orchestrator
{
    namespace
    {
        [[nodiscard]] Error codex_error(std::string message)
        {
            return Error{.code = 0, .message = std::move(message)};
        }

        [[nodiscard]] std::int64_t number_or_zero(const nlohmann::json& object, const char* key)
        {
            if (!object.is_object() || !object.contains(key) || !object.at(key).is_number())
            {
                return 0;
            }
            return object.at(key).is_number_integer() ? object.at(key).get<std::int64_t>()
                                                       : static_cast<std::int64_t>(object.at(key).get<double>());
        }

        constexpr std::size_t kProviderErrorScanBytes = 8 * 1024; // bounds the redaction regexes' input
        constexpr std::size_t kProviderErrorBytes = 2000;
        constexpr std::size_t kProviderErrorLogBytes = 300;

        // A provider error message is shown verbatim except
        // for credentials. There is no shared redaction helper (the only one
        // in the tree is ToolsOrchestrator's private command-line redactor),
        // so this is the narrow set a provider/HTTP error can plausibly echo:
        // key=value / "key": "value" pairs for secret-ish names, Authorization
        // schemes, well-known token prefixes, JWTs, and any long opaque run.
        [[nodiscard]] std::string redact_provider_message(std::string_view message, std::size_t max_bytes = kProviderErrorBytes)
        {
            static const std::regex kPairs(
                R"((api[_-]?key|access[_-]?token|refresh[_-]?token|id[_-]?token|auth[_-]?token|token|secret|password|passwd|authorization)(["']?\s*[:=]\s*["']?)(?:bearer\s+|basic\s+)?[^\s"',;&]+)",
                std::regex::icase | std::regex::optimize);
            static const std::regex kScheme(R"(\b(bearer|basic)\s+[A-Za-z0-9._~+/=-]{8,})", std::regex::icase | std::regex::optimize);
            static const std::regex kPrefixed(R"(\b(?:sk-|gh[pousr]_|github_pat_|xox[baprs]-|AKIA)[A-Za-z0-9_-]{8,})", std::regex::optimize);
            static const std::regex kJwt(R"(\beyJ[A-Za-z0-9_-]{8,}\.[A-Za-z0-9_-]{8,}(?:\.[A-Za-z0-9_-]*)?)", std::regex::optimize);
            static const std::regex kOpaque(R"([A-Za-z0-9_+=-]{40,})", std::regex::optimize);
            auto text = kaarne::truncate_utf8_safe(message, kProviderErrorScanBytes);
            text = std::regex_replace(text, kPairs, "$1$2[redacted]");
            text = std::regex_replace(text, kScheme, "$1 [redacted]");
            text = std::regex_replace(text, kPrefixed, "[redacted]");
            text = std::regex_replace(text, kJwt, "[redacted]");
            text = std::regex_replace(text, kOpaque, "[redacted]");
            // The same function the raw-frame persistence uses, so an
            // error line cannot carry what the persisted frame no longer does.
            text = redact_secrets(text).text;
            return kaarne::truncate_utf8_safe(text, max_bytes);
        }

        // Text the app-server chose (method, ids, server/tool names,
        // prompt) shown in one line: redacted, control characters (a forged
        // log line, a broken transcript) folded to spaces, and capped.
        [[nodiscard]] std::string one_line_bounded(std::string_view text, std::size_t max_bytes)
        {
            auto out = redact_provider_message(text);
            std::replace_if(
                out.begin(), out.end(), [](char c) { return static_cast<unsigned char>(c) < 0x20 || c == 0x7f; }, ' ');
            return kaarne::truncate_utf8_safe(out, max_bytes);
        }

        [[nodiscard]] std::string string_member(const nlohmann::json& object, const char* key)
        {
            if (object.is_object())
            {
                if (const auto found = object.find(key); found != object.end() && found->is_string())
                {
                    return found->get<std::string>();
                }
            }
            return {};
        }

        using Json = nlohmann::json;

        // ---- tool item projection helpers ------------------
        constexpr std::size_t kToolInputBytes = 2000;        // serialized arguments kept in a tool_use input
        constexpr std::size_t kToolInputWalkBytes = 16 * 1024; // larger arguments are not walked, only previewed
        constexpr std::size_t kToolStringBytes = 1000;       // one string leaf of the arguments
        constexpr std::size_t kToolOutputBytes = 4096;       // stdout / diff / tool text kept in a tool_result
        constexpr std::size_t kToolNameBytes = 120;
        constexpr std::size_t kToolPathBytes = 500;
        constexpr std::size_t kDecidedByBytes = 120; // The decider label of an approval note
        constexpr std::size_t kToolChanges = 20;

        [[nodiscard]] bool is_tool_item_type(std::string_view type)
        {
            return type == "mcpToolCall" || type == "commandExecution" || type == "fileChange" || type == "dynamicToolCall";
        }

        // Names/paths the app-server chose, shown as one line without
        // credential redaction (a long path component is not a secret).
        [[nodiscard]] std::string clean_text(std::string_view text, std::size_t max_bytes)
        {
            auto out = kaarne::truncate_utf8_safe(text, max_bytes);
            std::replace_if(
                out.begin(), out.end(), [](char c) { return static_cast<unsigned char>(c) < 0x20 || c == 0x7f; }, ' ');
            return out;
        }

        [[nodiscard]] bool secret_key(std::string key)
        {
            std::transform(key.begin(), key.end(), key.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            for (const char* needle : {"token", "secret", "password", "passwd", "api_key", "apikey", "api-key", "authorization", "credential"})
            {
                if (key.find(needle) != std::string::npos)
                {
                    return true;
                }
            }
            return false;
        }

        [[nodiscard]] Json redact_json(const Json& value, int depth)
        {
            if (depth > 8)
            {
                return "[...]";
            }
            if (value.is_string())
            {
                return redact_provider_message(value.get_ref<const std::string&>(), kToolStringBytes);
            }
            if (value.is_object())
            {
                Json out = Json::object();
                for (const auto& [key, member] : value.items())
                {
                    out[key] = (member.is_string() && secret_key(key)) ? Json("[redacted]") : redact_json(member, depth + 1);
                }
                return out;
            }
            if (value.is_array())
            {
                Json out = Json::array();
                for (const auto& member : value)
                {
                    if (out.size() >= 50)
                    {
                        break;
                    }
                    out.push_back(redact_json(member, depth + 1));
                }
                return out;
            }
            return value;
        }

        [[nodiscard]] std::string dump_lossy(const Json& value)
        {
            return value.dump(-1, ' ', false, Json::error_handler_t::replace);
        }

        // Arguments the model chose, as the tool_use `input`: secrets redacted
        // per leaf (the structure survives), bounded in total. Anything over
        // the bound becomes {truncated:true, preview:<redacted text>}.
        [[nodiscard]] Json bounded_input(const Json& value)
        {
            auto text = dump_lossy(value);
            if (text.size() <= kToolInputWalkBytes)
            {
                Json redacted = redact_json(value, 0);
                auto dumped = dump_lossy(redacted);
                if (dumped.size() <= kToolInputBytes)
                {
                    return redacted;
                }
                text = std::move(dumped);
            }
            return Json{{"truncated", true}, {"preview", redact_provider_message(text, kToolInputBytes)}};
        }

        // stdout / diff / tool text: redacted, capped, and marked when cut.
        [[nodiscard]] std::string bounded_output(std::string_view text)
        {
            auto out = redact_provider_message(text, kToolOutputBytes);
            if (text.size() > kToolOutputBytes)
            {
                out += "\n[... output truncated]";
            }
            return out;
        }

        [[nodiscard]] std::string change_type(const Json& change)
        {
            return change.is_object() && change.contains("kind") && change.at("kind").is_object()
                ? string_member(change.at("kind"), "type")
                : std::string{};
        }

        [[nodiscard]] Json tool_use_input(const Json& item, std::string_view type)
        {
            if (type == "commandExecution")
            {
                return Json{{"command", redact_provider_message(string_member(item, "command"), kToolInputBytes)}};
            }
            if (type == "fileChange")
            {
                Json changes = Json::array();
                std::string first_path;
                std::size_t total = 0;
                if (item.contains("changes") && item.at("changes").is_array())
                {
                    for (const auto& change : item.at("changes"))
                    {
                        if (!change.is_object())
                        {
                            continue;
                        }
                        const auto path = clean_text(string_member(change, "path"), kToolPathBytes);
                        if (total++ == 0)
                        {
                            first_path = path;
                        }
                        if (changes.size() < kToolChanges)
                        {
                            Json kind = Json::object();
                            kind["type"] = clean_text(change_type(change), kToolNameBytes);
                            if (const auto source = change.find("kind"); source != change.end())
                            {
                                const auto moved = string_member(*source, "move_path");
                                if (!moved.empty())
                                {
                                    kind["move_path"] = clean_text(moved, kToolPathBytes);
                                }
                            }
                            changes.push_back({{"path", path}, {"kind", std::move(kind)}});
                        }
                    }
                }
                Json input{{"changes", std::move(changes)}};
                if (!first_path.empty())
                {
                    input["file_path"] = first_path;
                }
                if (total > kToolChanges)
                {
                    input["more_changes"] = total - kToolChanges;
                }
                return input;
            }
            const auto arguments = item.find("arguments");
            if (arguments == item.end() || arguments->is_null())
            {
                return Json::object();
            }
            return bounded_input(*arguments);
        }

        [[nodiscard]] std::string tool_use_name(const Json& item, std::string_view type)
        {
            if (type == "mcpToolCall")
            {
                return "mcp__" + clean_text(string_member(item, "server"), kToolNameBytes) + "__" +
                    clean_text(string_member(item, "tool"), kToolNameBytes);
            }
            if (type == "commandExecution")
            {
                return "Bash";
            }
            if (type == "fileChange")
            {
                std::string first;
                if (item.contains("changes") && item.at("changes").is_array() && !item.at("changes").empty())
                {
                    first = change_type(item.at("changes").at(0));
                }
                return first == "add" ? "Write" : first == "delete" ? "Delete" : "Edit";
            }
            const auto ns = clean_text(string_member(item, "namespace"), kToolNameBytes);
            return (ns.empty() ? std::string{} : ns + "__") + clean_text(string_member(item, "tool"), kToolNameBytes);
        }

        // The tool_result text of a finished item and whether it is an error.
        struct ToolOutcome
        {
            std::string text;
            bool is_error = false;
        };

        [[nodiscard]] std::string text_items(const Json& items, const char* text_type)
        {
            std::string out;
            if (!items.is_array())
            {
                return out;
            }
            for (const auto& entry : items)
            {
                if (entry.is_object() && string_member(entry, "type") == text_type && entry.contains("text") && entry.at("text").is_string())
                {
                    if (!out.empty())
                    {
                        out += '\n';
                    }
                    out += entry.at("text").get<std::string>();
                    if (out.size() > kToolOutputBytes * 2)
                    {
                        break; // enough to fill the cap; never copy an unbounded payload
                    }
                }
            }
            return out;
        }

        [[nodiscard]] ToolOutcome tool_outcome(const Json& item, std::string_view type)
        {
            const auto status = string_member(item, "status");
            ToolOutcome outcome;
            outcome.is_error = status != "completed";
            if (status == "declined")
            {
                outcome.text = type == "commandExecution"
                    ? "Declined: Codex asked for approval to run this command and it was refused, so the command did not run."
                    : "Declined: Codex asked for approval to apply this change and it was refused, so nothing was changed.";
                return outcome;
            }
            std::string text;
            if (type == "mcpToolCall")
            {
                const auto error = item.find("error");
                if (status == "failed" || (error != item.end() && error->is_object()))
                {
                    text = error != item.end() ? string_member(*error, "message") : std::string{};
                    if (text.empty())
                    {
                        text = "The MCP tool call failed (the app-server sent no error text).";
                    }
                    outcome.is_error = true;
                }
                else if (const auto result = item.find("result"); result != item.end() && result->is_object())
                {
                    if (const auto content = result->find("content"); content != result->end())
                    {
                        text = text_items(*content, "text");
                    }
                    if (text.empty())
                    {
                        if (const auto structured = result->find("structuredContent"); structured != result->end() && !structured->is_null())
                        {
                            text = dump_lossy(*structured);
                        }
                    }
                }
            }
            else if (type == "commandExecution")
            {
                if (const auto output = item.find("aggregatedOutput"); output != item.end() && output->is_string())
                {
                    text = output->get<std::string>();
                }
                if (const auto exit = item.find("exitCode"); exit != item.end() && exit->is_number_integer())
                {
                    text = bounded_output(text);
                    text += std::string(text.empty() ? "" : "\n") + "exit code " + std::to_string(exit->get<std::int64_t>());
                    outcome.text = std::move(text);
                    return outcome;
                }
            }
            else if (type == "fileChange")
            {
                std::size_t shown = 0;
                if (item.contains("changes") && item.at("changes").is_array())
                {
                    for (const auto& change : item.at("changes"))
                    {
                        if (!change.is_object())
                        {
                            continue;
                        }
                        if (++shown > kToolChanges || text.size() > kToolOutputBytes * 2)
                        {
                            break;
                        }
                        text += (text.empty() ? "" : "\n") + change_type(change) + " " + clean_text(string_member(change, "path"), kToolPathBytes) + "\n" +
                            string_member(change, "diff");
                    }
                }
            }
            else // dynamicToolCall
            {
                if (const auto content = item.find("contentItems"); content != item.end())
                {
                    text = text_items(*content, "inputText");
                }
                if (item.contains("success") && item.at("success").is_boolean() && !item.at("success").get<bool>())
                {
                    outcome.is_error = true;
                }
            }
            outcome.text = bounded_output(text);
            return outcome;
        }

        [[nodiscard]] bool remember_id(std::deque<std::string>& ids, const std::string& id, std::size_t limit)
        {
            if (std::find(ids.begin(), ids.end(), id) != ids.end())
            {
                return false;
            }
            ids.push_back(id);
            if (ids.size() > limit)
            {
                ids.pop_front();
            }
            return true;
        }

        // The same one-line shape every Orchestrator server.log writer uses
        // (ProcessSupervisor's write_process_log is private to it).
        void write_server_log(std::string_view line)
        {
            kaarne::append_server_log_line(line);
        }

        // The codexErrorInfo of a TurnError
        // {message, codexErrorInfo, additionalDetails} -- a bare label ("usageLimitExceeded", "other") or an object
        // with one key ({"httpConnectionFailed":{"httpStatusCode":503}}). The label goes to the turn_end's
        // error.code (the kaarne_event schema's field), the status to error.http_status; the auto-resume
        // classifier reads both (TranscriptEvents::codex_api_error_of).
        struct TurnErrorInfo
        {
            std::string code;
            std::int64_t http_status = 0;
        };
        [[nodiscard]] TurnErrorInfo turn_error_info(const nlohmann::json& error)
        {
            TurnErrorInfo info;
            if (!error.is_object())
            {
                return info;
            }
            const auto found = error.find("codexErrorInfo");
            if (found == error.end())
            {
                return info;
            }
            if (found->is_string())
            {
                info.code = one_line_bounded(found->get<std::string>(), 64);
            }
            else if (found->is_object() && found->size() == 1)
            {
                info.code = one_line_bounded(found->begin().key(), 64);
                const auto& detail = found->begin().value();
                if (detail.is_object())
                {
                    if (const auto status = detail.find("httpStatusCode"); status != detail.end() && status->is_number_integer())
                    {
                        info.http_status = status->get<std::int64_t>();
                    }
                }
            }
            return info;
        }
    } // namespace

    namespace
    {
        // An adapter's generation token. A per-daemon random
        // salt plus a process-wide counter: two adapters of one daemon never
        // share a token, and a token minted before a daemon restart cannot
        // collide with one minted after it.
        [[nodiscard]] std::string next_generation_token()
        {
            static const std::string salt = [] {
                std::random_device device;
                const std::uint64_t value = (static_cast<std::uint64_t>(device()) << 32) ^ device();
                char buffer[17] = {};
                std::snprintf(buffer, sizeof buffer, "%016llx", static_cast<unsigned long long>(value));
                return std::string(buffer);
            }();
            static std::atomic<std::uint64_t> counter{0};
            return "cg-" + salt + "-" + std::to_string(counter.fetch_add(1, std::memory_order_relaxed) + 1);
        }

        // Approval handles are unique per daemon, not per adapter: one
        // session's handle never names a record on another session.
        [[nodiscard]] std::string next_approval_handle()
        {
            static std::atomic<std::uint64_t> counter{0};
            return "codex-approval-" + std::to_string(counter.fetch_add(1, std::memory_order_relaxed) + 1);
        }

        [[nodiscard]] CodexThreadOptions with_approval_capture(CodexThreadOptions options)
        {
            options.capture_approval_requests = true; // the consumer exists: decide_approval
            return options;
        }

        constexpr std::size_t kApprovalCommandBytes = 2000;
        constexpr std::size_t kApprovalTextBytes = 500;
        constexpr std::size_t kApprovalIdBytes = 120;
        constexpr std::size_t kFileChangeItems = 64;
        constexpr std::size_t kMaxApprovals = 64; // mirrors the core's own cap (CodexHarness.cpp kMaxPendingApprovals)

        // ---- secret user-input answers never leave the adapter ----
        // A secret answer is written to the child's stdin (the response frame)
        // and nowhere else. Codex (or the model) may echo it back on stdout;
        // every persisted copy of that output -- the raw frames
        // (filter_persisted_output), the projected transcript lines and the
        // server.log lines -- carries this marker in its place.
        constexpr std::string_view kUserInputAnswerMarker = "[redacted:user-input-answer]";
        // Forms remembered per adapter (= per app-server process). A session
        // that exceeds this drops its OLDEST forms first (documented gap).
        constexpr std::size_t kMaxSecretForms = 1024;
        constexpr int kMaxScrubDepth = 128;

        [[nodiscard]] std::string json_string_body(const std::string& text)
        {
            auto quoted = nlohmann::json(text).dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
            return quoted.size() >= 2 ? quoted.substr(1, quoted.size() - 2) : std::string{};
        }

        // The raw answer, its JSON-string-escaped form (how it sits inside a
        // frame) and the doubly escaped form (inside a JSON document that is
        // itself carried as a string, e.g. a tool output).
        void add_secret_forms(std::vector<std::string>& forms, const std::string& secret)
        {
            if (secret.empty())
            {
                return;
            }
            const auto once = json_string_body(secret);
            const auto twice = json_string_body(once);
            for (const auto* form : {&secret, &once, &twice})
            {
                if (!form->empty() && std::find(forms.begin(), forms.end(), *form) == forms.end())
                {
                    forms.push_back(*form);
                }
            }
        }

        [[nodiscard]] bool contains_any(std::string_view text, const std::vector<std::string>& forms)
        {
            return std::any_of(forms.begin(), forms.end(), [&](const std::string& form) { return text.find(form) != std::string_view::npos; });
        }

        // Replaces the forms inside every string (and object key) of `value`.
        // False when the document is nested deeper than kMaxScrubDepth.
        [[nodiscard]] bool scrub_json_strings(nlohmann::ordered_json& value, const std::vector<std::string>& forms, std::size_t& count, int depth)
        {
            if (depth > kMaxScrubDepth)
            {
                return false;
            }
            if (value.is_string())
            {
                count += redact_literals(value.get_ref<std::string&>(), forms, kUserInputAnswerMarker);
                return true;
            }
            if (value.is_array())
            {
                for (auto& member : value)
                {
                    if (!scrub_json_strings(member, forms, count, depth + 1))
                    {
                        return false;
                    }
                }
                return true;
            }
            if (value.is_object())
            {
                nlohmann::ordered_json rebuilt = nlohmann::ordered_json::object();
                for (auto& item : value.items())
                {
                    std::string key = item.key();
                    count += redact_literals(key, forms, kUserInputAnswerMarker);
                    if (!scrub_json_strings(item.value(), forms, count, depth + 1))
                    {
                        return false;
                    }
                    rebuilt[key] = std::move(item.value());
                }
                value = std::move(rebuilt);
            }
            return true;
        }

        // One line of output (a JSON frame, or any text) with every secret
        // form replaced. Text holding none comes back byte-identical. A line
        // that parses as JSON is rewritten through its string values (it
        // stays valid JSON); a secret still present after that (outside a
        // string), or a line that does not parse, is replaced as plain text.
        [[nodiscard]] std::string scrub_secret_answers(std::string_view line, const std::vector<std::string>& forms, std::size_t& count)
        {
            // A producer may \u-escape characters of the answer, so a line with
            // a \u escape is walked as JSON even when no form matched its bytes.
            if (forms.empty() || (!contains_any(line, forms) && line.find("\\u") == std::string_view::npos))
            {
                return std::string(line);
            }
            const std::size_t count_before = count;
            std::string_view body = line;
            std::string_view ending;
            if (body.ends_with("\r\n"))
            {
                ending = body.substr(body.size() - 2);
                body.remove_suffix(2);
            }
            else if (body.ends_with('\n'))
            {
                ending = body.substr(body.size() - 1);
                body.remove_suffix(1);
            }
            std::string out;
            try
            {
                auto value = nlohmann::ordered_json::parse(body);
                if (scrub_json_strings(value, forms, count, 0))
                {
                    out = value.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
                }
            }
            catch (const nlohmann::json::exception&)
            {
                out.clear();
            }
            if (out.empty())
            {
                out.assign(body);
            }
            count += redact_literals(out, forms, kUserInputAnswerMarker); // never persisted, whatever it breaks
            if (count == count_before)
            {
                return std::string(line); // nothing secret in it: byte-identical
            }
            out += ending;
            return out;
        }
    } // namespace

    CodexSessionHarness::CodexSessionHarness(
        CodexThreadOptions options, std::chrono::milliseconds startup_timeout, std::string tool_receipt_server)
        : receipt_mcp_server_(std::move(tool_receipt_server)), generation_(next_generation_token()),
          core_(with_approval_capture(std::move(options))), startup_timeout_(startup_timeout)
    {
    }

    bool CodexSessionHarness::ready_on_start() const
    {
        return delivery_ready();
    }

    bool CodexSessionHarness::delivery_ready() const
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        return !failure_ && core_.ready() && writes_.empty();
    }

    std::expected<std::string, Error> CodexSessionHarness::encode_message(std::string_view stored)
    {
        auto prepared = prepare_delivery(stored);
        if (!prepared)
        {
            return std::unexpected(prepared.error());
        }
        return std::move(prepared->wire);
    }

    std::optional<Error> CodexSessionHarness::refuses_message(const std::vector<UserImageAttachment>& images) const
    {
        // The registry asks this before queueing (the sender
        // hears it at once, whatever the turn state); prepare_delivery asks
        // it again for a row that was stored anyway (a restart's drain).
        if (images.empty())
        {
            return std::nullopt;
        }
        return Error{.code = kDeliveryRefusedErrorCode,
            .message = "Codex attachment delivery is not implemented: this session cannot receive images (" +
                       std::to_string(images.size()) + " attached)"};
    }

    std::expected<PreparedDelivery, Error> CodexSessionHarness::prepare_delivery(std::string_view stored)
    {
        return prepare_delivery_with_memory(stored, {});
    }

    std::expected<PreparedDelivery, Error> CodexSessionHarness::prepare_delivery_with_memory(
        std::string_view stored, std::string_view memory_context)
    {
        // Envelope or legacy line (read_user_message reads both); an unknown
        // version fails closed and the stored row is retained by the owner.
        auto message = read_user_message(stored);
        if (!message)
        {
            return std::unexpected(message.error());
        }
        if (auto refused = refuses_message(message->images))
        {
            // Refuses this one message, not the session (the
            // worker drops the row with a visible line; nothing is disconnected).
            return std::unexpected(std::move(*refused));
        }
        const std::lock_guard<std::mutex> lock(mutex_);
        if (failure_)
        {
            return std::unexpected(*failure_);
        }
        if (!writes_.empty())
        {
            return std::unexpected(codex_error("Codex control frames must be delivered before user input"));
        }
        auto frame = core_.start_turn(message->text, memory_context);
        if (!frame)
        {
            return std::unexpected(codex_error(frame.error()));
        }
        const auto id = nlohmann::json::parse(*frame).at("id").get<std::string>();
        return PreparedDelivery{.wire = std::move(*frame), .request_id = id, .external_session_id = core_.thread_id()};
    }

    std::size_t CodexSessionHarness::observe_output(std::string_view)
    {
        // The bytes were already parsed by observe_control_output on the
        // reader thread; never parse them twice. Ready = one message.
        return delivery_ready() ? 1 : 0;
    }

    void CodexSessionHarness::fail_locked(std::string_view reason, std::string_view subtype)
    {
        if (failure_)
        {
            return;
        }
        // Capture the turn BEFORE the core
        // disconnects. A session whose child died mid-answer used to leave
        // nothing on the transcript, board or log (only an in-memory event).
        const auto active_turn = core_.turn_id();
        failure_ = codex_error(std::string(reason));
        (void)core_.disconnect(reason);
        writes_.clear();
        // Every outstanding interrupt becomes Unknown (broken promise): the
        // transport ended before an answer, which proves nothing either way.
        pending_interrupts_.clear();
        // Reserve room for a terminal error even when a stalled consumer hit
        // the event backlog bound. Normal protocol failures retain prior events.
        if (buffered_bytes_ >= kBufferedLimit)
        {
            events_.clear();
        }
        events_.push_back(CodexEvent{.kind = CodexEventKind::Error, .method = {}, .raw_json = {}, .message = std::string(reason)});
        deadline_.reset();

        // failure_ is already set, so a transcript-limit failure inside the
        // append returns at the top of this function (the line is dropped).
        const auto why = one_line_bounded(reason, kProviderErrorLogBytes);
        const std::string thread = core_.thread_id();
        const bool exited = subtype == "process_exited";
        // Kaarne ended this process on purpose (see
        // note_stop_requested) and this IS that ending -- the child gone, or
        // the worker stopped by the registry. Everything else below still
        // runs except the error line and terminal_failure_.
        const bool requested_stop = stop_requested_ && (exited || reason == "session delivery stopped");
        // A kaarne_event `error` (scope session) naming the turn
        // it cut short, if any -- not a turn_end: the provider never ended it.
        auto line = kaarne_event_locked("error", active_turn);
        line["scope"] = "session";
        line["subtype"] = std::string(subtype);
        line["message"] = std::string(exited ? "The Codex app-server process exited" : "The Codex app-server connection failed") + " (" +
            why + "). " + (active_turn.empty() ? "No turn was in progress. " : "The turn did not complete. ") + "Nothing was replayed.";
        line["reason"] = why;
        // Kept for the board (terminal_failure()), so lastHarnessError
        // never depends on how far back the transcript line now sits.
        if (!requested_stop)
        {
            const std::time_t now = std::time(nullptr);
            std::tm utc{};
#ifdef _WIN32
            gmtime_s(&utc, &now);
#else
            gmtime_r(&now, &utc);
#endif
            char stamp[32] = {};
            std::strftime(stamp, sizeof stamp, "%Y-%m-%d %H:%M:%S", &utc);
            terminal_failure_ = TerminalFailure{.message = line.at("message").get<std::string>(), .turn_id = active_turn, .at = stamp};
        }
        // The core dropped its captured approvals in disconnect();
        // nothing can be written to this process any more, so a pending
        // decision is simply gone (visible, and refused if clicked later).
        invalidate_approvals_locked("process_lost",
            "The Codex app-server connection ended, so this approval request was dropped unanswered; a later decision is refused.");
        // A tool item whose tool_use line was
        // projected but whose item/completed never came (the app-server died
        // inside the call, e.g. mid orchestrator(wait)) is closed here with an
        // error tool_result -- otherwise the transcript-derived tool-call
        // index keeps it open forever (board: stuckHint "tool ... running").
        // Same kaarne_event tool_result shape as project_tool_item_locked's.
        for (const auto& id : tool_items_started_)
        {
            if (std::find(tool_items_ended_.begin(), tool_items_ended_.end(), id) != tool_items_ended_.end())
            {
                continue;
            }
            const std::string text = std::string(requested_stop ? "The session was stopped"
                                                     : exited   ? "The Codex app-server process exited"
                                                                : "The Codex app-server connection failed") +
                " before this tool call completed; no result was received.";
            auto result = kaarne_event_locked("tool_result", active_turn, id);
            result["id"] = id;
            result["is_error"] = true;
            result["text"] = text;
            append_transcript_line_locked(result);
        }
        tool_items_ended_ = tool_items_started_; // every started item is now closed
        if (requested_stop)
        {
            pending_logs_.push_back("codex-session-stopped thread=" + thread + " turn=" + active_turn + " subtype=" + std::string(subtype) +
                                    " reason=" + why);
            return;
        }
        append_transcript_line_locked(line);
        pending_logs_.push_back("codex-session-failed thread=" + thread + " turn=" + active_turn + " subtype=" + std::string(subtype) +
                                " reason=" + why);
    }

    void CodexSessionHarness::note_stop_requested()
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        stop_requested_ = true;
    }

    std::vector<std::string> CodexSessionHarness::take_pending_logs_locked()
    {
        auto logs = std::exchange(pending_logs_, {});
        if (!secret_forms_.empty())
        {
            std::size_t scrubbed = 0;
            for (auto& line : logs)
            {
                line = scrub_secret_answers(line, secret_forms_, scrubbed); // Never an answer in server.log
            }
        }
        return logs;
    }

    void CodexSessionHarness::flush_pending_logs()
    {
        std::vector<std::string> logs;
        {
            const std::lock_guard<std::mutex> lock(mutex_);
            logs = take_pending_logs_locked();
        }
        // mutex_ is a leaf lock and never held across I/O.
        for (const auto& log : logs)
        {
            write_server_log(log);
        }
    }

    void CodexSessionHarness::observe_control_output(std::string_view chunk)
    {
        std::vector<std::string> logs;
        {
            const std::lock_guard<std::mutex> lock(mutex_);
            observe_control_output_locked(chunk);
            logs = take_pending_logs_locked();
        }
        // mutex_ is a leaf lock and never held across I/O: the server.log
        // lines the projection queued are written only now.
        for (const auto& line : logs)
        {
            write_server_log(line);
        }
    }

    void CodexSessionHarness::observe_control_output_locked(std::string_view chunk)
    {
        if (failure_)
        {
            return;
        }
        if (deadline_ && std::chrono::steady_clock::now() >= *deadline_)
        {
            fail_locked("Codex startup handshake timed out");
            return;
        }
        auto output = core_.receive(chunk);
        // The core's own reason for failing (its last
        // Error event; a non-fatal "request rejected" one never comes after the
        // fatal one), captured before the events are moved out below. The
        // generic constant used to hide it from server.log, the transcript and
        // lastHarnessError.
        std::string core_reason;
        if (core_.failed())
        {
            for (auto event = output.events.rbegin(); event != output.events.rend(); ++event)
            {
                if (event->kind == CodexEventKind::Error && !event->message.empty())
                {
                    core_reason = event->message;
                    break;
                }
            }
        }
        for (auto& reply : output.turn_replies)
        {
            // One unsettled turn is permitted. Bound this independently of
            // transcript draining so an absent outcome consumer fails closed.
            if (!delivery_replies_.empty())
            {
                fail_locked("Codex delivery reply was not consumed before another turn");
                return;
            }
            delivery_replies_.push_back(
                DeliveryReply{.request_id = std::move(reply.request_id), .accepted = reply.accepted, .turn_id = std::move(reply.turn_id)});
        }
        for (const auto& reply : output.interrupt_replies)
        {
            if (!reply.accepted)
            {
                // The app-server refused the interrupt (even one the
                // caller already abandoned): the turn runs on, so its later
                // failure is a real error again.
                interrupt_requested_turn_.clear();
            }
            const auto found = pending_interrupts_.find(reply.request_id);
            if (found == pending_interrupts_.end())
            {
                continue; // abandoned or late: no state
            }
            found->second.set_value(reply.accepted ? InterruptAcknowledgement::Acknowledged : InterruptAcknowledgement::Rejected);
            pending_interrupts_.erase(found);
        }
        for (auto& frame : output.writes)
        {
            buffered_bytes_ += frame.size();
            if (buffered_bytes_ >= kBufferedLimit)
            {
                fail_locked("Codex protocol output backlog exceeded its byte limit");
                return;
            }
            writes_.push_back(std::move(frame));
        }
        for (auto& event : output.events)
        {
            // A
            // completed orchestrator(wait)/build call from the configured
            // Kaarne server is parsed into a receipt HERE (the reader only
            // parses); the SessionDelivery worker settles it in the Store.
            // A malformed Kaarne marker or a changed payload fails the
            // session closed -- never a partially accepted batch.
            if (!receipt_mcp_server_.empty() && event.kind == CodexEventKind::Notification && event.method == "item/completed")
            {
                ToolResultFrameFacts facts;
                auto observed = observe_tool_result_receipts(event.raw_json, receipt_mcp_server_, core_.thread_id(), &facts);
                note_tool_result_frame(receipt_diagnostics_, std::move(facts), core_.thread_id(), std::chrono::steady_clock::now());
                if (!observed)
                {
                    fail_locked(observed.error().message);
                    return;
                }
                for (auto& receipt : *observed)
                {
                    if (receipt.batch.receipts.size() > kMaxToolResultReceipts - pending_tool_receipts_)
                    {
                        fail_locked("Codex tool-result receipt backlog exceeded its limit");
                        return;
                    }
                    pending_tool_receipts_ += receipt.batch.receipts.size();
                    tool_result_receipts_.push_back(std::move(receipt));
                }
            }
            // Project agent output, usage and turn
            // completion into kaarne_event transcript lines (the raw frames
            // the drain persists match none of the transcript parsers).
            project_event_locked(event);
            if (failure_)
            {
                return;
            }
            buffered_bytes_ += sizeof(CodexEvent) + event.raw_json.size() + event.method.size() + event.message.size();
            if (buffered_bytes_ >= kBufferedLimit)
            {
                fail_locked("Codex protocol output backlog exceeded its byte limit");
                return;
            }
            if (event.kind == CodexEventKind::Ready)
            {
                deadline_.reset();
            }
            events_.push_back(std::move(event));
        }
        if (core_.failed())
        {
            fail_locked(core_reason.empty() ? std::string("Codex protocol failed") : "Codex protocol failed: " + core_reason);
            return;
        }
        project_start_observability_locked();
    }

    void CodexSessionHarness::project_start_observability_locked()
    {
        if (failure_ || core_.thread_id().empty())
        {
            return;
        }
        const auto thread = core_.thread_id();
        if (!start_logged_)
        {
            start_logged_ = true;
            const auto& facts = core_.start_facts();
            pending_logs_.push_back("codex-thread-opened thread=" + thread + " instructionSources=" + std::to_string(facts.instruction_sources.size()) +
                                    " approval=" + clean_text(core_.options().approval_policy, 40) + "/" + clean_text(facts.approval_policy, 40) +
                                    " sandbox=" + clean_text(core_.options().sandbox, 40) + "/" + clean_text(facts.sandbox, 40));
        }
        const auto& mcp = core_.kaarne_mcp();
        const bool failed = mcp.status && *mcp.status == "failed";
        const auto server = std::string(kKaarneMcpServerName);
        // Self-correcting verdict (no delay, no grace timer): the observation always holds the LATEST
        // status, and the transcript follows it as problem episodes.
        //  - first problem (absent | failed): one kaarne_event `error` line (scope session);
        //  - a repeat of the same problem (a second `failed`, `failed` -> `starting` -> `failed`): nothing;
        //  - absent -> failed is a different problem: it gets its own error line;
        //  - `ready` while an episode is open: ONE recovery note, and the episode closes, so
        //    failed -> ready -> failed is error, recovery, error (each transition the user can see once);
        //  - `starting` / `cancelled` while an episode is open: nothing yet (not recovered);
        //  - ready / starting / cancelled / unreported with no open episode: nothing.
        if (!failed && !mcp.absent)
        {
            if (mcp_problem_projected_ != McpProblem::None && mcp.status && *mcp.status == "ready")
            {
                mcp_problem_projected_ = McpProblem::None;
                auto note = kaarne_event_locked("note", {});
                note["subtype"] = "mcp_server_recovered";
                note["message"] = "The Kaarne MCP server is now ready in this Codex session.";
                note["server"] = server;
                append_transcript_line_locked(note);
                pending_logs_.push_back("codex-mcp-server-recovered thread=" + thread + " server=" + server);
            }
            return;
        }
        const auto kind = failed ? McpProblem::Failed : McpProblem::Absent;
        if (mcp_problem_projected_ == kind)
        {
            return;
        }
        mcp_problem_projected_ = kind;
        const auto error = one_line_bounded(mcp.error, 500);
        std::string message;
        if (failed)
        {
            message = "The Kaarne MCP server failed to start in this Codex session" + (error.empty() ? std::string(" (the app-server sent no error text)") : " (" + error + ")") +
                      ". The model cannot call Kaarne tools in this session.";
        }
        else
        {
            message = "The Kaarne MCP server is not loaded in this Codex session (the app-server lists no `" + server +
                      "` server for the thread). The model cannot call Kaarne tools in this session.";
        }
        auto line = kaarne_event_locked("error", {});
        line["scope"] = "session";
        line["subtype"] = failed ? "mcp_server_failed" : "mcp_server_absent";
        line["message"] = message;
        line["server"] = server;
        if (failed)
        {
            line["error"] = nlohmann::json{{"message", error}}; // the app-server's own text (bounded, redacted), as in turn_end
        }
        append_transcript_line_locked(line);
        pending_logs_.push_back("codex-mcp-server-problem thread=" + thread + " server=" + server + " state=" + (failed ? "failed" : "absent") +
                                (error.empty() ? std::string{} : " error=" + kaarne::truncate_utf8_safe(error, kProviderErrorLogBytes)));
    }

    CodexSessionHarness::StartObservation CodexSessionHarness::start_observation() const
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        StartObservation out;
        out.thread_opened = !core_.thread_id().empty();
        if (!out.thread_opened)
        {
            return out;
        }
        const auto& facts = core_.start_facts();
        for (const auto& source : facts.instruction_sources)
        {
            out.instruction_sources.push_back(clean_text(source, kMaxStartFactBytes));
        }
        out.applied_approval_policy = clean_text(facts.approval_policy, kMaxStartFactBytes);
        out.applied_sandbox = clean_text(facts.sandbox, kMaxStartFactBytes);
        const auto& mcp = core_.kaarne_mcp();
        if (mcp.status)
        {
            out.mcp_kaarne = clean_text(*mcp.status, 40);
            out.mcp_error = one_line_bounded(mcp.error, 500);
        }
        else if (mcp.absent)
        {
            out.mcp_kaarne = "absent";
        }
        return out;
    }

    void CodexSessionHarness::append_transcript_line_locked(const nlohmann::json& line)
    {
        // A projected line (an agent message, a tool result, an
        // error text...) that repeats a secret user-input answer carries the
        // marker instead.
        std::size_t scrubbed = 0;
        const auto text = scrub_secret_answers(line.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace), secret_forms_, scrubbed);
        if (text.size() + 1 > kTranscriptLimit - std::min(kTranscriptLimit, transcript_.size()))
        {
            fail_locked("Codex transcript output backlog exceeded its byte limit");
            return;
        }
        transcript_ += text;
        transcript_ += '\n';
    }

    nlohmann::json CodexSessionHarness::kaarne_event_locked(std::string_view kind, std::string_view turn, std::string_view item, std::int64_t at_ms)
    {
        const auto thread = core_.thread_id();
        const auto text_or_null = [](std::string_view value) { return value.empty() ? nlohmann::json(nullptr) : nlohmann::json(std::string(value)); };
        return nlohmann::json{{"kaarne_event", Storage::TranscriptEvents::kKaarneEventVersion},
                              {"kind", std::string(kind)},
                              {"harness", "codex"},
                              {"thread", text_or_null(thread)},
                              {"turn", text_or_null(turn)},
                              {"item", text_or_null(item)},
                              {"seq", ++event_seq_},
                              {"at_ms", at_ms > 0 ? nlohmann::json(at_ms) : nlohmann::json(nullptr)}};
    }

    void CodexSessionHarness::project_turn_error_locked(
        std::string_view source, const std::string& turn_id, const std::string& provider_message, const nlohmann::json* error)
    {
        const auto info = error != nullptr ? turn_error_info(*error) : TurnErrorInfo{};
        const auto message = provider_message.empty() ? std::string("Codex turn failed (the app-server sent no error text)")
                                                      : redact_provider_message(provider_message);
        error_turn_ = turn_id;
        // The turn's ONE turn_end, outcome
        // error -- it closes and counts the turn; lastTurnOutcome and
        // lastHarnessError still read it as an error, never a success.
        auto line = kaarne_event_locked("turn_end", turn_id);
        line["outcome"] = "error";
        line["requested_by"] = "provider";
        line["answer"] = turn_answer_;
        line["error"] = nlohmann::json{{"message", message}};
        if (!info.code.empty())
        {
            line["error"]["code"] = info.code;
        }
        if (info.http_status > 0)
        {
            line["error"]["http_status"] = info.http_status;
        }
        line["source"] = std::string(source);
        append_transcript_line_locked(line);
        auto one_line = kaarne::truncate_utf8_safe(message, kProviderErrorLogBytes);
        std::replace_if(
            one_line.begin(), one_line.end(), [](char c) { return c == '\n' || c == '\r'; }, ' ');
        pending_logs_.push_back("codex-turn-error thread=" + core_.thread_id() + " turn=" + turn_id + " source=" + std::string(source) +
                                " message=" + one_line);
    }

    void CodexSessionHarness::project_request_declined_locked(const CodexEvent& event)
    {
        constexpr std::size_t kNameBytes = 120;
        constexpr std::size_t kParamsBytes = 240;
        constexpr std::size_t kMetaKeys = 16;
        constexpr std::size_t kMetaKeyBytes = 40;
        std::string id_text;
        std::string server;
        std::string tool;
        std::string tool_title;
        std::string tool_params;
        std::string approval_kind;
        std::string mode;
        std::vector<std::string> meta_keys;
        std::string turn_id;
        try
        {
            const auto frame = nlohmann::json::parse(event.raw_json);
            if (frame.contains("id"))
            {
                id_text = frame.at("id").is_string() ? frame.at("id").get<std::string>() : frame.at("id").dump();
            }
            if (const auto params = frame.find("params"); params != frame.end() && params->is_object())
            {
                const nlohmann::json no_meta = nlohmann::json::object();
                const auto& meta = params->contains("_meta") ? params->at("_meta") : no_meta;
                // Schema 0.160.0 (McpServerElicitationRequestParams): serverName, threadId,
                // turnId, mode, message, requestedSchema|url, and an untyped _meta.
                server = string_member(*params, "serverName");
                mode = string_member(*params, "mode");
                approval_kind = string_member(meta, "codex_approval_kind");
                tool_title = string_member(meta, "tool_title");
                if (const auto shown = meta.is_object() ? meta.find("tool_params_display") : meta.end();
                    shown != meta.end() && !shown->is_null())
                {
                    tool_params = shown->is_string() ? shown->get<std::string>() : shown->dump();
                }
                if (meta.is_object())
                {
                    // Key NAMES only (never values): the first live decline shows the real _meta shape.
                    for (const auto& item : meta.items())
                    {
                        meta_keys.push_back(item.key());
                    }
                }
                // The prompt Codex shows: Allow the kaarne MCP server to run tool "ping"?
                // The quoted text is the name source (it may be a display title).
                const auto prompt = string_member(*params, "message");
                constexpr std::string_view kMarker = "tool \"";
                if (const auto at = prompt.find(kMarker); at != std::string::npos)
                {
                    const auto begin = at + kMarker.size();
                    if (const auto end = prompt.find('"', begin); end != std::string::npos)
                    {
                        tool = prompt.substr(begin, end - begin);
                    }
                }
                if (tool.empty())
                {
                    tool = tool_title; // display-only fallback when the prompt carries no quoted name
                }
                turn_id = string_member(*params, "turnId");
            }
        }
        catch (const nlohmann::json::exception&)
        {
            // An unparseable frame still gets its method/id line below.
        }
        const auto method = one_line_bounded(event.method, kNameBytes);
        const auto id = one_line_bounded(id_text, kNameBytes);
        server = one_line_bounded(server, kNameBytes);
        tool = one_line_bounded(tool, kNameBytes);
        tool_title = one_line_bounded(tool_title, kNameBytes);
        tool_params = one_line_bounded(tool_params, kParamsBytes);
        approval_kind = one_line_bounded(approval_kind, kNameBytes);
        mode = one_line_bounded(mode, kNameBytes);
        std::string subject = "`" + method + "`";
        if (!server.empty() || !tool.empty())
        {
            subject += " (";
            if (!server.empty())
            {
                subject += "MCP server \"" + server + "\"";
            }
            if (!tool.empty())
            {
                subject += std::string(server.empty() ? "" : ", ") + "tool \"" + tool + "\"";
            }
            subject += ")";
        }
        // A kaarne_event `error` (scope request); the request's
        // own turn (if it named one) is the envelope's `turn`.
        auto line = kaarne_event_locked("error", turn_id.empty() ? std::string{} : one_line_bounded(turn_id, kNameBytes));
        line["scope"] = "request";
        line["subtype"] = "request_declined";
        line["source"] = "server_request";
        line["message"] = "Codex asked for approval of " + subject +
            " and Kaarne declined it without a prompt: Kaarne holds command, file-change, permission and MCP "
            "elicitation requests for a decision only when they belong to the open turn of this thread and "
            "have a shape it can answer, so the call failed.";
        line["method"] = method;
        line["request_id"] = id;
        if (!server.empty())
        {
            line["mcp_server"] = server;
        }
        if (!tool.empty())
        {
            line["tool"] = tool;
        }
        if (!tool_title.empty())
        {
            line["tool_title"] = tool_title;
        }
        if (!tool_params.empty())
        {
            line["tool_params"] = tool_params;
        }
        if (!approval_kind.empty())
        {
            line["approval_kind"] = approval_kind;
        }
        if (!mode.empty())
        {
            line["mode"] = mode;
        }
        append_transcript_line_locked(line);
        pending_logs_.push_back("codex-request-declined method=" + method + " thread=" + core_.thread_id() + " id=" + id);
        // One bounded line per declined request: the _meta key NAMES (never values).
        std::string keys;
        std::size_t listed = 0;
        for (const auto& key : meta_keys)
        {
            if (listed == kMetaKeys)
            {
                keys += ",...";
                break;
            }
            keys += (listed++ == 0 ? "" : ",") + one_line_bounded(key, kMetaKeyBytes);
        }
        pending_logs_.push_back("codex-request-declined-meta thread=" + core_.thread_id() + " id=" + id + " meta_keys=[" + keys + "]");
    }

    void CodexSessionHarness::project_turn_finished_locked(const CodexEvent& event)
    {
        // Every turn ends in exactly ONE of three
        // outcomes, each carrying the turn id, so the board, the transcript and
        // lastTurnOutcome can tell them apart.
        // Each is a kaarne_event turn_end, and every one
        // closes and counts the turn (the outcome is kept on the line).
        //  - completed: outcome success;
        //  - interrupted: outcome interrupted. An interrupt Kaarne requested is
        //    never an error: a turn Kaarne sent turn/interrupt for that ends
        //    "failed" is interrupted too (requested_by "kaarne");
        //  - failed: outcome error with the provider's
        //    verbatim (redacted) message -- once per turn, even when an `error`
        //    notification already reported it.
        // A turn whose error notification already ended it (error_turn_) gets
        // no second turn_end here, whatever its final status.
        const auto& status = event.message;
        std::string turn_id;
        nlohmann::json turn_error; // The TurnError object, for its codexErrorInfo
        try
        {
            const auto parsed = nlohmann::json::parse(event.raw_json);
            const auto& turn = parsed.at("params").at("turn");
            turn_id = turn.at("id").get<std::string>();
            if (turn.contains("error"))
            {
                turn_error = turn.at("error");
            }
        }
        catch (const nlohmann::json::exception&)
        {
        }
        const bool kaarne_interrupt = !interrupt_requested_turn_.empty() && turn_id == interrupt_requested_turn_;
        interrupt_requested_turn_.clear();
        auto held_error = std::exchange(held_error_message_, {});
        const auto thread = core_.thread_id();
        const bool already_ended = !turn_id.empty() && turn_id == error_turn_;
        if (already_ended && !failure_)
        {
            if (status != "failed")
            {
                pending_logs_.push_back("codex-turn-outcome-after-error thread=" + thread + " turn=" + turn_id +
                                        " status=" + one_line_bounded(status, kProviderErrorLogBytes));
            }
        }
        else if (status == "completed" && !failure_)
        {
            auto line = kaarne_event_locked("turn_end", turn_id);
            line["outcome"] = "success";
            line["requested_by"] = "provider";
            line["answer"] = turn_answer_;
            append_transcript_line_locked(line);
        }
        else if ((status == "interrupted" || (status == "failed" && kaarne_interrupt)) && !failure_)
        {
            if (status == "failed")
            {
                // The provider's failure is the interrupt's own echo: kept for
                // diagnosis in server.log, never a transcript error line.
                auto text = event.error.empty() ? held_error : event.error;
                pending_logs_.push_back("codex-turn-failed-after-interrupt thread=" + thread + " turn=" + turn_id +
                                        " message=" + one_line_bounded(text, kProviderErrorLogBytes));
            }
            auto line = kaarne_event_locked("turn_end", turn_id);
            line["outcome"] = "interrupted";
            line["requested_by"] = kaarne_interrupt ? "kaarne" : "provider"; // No reader compares the value
            line["answer"] = turn_answer_;
            append_transcript_line_locked(line);
            pending_logs_.push_back("codex-turn-interrupted thread=" + thread + " turn=" + turn_id +
                                    " requested=" + (kaarne_interrupt ? "true" : "false"));
        }
        else if (status == "failed" && !failure_)
        {
            project_turn_error_locked("turn/completed", turn_id, event.error.empty() ? held_error : event.error, &turn_error);
        }
        turn_answer_.clear();
    }

    void CodexSessionHarness::project_tool_item_locked(const nlohmann::json& params, bool completed)
    {
        const auto& item = params.at("item");
        const auto type = item.value("type", std::string{});
        const auto id = item.value("id", std::string{});
        if (!is_tool_item_type(type) || id.empty())
        {
            return;
        }
        const auto status = item.value("status", std::string{});
        if (completed && status == "inProgress")
        {
            return; // not finished: no result yet (and the start, if any, already opened the call)
        }
        const auto time_field = [&](const char* key) {
            return params.contains(key) && params.at(key).is_number_integer() ? params.at(key).get<std::int64_t>() : std::int64_t{0};
        };
        const auto turn_id = string_member(params, "turnId");
        // A completed item whose start was never seen still gets its tool_call.
        if (remember_id(tool_items_started_, id, kRecentToolItems))
        {
            const auto started = time_field("startedAtMs");
            auto line = kaarne_event_locked("tool_call", turn_id, id, completed ? 0 : started);
            line["id"] = id;
            line["name"] = tool_use_name(item, type);
            auto input = tool_use_input(item, type);
            if (type == "fileChange" && input.contains("changes") && input.at("changes").is_array())
            {
                // The changed paths (bounded like `changes`); the
                // shared reader names the file from input.file_path.
                nlohmann::json paths = nlohmann::json::array();
                for (const auto& change : input.at("changes"))
                {
                    if (const auto path = string_member(change, "path"); !path.empty())
                    {
                        paths.push_back(path);
                    }
                }
                line["paths"] = std::move(paths);
            }
            line["input"] = std::move(input);
            append_transcript_line_locked(line);
        }
        if (!completed || !remember_id(tool_items_ended_, id, kRecentToolItems))
        {
            return;
        }
        const auto outcome = tool_outcome(item, type);
        auto line = kaarne_event_locked("tool_result", turn_id, id, time_field("completedAtMs"));
        line["id"] = id;
        line["is_error"] = outcome.is_error;
        line["text"] = outcome.text.empty() ? std::string("(no output)") : outcome.text;
        append_transcript_line_locked(line);
    }

    void CodexSessionHarness::project_other_item_locked(const nlohmann::json& params, bool completed)
    {
        // docs/codex-mcp.md "Codex item kinds" is the
        // contract; codex-cli 0.160 ThreadItem shapes.
        const auto found = params.find("item");
        if (found == params.end() || !found->is_object())
        {
            return;
        }
        const auto& item = *found;
        const auto type = string_member(item, "type");
        const auto id = string_member(item, "id");
        if (id.empty())
        {
            return;
        }
        const auto thread = core_.thread_id();
        const auto turn_id = string_member(params, "turnId");
        constexpr std::size_t kIdBytes = 120;
        if (type == "userMessage")
        {
            // Kaarne's own prompt echoed back (it is already on the transcript as
            // kaarne_user_message): dropped, with one server.log line per item.
            if (remember_id(other_items_, id, kRecentToolItems))
            {
                pending_logs_.push_back("codex-item-dropped type=userMessage thread=" + thread + " turn=" + one_line_bounded(turn_id, kIdBytes) +
                                        " item=" + one_line_bounded(id, kIdBytes));
            }
            return;
        }
        // reasoning: excluded deliberately (no line, no log); anything else
        // not in the table stays ignored. Notes are written on completion only.
        if (!completed)
        {
            return;
        }
        std::string message;
        if (type == "plan")
        {
            message = "Codex plan: " + string_member(item, "text");
        }
        else if (type == "contextCompaction")
        {
            message = "Codex compacted the conversation context.";
        }
        else if (type == "webSearch")
        {
            auto subject = string_member(item, "query");
            if (const auto action = item.find("action"); action != item.end() && action->is_object())
            {
                const auto kind = string_member(*action, "type");
                if (subject.empty())
                {
                    subject = string_member(*action, "url");
                }
                if (!kind.empty() && kind != "search")
                {
                    subject = kind + (subject.empty() ? std::string{} : " " + subject);
                }
            }
            message = "Codex web search" + (subject.empty() ? std::string{} : ": " + subject);
        }
        else if (type == "collabAgentToolCall")
        {
            std::size_t receivers = 0;
            if (const auto ids = item.find("receiverThreadIds"); ids != item.end() && ids->is_array())
            {
                receivers = ids->size();
            }
            message = "Codex collaborator-agent call " + string_member(item, "tool") + " (" + string_member(item, "status") + ", " +
                      std::to_string(receivers) + " receiver thread" + (receivers == 1 ? "" : "s") + ")";
            if (const auto prompt = string_member(item, "prompt"); !prompt.empty())
            {
                message += ": " + prompt;
            }
        }
        else if (type == "subAgentActivity")
        {
            message = "Codex sub-agent " + string_member(item, "kind") + ": " + string_member(item, "agentPath");
        }
        else
        {
            return;
        }
        if (!remember_id(other_items_, id, kRecentToolItems))
        {
            return; // a repeated item/completed for the same item id
        }
        auto line = kaarne_event_locked(
            "note", turn_id.empty() ? std::string{} : one_line_bounded(turn_id, kIdBytes), one_line_bounded(id, kIdBytes));
        line["subtype"] = "item_note";
        line["item_type"] = type;
        line["message"] = one_line_bounded(message, kItemNoteBytes);
        append_transcript_line_locked(line);
    }

    void CodexSessionHarness::project_event_locked(const CodexEvent& event)
    {
        if (failure_)
        {
            return;
        }
        if (event.kind == CodexEventKind::TurnStarted && event.message == "server_initiated")
        {
            // A turn Codex started on its own (e.g. a
            // /goal continuation) -- the core adopted it. One note line so the
            // transcript says why a turn runs that no Kaarne message started,
            // and one server.log line. Its items, usage and outcome line are
            // projected like any turn's.
            std::string turn_id;
            try
            {
                turn_id = nlohmann::json::parse(event.raw_json).at("params").at("turn").at("id").get<std::string>();
            }
            catch (const nlohmann::json::exception&)
            {
            }
            const auto thread = core_.thread_id();
            auto note = kaarne_event_locked("note", turn_id);
            note["subtype"] = "turn_started_by_codex";
            note["message"] = "Codex started this turn on its own (no Kaarne message started it; e.g. a goal continuation). Kaarne follows it "
                              "like any turn; queued messages wait until it ends.";
            append_transcript_line_locked(note);
            pending_logs_.push_back("codex-turn-adopted thread=" + thread + " turn=" + clean_text(turn_id, kApprovalIdBytes));
            return;
        }
        if (event.kind == CodexEventKind::TurnCompleted)
        {
            // The core already queued a decline for every approval
            // still open in this turn; their records go first, then the turn's own line.
            reconcile_approvals_locked("turn_completed",
                "The Codex turn ended before a decision, so this approval request was declined; a later decision is refused.");
            file_change_paths_.clear();
            project_turn_finished_locked(event);
            return;
        }
        if (event.kind == CodexEventKind::RequestRejected)
        {
            project_request_declined_locked(event);
            return;
        }
        if (event.kind == CodexEventKind::ApprovalRequested)
        {
            project_approval_requested_locked(event);
            return;
        }
        if (event.kind == CodexEventKind::Notification && event.method == "serverRequest/resolved")
        {
            reconcile_approvals_locked("resolved_by_codex",
                "Codex resolved this approval request on its own, so it is no longer waiting; a later decision is refused.");
            return;
        }
        if (event.kind == CodexEventKind::Notification && event.method == "error")
        {
            // The server-side error notification
            // {threadId, turnId, error:{message,...}, willRetry}. A retrying
            // error is transient (Codex tries again) and says nothing yet.
            try
            {
                const auto frame = nlohmann::json::parse(event.raw_json);
                const auto& params = frame.at("params");
                if (params.value("willRetry", false) ||
                    (params.contains("threadId") && params.at("threadId").is_string() && params.at("threadId").get<std::string>() != core_.thread_id()))
                {
                    return;
                }
                const auto turn_id = params.value("turnId", std::string{});
                if (turn_id.empty() || turn_id == error_turn_)
                {
                    return;
                }
                std::string provider_message;
                if (params.contains("error"))
                {
                    const auto& error = params.at("error");
                    if (error.is_string())
                    {
                        provider_message = error.get<std::string>();
                    }
                    else if (error.is_object() && error.contains("message") && error.at("message").is_string())
                    {
                        provider_message = error.at("message").get<std::string>();
                    }
                    else
                    {
                        provider_message = error.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
                    }
                }
                if (turn_id == interrupt_requested_turn_)
                {
                    // Kaarne asked this turn to stop; an error now is the
                    // interrupt's echo, not a turn failure. Held (bounded) in case
                    // the app-server refuses the interrupt and the turn then fails.
                    held_error_message_ = kaarne::truncate_utf8_safe(provider_message, kProviderErrorScanBytes);
                    pending_logs_.push_back("codex-turn-error-after-interrupt thread=" + core_.thread_id() + " turn=" + turn_id +
                                            " message=" + one_line_bounded(provider_message, kProviderErrorLogBytes));
                    return;
                }
                project_turn_error_locked("error", turn_id, provider_message, params.contains("error") ? &params.at("error") : nullptr);
            }
            catch (const nlohmann::json::exception&)
            {
            }
            return;
        }
        if (event.kind != CodexEventKind::Notification ||
            (event.method != "item/completed" && event.method != "item/started" && event.method != "thread/tokenUsage/updated"))
        {
            return;
        }
        try
        {
            const auto frame = nlohmann::json::parse(event.raw_json);
            const auto& params = frame.at("params");
            if (!params.at("threadId").is_string() || params.at("threadId").get<std::string>() != core_.thread_id())
            {
                return; // another thread's output is not this session's transcript
            }
            const auto turn_id = params.value("turnId", std::string{});
            if (event.method == "item/started")
            {
                if (params.contains("item") && params.at("item").is_object() &&
                    params.at("item").value("type", std::string{}) == "fileChange")
                {
                    remember_file_change_paths_locked(params.at("item")); // what a file approval would touch
                }
                project_tool_item_locked(params, false); // every non-tool item type is ignored there
                project_other_item_locked(params, false); // Only userMessage acts on a start
                return;
            }
            if (event.method == "item/completed")
            {
                const auto& item = params.at("item");
                if (is_tool_item_type(item.value("type", std::string{})))
                {
                    project_tool_item_locked(params, true);
                    return;
                }
                if (item.value("type", std::string{}) != "agentMessage")
                {
                    project_other_item_locked(params, true);
                    return;
                }
                if (!item.contains("text") || !item.at("text").is_string())
                {
                    return;
                }
                const auto text = item.at("text").get<std::string>();
                if (text.empty())
                {
                    return;
                }
                const auto id = item.value("id", std::string{});
                if (!id.empty())
                {
                    if (std::find(recent_messages_.begin(), recent_messages_.end(), id) != recent_messages_.end())
                    {
                        return; // duplicate notification
                    }
                    recent_messages_.push_back(id);
                    if (recent_messages_.size() > kRecentMessages)
                    {
                        recent_messages_.pop_front();
                    }
                }
                const bool commentary = item.value("phase", std::string{}) == "commentary";
                if (!commentary)
                {
                    turn_answer_ = text; // the turn's result text; interim commentary is not the answer
                }
                const auto at = params.contains("completedAtMs") && params.at("completedAtMs").is_number_integer()
                    ? params.at("completedAtMs").get<std::int64_t>()
                    : std::int64_t{0};
                auto line = kaarne_event_locked("text", turn_id, id, at);
                line["role"] = "assistant";
                line["text"] = text;
                line["phase"] = commentary ? "commentary" : "final";
                append_transcript_line_locked(line);
                return;
            }
            const auto& usage = params.at("tokenUsage");
            const auto total = number_or_zero(usage.at("total"), "totalTokens");
            if (total == last_usage_total_)
            {
                return; // the same running total again: a duplicate notification, not a new model call
            }
            last_usage_total_ = total;
            const auto& last = usage.at("last");
            const auto cached = number_or_zero(last, "cachedInputTokens");
            const auto written = number_or_zero(last, "cacheWriteInputTokens");
            // Codex's inputTokens counts the whole prompt, cached part
            // included (total = input + output in every captured rollout);
            // Claude's input_tokens is the uncached remainder.
            const auto input = std::max<std::int64_t>(0, number_or_zero(last, "inputTokens") - cached - written);
            // A kaarne_event usage line, deduped by `call`
            // downstream (UsageIngest), never by its text.
            auto line = kaarne_event_locked("usage", turn_id);
            line["call"] = "codex-usage-" + turn_id + "-" + std::to_string(++usage_sequence_);
            line["input_uncached"] = input;
            line["cache_read"] = cached;
            line["cache_write"] = written;
            line["output"] = number_or_zero(last, "outputTokens");
            line["reasoning_output"] = number_or_zero(last, "reasoningOutputTokens");
            line["cumulative_total"] = total;
            if (usage.contains("modelContextWindow") && usage.at("modelContextWindow").is_number_integer())
            {
                line["context_window"] = usage.at("modelContextWindow").get<std::int64_t>();
            }
            append_transcript_line_locked(line);
        }
        catch (const nlohmann::json::exception&)
        {
            // A notification shape this projection does not understand is
            // skipped, never a protocol failure: the core already validated
            // the frame and the raw bytes are still persisted verbatim.
        }
    }

    std::string CodexSessionHarness::filter_persisted_output(std::string_view chunk, bool final)
    {
        // Reader thread only (persist_carry_ is not guarded). The app-server speaks
        // newline-delimited JSON, so a frame is redacted whole: a partial line is
        // withheld until its newline (or end of stream) so a secret split across
        // two pipe reads cannot slip through. The rest of the frame is unchanged.
        persist_carry_.append(chunk);
        std::string ready;
        if (final || persist_carry_.size() > kPersistCarryLimit)
        {
            ready = std::exchange(persist_carry_, {});
        }
        else if (const auto newline = persist_carry_.rfind('\n'); newline != std::string::npos)
        {
            ready = persist_carry_.substr(0, newline + 1);
            persist_carry_.erase(0, newline + 1);
        }
        else
        {
            return {};
        }
        // The secret user-input answers decided so far (copied
        // under the leaf lock; decide_request records them before the answer
        // frame is even queued, so any echo read later is covered).
        std::vector<std::string> forms;
        {
            const std::lock_guard<std::mutex> lock(mutex_);
            forms = secret_forms_;
        }
        std::string out;
        out.reserve(ready.size());
        std::size_t begin = 0;
        while (begin < ready.size())
        {
            const auto newline = ready.find('\n', begin);
            const auto end = newline == std::string::npos ? ready.size() : newline + 1;
            std::size_t answers = 0;
            const auto scrubbed = scrub_secret_answers(std::string_view(ready.data() + begin, end - begin), forms, answers);
            const std::string_view frame(scrubbed);
            auto redacted = redact_secrets(frame);
            if (redacted.total() > 0 || answers > 0)
            {
                // Counts only, never a value.
                write_server_log("codex-frame-redacted thread=" + thread_id() + " " + redacted.summary() +
                                 (answers > 0 ? std::string(redacted.total() > 0 ? " " : "") + "user_input_answer=" + std::to_string(answers)
                                              : std::string{}) +
                                 " frameBytes=" + std::to_string(end - begin));
            }
            out += redacted.text;
            begin = end;
        }
        return out;
    }

    std::string CodexSessionHarness::take_transcript_output()
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        // The transcript drain is the production consumer of the protocol
        // events: everything observed so far has now been projected (above)
        // or is carried verbatim by the raw bytes the same read_output()
        // returned, so release the retained events. Without this nothing in
        // production ever called take_events(), buffered_bytes_ only grew,
        // and any long session failed closed at kBufferedLimit. A failed
        // session keeps its terminal Error event (the failure itself is
        // held in failure_ either way).
        if (!failure_)
        {
            events_.clear();
            buffered_bytes_ = 0;
            for (const auto& frame : writes_)
            {
                buffered_bytes_ += frame.size();
            }
        }
        return std::exchange(transcript_, {});
    }

    std::expected<HarnessInterrupt, Error> CodexSessionHarness::begin_interrupt()
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        if (failure_)
        {
            return std::unexpected(*failure_);
        }
        auto frame = core_.interrupt();
        if (!frame)
        {
            // No accepted turn yet, already finished, or one already pending:
            // an honest refusal, never a console fallback.
            return std::unexpected(codex_error(frame.error()));
        }
        // This turn's end is "interrupted", never "error" (see
        // project_turn_finished_locked).
        interrupt_requested_turn_ = core_.turn_id();
        // An interrupt withdraws every approval the turn is still
        // waiting on -- declined on the wire (queued for the delivery worker,
        // like every control frame) so the app-server never waits on a human
        // for a turn being stopped, even if it later refuses the interrupt.
        for (auto& decline : core_.decline_pending_approvals())
        {
            buffered_bytes_ += decline.size();
            writes_.push_back(std::move(decline));
        }
        invalidate_approvals_locked("interrupted",
            "The Codex turn was interrupted, so this approval request was declined; a later decision is refused.");
        std::string id = nlohmann::json::parse(*frame).at("id").get<std::string>();
        std::promise<InterruptAcknowledgement> reply;
        HarnessInterrupt request{.id = id, .wire = std::move(*frame), .acknowledgement = reply.get_future()};
        pending_interrupts_.emplace(std::move(id), std::move(reply));
        return request;
    }

    void CodexSessionHarness::abandon_interrupt(std::string_view id)
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        pending_interrupts_.erase(std::string(id));
    }

    std::expected<std::vector<std::string>, Error> CodexSessionHarness::pump_protocol(std::chrono::steady_clock::time_point now)
    {
        std::expected<std::vector<std::string>, Error> result;
        {
            const std::lock_guard<std::mutex> lock(mutex_);
            result = pump_protocol_locked(now);
        }
        flush_pending_logs(); // a startup failure queued a log line
        return result;
    }

    std::expected<std::vector<std::string>, Error> CodexSessionHarness::pump_protocol_locked(std::chrono::steady_clock::time_point now)
    {
        if (deadline_ && now >= *deadline_)
        {
            fail_locked("Codex startup handshake timed out");
        }
        if (failure_)
        {
            return std::unexpected(*failure_);
        }
        if (!started_)
        {
            if (startup_timeout_ <= std::chrono::milliseconds::zero())
            {
                fail_locked("Codex startup timeout must be positive");
                return std::unexpected(*failure_);
            }
            auto frame = core_.initialize();
            if (!frame)
            {
                fail_locked(frame.error());
                return std::unexpected(*failure_);
            }
            started_ = true;
            deadline_ = now + startup_timeout_;
            return std::vector<std::string>{std::move(*frame)};
        }
        for (const auto& frame : writes_)
        {
            buffered_bytes_ -= frame.size();
        }
        return std::exchange(writes_, {});
    }

    void CodexSessionHarness::transport_failed(std::string_view reason)
    {
        {
            const std::lock_guard<std::mutex> lock(mutex_);
            // The registry reports a closed stdout as "session protocol stdout
            // closed"; every other reason is a transport/protocol failure.
            fail_locked(reason, reason.find("stdout closed") != std::string_view::npos ? "process_exited" : "transport_failed");
        }
        flush_pending_logs();
    }

    std::vector<CodexEvent> CodexSessionHarness::take_events()
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        auto events = std::exchange(events_, {});
        buffered_bytes_ = 0;
        for (const auto& frame : writes_)
        {
            buffered_bytes_ += frame.size();
        }
        return events;
    }

    std::optional<CodexSessionHarness::TerminalFailure> CodexSessionHarness::terminal_failure() const
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        return terminal_failure_;
    }

    std::string CodexSessionHarness::thread_id() const
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        return core_.thread_id();
    }

    std::string CodexSessionHarness::memory_context_thread() const
    {
        // start_turn() only ever targets this thread; a failed
        // adapter delivers nothing, so it asks for nothing either.
        const std::lock_guard<std::mutex> lock(mutex_);
        return failure_ ? std::string{} : core_.thread_id();
    }

    void CodexSessionHarness::note_memory_context(std::string_view context)
    {
        if (context.empty())
        {
            return;
        }
        const std::lock_guard<std::mutex> lock(mutex_);
        if (failure_)
        {
            return;
        }
        // Not yet tied to a turn id (turn/start has not been answered); the
        // note sits right before the turn's own lines on the transcript.
        auto note = kaarne_event_locked("note", {});
        note["subtype"] = "memory_context";
        note["message"] = kaarne::truncate_utf8_safe(redact_secrets(context).text, kMaxMemoryContextBytes);
        append_transcript_line_locked(note);
    }

    CodexSessionHarness::EffectivePolicy CodexSessionHarness::effective_policy() const
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        return EffectivePolicy{core_.options().approval_policy, core_.options().sandbox, core_.cli_version()};
    }

    std::optional<HarnessLaunchFacts> CodexSessionHarness::launch_facts() const
    {
        const auto effective = effective_policy();
        return HarnessLaunchFacts{effective.approval_policy, effective.sandbox, effective.cli_version};
    }

    std::vector<DeliveryReply> CodexSessionHarness::take_delivery_replies()
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        return std::exchange(delivery_replies_, {});
    }

    bool CodexSessionHarness::tracks_tool_result_receipts() const
    {
        return !receipt_mcp_server_.empty();
    }

    std::optional<ToolResultContext> CodexSessionHarness::tool_result_context() const
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        if (failure_ || receipt_mcp_server_.empty() || core_.thread_id().empty() || core_.turn_id().empty())
        {
            return std::nullopt;
        }
        return ToolResultContext{.thread_id = core_.thread_id(), .turn_id = core_.turn_id()};
    }

    ToolResultReceiptDiagnostics CodexSessionHarness::tool_result_receipt_diagnostics() const
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        return receipt_diagnostics_;
    }

    std::vector<ToolResultReceiptEvent> CodexSessionHarness::take_tool_result_receipts()
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        pending_tool_receipts_ = 0;
        return std::exchange(tool_result_receipts_, {});
    }

    // ---- command / file-change approvals --------

    void CodexSessionHarness::remember_file_change_paths_locked(const nlohmann::json& item)
    {
        const auto id = string_member(item, "id");
        if (id.empty() || !item.contains("changes") || !item.at("changes").is_array())
        {
            return;
        }
        std::vector<std::string> paths;
        for (const auto& change : item.at("changes"))
        {
            if (paths.size() >= kMaxApprovalPaths)
            {
                break;
            }
            if (const auto path = clean_text(string_member(change, "path"), kToolPathBytes); !path.empty())
            {
                paths.push_back(path);
            }
        }
        for (auto& [known, known_paths] : file_change_paths_)
        {
            if (known == id)
            {
                known_paths = std::move(paths);
                return;
            }
        }
        file_change_paths_.emplace_back(id, std::move(paths));
        if (file_change_paths_.size() > kFileChangeItems)
        {
            file_change_paths_.pop_front();
        }
    }

    void CodexSessionHarness::append_approval_note_locked(const CodexApprovalView& view, std::string_view subtype,
        std::string_view message, std::string_view cause, const nlohmann::json* extra)
    {
        // A kaarne_event `note`. The approval's own fields are
        // snake_case like the schema's; the request's kind is `request_kind`
        // (the envelope owns `kind`); thread / turn / item are the envelope's.
        auto line = kaarne_event_locked("note", view.turn_id, view.item_id);
        if (!view.thread_id.empty())
        {
            line["thread"] = view.thread_id;
        }
        line["subtype"] = std::string(subtype);
        line["message"] = std::string(message);
        line["request_id"] = view.request_id;
        line["method"] = view.method;
        line["request_kind"] = view.kind;
        if (!view.approval_id.empty())
        {
            line["approval_id"] = view.approval_id;
        }
        if (!view.command.empty())
        {
            line["command"] = view.command;
        }
        if (!view.cwd.empty())
        {
            line["cwd"] = view.cwd;
        }
        if (!view.paths.empty())
        {
            line["paths"] = view.paths;
        }
        if (!view.reason.empty())
        {
            line["reason"] = view.reason;
        }
        // The other kinds' display fields (all bounded and
        // redacted at capture; never an answer, content or secret value).
        if (!view.grants.empty())
        {
            nlohmann::json grants = nlohmann::json::array();
            for (const auto& grant : view.grants)
            {
                grants.push_back({{"key", grant.key}, {"kind", grant.kind}, {"value", grant.value}});
            }
            line["requested_grants"] = std::move(grants);
        }
        if (!view.server_name.empty())
        {
            line["mcp_server"] = view.server_name;
        }
        if (!view.mode.empty())
        {
            line["mode"] = view.mode;
        }
        if (!view.tool_title.empty())
        {
            line["tool_title"] = view.tool_title;
        }
        if (!view.approval_kind.empty())
        {
            line["approval_kind"] = view.approval_kind;
        }
        if (!view.questions.empty())
        {
            nlohmann::json ids = nlohmann::json::array();
            for (const auto& question : view.questions)
            {
                ids.push_back(question.id);
            }
            line["question_ids"] = std::move(ids);
        }
        if (!cause.empty())
        {
            line["cause"] = std::string(cause);
        }
        if (extra != nullptr && extra->is_object())
        {
            // The decision's own fields (decision, granted, scope, contentFields,
            // answeredQuestions, answers), snake_cased; the grant `scope` is
            // `grant_scope` so it never reads as the schema's error scope.
            for (const auto& item : extra->items())
            {
                std::string key;
                for (const char c : item.key())
                {
                    if (std::isupper(static_cast<unsigned char>(c)) != 0)
                    {
                        key += '_';
                        key += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                    }
                    else
                    {
                        key += c;
                    }
                }
                line[key == "scope" ? std::string("grant_scope") : key] = item.value();
            }
        }
        append_transcript_line_locked(line);
    }

    namespace
    {
        // Bounds for the new request kinds' projections.
        constexpr std::size_t kMaxGrants = 40;
        constexpr std::size_t kMaxQuestions = 20;
        constexpr std::size_t kMaxQuestionOptions = 20;
        constexpr std::size_t kMaxFormFields = 40;
        constexpr std::size_t kElicitationMessageBytes = 2000;
        constexpr std::size_t kAnswerBytes = 4000;
        constexpr std::size_t kMaxAnswersPerQuestion = 20;
        constexpr std::size_t kElicitationContentBytes = 16 * 1024;

        [[nodiscard]] std::string kind_of(std::string_view method)
        {
            if (method == "item/fileChange/requestApproval")
                return "fileChange";
            if (method == "item/permissions/requestApproval")
                return "permissions";
            if (method == "mcpServer/elicitation/request")
                return "elicitation";
            if (method == "item/tool/requestUserInput")
                return "userInput";
            return "command";
        }

        [[nodiscard]] std::vector<std::string> decisions_of(std::string_view kind)
        {
            if (kind == "command" || kind == "fileChange")
                return {"accept", "acceptForSession", "decline", "cancel"};
            if (kind == "elicitation")
                return {"accept", "decline", "cancel"};
            return {"accept", "decline"}; // permissions, userInput
        }

        // The JSON-RPC result that says "no" for each kind (mirrors the core's decline_result).
        [[nodiscard]] nlohmann::json decline_body(std::string_view kind, std::string_view decision = "decline")
        {
            if (kind == "permissions")
                return {{"permissions", nlohmann::json::object()}, {"scope", "turn"}};
            if (kind == "elicitation")
                return {{"action", std::string(decision)}, {"content", nullptr}, {"_meta", nullptr}};
            if (kind == "userInput")
                return {{"answers", nlohmann::json::object()}};
            return {{"decision", std::string(decision)}};
        }
    } // namespace

    void CodexSessionHarness::project_approval_requested_locked(const CodexEvent& event)
    {
        // The core captured it (open turn, this thread, a turn id, under its
        // 64 cap); only a frame this projection cannot read is declined here.
        PendingApproval pending;
        CodexApprovalView& view = pending.view;
        std::string& rpc_key = pending.rpc_key;
        try
        {
            const auto frame = nlohmann::json::parse(event.raw_json);
            rpc_key = frame.at("id").dump();
            const auto& params = frame.at("params");
            view.method = event.method;
            view.kind = kind_of(event.method);
            view.decisions = decisions_of(view.kind);
            view.thread_id = clean_text(string_member(params, "threadId"), kApprovalIdBytes);
            view.turn_id = clean_text(string_member(params, "turnId"), kApprovalIdBytes);
            if (view.turn_id.empty())
            {
                view.turn_id = clean_text(core_.turn_id(), kApprovalIdBytes); // elicitation: null turnId = the open turn
            }
            view.item_id = clean_text(string_member(params, "itemId"), kApprovalIdBytes);
            view.approval_id = clean_text(string_member(params, "approvalId"), kApprovalIdBytes);
            if (view.kind == "command")
            {
                view.command_kind = clean_text(string_member(params, "kind"), 40);
            }
            view.command = redact_provider_message(string_member(params, "command"), kApprovalCommandBytes);
            view.cwd = clean_text(string_member(params, "cwd"), kToolPathBytes);
            view.reason = one_line_bounded(string_member(params, "reason"), kApprovalTextBytes);
            view.grant_root = clean_text(string_member(params, "grantRoot"), kToolPathBytes);
            if (params.contains("startedAtMs") && params.at("startedAtMs").is_number_integer())
            {
                view.started_at_ms = params.at("startedAtMs").get<std::int64_t>();
            }
            if (view.kind == "fileChange")
            {
                for (const auto& [item, paths] : file_change_paths_)
                {
                    if (item == view.item_id)
                    {
                        view.paths = paths;
                    }
                }
            }
            else if (view.kind == "permissions")
            {
                // RequestPermissionProfile {network: {enabled}|null, fileSystem:
                // {read: [path]|null, write: [path]|null, entries?: [..]}|null}:
                // one selectable grant per thing asked for.
                const auto& permissions = params.at("permissions");
                const auto add = [&](std::string key, std::string kind, std::string shown, const nlohmann::json& value) {
                    if (view.grants.size() >= kMaxGrants)
                    {
                        return; // never offered, so never granted
                    }
                    view.grants.push_back(CodexPermissionGrantView{key, std::move(kind), std::move(shown)});
                    pending.grant_values.emplace_back(std::move(key), value.dump());
                };
                if (const auto network = permissions.find("network"); network != permissions.end() && network->is_object() &&
                    network->contains("enabled") && network->at("enabled") == nlohmann::json(true))
                {
                    add("network", "network", "enabled", nlohmann::json(true));
                }
                if (const auto fs = permissions.find("fileSystem"); fs != permissions.end() && fs->is_object())
                {
                    for (const char* part : {"read", "write"})
                    {
                        if (const auto paths = fs->find(part); paths != fs->end() && paths->is_array())
                        {
                            std::size_t n = 0;
                            for (const auto& path : *paths)
                            {
                                if (path.is_string())
                                {
                                    add(std::string(part) + ":" + std::to_string(n), part,
                                        clean_text(path.get_ref<const std::string&>(), kToolPathBytes), path);
                                }
                                ++n;
                            }
                        }
                    }
                    if (const auto entries = fs->find("entries"); entries != fs->end() && entries->is_array())
                    {
                        std::size_t n = 0;
                        for (const auto& entry : *entries)
                        {
                            add("entry:" + std::to_string(n++), "entry",
                                clean_text(entry.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace), kToolPathBytes), entry);
                        }
                    }
                }
            }
            else if (view.kind == "elicitation")
            {
                view.server_name = one_line_bounded(string_member(params, "serverName"), kApprovalIdBytes);
                view.mode = clean_text(string_member(params, "mode"), 40);
                view.message = one_line_bounded(string_member(params, "message"), kElicitationMessageBytes);
                view.url = one_line_bounded(string_member(params, "url"), kToolPathBytes);
                view.elicitation_id = clean_text(string_member(params, "elicitationId"), kApprovalIdBytes);
                if (const auto meta = params.find("_meta"); meta != params.end() && meta->is_object())
                {
                    view.approval_kind = one_line_bounded(string_member(*meta, "codex_approval_kind"), kApprovalIdBytes);
                    view.tool_title = one_line_bounded(string_member(*meta, "tool_title"), kApprovalIdBytes);
                }
                if (const auto schema = params.find("requestedSchema"); schema != params.end() && schema->is_object())
                {
                    if (const auto properties = schema->find("properties"); properties != schema->end() && properties->is_object())
                    {
                        for (const auto& item : properties->items())
                        {
                            if (view.fields.size() >= kMaxFormFields)
                            {
                                break;
                            }
                            view.fields.push_back(one_line_bounded(item.key(), kApprovalIdBytes));
                        }
                    }
                }
            }
            else if (view.kind == "userInput")
            {
                // ToolRequestUserInputQuestion {id, header, question, isOther, isSecret, options: [{label, description}]|null}.
                for (const auto& question : params.at("questions"))
                {
                    if (view.questions.size() >= kMaxQuestions)
                    {
                        break; // an unlisted question is simply left unanswered
                    }
                    CodexQuestionView shown;
                    PendingApproval::Question raw;
                    raw.id = question.at("id").get<std::string>();
                    shown.id = clean_text(raw.id, kApprovalIdBytes);
                    shown.header = one_line_bounded(string_member(question, "header"), kApprovalIdBytes);
                    shown.question = one_line_bounded(string_member(question, "question"), kApprovalTextBytes);
                    shown.is_other = question.value("isOther", false);
                    shown.is_secret = question.value("isSecret", false);
                    raw.is_other = shown.is_other;
                    raw.is_secret = shown.is_secret;
                    if (const auto options = question.find("options"); options != question.end() && options->is_array())
                    {
                        for (const auto& option : *options)
                        {
                            if (shown.options.size() >= kMaxQuestionOptions)
                            {
                                break;
                            }
                            const auto label = string_member(option, "label");
                            raw.labels.push_back(label);
                            shown.options.emplace_back(one_line_bounded(label, kApprovalIdBytes),
                                                       one_line_bounded(string_member(option, "description"), kApprovalTextBytes));
                        }
                    }
                    view.questions.push_back(std::move(shown));
                    pending.questions.push_back(std::move(raw));
                }
            }
        }
        catch (const nlohmann::json::exception&)
        {
            rpc_key.clear();
        }
        if (rpc_key.empty() || approvals_.size() >= kMaxApprovals)
        {
            // Never leave the app-server waiting: answer it now. (Unreachable
            // with the core's own checks; kept so the bridge cannot hang.)
            if (!rpc_key.empty())
            {
                if (auto wire = core_.answer_request(rpc_key, decline_body(kind_of(event.method)).dump()))
                {
                    buffered_bytes_ += wire->size();
                    writes_.push_back(std::move(*wire));
                }
            }
            pending_logs_.push_back("codex-approval-unreadable method=" + one_line_bounded(event.method, kApprovalIdBytes) +
                                    " thread=" + core_.thread_id());
            return;
        }
        view.request_id = next_approval_handle();
        std::string subject;
        if (view.kind == "command")
        {
            subject = view.command.empty() ? std::string("run a command") : "run `" + one_line_bounded(view.command, 300) + "`";
        }
        else if (view.kind == "fileChange")
        {
            subject = view.paths.empty() ? std::string("apply a file change") : "change " + view.paths.front() +
                (view.paths.size() > 1 ? " and " + std::to_string(view.paths.size() - 1) + " more" : std::string{});
        }
        else if (view.kind == "permissions")
        {
            subject = "use " + std::to_string(view.grants.size()) + " extra permission(s)";
            for (std::size_t n = 0; n < view.grants.size() && n < 3; ++n)
            {
                subject += (n == 0 ? ": " : ", ") + view.grants[n].kind + " " + one_line_bounded(view.grants[n].value, 120);
            }
        }
        else if (view.kind == "elicitation")
        {
            subject = "answer the MCP server \"" + view.server_name + "\"" +
                (view.message.empty() ? std::string{} : ": " + one_line_bounded(view.message, 300));
        }
        else
        {
            subject = "answer " + std::to_string(view.questions.size()) + " question(s)";
        }
        append_approval_note_locked(view, "approval_requested",
            "Codex asks for approval to " + subject + (view.reason.empty() ? std::string{} : " (" + view.reason + ")") +
                ". Waiting for a decision.");
        pending_logs_.push_back("codex-approval-requested request=" + view.request_id + " method=" + view.method + " thread=" +
                                view.thread_id + " turn=" + view.turn_id + " rpc_id=" + one_line_bounded(rpc_key, kApprovalIdBytes));
        approvals_.push_back(std::move(pending));
    }

    void CodexSessionHarness::reconcile_approvals_locked(std::string_view cause, std::string_view message)
    {
        for (auto it = approvals_.begin(); it != approvals_.end();)
        {
            if (core_.approval_pending(it->rpc_key))
            {
                ++it;
                continue;
            }
            const auto view = std::move(it->view);
            it = approvals_.erase(it);
            append_approval_note_locked(view, "approval_invalidated", message, cause);
            pending_logs_.push_back("codex-approval-invalidated request=" + view.request_id + " cause=" + std::string(cause) +
                                    " thread=" + view.thread_id + " turn=" + view.turn_id);
        }
    }

    void CodexSessionHarness::invalidate_approvals_locked(std::string_view cause, std::string_view message)
    {
        auto dropped = std::exchange(approvals_, {});
        for (const auto& approval : dropped)
        {
            append_approval_note_locked(approval.view, "approval_invalidated", message, cause);
            pending_logs_.push_back("codex-approval-invalidated request=" + approval.view.request_id + " cause=" + std::string(cause) +
                                    " thread=" + approval.view.thread_id + " turn=" + approval.view.turn_id);
        }
    }

    std::optional<std::string> CodexSessionHarness::set_effort(std::string_view kaarne_effort, const std::vector<std::string>* advertised)
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        return core_.set_effort(kaarne_effort, advertised);
    }

    CodexApprovalSnapshot CodexSessionHarness::pending_approvals() const
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        CodexApprovalSnapshot snapshot{.generation = generation_, .live = !failure_, .requests = {}};
        snapshot.requests.reserve(approvals_.size());
        for (const auto& approval : approvals_)
        {
            snapshot.requests.push_back(approval.view);
        }
        return snapshot;
    }

    std::expected<std::string, std::string> CodexSessionHarness::build_result(
        const PendingApproval& approval, const nlohmann::json& body, nlohmann::json& note_fields, std::vector<std::string>& secrets)
    {
        const auto& view = approval.view;
        const std::string decision = body.is_object() ? string_member(body, "decision") : std::string{};
        const auto& allowed = view.decisions;
        if (std::find(allowed.begin(), allowed.end(), decision) == allowed.end())
        {
            std::string list;
            for (const auto& item : allowed)
            {
                list += (list.empty() ? "" : ", ") + ("\"" + item + "\"");
            }
            return std::unexpected("`decision` for a " + view.kind + " request must be one of " + list + ".");
        }
        note_fields["decision"] = decision;
        if (view.kind == "command" || view.kind == "fileChange")
        {
            return nlohmann::json{{"decision", decision}}.dump();
        }
        if (decision != "accept")
        {
            return decline_body(view.kind, decision).dump();
        }
        if (view.kind == "permissions")
        {
            // Grant only what was requested AND selected: each key names one
            // of this request's own grants; nothing else can be expressed.
            const auto grant = body.find("grant");
            if (grant == body.end() || !grant->is_array() || grant->empty())
            {
                return std::unexpected("`grant` must list at least one key from the request's grants (or decide \"decline\").");
            }
            const std::string scope = body.contains("scope") ? string_member(body, "scope") : std::string("turn");
            if (scope != "turn" && scope != "session")
            {
                return std::unexpected("`scope` must be \"turn\" or \"session\".");
            }
            nlohmann::json network;
            nlohmann::json read = nlohmann::json::array();
            nlohmann::json write = nlohmann::json::array();
            nlohmann::json entries = nlohmann::json::array();
            nlohmann::json granted_keys = nlohmann::json::array();
            for (const auto& key : *grant)
            {
                const auto found = key.is_string()
                    ? std::find_if(approval.grant_values.begin(), approval.grant_values.end(),
                          [&](const auto& item) { return item.first == key.get_ref<const std::string&>(); })
                    : approval.grant_values.end();
                if (found == approval.grant_values.end())
                {
                    return std::unexpected("`grant` names something this request did not ask for.");
                }
                if (std::find(granted_keys.begin(), granted_keys.end(), key) != granted_keys.end())
                {
                    continue; // the same key twice grants it once
                }
                granted_keys.push_back(key);
                const auto value = nlohmann::json::parse(found->second);
                const auto& name = found->first;
                if (name == "network")
                {
                    network = {{"enabled", true}};
                }
                else if (name.rfind("read:", 0) == 0)
                {
                    read.push_back(value);
                }
                else if (name.rfind("write:", 0) == 0)
                {
                    write.push_back(value);
                }
                else
                {
                    entries.push_back(value);
                }
            }
            nlohmann::json permissions = nlohmann::json::object();
            if (!network.is_null())
            {
                permissions["network"] = std::move(network);
            }
            if (!read.empty() || !write.empty() || !entries.empty())
            {
                // AdditionalFileSystemPermissions: read/write are required (nullable).
                nlohmann::json fs{{"read", read.empty() ? nlohmann::json(nullptr) : read},
                                  {"write", write.empty() ? nlohmann::json(nullptr) : write}};
                if (!entries.empty())
                {
                    fs["entries"] = std::move(entries);
                }
                permissions["fileSystem"] = std::move(fs);
            }
            note_fields["granted"] = std::move(granted_keys);
            note_fields["scope"] = scope;
            return nlohmann::json{{"permissions", std::move(permissions)}, {"scope", scope}}.dump();
        }
        if (view.kind == "elicitation")
        {
            nlohmann::json content = nullptr;
            if (view.mode != "url")
            {
                const auto given = body.find("content");
                content = given == body.end() || given->is_null() ? nlohmann::json::object() : *given;
                if (!content.is_object())
                {
                    return std::unexpected("`content` must be an object (the form's field values).");
                }
                if (content.dump().size() > kElicitationContentBytes)
                {
                    return std::unexpected("`content` is too large.");
                }
            }
            else if (body.contains("content") && !body.at("content").is_null())
            {
                return std::unexpected("A url elicitation is accepted without `content`.");
            }
            nlohmann::json fields = nlohmann::json::array();
            if (content.is_object())
            {
                for (const auto& item : content.items())
                {
                    fields.push_back(one_line_bounded(item.key(), kApprovalIdBytes)); // names only, never values
                }
            }
            note_fields["contentFields"] = std::move(fields);
            return nlohmann::json{{"action", "accept"}, {"content", std::move(content)}, {"_meta", nullptr}}.dump();
        }
        // userInput: answers keyed by question id -- every listed question
        // answered, nothing else.
        const auto answers = body.find("answers");
        if (answers == body.end() || !answers->is_object() || answers->empty())
        {
            return std::unexpected("`answers` must map every question id to its answer(s) (or decide \"decline\").");
        }
        for (const auto& question : view.questions)
        {
            if (!answers->contains(question.id))
            {
                return std::unexpected("`answers` must answer every question; \"" + question.id + "\" is missing.");
            }
        }
        nlohmann::json out = nlohmann::json::object();
        nlohmann::json answered = nlohmann::json::array();
        nlohmann::json shown = nlohmann::json::object();
        std::vector<std::string> secret_answers;
        for (const auto& item : answers->items())
        {
            std::size_t index = 0;
            while (index < view.questions.size() && view.questions[index].id != item.key())
            {
                ++index;
            }
            if (index == view.questions.size())
            {
                return std::unexpected("`answers` names a question this request did not ask.");
            }
            const auto& raw = approval.questions[index];
            nlohmann::json list = item.value().is_string() ? nlohmann::json::array({item.value()}) : item.value();
            if (!list.is_array() || list.empty() || list.size() > kMaxAnswersPerQuestion)
            {
                return std::unexpected("Each answer is a string or a non-empty list of strings.");
            }
            for (const auto& text : list)
            {
                if (!text.is_string() || text.get_ref<const std::string&>().size() > kAnswerBytes)
                {
                    return std::unexpected("Each answer is a string or a non-empty list of strings.");
                }
                if (!raw.labels.empty() && !raw.is_other &&
                    std::find(raw.labels.begin(), raw.labels.end(), text.get_ref<const std::string&>()) == raw.labels.end())
                {
                    return std::unexpected("An answer to a question without free text must be one of its option labels.");
                }
            }
            if (raw.is_secret)
            {
                for (const auto& text : list)
                {
                    secret_answers.push_back(text.get<std::string>());
                }
                shown[view.questions[index].id] = std::string(kUserInputAnswerMarker);
            }
            else
            {
                std::string joined;
                for (const auto& text : list)
                {
                    joined += (joined.empty() ? "" : "; ") + text.get<std::string>();
                }
                shown[view.questions[index].id] = redact_provider_message(joined, kApprovalTextBytes);
            }
            out[raw.id] = {{"answers", std::move(list)}};
            answered.push_back(view.questions[index].id);
        }
        note_fields["answeredQuestions"] = std::move(answered);
        // What was answered, as the transcript shows it -- a
        // secret question's answer is the marker, never its text.
        note_fields["answers"] = std::move(shown);
        secrets = std::move(secret_answers);
        return nlohmann::json{{"answers", std::move(out)}}.dump();
    }

    std::expected<void, CodexDecisionFailure> CodexSessionHarness::decide_approval(
        std::string_view generation, std::string_view request_id, std::string_view decision)
    {
        return decide_request(generation, request_id, nlohmann::json{{"decision", std::string(decision)}});
    }

    std::expected<void, CodexDecisionFailure> CodexSessionHarness::decide_request(
        std::string_view generation, std::string_view request_id, const nlohmann::json& body)
    {
        std::expected<void, CodexDecisionFailure> result;
        std::vector<std::string> logs;
        {
            const std::lock_guard<std::mutex> lock(mutex_);
            const auto stale = [](std::string message) {
                return std::unexpected(CodexDecisionFailure{CodexDecisionFailure::Kind::Stale, std::move(message)});
            };
            const auto invalid = [](std::string message) {
                return std::unexpected(CodexDecisionFailure{CodexDecisionFailure::Kind::InvalidDecision, std::move(message)});
            };
            const auto found = std::find_if(approvals_.begin(), approvals_.end(),
                [&](const PendingApproval& approval) { return approval.view.request_id == request_id; });
            nlohmann::json note_fields = nlohmann::json::object();
            std::vector<std::string> secrets;
            std::expected<std::string, std::string> answer;
            if (failure_)
            {
                result = stale("The Codex app-server process for this session is gone; the request can no longer be answered.");
            }
            else if (generation != generation_)
            {
                result = stale("The generation does not match this session's current Codex app-server process; reload the "
                               "pending requests.");
            }
            else if (found == approvals_.end())
            {
                result = stale("No such pending Codex request: it was already decided, or the turn ended, was interrupted or "
                               "Codex resolved it.");
            }
            else if (answer = build_result(*found, body, note_fields, secrets); !answer)
            {
                result = invalid(answer.error()); // still pending
            }
            else if (auto wire = core_.answer_request(found->rpc_key, *answer); !wire)
            {
                if (core_.approval_pending(found->rpc_key))
                {
                    // The core's schema check refused it: nothing written, still pending.
                    result = invalid("The answer does not fit this Codex request: " + wire.error());
                }
                else
                {
                    // The core no longer holds it (cannot normally happen: every
                    // core-side drop reconciles these records). Drop the record.
                    const auto view = std::move(found->view);
                    approvals_.erase(found);
                    append_approval_note_locked(view, "approval_invalidated",
                        "This approval request was no longer open in Codex; the decision was refused.", "stale_in_core");
                    result = stale("The Codex request is no longer open: " + wire.error());
                }
            }
            else
            {
                // Remember the secret answers BEFORE the frame is
                // queued, so every echo read after it is written is scrubbed
                // (filter_persisted_output, the transcript, server.log).
                for (const auto& secret : secrets)
                {
                    add_secret_forms(secret_forms_, secret);
                }
                if (secret_forms_.size() > kMaxSecretForms)
                {
                    secret_forms_.erase(secret_forms_.begin(),
                        secret_forms_.begin() + static_cast<std::ptrdiff_t>(secret_forms_.size() - kMaxSecretForms));
                }
                buffered_bytes_ += wire->size();
                writes_.push_back(std::move(*wire));
                const auto view = std::move(found->view);
                approvals_.erase(found);
                const auto decision = note_fields.value("decision", std::string{});
                // Who decided. The caller (the dashboard route or
                // a lead's decide) sets `decidedBy` from its authenticated
                // identity; it is display text, bounded, never an authority.
                const auto decided_by = clean_text(string_member(body, "decidedBy"), kDecidedByBytes);
                if (!decided_by.empty())
                {
                    note_fields["decidedBy"] = decided_by;
                }
                const bool accepted = decision == "accept" || decision == "acceptForSession";
                const bool cancelled = decision == "cancel";
                std::string message = accepted ? "Approved: Codex may go ahead with this request."
                    : cancelled              ? "Cancelled: Codex was told to stop this request."
                                             : "Declined: Codex was told not to go ahead with this request.";
                if (decision == "acceptForSession")
                {
                    message = "Approved for the rest of this Codex session: Codex may go ahead with this and similar requests.";
                }
                if (!decided_by.empty())
                {
                    message += " (decided by " + decided_by + ")";
                }
                append_approval_note_locked(view, accepted ? "approval_accepted" : cancelled ? "approval_cancelled" : "approval_declined",
                    message, {}, &note_fields);
                pending_logs_.push_back("codex-approval-decided request=" + view.request_id + " decision=" + decision +
                                        " thread=" + view.thread_id + " turn=" + view.turn_id +
                                        (decided_by.empty() ? std::string{} : " by=" + decided_by));
            }
            logs = take_pending_logs_locked();
        }
        // mutex_ is a leaf lock and never held across I/O.
        for (const auto& line : logs)
        {
            write_server_log(line);
        }
        return result;
    }
} // namespace kaarne::Orchestrator
