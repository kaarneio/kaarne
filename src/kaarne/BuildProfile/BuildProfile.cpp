// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/BuildProfile/BuildProfile.hpp"

namespace kaarne::Build
{
    std::string to_string(BuildSystem system)
    {
        switch (system)
        {
        case BuildSystem::None:
            return "none";
        case BuildSystem::CMake:
            return "cmake";
        case BuildSystem::Cargo:
            return "cargo";
        case BuildSystem::Gradle:
            return "gradle";
        case BuildSystem::Maven:
            return "maven";
        case BuildSystem::Npm:
            return "npm";
        case BuildSystem::Pnpm:
            return "pnpm";
        case BuildSystem::Godot:
            return "godot";
        }
        return "none"; // unreachable for a valid enumerator; honest fallback over UB
    }

    BuildSystem build_system_from_string(std::string_view text)
    {
        if (text == "cmake")
        {
            return BuildSystem::CMake;
        }
        if (text == "cargo")
        {
            return BuildSystem::Cargo;
        }
        if (text == "gradle")
        {
            return BuildSystem::Gradle;
        }
        if (text == "maven")
        {
            return BuildSystem::Maven;
        }
        if (text == "npm")
        {
            return BuildSystem::Npm;
        }
        if (text == "pnpm")
        {
            return BuildSystem::Pnpm;
        }
        if (text == "godot")
        {
            return BuildSystem::Godot;
        }
        return BuildSystem::None;
    }

    namespace
    {
        [[nodiscard]] std::map<std::string, std::string> env_from_json(const nlohmann::json& j)
        {
            std::map<std::string, std::string> env;
            if (!j.is_object())
            {
                return env;
            }
            for (const auto& [key, value] : j.items())
            {
                if (value.is_string())
                {
                    env[key] = value.get<std::string>();
                }
            }
            return env;
        }

        [[nodiscard]] std::vector<SecondaryBuildSystem> secondary_from_json(const nlohmann::json& j)
        {
            std::vector<SecondaryBuildSystem> secondary;
            if (!j.is_array())
            {
                return secondary;
            }
            for (const auto& entry : j)
            {
                if (!entry.is_object())
                {
                    continue;
                }
                SecondaryBuildSystem sys;
                if (auto it = entry.find("system"); it != entry.end() && it->is_string())
                {
                    sys.system = build_system_from_string(it->get<std::string>());
                }
                if (auto it = entry.find("path"); it != entry.end() && it->is_string())
                {
                    sys.path = it->get<std::string>();
                }
                secondary.push_back(std::move(sys));
            }
            return secondary;
        }

        [[nodiscard]] std::vector<std::string> string_array_from_json(const nlohmann::json& j)
        {
            std::vector<std::string> out;
            if (!j.is_array())
            {
                return out;
            }
            for (const auto& entry : j)
            {
                if (entry.is_string())
                {
                    out.push_back(entry.get<std::string>());
                }
            }
            return out;
        }

        // Tolerant field-by-field, same discipline as
        // BuildProfile::from_json itself: starts from `base` (either a
        // fresh default-constructed gate, or the detected default already
        // sitting on the profile this overlay is being applied to) so a
        // `.kaarne/build.json` override that only sets `loadTolerant`
        // leaves every other field at whatever the detector already chose.
        [[nodiscard]] BuildProfileGate gate_from_json(const nlohmann::json& j, BuildProfileGate base)
        {
            if (auto it = j.find("summaryRegex"); it != j.end() && it->is_string())
            {
                base.summaryRegex = it->get<std::string>();
            }
            if (auto it = j.find("watchdogRegex"); it != j.end() && it->is_string())
            {
                base.watchdogRegex = it->get<std::string>();
            }
            if (auto it = j.find("singleRedRerunAlone"); it != j.end() && it->is_number_integer())
            {
                base.singleRedRerunAlone = it->get<int>();
            }
            if (auto it = j.find("singleRedRequiresGreenFull"); it != j.end() && it->is_boolean())
            {
                base.singleRedRequiresGreenFull = it->get<bool>();
            }
            if (auto it = j.find("maxRedsBeforeStop"); it != j.end() && it->is_number_integer())
            {
                base.maxRedsBeforeStop = it->get<int>();
            }
            if (auto it = j.find("loadTolerant"); it != j.end() && it->is_array())
            {
                base.loadTolerant = string_array_from_json(*it);
            }
            if (auto it = j.find("phases"); it != j.end() && it->is_object())
            {
                if (auto c = it->find("concurrentArgs"); c != it->end() && c->is_string())
                {
                    base.concurrentArgs = c->get<std::string>();
                }
                if (auto e = it->find("exclusiveArgs"); e != it->end() && e->is_string())
                {
                    base.exclusiveArgs = e->get<std::string>();
                }
            }
            if (auto it = j.find("exclusiveOverride"); it != j.end() && it->is_array())
            {
                base.exclusiveOverride = string_array_from_json(*it);
            }
            return base;
        }

        // Same tolerant discipline.
        [[nodiscard]] BuildProfileDesktopTest desktop_test_from_json(const nlohmann::json& j, BuildProfileDesktopTest base)
        {
            if (auto it = j.find("paths"); it != j.end() && it->is_array())
            {
                base.paths = string_array_from_json(*it);
            }
            if (auto it = j.find("timeoutSec"); it != j.end() && it->is_number_integer())
            {
                base.timeoutSec = it->get<int>();
            }
            return base;
        }

        // Same tolerant discipline; a field of the wrong type keeps its base.
        [[nodiscard]] BuildProfileDesktop desktop_from_json(const nlohmann::json& j, BuildProfileDesktop base)
        {
            for (auto [key, target] : {std::pair<const char*, std::string*>{"dir", &base.dir}, {"command", &base.command},
                     {"artifact", &base.artifact}, {"output", &base.output}})
            {
                if (auto it = j.find(key); it != j.end() && it->is_string())
                {
                    *target = it->get<std::string>();
                }
            }
            if (auto it = j.find("inAll"); it != j.end() && it->is_boolean())
            {
                base.inAll = it->get<bool>();
            }
            return base;
        }

        // A memory limit field: a non-negative integer (MB, 0 =
        // no limit) or it is ignored, keeping whatever `current` held.
        void memory_mb_from_json(const nlohmann::json& j, const char* key, std::optional<int>& current)
        {
            if (auto it = j.find(key); it != j.end() && it->is_number_integer())
            {
                const auto value = it->get<long long>();
                if (value >= 0 && value <= 16LL * 1024 * 1024)
                {
                    current = static_cast<int>(value);
                }
            }
        }

        // Same tolerant field-by-field discipline as gate_from_json.
        [[nodiscard]] BuildProfileWebTest web_test_from_json(const nlohmann::json& j, BuildProfileWebTest base)
        {
            if (auto it = j.find("command"); it != j.end() && it->is_string())
            {
                base.command = it->get<std::string>();
            }
            if (auto it = j.find("paths"); it != j.end() && it->is_array())
            {
                base.paths = string_array_from_json(*it);
            }
            if (auto it = j.find("exclude"); it != j.end() && it->is_array())
            {
                base.exclude = string_array_from_json(*it);
            }
            if (auto it = j.find("timeoutSec"); it != j.end() && it->is_number_integer())
            {
                base.timeoutSec = it->get<int>();
            }
            if (auto it = j.find("minNodeMajor"); it != j.end() && it->is_number_integer())
            {
                base.minNodeMajor = it->get<int>();
            }
            memory_mb_from_json(j, "maxProcessMemoryMb", base.maxProcessMemoryMb);
            memory_mb_from_json(j, "maxJobMemoryMb", base.maxJobMemoryMb);
            // The optional browser block, same tolerant discipline.
            if (auto it = j.find("browser"); it != j.end() && it->is_object())
            {
                BuildProfileWebBrowser browser = base.browser.value_or(BuildProfileWebBrowser{});
                if (auto field = it->find("command"); field != it->end() && field->is_string())
                {
                    browser.command = field->get<std::string>();
                }
                if (auto field = it->find("timeoutSec"); field != it->end() && field->is_number_integer())
                {
                    browser.timeoutSec = field->get<int>();
                }
                if (auto field = it->find("maxRepeat"); field != it->end() && field->is_number_integer())
                {
                    browser.maxRepeat = field->get<int>();
                }
                memory_mb_from_json(*it, "maxProcessMemoryMb", browser.maxProcessMemoryMb);
                memory_mb_from_json(*it, "maxJobMemoryMb", browser.maxJobMemoryMb);
                base.browser = std::move(browser);
            }
            return base;
        }
    } // namespace

    WebTestMemoryLimitMb resolve_web_test_memory_limit(const BuildProfileWebTest& web, bool browser)
    {
        WebTestMemoryLimitMb out;
        out.process_mb = web.maxProcessMemoryMb.value_or(kProvisionalWebProcessMemoryMb);
        out.job_mb = web.maxJobMemoryMb.value_or(kProvisionalWebJobMemoryMb);
        if (browser)
        {
            const BuildProfileWebBrowser block = web.browser.value_or(BuildProfileWebBrowser{});
            out.process_mb = block.maxProcessMemoryMb.value_or(out.process_mb);
            out.job_mb = block.maxJobMemoryMb.value_or(kProvisionalBrowserJobMemoryMb);
        }
        return out;
    }

    bool is_valid_configuration_name(std::string_view name)
    {
        if (name.empty() || name.size() > 24)
        {
            return false;
        }
        for (const char c : name)
        {
            const bool ok = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-';
            if (!ok)
            {
                return false;
            }
        }
        return name.front() != '-';
    }

    nlohmann::json BuildProfile::to_json() const
    {
        nlohmann::json secondary_json = nlohmann::json::array();
        for (const auto& sys : secondary)
        {
            secondary_json.push_back(nlohmann::json{
                {"system", to_string(sys.system)},
                {"path", sys.path},
            });
        }

        nlohmann::json result{
            {"version", version},
            {"system", to_string(system)},
            {"configure", configure},
            {"build", build},
            {"test", test},
            {"env", env},
            {"cache",
             nlohmann::json{
                 {"launcher", cache.launcher},
                 {"root", cache.root},
                 {"sourceCache", cache.sourceCache},
             }},
            {"buildDirPolicy", buildDirPolicy},
            {"toolchainInit", toolchainInit},
            {"secondary", secondary_json},
            {"warnings", warnings},
            {"sparse", sparse},
        };
        // Omitted entirely (never a `"gate": null`) when
        // unset, same "absence over a null placeholder" shape every other
        // std::optional-backed field elsewhere in this codebase's own
        // to_json functions already follows.
        if (gate.has_value())
        {
            result["gate"] = nlohmann::json{
                {"summaryRegex", gate->summaryRegex},
                {"watchdogRegex", gate->watchdogRegex},
                {"singleRedRerunAlone", gate->singleRedRerunAlone},
                {"singleRedRequiresGreenFull", gate->singleRedRequiresGreenFull},
                {"maxRedsBeforeStop", gate->maxRedsBeforeStop},
                {"loadTolerant", gate->loadTolerant},
            };
            // Only when set, so every existing profile's JSON
            // stays byte-identical.
            if (!gate->concurrentArgs.empty() || !gate->exclusiveArgs.empty())
            {
                result["gate"]["phases"] = nlohmann::json{{"concurrentArgs", gate->concurrentArgs}, {"exclusiveArgs", gate->exclusiveArgs}};
            }
            if (!gate->exclusiveOverride.empty())
            {
                result["gate"]["exclusiveOverride"] = gate->exclusiveOverride;
            }
        }
        // Omitted when unset, like `gate`.
        if (webTest.has_value())
        {
            result["webTest"] = nlohmann::json{
                {"command", webTest->command},
                {"paths", webTest->paths},
                {"exclude", webTest->exclude},
                {"timeoutSec", webTest->timeoutSec},
                {"minNodeMajor", webTest->minNodeMajor},
            };
            // Written only when set (unset = the provisional default).
            if (webTest->maxProcessMemoryMb.has_value())
            {
                result["webTest"]["maxProcessMemoryMb"] = *webTest->maxProcessMemoryMb;
            }
            if (webTest->maxJobMemoryMb.has_value())
            {
                result["webTest"]["maxJobMemoryMb"] = *webTest->maxJobMemoryMb;
            }
            if (webTest->browser.has_value())
            {
                result["webTest"]["browser"] = nlohmann::json{
                    {"command", webTest->browser->command},
                    {"timeoutSec", webTest->browser->timeoutSec},
                    {"maxRepeat", webTest->browser->maxRepeat},
                };
                if (webTest->browser->maxProcessMemoryMb.has_value())
                {
                    result["webTest"]["browser"]["maxProcessMemoryMb"] = *webTest->browser->maxProcessMemoryMb;
                }
                if (webTest->browser->maxJobMemoryMb.has_value())
                {
                    result["webTest"]["browser"]["maxJobMemoryMb"] = *webTest->browser->maxJobMemoryMb;
                }
            }
        }
        if (desktopTest.has_value())
        {
            result["desktopTest"] = nlohmann::json{{"paths", desktopTest->paths}, {"timeoutSec", desktopTest->timeoutSec}};
        }
        if (desktop.has_value())
        {
            result["desktop"] = nlohmann::json{{"dir", desktop->dir}, {"command", desktop->command}, {"artifact", desktop->artifact},
                {"output", desktop->output}, {"inAll", desktop->inAll}};
        }
        // Omitted when empty, so every existing profile's JSON stays byte-identical.
        if (!storageBackends.empty())
        {
            result["storageBackends"] = storageBackends;
        }
        // Omitted when empty, like storageBackends.
        if (!configurations.empty())
        {
            nlohmann::json configs = nlohmann::json::object();
            for (const auto& [name, configuration] : configurations)
            {
                configs[name] = nlohmann::json{{"configure", configuration.configure}};
            }
            result["configurations"] = std::move(configs);
        }
        return result;
    }

    void BuildProfile::from_json(const nlohmann::json& j, BuildProfile& out)
    {
        // Tolerant field-by-field: every accessor below checks `contains`
        // (or `find`) first, so a partial object — a cached row from an
        // older/newer schema version, or a `.kaarne/build.json` overlay
        // that only sets two fields — leaves `out`'s existing value alone
        // for anything absent. Never `.at()` here; a malformed value is
        // the caller's (BuildProfileDetector's overlay) problem to
        // surface as a warning, not this function's to throw on.
        if (!j.is_object())
        {
            return;
        }
        if (auto it = j.find("version"); it != j.end() && it->is_number_integer())
        {
            out.version = it->get<int>();
        }
        if (auto it = j.find("system"); it != j.end() && it->is_string())
        {
            out.system = build_system_from_string(it->get<std::string>());
        }
        if (auto it = j.find("configure"); it != j.end() && it->is_string())
        {
            out.configure = it->get<std::string>();
        }
        if (auto it = j.find("build"); it != j.end() && it->is_string())
        {
            out.build = it->get<std::string>();
        }
        if (auto it = j.find("test"); it != j.end() && it->is_string())
        {
            out.test = it->get<std::string>();
        }
        if (auto it = j.find("env"); it != j.end() && it->is_object())
        {
            out.env = env_from_json(*it);
        }
        if (auto it = j.find("cache"); it != j.end() && it->is_object())
        {
            if (auto launcher = it->find("launcher"); launcher != it->end() && launcher->is_string())
            {
                out.cache.launcher = launcher->get<std::string>();
            }
            if (auto root = it->find("root"); root != it->end() && root->is_string())
            {
                out.cache.root = root->get<std::string>();
            }
            if (auto source_cache = it->find("sourceCache"); source_cache != it->end() && source_cache->is_string())
            {
                out.cache.sourceCache = source_cache->get<std::string>();
            }
        }
        if (auto it = j.find("buildDirPolicy"); it != j.end() && it->is_string())
        {
            out.buildDirPolicy = it->get<std::string>();
        }
        if (auto it = j.find("toolchainInit"); it != j.end() && it->is_string())
        {
            out.toolchainInit = it->get<std::string>();
        }
        if (auto it = j.find("secondary"); it != j.end() && it->is_array())
        {
            out.secondary = secondary_from_json(*it);
        }
        if (auto it = j.find("warnings"); it != j.end() && it->is_array())
        {
            out.warnings = string_array_from_json(*it);
        }
        if (auto it = j.find("sparse"); it != j.end() && it->is_array())
        {
            out.sparse = string_array_from_json(*it);
        }
        if (auto it = j.find("gate"); it != j.end() && it->is_object())
        {
            out.gate = gate_from_json(*it, out.gate.value_or(BuildProfileGate{}));
        }
        if (auto it = j.find("webTest"); it != j.end() && it->is_object())
        {
            out.webTest = web_test_from_json(*it, out.webTest.value_or(BuildProfileWebTest{}));
        }
        if (auto it = j.find("desktopTest"); it != j.end() && it->is_object())
        {
            out.desktopTest = desktop_test_from_json(*it, out.desktopTest.value_or(BuildProfileDesktopTest{}));
        }
        if (auto it = j.find("desktop"); it != j.end() && it->is_object())
        {
            out.desktop = desktop_from_json(*it, out.desktop.value_or(BuildProfileDesktop{}));
        }
        if (auto it = j.find("storageBackends"); it != j.end() && it->is_array())
        {
            out.storageBackends = string_array_from_json(*it);
        }
        if (auto it = j.find("configurations"); it != j.end() && it->is_object())
        {
            for (const auto& [name, value] : it->items())
            {
                if (!is_valid_configuration_name(name))
                {
                    out.warnings.push_back("`configurations`: name \"" + name + "\" is not [a-z0-9-]{1,24} -- ignored.");
                    continue;
                }
                const auto configure = value.is_object() ? value.find("configure") : value.end();
                if (!value.is_object() || configure == value.end() || !configure->is_string() || configure->get<std::string>().empty())
                {
                    out.warnings.push_back("`configurations." + name + "`: needs a non-empty string `configure` -- ignored.");
                    continue;
                }
                out.configurations[name] = BuildProfileConfiguration{.configure = configure->get<std::string>()};
            }
        }
    }

    BuildProfile BuildProfile::from_json(const nlohmann::json& j)
    {
        BuildProfile profile;
        from_json(j, profile);
        return profile;
    }
} // namespace kaarne::Build
