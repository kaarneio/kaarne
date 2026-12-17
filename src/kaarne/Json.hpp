// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include "kaarne/Error.hpp"

#include <concepts>
#include <expected>
#include <initializer_list>
#include <nlohmann/json_fwd.hpp>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace kaarne
{
    // Deliberately small and explicit rather than "anything nlohmann::json
    // can decode" — silently accepting a type that happens to decode from
    // the wrong wire shape (e.g. a JSON number decoding to bool as 0/1) is
    // worse than a compile error listing what's actually supported. Extend
    // this list only when a real field needs a type not covered yet.
    //
    // `int` and `std::vector<std::string>`
    // close the gap that used to force a raw `.contains()` +
    // `.at(...).get<T>()` idiom at every `limit`/`line`/`depth`-shaped or
    // `include`/string-array-shaped call site — this was the one place
    // Json.hpp's own doc comment ("the one place field-extraction logic
    // should be written") was actually false. A closed-set "string that
    // must be one of these allowed values" (the `scope`/`direction`-shaped
    // "enum" case) is deliberately NOT expressed as a type
    // here — it's a value-set validation, not a shape check — see
    // `require_string_enum` below instead.
    template <typename T>
    concept JsonFieldType = std::same_as<T, std::string> || std::same_as<T, bool> || std::same_as<T, int> ||
        std::same_as<T, std::vector<std::string>> || std::same_as<T, nlohmann::json>;

    namespace detail
    {
        template <JsonFieldType T>
        [[nodiscard]] bool json_holds(const nlohmann::json& value)
        {
            if constexpr (std::same_as<T, std::string>)
            {
                return value.is_string();
            }
            else if constexpr (std::same_as<T, bool>)
            {
                return value.is_boolean();
            }
            else if constexpr (std::same_as<T, int>)
            {
                return value.is_number_integer();
            }
            else if constexpr (std::same_as<T, std::vector<std::string>>)
            {
                if (!value.is_array())
                {
                    return false;
                }
                for (const auto& item : value)
                {
                    if (!item.is_string())
                    {
                        return false;
                    }
                }
                return true;
            }
            else
            {
                return true; // nlohmann::json accepts any shape by definition
            }
        }
    } // namespace detail

    // Extracts `object[field_name]` as T, or a descriptive Error if the
    // object isn't a JSON object, the field is missing, or it's the wrong
    // type. Generic and protocol-agnostic — callers at a specific boundary
    // (e.g. Mcp/) remap `.code` via `.transform_error()` to their own error
    // codes rather than this function knowing about JSON-RPC at all. This
    // is the one place field-extraction logic should be written; call sites
    // should never hand-roll `.is_string()` + `.value()` again.
    template <JsonFieldType T>
    [[nodiscard]] std::expected<T, Error> require_field(const nlohmann::json& object, std::string_view field_name)
    {
        if (!object.is_object())
        {
            return std::unexpected(Error{.code = 0, .message = "expected a JSON object"});
        }

        const std::string key{field_name};
        if (!object.contains(key))
        {
            return std::unexpected(Error{.code = 0, .message = "missing required field `" + key + "`"});
        }

        const auto& value = object.at(key);
        if (!detail::json_holds<T>(value))
        {
            return std::unexpected(Error{.code = 0, .message = "field `" + key + "` has the wrong type"});
        }

        if constexpr (std::same_as<T, nlohmann::json>)
        {
            return value;
        }
        else
        {
            return value.get<T>();
        }
    }

    // Same as require_field, but returns `fallback` when the field is
    // absent instead of erroring. Still errors on a type mismatch — an
    // explicitly-present, wrongly-typed field is worth surfacing, unlike a
    // genuinely optional one.
    template <JsonFieldType T>
    [[nodiscard]] std::expected<T, Error> optional_field(const nlohmann::json& object, std::string_view field_name, T fallback)
    {
        if (!object.is_object() || !object.contains(std::string{field_name}))
        {
            return fallback;
        }
        return require_field<T>(object, field_name);
    }

    // The "enum" case — a string field whose only
    // legal values are a fixed, closed set (e.g. `scope` in
    // ["symbols","memories","all"], `direction` in
    // ["parents","children","both"]). Not expressible as a JsonFieldType:
    // there's no wire-level type distinguishing a legal from an illegal
    // string, only a value-set check, so this is its own function rather
    // than a require_field<T> specialization. `fallback`, when given,
    // makes the field optional (same "absent means fallback, present-but-
    // wrong still errors" convention as optional_field); omit it to make
    // the field required.
    [[nodiscard]] inline std::expected<std::string, Error> require_string_enum(
        const nlohmann::json& object, std::string_view field_name, std::initializer_list<std::string_view> allowed,
        std::optional<std::string_view> fallback = std::nullopt)
    {
        const std::string key{field_name};
        if ((!object.is_object() || !object.contains(key)) && fallback)
        {
            return std::string(*fallback);
        }

        auto value = require_field<std::string>(object, field_name);
        if (!value)
        {
            return value;
        }

        for (const auto candidate : allowed)
        {
            if (*value == candidate)
            {
                return value;
            }
        }

        std::string allowed_list;
        bool first = true;
        for (const auto candidate : allowed)
        {
            if (!first)
            {
                allowed_list += ", ";
            }
            allowed_list += "\"" + std::string(candidate) + "\"";
            first = false;
        }
        return std::unexpected(
            Error{.code = 0, .message = "field `" + key + "` must be one of " + allowed_list + ", got \"" + *value + "\""});
    }
} // namespace kaarne
