// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Brand.hpp"
#include "kaarne/ModelHost/ServerKey.hpp"

#include "kaarne/ModelHost/ModelHostProcess.hpp"
#include "kaarne/Platform/Paths.hpp"
#include "kaarne/Providers/LocalSecretStore.hpp"
#include "kaarne/Utf8Path.hpp"

#include <fstream>
#include <iterator>
#include <optional>
#include <random>

namespace kaarne::ModelHost
{
    namespace
    {
        const std::string kUsage = "usage: " + Brand::brand_command("model-host key <name> [--rotate] [--config <path>]");

        // `bytes` random bytes from the OS generator (std::random_device), lower-case hex.
        [[nodiscard]] std::string random_hex(std::size_t bytes)
        {
            static constexpr char kHex[] = "0123456789abcdef";
            std::random_device device;
            std::string out;
            out.reserve(bytes * 2);
            while (out.size() < bytes * 2)
            {
                const unsigned value = device();
                for (int i = 0; i < 4 && out.size() < bytes * 2; ++i)
                {
                    const unsigned byte = (value >> (8 * i)) & 0xFFu;
                    out.push_back(kHex[byte >> 4]);
                    out.push_back(kHex[byte & 0xF]);
                }
            }
            return out;
        }

        // The secret store under `home`, its file owner-only before the first write.
        [[nodiscard]] std::expected<Providers::LocalSecretStore, std::string> open_store(const std::filesystem::path& home)
        {
            if (const auto ec = Platform::ensure_private_dir(home); ec)
            {
                return std::unexpected("could not create " + utf8_string(home) + ": " + ec.message());
            }
            const auto path = home / kSecretsFileName;
            Platform::create_private_file_if_missing(path);
            std::error_code size_ec;
            if (std::filesystem::exists(path, size_ec) && std::filesystem::file_size(path, size_ec) == 0 && !size_ec)
            {
                if (const auto written = Platform::write_secret_file(path, "{}"); !written)
                {
                    return std::unexpected("could not write " + utf8_string(path) + ": " + written.error().message);
                }
            }
            return Providers::LocalSecretStore{.path = path};
        }

        [[nodiscard]] std::string new_key()
        {
            return "kmh_" + random_hex(32);
        }
    } // namespace

    std::expected<std::string, std::string> ensure_server_key(const std::filesystem::path& home, const std::string& server)
    {
        const auto store = open_store(home);
        if (!store)
        {
            return std::unexpected(store.error());
        }
        const std::string name = std::string(kServerKeyPrefix) + server;
        const auto existing = store->token(name);
        if (!existing)
        {
            return std::unexpected("the secret store is unreadable: " + existing.error().message);
        }
        if (*existing && !(*existing)->empty())
        {
            return **existing;
        }
        std::string key = new_key();
        if (const auto stored = store->set_token(name, key); !stored)
        {
            return std::unexpected("could not store the key: " + stored.error().message);
        }
        return key;
    }

    int run_key_in(const std::filesystem::path& home, const std::vector<std::string>& args, std::ostream& out, std::ostream& err)
    {
        std::string server;
        bool rotate = false;
        std::optional<std::filesystem::path> config_arg;
        for (std::size_t i = 0; i < args.size(); ++i)
        {
            const std::string& arg = args[i];
            if (arg == "--rotate")
            {
                rotate = true;
            }
            else if (arg == "--config" && i + 1 < args.size() && !args[i + 1].empty())
            {
                config_arg = path_from_utf8(args[++i]); // the flag `model-host run` takes; the secret store stays in KAARNE_HOME
            }
            else if (server.empty() && !arg.empty() && arg.front() != '-')
            {
                server = arg;
            }
            else
            {
                err << Brand::brand_command("model-host key: unexpected argument \"") << arg << "\"\n" << kUsage << "\n";
                return 2;
            }
        }
        if (server.empty())
        {
            err << kUsage << "\n";
            return 2;
        }

        // The entry must exist in the file and ask for a generated key.
        const auto config_path = config_arg ? *config_arg : home / kConfigFileName;
        std::ifstream in(config_path, std::ios::binary);
        const std::string text{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
        const auto config = parse_host_config(text);
        if (!config)
        {
            err << Brand::brand_command("model-host key: ") << utf8_string(config_path) << " is not usable: " << config.error() << "\n";
            return 3;
        }
        bool found = false;
        for (const auto& entry : config->servers)
        {
            found = found || (entry.name == server && entry.generate_key);
        }
        if (!found)
        {
            err << Brand::brand_command("model-host key: no server named \"") << server << "\" with \"generateKey\": true in " << utf8_string(config_path) << "\n";
            return 3;
        }

        const auto store = open_store(home);
        if (!store)
        {
            err << Brand::brand_command("model-host key: ") << store.error() << "\n";
            return 1;
        }
        const std::string shown_name = std::string(kServerKeyShownPrefix) + server;
        const auto shown = store->token(shown_name);
        if (!shown)
        {
            err << Brand::brand_command("model-host key: the secret store is unreadable: ") << shown.error().message << "\n";
            return 1;
        }
        if (*shown && !rotate)
        {
            err << Brand::brand_command("model-host key: the key of \"") << server << "\" was already shown once and is not shown again; "
                << "`" + Brand::brand_command("model-host key ") << server << " --rotate` makes a new one\n";
            return 1;
        }
        std::string key;
        if (rotate)
        {
            key = new_key();
            if (const auto stored = store->set_token(std::string(kServerKeyPrefix) + server, key); !stored)
            {
                err << Brand::brand_command("model-host key: could not store the key: ") << stored.error().message << "\n";
                return 1;
            }
        }
        else
        {
            const auto ensured = ensure_server_key(home, server);
            if (!ensured)
            {
                err << Brand::brand_command("model-host key: ") << ensured.error() << "\n";
                return 1;
            }
            key = *ensured;
        }
        // Marked shown BEFORE it is printed: a key that was printed is never offered a second time.
        if (const auto marked = store->set_token(shown_name, "1"); !marked)
        {
            err << Brand::brand_command("model-host key: could not record that the key was shown: ") << marked.error().message << "\n";
            return 1;
        }
        out << "Key for model server \"" << server << "\" (shown once; keep it):\n" << key << "\n"
            << "Enter it as the credential of this server's endpoint on the Kaarne server, and allow remote on that endpoint.\n";
        if (rotate)
        {
            out << "A running model host keeps the old key for its running server until the host starts it again "
                << "(`" + Brand::brand_command("model-host stop`, then `") + Brand::brand_command("model-host run`).\n");
        }
        return 0;
    }
} // namespace kaarne::ModelHost
