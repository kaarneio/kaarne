// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// The array-drop loop shared by the three copies
// of enforce_result_byte_budget (ToolsOrchestrator.cpp, ToolsGit.cpp,
// ToolsWork.cpp), made linear.
//
// The original loop, per dropped element, did `envelope.dump()` (the whole
// envelope) for the budget check AND `value.dump()` for EVERY top-level array
// to pick the largest -- O(elements dropped x envelope bytes). At 2,003 full
// `sessions` rows that was 33.9 s.
//
// This replays the IDENTICAL decision sequence (largest array by serialised
// size, first key in map order wins ties; pop its last element; rewrite the
// `truncated` marker; stop when the envelope fits, nothing array-shaped is
// left, or 20000 iterations ran) but keeps every serialised size as a number:
//   - each element's dump().size() is taken ONCE up front;
//   - an array's dump is `[` + elements joined by `,` + `]`, so popping the
//     last element shrinks it by that element's size plus one comma (none for
//     the last remaining element);
//   - the envelope shrinks by the same amount;
//   - the marker's contribution is re-measured each step (it is a few bytes:
//     a count per array key and the hint), replacing the previous one.
// Output is byte-identical to the old loop; tests/result_budget_test.cpp runs
// the old algorithm verbatim as an oracle to prove it.

#include <nlohmann/json.hpp>

#include <cstddef>
#include <string>
#include <vector>

namespace kaarne::Mcp::Tools::detail
{
    // `structured` is the envelope's `structuredContent` object;
    // `envelope_size` is the CURRENT envelope.dump().size() (the caller has
    // already computed it for its early-return check) and must exceed
    // `budget_bytes`. Returns the per-key dropped counts (an empty object when
    // nothing was dropped); on any drop `structured["truncated"]` is written
    // as {"dropped": counts, "hint": hint}.
    [[nodiscard]] inline nlohmann::json shrink_largest_arrays_to_budget(
        nlohmann::json& structured, std::size_t envelope_size, std::size_t budget_bytes, const std::string& hint)
    {
        struct Candidate
        {
            std::string key;
            nlohmann::json* array = nullptr;
            std::vector<std::size_t> element_sizes;
            std::size_t dump_size = 0; // current array.dump().size()
        };

        nlohmann::json dropped_counts = nlohmann::json::object();

        // Candidates in the same (map) order structured.items() visits them.
        std::vector<Candidate> candidates;
        for (auto& [key, value] : structured.items())
        {
            if (key == "truncated" || !value.is_array() || value.empty())
            {
                continue;
            }
            Candidate candidate;
            candidate.key = key;
            candidate.array = &value;
            candidate.element_sizes.reserve(value.size());
            std::size_t sum = 2; // the brackets
            for (const auto& element : value)
            {
                const std::size_t element_size = element.dump().size();
                candidate.element_sizes.push_back(element_size);
                sum += element_size;
            }
            sum += value.size() - 1; // commas
            candidate.dump_size = sum;
            candidates.push_back(std::move(candidate));
        }

        // Size of the existing `"truncated":<value>` entry's value, if any.
        const bool marker_preexisting = structured.contains("truncated");
        std::size_t marker_value_size = marker_preexisting ? structured.at("truncated").dump().size() : 0;
        bool marker_present = marker_preexisting;
        constexpr std::size_t kMarkerKeyOverhead = 12 + 1; // `"truncated":` plus the separating comma

        std::size_t total = envelope_size;
        int guard = 0;
        constexpr int kMaxDropIterations = 20000; // generous -- bounded arrays make this rare in practice
        while (total > budget_bytes && guard++ < kMaxDropIterations)
        {
            Candidate* best = nullptr;
            std::size_t best_size = 0;
            for (auto& candidate : candidates)
            {
                if (candidate.array->empty())
                {
                    continue;
                }
                if (candidate.dump_size > best_size)
                {
                    best_size = candidate.dump_size;
                    best = &candidate;
                }
            }
            if (best == nullptr)
            {
                break; // nothing left that can be shrunk further
            }

            const std::size_t count_before = best->array->size();
            const std::size_t removed = best->element_sizes.back() + (count_before >= 2 ? 1 : 0);
            best->array->erase(count_before - 1);
            best->element_sizes.pop_back();
            best->dump_size -= removed;
            total -= removed;

            dropped_counts[best->key] = dropped_counts.value(best->key, 0) + 1;

            // The marker is rewritten on every drop, and its own bytes count
            // toward the NEXT budget check -- so its
            // size is re-measured each step.
            const std::size_t new_marker_size =
                nlohmann::json{{"dropped", dropped_counts}, {"hint", hint}}.dump().size();
            if (marker_present)
            {
                total = total - marker_value_size + new_marker_size;
            }
            else
            {
                total += kMarkerKeyOverhead + new_marker_size;
                marker_present = true;
            }
            marker_value_size = new_marker_size;
        }

        if (!dropped_counts.empty())
        {
            structured["truncated"] = nlohmann::json{{"dropped", dropped_counts}, {"hint", hint}};
        }
        return dropped_counts;
    }
} // namespace kaarne::Mcp::Tools::detail
