// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/ModelHost/DeviceSampler.hpp"

#include "kaarne/Env.hpp"
#include "kaarne/ModelHost/Detect.hpp"
#include "kaarne/ModelHost/Gguf.hpp"
#include "kaarne/ModelHost/Store.hpp"
#include "kaarne/Orchestrator/ClockSeam.hpp"
#include "kaarne/Orchestrator/ProcessSupervisor.hpp"
#include "kaarne/Orchestrator/RootsConfig.hpp"
#include "kaarne/Platform/PlatformName.hpp"
#include "kaarne/Platform/Process.hpp"
#include "kaarne/Platform/Time.hpp"
#include "kaarne/Utf8Path.hpp"

#include <algorithm>
#include <atomic>
#include <ctime>
#include <memory>
#include <mutex>
#include <system_error>
#include <thread>

namespace kaarne::ModelHost
{
    namespace
    {
        namespace fs = std::filesystem;
        using json = nlohmann::json;

        [[nodiscard]] std::string utc_now_text()
        {
            const std::time_t now = std::time(nullptr);
            std::tm utc{};
            char stamp[32] = "";
            if (Platform::utc_tm(now, utc))
            {
                std::strftime(stamp, sizeof(stamp), "%Y-%m-%dT%H:%M:%SZ", &utc);
            }
            return stamp;
        }

        // The cache in front of one worker thread (see the header). Owned by the returned std::function; the worker holds
        // a raw pointer to it and is joined by the destructor, so the pointer cannot dangle.
        class SamplerState
        {
        public:
            explicit SamplerState(DeviceSamplerOptions options) : options_(std::move(options)) {}
            ~SamplerState() = default; // std::jthread joins

            SamplerState(const SamplerState&) = delete;
            SamplerState& operator=(const SamplerState&) = delete;

            [[nodiscard]] std::string current()
            {
                if (!options_.read)
                {
                    return {};
                }
                const auto now = Orchestrator::Clock::now();
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    if (busy_ || (next_at_ && now < *next_at_))
                    {
                        return cache_;
                    }
                    next_at_ = now + options_.interval;
                    if (!options_.synchronous)
                    {
                        if (worker_.joinable())
                        {
                            worker_.join(); // finished: busy_ is cleared under this lock as the worker's last locked step
                        }
                        busy_ = true;
                        worker_ = std::jthread([this] { sample(); });
                        return cache_;
                    }
                    busy_ = true;
                }
                sample();
                std::lock_guard<std::mutex> lock(mutex_);
                return cache_;
            }

        private:
            void sample()
            {
                std::string text;
                try
                {
                    text = to_json(options_.read()).dump();
                }
                catch (...)
                {
                    text.clear(); // keep the previous sample rather than publish nothing over it
                }
                std::lock_guard<std::mutex> lock(mutex_);
                if (!text.empty())
                {
                    cache_ = std::move(text);
                }
                busy_ = false;
            }

            const DeviceSamplerOptions options_;
            std::mutex mutex_;
            std::string cache_;
            std::optional<Orchestrator::Clock::TimePoint> next_at_;
            bool busy_ = false;
            std::jthread worker_;
        };

        [[nodiscard]] json gpu_json(const std::vector<Platform::GpuInfo>& gpus)
        {
            json out = json::array();
            for (const auto& gpu : gpus)
            {
                out.push_back(json{{"name", gpu.name}, {"vramTotalBytes", gpu.vram_total_bytes}, {"vramFreeBytes", gpu.vram_free_bytes()}});
            }
            return out;
        }

        [[nodiscard]] const StoreModel* find_store_model(const StoreIndex& index, const std::string& model)
        {
            const std::string with_latest = model.find(':') == std::string::npos ? model + ":latest" : model;
            for (const auto& entry : index.models)
            {
                if (entry.ref == model || entry.ref == with_latest)
                {
                    return &entry;
                }
            }
            return nullptr;
        }
    } // namespace

    json to_json(const DeviceFacts& facts)
    {
        json store = nullptr;
        if (facts.store)
        {
            store = json{{"path", facts.store->path}};
            if (!facts.store->error.empty())
            {
                store["error"] = facts.store->error;
            }
            else
            {
                store["usedBytes"] = facts.store->used_bytes;
                store["freeBytes"] = facts.store->free_bytes < 0 ? json(nullptr) : json(facts.store->free_bytes);
                store["models"] = facts.store->models;
            }
        }
        return json{
            {"hostname", facts.hostname},
            {"os", facts.os},
            {"ramTotalBytes", facts.memory ? json(facts.memory->total_bytes) : json(nullptr)},
            {"ramFreeBytes", facts.memory ? json(facts.memory->available_bytes) : json(nullptr)},
            {"cpuThreads", facts.cpu_threads},
            {"gpu", facts.gpu ? gpu_json(*facts.gpu) : json(nullptr)},
            {"store", std::move(store)},
            {"sampledAt", facts.sampled_at},
        };
    }

    std::optional<std::vector<Platform::GpuInfo>> probe_gpu(const GpuProbeOptions& options)
    {
        try
        {
            const auto found = find_binary(options.path_dirs, options.binary_name);
            if (!found)
            {
                return std::nullopt;
            }
            Platform::CommandSpec command;
            command.program = Platform::CommandArg(utf8_string(*found));
            if (options.args.empty())
            {
                command.args.emplace_back(Platform::kNvidiaSmiQueryArg);
                command.args.emplace_back(Platform::kNvidiaSmiFormatArg);
            }
            for (const auto& arg : options.args)
            {
                command.args.emplace_back(arg);
            }
            auto process = Orchestrator::AgentProcess::spawn(command, "model-host-gpu-probe");
            if (!process)
            {
                return std::nullopt;
            }
            const auto bound_ms = static_cast<int>(std::max<std::chrono::milliseconds::rep>(1, options.timeout.count()));
            const std::optional<int> exit_code = (*process)->wait(bound_ms);
            if (!exit_code)
            {
                (*process)->kill(); // the hang: bounded, never waited for again
                return std::nullopt;
            }
            if (*exit_code != 0)
            {
                return std::nullopt;
            }
            return Platform::parse_nvidia_smi_csv((*process)->read_output());
        }
        catch (...)
        {
            return std::nullopt;
        }
    }

    DeviceFacts read_device_facts(const SystemReadOptions& options)
    {
        DeviceFacts facts;
        facts.hostname = Platform::host_name();
        facts.os = Platform::platform_name();
        facts.memory = Platform::system_memory();
        facts.cpu_threads = Platform::cpu_threads();
        facts.gpu = probe_gpu(options.gpu);
        if (options.model_store)
        {
            if (const auto store = options.model_store())
            {
                const StoreIndex index = index_store(*store);
                facts.store = StoreFacts{.path = index.path,
                    .error = index.error,
                    .used_bytes = index.used_bytes,
                    .free_bytes = index.free_bytes,
                    .models = index.models.size()};
            }
        }
        facts.sampled_at = utc_now_text();
        return facts;
    }

    DeviceSampler make_device_sampler(DeviceSamplerOptions options)
    {
        auto state = std::make_shared<SamplerState>(std::move(options));
        return [state] { return state->current(); };
    }

    ModelFactsProvider make_model_facts_provider()
    {
        return [](const ModelFactsQuery& query) -> std::optional<ModelFacts> {
            if (query.kind == ServerKind::llama_server)
            {
                if (query.model_source != ModelSource::file)
                {
                    return std::nullopt; // -hf: llama-server downloads it; no file to size yet
                }
                const fs::path path = path_from_utf8(query.resolved_path.empty() ? query.model : query.resolved_path);
                std::error_code ec;
                const auto size = fs::file_size(path, ec);
                if (ec)
                {
                    return std::nullopt;
                }
                ModelFacts facts{.weights_bytes = static_cast<std::uint64_t>(size), .layer_count = std::nullopt};
                if (const auto header = read_gguf_header(path); header && header->block_count && *header->block_count > 0
                    && *header->block_count < 100000)
                {
                    facts.layer_count = static_cast<int>(*header->block_count);
                }
                return facts;
            }
            if (query.model_store.empty())
            {
                return std::nullopt;
            }
            const StoreIndex index = index_store(path_from_utf8(query.model_store));
            const StoreModel* model = find_store_model(index, query.model);
            if (model == nullptr || model->size_bytes <= 0)
            {
                return std::nullopt;
            }
            ModelFacts facts{.weights_bytes = static_cast<std::uint64_t>(model->size_bytes), .layer_count = std::nullopt};
            if (model->layers && *model->layers > 0 && *model->layers < 100000)
            {
                facts.layer_count = static_cast<int>(*model->layers);
            }
            return facts;
        };
    }

    void install_device_facts(HostOptions& options, const fs::path& model_host_json)
    {
        SystemReadOptions read;
        read.gpu.path_dirs = environment_options().path_dirs;
        read.model_store = [model_host_json] {
            return resolve_model_store_for(model_host_json, Orchestrator::roots_config_path(),
                [](const std::string& name) { return kaarne::getenv_string(name.c_str()); });
        };
        options.device_sampler = make_device_sampler(DeviceSamplerOptions{
            .read = [read = std::move(read)] { return read_device_facts(read); }, .interval = std::chrono::milliseconds(15000), .synchronous = false});
        options.model_facts = make_model_facts_provider();
    }
} // namespace kaarne::ModelHost
