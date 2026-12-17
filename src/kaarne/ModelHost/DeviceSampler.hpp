// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include <chrono>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "kaarne/ModelHost/ModelHostProcess.hpp"
#include "kaarne/Platform/SystemInfo.hpp"

// The producer behind HostOptions::device_sampler (the status
// file's "device" block) and HostOptions::model_facts (the per-server fit estimate's weights and layer count).
//
// THE OWNER TICK IS NEVER HELD. Reading the device can be slow -- nvidia-smi is a child process, the store index walks a
// directory -- so the sampler is a tiny cache in front of ONE worker thread: a call returns the last finished sample at
// once ("" before the first one lands) and, when the interval has passed on the Clock seam and no sample is running,
// starts the next one. The status file therefore shows the device block from the second publish on, and a hung
// nvidia-smi (killed at its own bound) costs the worker time, never a tick. Shutdown joins the worker: at most one
// bound.
//
// device block (the host adds ramBudgetGb itself):
//   {hostname, os, ramTotalBytes, ramFreeBytes, cpuThreads, gpu: [{name, vramTotalBytes, vramFreeBytes}] | null,
//    store: {path, usedBytes, freeBytes, models} | null, sampledAt}
// ramTotalBytes / ramFreeBytes are null when the OS would not say; gpu is null with no nvidia-smi on PATH (an AMD or
// Intel GPU, a machine without one, a driver that printed something unexpected) -- never an error.
namespace kaarne::ModelHost
{
    struct StoreFacts
    {
        std::string path;
        std::string error; // non-empty: the index could not be read
        std::int64_t used_bytes = 0;
        std::int64_t free_bytes = -1;
        std::size_t models = 0;
    };

    struct DeviceFacts
    {
        std::string hostname;
        std::string os; // Platform::platform_name(): "windows" | "linux"
        std::optional<Platform::MemoryInfo> memory;
        unsigned cpu_threads = 1;
        std::optional<std::vector<Platform::GpuInfo>> gpu;
        std::optional<StoreFacts> store;
        std::string sampled_at; // UTC, "2026-10-26T12:00:00Z"
    };

    [[nodiscard]] nlohmann::json to_json(const DeviceFacts& facts);

    struct GpuProbeOptions
    {
        // The PATH entries searched for nvidia-smi (Detect's find_binary; never the current directory).
        std::vector<std::filesystem::path> path_dirs;
        std::string binary_name = "nvidia-smi";
        // Arguments after the program; empty = the real query (Platform::kNvidiaSmiQueryArg / kNvidiaSmiFormatArg).
        std::vector<std::string> args;
        // The hard bound on the run: past it the child is killed and the answer is nullopt.
        std::chrono::milliseconds timeout{3000};
    };

    // nullopt = no nvidia-smi on the PATH, it could not start, hung past the bound (killed), exited non-zero or printed
    // text the strict parser refuses. Never throws, never an error.
    [[nodiscard]] std::optional<std::vector<Platform::GpuInfo>> probe_gpu(const GpuProbeOptions& options);

    struct SystemReadOptions
    {
        GpuProbeOptions gpu;
        // The model store to summarise, resolved on every sample (this file's `modelStore` > env
        // KAARNE_MODEL_STORE > config.json `model_store`, Store.hpp resolve_model_store_for). A function so an edit of the file is seen.
        std::function<std::optional<std::filesystem::path>()> model_store;
    };

    // One full read of THIS machine (blocking; runs on the sampler's worker).
    [[nodiscard]] DeviceFacts read_device_facts(const SystemReadOptions& options);

    struct DeviceSamplerOptions
    {
        std::function<DeviceFacts()> read;
        // Minimum time between the START of two samples, on the Clock seam (Orchestrator/ClockSeam.hpp).
        std::chrono::milliseconds interval{15000};
        // Run the read on the calling thread instead of the worker (tests that need a deterministic order).
        bool synchronous = false;
    };

    // The cache-in-front-of-a-worker described above; its function returns the JSON text of the device block ("" until
    // the first sample finished).
    [[nodiscard]] DeviceSampler make_device_sampler(DeviceSamplerOptions options);

    // Production wiring: the system reader for this machine (PATH from the environment, the store resolved against
    // `model_host_json` and config.json) as options.device_sampler, and the weights/layers reader as options.model_facts.
    void install_device_facts(HostOptions& options, const std::filesystem::path& model_host_json);

    // The production model_facts provider (a .gguf file's size + block_count; an Ollama model's size + layers from the
    // store index). nullopt = unknown, which leaves the server without a fit block.
    [[nodiscard]] ModelFactsProvider make_model_facts_provider();
} // namespace kaarne::ModelHost
