// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/ModelHost/Fit.hpp"

#include <algorithm>
#include <cstdio>

namespace kaarne::ModelHost
{
    std::uint64_t kv_cache_bytes(int layer_count, std::int64_t context_tokens, int parallel, KvCacheType type)
    {
        if (layer_count <= 0 || context_tokens <= 0 || parallel <= 0)
        {
            return 0;
        }
        std::uint64_t numerator = 1;
        std::uint64_t denominator = 1;
        switch (type)
        {
        case KvCacheType::f16:
            break;
        case KvCacheType::q8_0:
            numerator = 17;
            denominator = 32;
            break;
        case KvCacheType::q4_0:
            numerator = 9;
            denominator = 32;
            break;
        }
        const std::uint64_t slots_tokens = static_cast<std::uint64_t>(context_tokens) * static_cast<std::uint64_t>(parallel);
        const std::uint64_t f16_bytes = static_cast<std::uint64_t>(layer_count) * kKvBytesPerTokenPerLayerF16 * slots_tokens;
        return f16_bytes / denominator * numerator + (f16_bytes % denominator) * numerator / denominator;
    }

    FitResult estimate(std::uint64_t weights_bytes, int layer_count, std::int64_t context_tokens, int parallel, KvCacheType kv_cache_type,
        std::uint64_t vram_bytes, std::optional<std::uint64_t> ram_budget_bytes)
    {
        FitResult result;
        result.kv_bytes = kv_cache_bytes(layer_count, context_tokens, parallel, kv_cache_type);
        const std::uint64_t total = weights_bytes + result.kv_bytes;
        result.on_gpu_bytes = std::min(total, vram_bytes);
        result.on_ram_bytes = total - result.on_gpu_bytes;
        if (ram_budget_bytes)
        {
            result.fits = result.on_ram_bytes <= *ram_budget_bytes;
            result.over_by = result.on_ram_bytes > *ram_budget_bytes ? result.on_ram_bytes - *ram_budget_bytes : 0;
        }
        return result;
    }

    std::string format_gb(std::uint64_t bytes)
    {
        char text[48] = "";
        std::snprintf(text, sizeof(text), "%.1f GB", static_cast<double>(bytes) / static_cast<double>(kBytesPerGb));
        return text;
    }

    std::string budget_warning(const FitResult& fit, std::uint64_t weights_bytes, std::int64_t context_tokens, int parallel,
        KvCacheType kv_cache_type, std::uint64_t vram_bytes, std::optional<std::uint64_t> ram_budget_bytes)
    {
        if (!ram_budget_bytes || fit.over_by == 0)
        {
            return {};
        }
        return "weights " + format_gb(weights_bytes) + " + KV cache " + format_gb(fit.kv_bytes) + " (" + std::to_string(context_tokens) + " tokens x "
            + std::to_string(parallel) + " slot" + (parallel == 1 ? "" : "s") + ", " + std::string(kv_cache_type_name(kv_cache_type)) + ") need "
            + format_gb(weights_bytes + fit.kv_bytes) + "; VRAM " + format_gb(vram_bytes) + " + RAM budget " + format_gb(*ram_budget_bytes)
            + " = " + format_gb(vram_bytes + *ram_budget_bytes) + ": over by " + format_gb(fit.over_by)
            + ". Warning only: the server is neither stopped nor blocked.";
    }
} // namespace kaarne::ModelHost
