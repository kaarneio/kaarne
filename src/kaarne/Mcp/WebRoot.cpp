// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Mcp/WebRoot.hpp"

#include "kaarne/Env.hpp"
#include "kaarne/Platform/Paths.hpp"
#include "kaarne/Utf8Path.hpp"

namespace kaarne::Mcp
{
    namespace
    {
        [[nodiscard]] bool is_dir(const std::filesystem::path& path)
        {
            std::error_code ec;
            return std::filesystem::is_directory(path, ec);
        }
    } // namespace

    const char* web_root_source_name(WebRootResolution::Source source)
    {
        switch (source)
        {
        case WebRootResolution::Source::env:
            return "env";
        case WebRootResolution::Source::cwd:
            return "cwd";
        case WebRootResolution::Source::exe_dir:
            return "exe_dir";
        case WebRootResolution::Source::none:
            break;
        }
        return "none";
    }

    WebRootResolution resolve_web_root(
        const std::optional<std::string>& env_value,
        const std::filesystem::path& cwd_web,
        const std::filesystem::path& exe_path)
    {
        WebRootResolution out;

        if (env_value && !env_value->empty())
        {
            out.source = WebRootResolution::Source::env;
            out.path = *env_value;
            out.found = is_dir(path_from_utf8(*env_value));
            out.log_line = out.found ? "web root: " + out.path + " (source=env KAARNE_WEB_ROOT)"
                                     : "web root: KAARNE_WEB_ROOT=" + out.path + " is not a directory; dashboard not mounted";
            return out;
        }

        if (is_dir(cwd_web))
        {
            out.source = WebRootResolution::Source::cwd;
            out.path = utf8_string(cwd_web);
            out.found = true;
            out.log_line = "web root: " + out.path + " (source=cwd ./web)";
            return out;
        }

        std::filesystem::path exe_web;
        if (!exe_path.empty())
        {
            exe_web = exe_path.parent_path() / "web";
            if (is_dir(exe_web))
            {
                out.source = WebRootResolution::Source::exe_dir;
                out.path = utf8_string(exe_web);
                out.found = true;
                out.log_line = "web root: " + out.path + " (source=exe_dir <exe dir>/web)";
                return out;
            }
        }

        out.source = WebRootResolution::Source::none;
        out.path = "web";
        out.found = false;
        out.log_line = "web root: not found; dashboard not mounted. Looked at: (1) KAARNE_WEB_ROOT=" +
            std::string("(unset)") + ", (2) " + utf8_string(cwd_web) + " (cwd ./web), (3) " +
            (exe_web.empty() ? std::string("<exe dir>/web (executable path unknown)") : utf8_string(exe_web) + " (<exe dir>/web)");
        return out;
    }

    WebRootResolution resolve_web_root_now()
    {
        std::error_code ec;
        const std::filesystem::path cwd = std::filesystem::current_path(ec);
        return resolve_web_root(brand_env("WEB_ROOT"), ec ? std::filesystem::path("web") : cwd / "web", Platform::self_exe());
    }
} // namespace kaarne::Mcp
