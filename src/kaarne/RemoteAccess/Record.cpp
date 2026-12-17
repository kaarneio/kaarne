// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/RemoteAccess/Record.hpp"

#include "kaarne/Orchestrator/RootsConfig.hpp"
#include "kaarne/Platform/ProcessTable.hpp"
#include "kaarne/RemoteAccess/Keys.hpp"
#include "kaarne/RemoteAccess/Render.hpp"
#include "kaarne/Utf8Path.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <fstream>
#include <iterator>
#include <set>
#include <sstream>
#include <thread>

namespace kaarne::RemoteAccess
{
    namespace
    {
        using json = nlohmann::json;

        [[nodiscard]] std::optional<std::string> refuse_unknown(const json& object, const std::set<std::string>& known, const std::string& where)
        {
            for (const auto& [key, value] : object.items())
            {
                (void)value;
                if (!known.contains(key))
                {
                    return where + ": unknown field \"" + key + "\"";
                }
            }
            return std::nullopt;
        }

        [[nodiscard]] std::optional<std::string> string_field(const json& object, const char* key, const std::string& where, std::string& out)
        {
            const auto it = object.find(key);
            if (it == object.end())
            {
                return where + ": \"" + key + "\" is required";
            }
            if (!it->is_string())
            {
                return where + ": \"" + key + "\" must be a string";
            }
            out = it->get<std::string>();
            return std::nullopt;
        }

        // A /32 address inside `subnet`.
        [[nodiscard]] bool host_address_in(std::string_view address, const Subnet& subnet)
        {
            constexpr std::string_view kSuffix = "/32";
            if (address.size() <= kSuffix.size() || address.substr(address.size() - kSuffix.size()) != kSuffix)
            {
                return false;
            }
            const auto ip = parse_ipv4(address.substr(0, address.size() - kSuffix.size()));
            if (!ip)
            {
                return false;
            }
            const std::uint32_t mask = 0xFFFFFFFFU << (32 - subnet.prefix);
            return (*ip & mask) == subnet.network && *ip != subnet.network && (*ip | mask) != 0xFFFFFFFFU;
        }

        [[nodiscard]] std::string lower(std::string_view text)
        {
            std::string out(text);
            std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            return out;
        }
    } // namespace

    std::expected<Record, std::string> parse_record(std::string_view json_text)
    {
        const json doc = json::parse(json_text, nullptr, false);
        if (doc.is_discarded())
        {
            return std::unexpected(std::string("not valid JSON"));
        }
        if (!doc.is_object())
        {
            return std::unexpected(std::string("the top level must be an object"));
        }
        static const std::set<std::string> kTop{"tunnelName", "subnet", "port", "endpointHost", "createdAt", "createdBy", "peers"};
        if (auto bad = refuse_unknown(doc, kTop, "remote-access.json"))
        {
            return std::unexpected(*bad);
        }
        Record record;
        const std::string top = "remote-access.json";
        for (const auto& [key, out] : {std::pair<const char*, std::string*>{"tunnelName", &record.tunnel_name}, {"subnet", &record.subnet},
                 {"endpointHost", &record.endpoint_host}, {"createdAt", &record.created_at}, {"createdBy", &record.created_by}})
        {
            if (auto bad = string_field(doc, key, top, *out))
            {
                return std::unexpected(*bad);
            }
        }
        if (!valid_label(record.tunnel_name))
        {
            return std::unexpected(top + ": \"tunnelName\" must be 1-32 characters of A-Z a-z 0-9 . _ -");
        }
        const auto subnet = parse_subnet(record.subnet);
        if (!subnet)
        {
            return std::unexpected(top + ": \"subnet\": " + subnet.error());
        }
        const auto port = doc.find("port");
        if (port == doc.end())
        {
            return std::unexpected(top + ": \"port\" is required");
        }
        if (!port->is_number_integer() || port->get<long long>() < 1 || port->get<long long>() > 65535)
        {
            return std::unexpected(top + ": \"port\" must be an integer 1..65535");
        }
        record.port = port->get<int>();
        if (!valid_endpoint_host(record.endpoint_host))
        {
            return std::unexpected(top + ": \"endpointHost\" must be a DNS name or an IPv4 address");
        }
        const auto peers = doc.find("peers");
        if (peers == doc.end())
        {
            return std::unexpected(top + ": \"peers\" is required");
        }
        if (!peers->is_array())
        {
            return std::unexpected(top + ": \"peers\" must be an array");
        }
        static const std::set<std::string> kPeer{"label", "address", "publicKey", "createdAt"};
        std::set<std::string> labels;
        std::set<std::string> addresses;
        for (std::size_t i = 0; i < peers->size(); ++i)
        {
            const json& item = (*peers)[i];
            const std::string where = "peers[" + std::to_string(i) + "]";
            if (!item.is_object())
            {
                return std::unexpected(where + " must be an object");
            }
            if (auto bad = refuse_unknown(item, kPeer, where))
            {
                return std::unexpected(*bad);
            }
            RecordPeer peer;
            for (const auto& [key, out] : {std::pair<const char*, std::string*>{"label", &peer.label}, {"address", &peer.address},
                     {"publicKey", &peer.public_key}, {"createdAt", &peer.created_at}})
            {
                if (auto bad = string_field(item, key, where, *out))
                {
                    return std::unexpected(*bad);
                }
            }
            if (!valid_label(peer.label))
            {
                return std::unexpected(where + ": \"label\" must be 1-32 characters of A-Z a-z 0-9 . _ -");
            }
            if (!host_address_in(peer.address, *subnet))
            {
                return std::unexpected(where + ": \"address\" must be a host address /32 inside " + record.subnet);
            }
            if (!valid_key_text(peer.public_key))
            {
                return std::unexpected(where + ": \"publicKey\" is not a WireGuard key (44 base64 characters)");
            }
            if (!labels.insert(lower(peer.label)).second)
            {
                return std::unexpected(where + ": label \"" + peer.label + "\" is used twice");
            }
            if (!addresses.insert(peer.address).second)
            {
                return std::unexpected(where + ": address " + peer.address + " is used twice");
            }
            record.peers.push_back(std::move(peer));
        }
        return record;
    }

    nlohmann::json record_to_json(const Record& record)
    {
        json peers = json::array();
        for (const auto& peer : record.peers)
        {
            peers.push_back({{"label", peer.label}, {"address", peer.address}, {"publicKey", peer.public_key}, {"createdAt", peer.created_at}});
        }
        return {{"tunnelName", record.tunnel_name},
            {"subnet", record.subnet},
            {"port", record.port},
            {"endpointHost", record.endpoint_host},
            {"createdAt", record.created_at},
            {"createdBy", record.created_by},
            {"peers", std::move(peers)}};
    }

    std::string record_text(const Record& record)
    {
        return record_to_json(record).dump(2, ' ', false, json::error_handler_t::replace) + "\n";
    }

    std::filesystem::path default_record_path()
    {
        return Orchestrator::kaarne_home_dir() / std::string(kRecordFileName);
    }

    std::expected<std::optional<Record>, std::string> read_record(const std::filesystem::path& path)
    {
        std::error_code ec;
        if (!std::filesystem::exists(path, ec))
        {
            if (ec)
            {
                return std::unexpected(kaarne::utf8_string(path) + ": " + ec.message());
            }
            return std::optional<Record>{};
        }
        std::ifstream in(path, std::ios::binary);
        if (!in)
        {
            return std::unexpected(kaarne::utf8_string(path) + ": could not be opened");
        }
        std::ostringstream text;
        text << in.rdbuf();
        auto parsed = parse_record(text.str());
        if (!parsed)
        {
            return std::unexpected(kaarne::utf8_string(path) + ": " + parsed.error());
        }
        return std::optional<Record>{std::move(*parsed)};
    }

    std::expected<void, std::string> write_record(const std::filesystem::path& path, const Record& record)
    {
        const std::string text = record_text(record);
        if (auto valid = parse_record(text); !valid)
        {
            return std::unexpected("the record is not valid (" + valid.error() + "); nothing written");
        }
        std::error_code ec;
        if (path.has_parent_path())
        {
            std::filesystem::create_directories(path.parent_path(), ec);
        }
        auto tmp = path;
        tmp += "." + std::to_string(Platform::current_pid()) + ".tmp";
        {
            std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
            if (!out || !(out << text) || !out.flush())
            {
                out.close();
                std::filesystem::remove(tmp, ec);
                return std::unexpected(kaarne::utf8_string(tmp) + ": could not be written");
            }
        }
        for (int attempt = 0; attempt < 3; ++attempt)
        {
            std::filesystem::rename(tmp, path, ec);
            if (!ec)
            {
                return {};
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        const std::string reason = ec.message();
        std::filesystem::remove(tmp, ec);
        return std::unexpected(kaarne::utf8_string(path) + ": rename failed: " + reason);
    }
} // namespace kaarne::RemoteAccess
