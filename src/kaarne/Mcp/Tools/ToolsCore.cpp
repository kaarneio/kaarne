// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Mcp/Tools/ToolsCore.hpp"

#include "kaarne/Json.hpp"
#include "kaarne/Mcp/BuildInfo.hpp"
#include "kaarne/Mcp/ToolDeps.hpp"
#include "kaarne/Mcp/Tools/ToolHelpers.hpp"
#include "kaarne/Orchestrator/RegistryProxyClient.hpp"
#include "kaarne/Parsing/Languages.hpp"
#include "kaarne/Parsing/TreeSitterParser.hpp"

#include <nlohmann/json.hpp>

namespace kaarne::Mcp::Tools
{
    namespace
    {
        // Per-phase httplib timeout (connect / write / read) of ping's one
        // GET /api/version against the daemon. 300 ms: the
        // route is unauthenticated, takes no dispatch lock on the daemon and
        // answers in single-digit ms on a local socket, so 300 ms leaves ample headroom,
        // while a stalled daemon costs ping ~0.3 s per phase
        // (a timeout just reports daemon=null, never an error). The lock
        // is no longer held across the probe either way.
        constexpr int kPingDaemonProbeTimeoutMs = 300;

        nlohmann::json handle_ping_tool(ToolDeps& deps, const nlohmann::json& arguments, const CallContext& context)
        {
            // Deliberately lenient: ping is a diagnostic/proof-of-transport
            // tool, so a missing or wrong-type `message` just falls back
            // rather than erroring — unlike parse's `content` below, which
            // is a real required argument and should surface a proper
            // error.
            const auto message = optional_field<std::string>(arguments, "message", std::string{"pong"}).value_or("pong");

            // The answer is a small JSON
            // document — this process's build identity + pid + start time
            // (BuildInfo.hpp; compile-time / process-local, no DB), who is
            // calling, and the DAEMON's identity, so the Chief can verify a
            // redeploy with one call. No DB, no dispatch-lock work here.
            nlohmann::json body = local_identity_json();
            body["pong"] = true;
            body["message"] = message;
            body["role"] = !context.principal ? "operator" : (context.principal->is_admin ? "admin" : "member");
            body["nested"] = deps.own_agent_session_id.has_value();

            // "daemon": this process's own identity when it IS the daemon;
            // otherwise ONE bounded GET /api/version against the daemon's
            // URL (nested: env/sidecar coordinates; plain stdio: env/sidecar
            // url). Unreachable / unknown => null, never an error.
            if (deps.is_daemon_process)
            {
                body["daemon"] = local_identity_json();
            }
            else
            {
                nlohmann::json daemon = nullptr;
                if (const auto url = deps.daemon_identity_url ? deps.daemon_identity_url() : std::nullopt; url)
                {
                    // The probe is
                    // pure network I/O with nothing to do with db_, so the
                    // caller's dispatch lock is released for exactly its
                    // duration (the same UnlockForSlowIo the launch tool
                    // uses). Otherwise N parallel pings in one stdio
                    // process would queue behind each other, one probe each.
                    // dispatch_mutex_held_by_caller is null for a direct
                    // handler call, which makes this a no-op there.
                    std::optional<nlohmann::json> identity;
                    {
                        UnlockForSlowIo unlocked(
                            deps.dispatch_mutex_held_by_caller, deps.note_dispatch_unlocked_ms, deps.dispatch_holder_for_caller);
                        identity = Orchestrator::proxy_fetch_daemon_identity(*url, kPingDaemonProbeTimeoutMs);
                    }
                    if (identity)
                    {
                        daemon = std::move(*identity);
                    }
                }
                body["daemon"] = std::move(daemon);
            }
            return tool_result(body.dump(), body);
        }

        // Built from Languages::all() rather than a hardcoded "cpp"/
        // "gdscript" literal — the same staleness the JSON schema's own
        // `language` enum already avoided (see language_schema() below);
        // these two error-message call sites would otherwise be the one
        // place that literal survives.
        [[nodiscard]] std::string supported_language_list()
        {
            std::string joined;
            for (const auto& spec : Parsing::Languages::all())
            {
                if (!joined.empty())
                {
                    joined += ", ";
                }
                joined += "\"" + std::string(spec.name) + "\"";
            }
            return joined;
        }

        std::expected<nlohmann::json, Error> handle_parse_tool(ToolDeps& /*deps*/, const nlohmann::json& arguments, const CallContext& /*context*/)
        {
            auto content = invalid_params(require_field<std::string>(arguments, "content"), "parse requires a string `content` argument");
            if (!content)
            {
                return std::unexpected(std::move(content).error());
            }

            auto language = invalid_params(
                require_field<std::string>(arguments, "language"),
                "parse requires a string `language` argument (" + supported_language_list() + ")");
            if (!language)
            {
                return std::unexpected(std::move(language).error());
            }

            auto spec = Parsing::Languages::find_by_name(*language);
            if (!spec)
            {
                return std::unexpected(Error{
                    .code = ErrorCode::InvalidParams,
                    .message = "unsupported `language`: " + *language + " (expected one of " + supported_language_list() + ")",
                });
            }

            auto parser = Parsing::Parser::create(*spec);
            if (!parser)
            {
                return std::unexpected(make_internal_error(parser.error().message));
            }

            auto result = parser->parse_symbols(*content);
            if (!result)
            {
                return std::unexpected(make_internal_error(result.error().message));
            }

            nlohmann::json symbols_json = nlohmann::json::array();
            std::string summary = std::to_string(result->symbols.size()) + " symbol(s) found";
            if (result->has_error)
            {
                summary += " (parse had errors — grammar's error recovery kicked in, treat symbols as incomplete)";
            }
            summary += ":\n";
            for (const auto& symbol : result->symbols)
            {
                symbols_json.push_back(nlohmann::json{
                    {"kind", symbol.kind},
                    {"name", symbol.name},
                    {"qualifiedName", symbol.qualified_name},
                    {"startLine", symbol.start_line},
                    {"endLine", symbol.end_line},
                    {"startByte", symbol.start_byte},
                    {"endByte", symbol.end_byte},
                    {"text", symbol.text},
                    {"parentIndex", symbol.parent_index ? nlohmann::json(*symbol.parent_index) : nlohmann::json(nullptr)},
                });
                summary += "  " + symbol.kind + " " + symbol.name + " (lines " + std::to_string(symbol.start_line) + "-" +
                    std::to_string(symbol.end_line) + ")\n";
            }

            return tool_result(summary, nlohmann::json{{"symbols", symbols_json}, {"hasError", result->has_error}});
        }

        // Built from Parsing::Languages::all() rather than a hardcoded
        // {"cpp", "gdscript"} literal repeated at each of this file's
        // `language` schema sites — adding a language would otherwise
        // mean finding and updating every one of those by hand, the
        // same class of hardcoding LanguageSpec's static interface exists
        // to remove (see Languages.hpp).
        [[nodiscard]] nlohmann::json language_schema()
        {
            nlohmann::json names = nlohmann::json::array();
            for (const auto& spec : Parsing::Languages::all())
            {
                names.push_back(std::string(spec.name));
            }
            return nlohmann::json{{"type", "string"}, {"enum", names}};
        }
    } // namespace

    void register_core_tools(std::vector<Server::Tool>& tools)
    {
        // The MSVC ~4-level nested-brace-init rule (see the
        // project memory entry and Server.cpp's own long-form comment
        // history) is a standing project rule, not Server.cpp trivia — it
        // travels into every file holding schemas. Neither schema below
        // gets close to that depth, so no hoisted locals are needed here
        // beyond `language_schema()` itself (already its own function).
        static const nlohmann::json language = language_schema();

        tools.push_back(Server::Tool{
            .name = "ping",
            .description = "Proves the tools/call path end-to-end and identifies the build. Returns JSON text (also as structuredContent): "
                           "{\"pong\":true, \"message\":<echo of `message`, default \"pong\">, \"version\":\"0.3.0-dev\", \"commit\":<git short sha this binary was "
                           "built from, or \"unknown\">, \"dirty\":<tracked files differed from HEAD at build>, \"buildTime\":<UTC, fixed per build identity>, "
                           "\"pid\":<this process>, \"schemaVersion\":<DB schema this build expects>, \"startedAt\":<this process's start, UTC>, "
                           "\"role\":\"operator\"|\"admin\"|\"member\" (the caller), \"nested\":<true in a per-session stdio process>, "
                           "\"daemon\":{version, commit, dirty, buildTime, pid, schemaVersion, startedAt} of the long-running HTTP daemon "
                           "(this process itself when it is the daemon; null if unreachable or unknown)}. "
                           "Compare daemon.commit with `git rev-parse --short HEAD` to verify a redeploy. Cheap: no database access.",
            .input_schema = nlohmann::json{
                {"type", "object"},
                {"properties", nlohmann::json{{"message", nlohmann::json{{"type", "string"}}}}},
            },
            .handler = [](ToolDeps& deps, const nlohmann::json& arguments, const CallContext& context) -> std::expected<nlohmann::json, Error> {
                return handle_ping_tool(deps, arguments, context);
            },
            .min_role = std::nullopt,
        });

        tools.push_back(Server::Tool{
            .name = "parse",
            .description = "Parses source text with tree-sitter and returns its symbols (kind, line range, text, parentIndex), recursing into each language's container kinds (namespace/class/struct/extern \"C\" for C++; inner classes for GDScript; mod/impl/trait/struct/enum for Rust; class/interface/enum/namespace for TypeScript/TSX, with export/const wrappers transparently unwrapped). Also reports hasError if tree-sitter's own error recovery kicked in anywhere in the parse.",
            .input_schema = nlohmann::json{
                {"type", "object"},
                {"properties", nlohmann::json{
                    {"content", nlohmann::json{{"type", "string"}}},
                    {"language", language},
                }},
                {"required", nlohmann::json::array({"content", "language"})},
            },
            .handler = handle_parse_tool,
            .min_role = Storage::Role::Viewer,
        });
    }
} // namespace kaarne::Mcp::Tools
