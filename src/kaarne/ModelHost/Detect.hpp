// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <ostream>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "kaarne/ModelHost/Store.hpp"

// `kaarne model-host detect [--json]`.
//
// One read-only report of the two model servers Kaarne knows (Ollama, llama-server) on THIS machine:
//   - is the binary present (the PATH entries first, then the default install folders), and its version via
//     `<binary> --version` under a hard timeout (the HarnessProbe pattern, on the portable AgentProcess spawn);
//   - is a server answering (default http://127.0.0.1:11434 / :8080, or a URL given), and through the existing
//     Providers clients its version, models and effective context;
//   - the model store index (Store.hpp) when one is configured -- a read-only directory walk;
//   - whether wsl.exe exists. WSL is NEVER entered: the file is looked up, never run.
// READ-ONLY by construction: the only HTTP calls are GETs (OllamaClient::version/list_models/ps,
// LlamaServerClient::health/props/list_models; /api/show and /tokenize are POSTs and are not used), nothing is
// written, started or stopped (a `--version` child is the one process, killed at the bound).
//
// HERMETIC / OS-AGNOSTIC: everything the host would otherwise be asked (the PATH entries, the default install
// folders, the URLs, the version argument and its bound) is a field of DetectOptions, so a test passes its own
// scratch folders and a port-0 fake server. environment_options() is the single seam that fills them from this
// machine; the OS differences live in it and in Platform::, not in the detection itself.
namespace kaarne::ModelHost
{
    struct DetectOptions
    {
        // Directories searched in order for the binaries (the PATH entries). Empty entries are skipped: the
        // current directory is never searched.
        std::vector<std::filesystem::path> path_dirs;
        // Searched after path_dirs: the default install folders of each server / of wsl.exe.
        std::vector<std::filesystem::path> ollama_default_dirs;
        std::vector<std::filesystem::path> llama_server_default_dirs;
        std::vector<std::filesystem::path> wsl_default_dirs;

        // Base names looked up (a platform executable suffix is appended where the OS has one).
        std::string ollama_name = "ollama";
        std::string llama_server_name = "llama-server";
        std::string wsl_name = "wsl";

        // Arguments of the version run, and the hard bound on it.
        std::vector<std::string> version_args = {"--version"};
        std::chrono::milliseconds version_timeout{8000};

        std::string ollama_url = "http://127.0.0.1:11434";
        std::string llama_server_url = "http://127.0.0.1:8080";

        // The model store to index (read-only), already resolved. nullopt = no store configured, the
        // report's `store` is null. environment_options() resolves it: model-host.json `modelStore` > KAARNE_MODEL_STORE
        // > config.json `model_store` (resolve_model_store_for, Store.hpp).
        std::optional<std::filesystem::path> model_store;
    };

    struct BinaryReport
    {
        bool found = false;
        std::string path;               // the full path found; empty when absent
        std::string version;            // the extracted version token; empty when none was read
        std::string version_text;       // the first line the binary printed (bounded); empty when none
        bool timed_out = false;         // `--version` did not exit within the bound and was killed
        std::string error;              // why the version could not be read; empty when it was
    };

    struct LoadedModelReport
    {
        std::string name;
        std::optional<std::int64_t> context_tokens;
    };

    struct ServerReport
    {
        std::string url;
        bool running = false;
        std::string state;              // llama-server: "ok" | "loading"; Ollama: "ok"; empty when not running
        std::string version;
        std::vector<std::string> models;
        std::vector<LoadedModelReport> loaded;      // Ollama /api/ps
        std::optional<std::int64_t> context_tokens; // the effective context ONE session gets; nullopt = unknown
        std::optional<int> slots;                   // llama-server: total_slots
        std::string error;              // the first failure when not running (transport/HTTP), empty otherwise
    };

    struct ServerKindReport
    {
        std::string kind; // "ollama" | "llama-server"
        BinaryReport binary;
        ServerReport server;
    };

    struct WslReport
    {
        bool present = false;
        std::string path;
    };

    struct DetectReport
    {
        ServerKindReport ollama;
        ServerKindReport llama_server;
        WslReport wsl;
        std::optional<StoreIndex> store; // nullopt when no store is configured (JSON: "store": null)
    };

    // The options for THIS machine: PATH from the environment, the platform's default install folders.
    [[nodiscard]] DetectOptions environment_options();
    // The same, with the environment read through `env` and KAARNE_HOME's directory and config.json passed in (a test
    // passes its own; environment_options() passes the process environment and the real home).
    [[nodiscard]] DetectOptions environment_options(
        const StoreEnvLookup& env, const std::filesystem::path& home, const std::filesystem::path& config_json);

    // Finds `base_name` (+ the platform's executable suffix) in `dirs`, first match wins. Pure file-system look-up.
    [[nodiscard]] std::optional<std::filesystem::path> find_binary(
        const std::vector<std::filesystem::path>& dirs, const std::string& base_name);

    // First dotted number ("0.12.3"), else the word after "version:"/"version " ("6123"); empty when none.
    [[nodiscard]] std::string extract_version(const std::string& text);

    [[nodiscard]] DetectReport detect(const DetectOptions& options);
    [[nodiscard]] nlohmann::json to_json(const DetectReport& report);
    [[nodiscard]] std::string to_text(const DetectReport& report);

    // `kaarne model-host detect [--json] [--ollama-url URL] [--llama-server-url URL] [--version-timeout-ms N]`:
    // prints the report and returns 0 whether or not anything is installed; 2 on a bad argument. `base` carries the
    // injected environment (a test passes its own); the overload below uses environment_options().
    [[nodiscard]] int run_detect(
        const std::vector<std::string>& args, std::ostream& out, std::ostream& err, const DetectOptions& base);
    [[nodiscard]] int run_detect(const std::vector<std::string>& args, std::ostream& out, std::ostream& err);
} // namespace kaarne::ModelHost
