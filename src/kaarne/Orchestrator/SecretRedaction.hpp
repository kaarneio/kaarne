// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include <array>
#include <cstddef>
#include <span>
#include <string>
#include <string_view>

// A bounded, byte-preserving
// credential redactor for text that is persisted as-is (a raw app-server
// frame, a provider error message). Unlike the lossy message redactor in
// CodexSessionHarness.cpp it never truncates and never rewrites anything
// except the matched secret spans, so a frame that carries no secret comes
// back byte-identical and one that does stays valid JSON (a replaced span
// never contains a quote or a backslash, and a replaced JSON string value
// keeps its quotes).
//
// Hand-written scanners, no std::regex: frames can be a megabyte long and a
// backtracking regex over that is a stack-depth and latency hazard.
//
// Known limits (deliberate): a key spelled with JSON unicode escapes
// ("api_key") or a secret split across two JSON string fragments is not
// recognised; only STRING values of secret-named JSON keys are redacted
// (numbers and objects, e.g. a "tokenUsage" object, are left alone).
namespace kaarne::Orchestrator
{
    enum class SecretKind : std::size_t
    {
        JsonValue = 0,   // string value of a JSON key named like key/token/secret/password/authorization
        Authorization,   // Authorization: / Proxy-Authorization: header value
        Bearer,          // Bearer <token>
        Parameter,       // api_key= / apikey= / token= / secret= / password= value
        KeyShape,        // sk-... / ghp_... style key
        Count
    };

    [[nodiscard]] std::string_view secret_kind_name(SecretKind kind);

    struct RedactionResult
    {
        std::string text;
        std::array<std::size_t, static_cast<std::size_t>(SecretKind::Count)> counts{};

        [[nodiscard]] std::size_t total() const
        {
            std::size_t sum = 0;
            for (const auto count : counts)
            {
                sum += count;
            }
            return sum;
        }
        // "authorization=1 bearer=1" -- nonzero kinds only; counts, never values.
        [[nodiscard]] std::string summary() const;
    };

    // Replaces each secret span with "[redacted:<kind>]". Idempotent: text
    // that already holds a "[redacted" marker is not redacted again.
    [[nodiscard]] RedactionResult redact_secrets(std::string_view text);

    // Replaces, in place, every occurrence of each of
    // `literals` (exact bytes; an empty literal is ignored) with `marker`,
    // longest literal first, and returns how many were replaced. For a value
    // known to be secret (e.g. a Codex user-input answer the human marked
    // isSecret), not a pattern: the caller decides which forms (raw, JSON-
    // escaped) to pass. Bytes outside a match are left unchanged.
    [[nodiscard]] std::size_t redact_literals(std::string& text, std::span<const std::string> literals, std::string_view marker);
} // namespace kaarne::Orchestrator
