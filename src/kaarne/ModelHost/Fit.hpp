// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include <cstdint>
#include <optional>
#include <string>

#include "kaarne/ModelHost/Runtime.hpp"

// The fit estimate behind the Settings page's "What fits"
// table and the host's budget warning (the mock-up's cards B and C). PURE: numbers in, numbers out -- no file, no
// process, no clock.
//
// THE RULE (the mock-up's own footnote): a server FITS when
//
//     weights + KV cache at the configured context  <=  VRAM + the RAM budget.
//
// where VRAM is the VRAM available to local models. Judging a server BEFORE it loads that is the free VRAM; the host
// passes the device's TOTAL VRAM instead, because the free number shrinks by the very server being judged once it
// loads and a fitting server would flip to "over" the moment it came up (the mock-up's rule text also says VRAM, not
// free VRAM). The KV cache holds `contextTokens` for each of `parallel` slots (DesiredState::context_tokens is PER SLOT; both
// servers size their cache as context x slots). onGpuBytes is what fits in VRAM, onRamBytes the rest, so the
// rule is the same as `onRamBytes <= ramBudget`.
//
// KV PER TOKEN is an ESTIMATE, and the file says which kind. GgufInfo (S-1) keeps the layer count only, not the head
// counts, so the head-dimension form (2 * layers * kvHeads * headDim * bytes) is not available; the estimate uses a
// stated per-layer constant, kKvBytesPerTokenPerLayerF16 = 4096 (K and V, 8 KV heads x 128 dims x 2 bytes -- the shape of
// the 7B..72B dense models of the mock-up; a model with fewer KV heads is overestimated, which is the safe side for a
// warning). The cache type scales it: f16 x1, q8_0 x17/32 (34 bytes per 32 values), q4_0 x9/32 (18 bytes per 32).
// When the layer count is unknown the caller passes kAssumedLayerCount and says so (FitFacts::layers_assumed).
//
// `ramBudgetBytes` nullopt = no budget configured: the estimate is still made, `fits` stays nullopt (no verdict is
// invented) and overBy is 0. "GB" in device.ramBudgetGb is GiB (1024^3), the unit RAM is sold and reported in.
namespace kaarne::ModelHost
{
    inline constexpr std::uint64_t kKvBytesPerTokenPerLayerF16 = 4096;
    inline constexpr int kAssumedLayerCount = 64;
    inline constexpr std::uint64_t kBytesPerGb = 1024ull * 1024ull * 1024ull;

    struct FitResult
    {
        std::uint64_t kv_bytes = 0;
        std::uint64_t on_gpu_bytes = 0; // weights + KV that sit in VRAM
        std::uint64_t on_ram_bytes = 0; // weights + KV that spill to RAM
        std::optional<bool> fits;       // nullopt = no RAM budget configured
        std::uint64_t over_by = 0;      // bytes beyond VRAM + budget; 0 when it fits or there is no budget
    };

    // KV cache bytes for `context_tokens` per slot x `parallel` slots over `layer_count` layers.
    [[nodiscard]] std::uint64_t kv_cache_bytes(int layer_count, std::int64_t context_tokens, int parallel, KvCacheType type);

    [[nodiscard]] FitResult estimate(std::uint64_t weights_bytes, int layer_count, std::int64_t context_tokens, int parallel,
        KvCacheType kv_cache_type, std::uint64_t vram_bytes, std::optional<std::uint64_t> ram_budget_bytes);

    // "17.3 GB" (GiB, one decimal) -- the unit of the warning text and the page.
    [[nodiscard]] std::string format_gb(std::uint64_t bytes);

    // The budget-warning sentence for an estimate that does not fit, naming what was asked and the overshoot:
    //   "weights 43.0 GB + KV cache 42.9 GB (32768 tokens x 4 slots, f16) need 85.9 GB; VRAM 10.0 GB + RAM budget
    //    64 GB = 73.1 GB: over by 12.8 GB. Warning only: the server is neither stopped nor blocked."
    // Empty when the estimate fits or no budget is configured.
    [[nodiscard]] std::string budget_warning(const FitResult& fit, std::uint64_t weights_bytes, std::int64_t context_tokens, int parallel,
        KvCacheType kv_cache_type, std::uint64_t vram_bytes, std::optional<std::uint64_t> ram_budget_bytes);
} // namespace kaarne::ModelHost
