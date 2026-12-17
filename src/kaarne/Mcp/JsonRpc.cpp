// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Mcp/JsonRpc.hpp"

#include "kaarne/Json.hpp"

// kaarne/Json.hpp declares its extraction templates against a forward
// declaration; instantiating them here needs the complete type.
#include <nlohmann/json.hpp>

namespace kaarne::Mcp
{
    std::expected<Request, Error> Request::parse(std::string_view raw_line)
    {
        // Exception -> Error translation boundary: nlohmann::json::parse is
        // the only place in this file allowed to throw. Everything past
        // this point works with already-validated data via require_field,
        // never exceptions.
        nlohmann::json document;
        try
        {
            document = nlohmann::json::parse(raw_line);
        }
        catch (const nlohmann::json::parse_error& e)
        {
            return std::unexpected(make_parse_error(e.what()));
        }

        // require_field's own code (0, generic) isn't meaningful in a
        // JSON-RPC response — remap it to InvalidRequest while keeping its
        // more specific message ("missing required field" vs. "wrong type").
        auto method = require_field<std::string>(document, "method")
                          .transform_error([](Error error) {
                              error.code = ErrorCode::InvalidRequest;
                              return error;
                          });
        if (!method)
        {
            return std::unexpected(std::move(method).error());
        }

        // `params`/`id` accept any JSON shape by spec, so there's no type to
        // check — nlohmann's own non-throwing `.value()` is sufficient here;
        // require_field's extra validation only pays for itself where a
        // wrong-type field is a real, distinguishable error case.
        return Request{
            .method = *std::move(method),
            .params = document.value("params", nlohmann::json(nullptr)),
            .id = document.value("id", nlohmann::json(nullptr)),
        };
    }

    Response Response::success(nlohmann::json id, nlohmann::json result)
    {
        return Response{.id = std::move(id), .result = std::move(result), .error = std::nullopt};
    }

    Response Response::failure(nlohmann::json id, Error error)
    {
        return Response{.id = std::move(id), .result = std::nullopt, .error = std::move(error)};
    }

    namespace
    {
        // Renders a kaarne::Error as a JSON-RPC 2.0 error object. Lives here
        // rather than as an `Error::to_json()` member so that kaarne/Error.hpp
        // — reached by nearly every header in the project — stays free of any
        // JSON dependency (see the include policy in the
        // coding conventions). `data` is omitted entirely: Error carries no
        // structured payload, and JSON-RPC treats the member as optional.
        [[nodiscard]] nlohmann::json error_to_json(const Error& error)
        {
            return nlohmann::json{
                {"code", error.code},
                {"message", error.message},
            };
        }
    } // namespace

    nlohmann::json Response::to_json() const
    {
        nlohmann::json j{
            {"jsonrpc", "2.0"},
            {"id", id},
        };
        if (error.has_value())
        {
            j["error"] = error_to_json(*error);
        }
        else
        {
            j["result"] = result.value_or(nlohmann::json(nullptr));
        }
        return j;
    }
} // namespace kaarne::Mcp
