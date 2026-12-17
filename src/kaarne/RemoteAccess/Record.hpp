// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include <expected>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

// The PUBLIC record of the remote-access setup, kept at
// <KAARNE_HOME>/remote-access.json beside model-host.json (ruling Q-F2-4 = A). Strict, like model-host.json's
// parse_host_config: an unknown key anywhere is refused, so a private key can never ride along unnoticed.
//
//   {"tunnelName": "kaarne", "subnet": "10.77.0.0/24", "port": 51820, "endpointHost": "home.example.net",
//    "createdAt": "2026-10-25T20:00:00Z", "createdBy": "admin",
//    "peers": [{"label": "Pixel", "address": "10.77.0.2/32", "publicKey": "<44 chars>", "createdAt": "..."}]}
//
// R2 only reads it (GET /api/instance/remote-access's `record`); the file is written by R3 on a successful install,
// through write_record.
namespace kaarne::RemoteAccess
{
    inline constexpr std::string_view kRecordFileName = "remote-access.json";

    struct RecordPeer
    {
        std::string label;
        std::string address;    // "10.77.0.2/32"
        std::string public_key; // 44-char base64
        std::string created_at;
    };

    struct Record
    {
        std::string tunnel_name;
        std::string subnet;
        int port = 0;
        std::string endpoint_host;
        std::string created_at;
        std::string created_by;
        std::vector<RecordPeer> peers;
    };

    // Pure. Every key is required; unknown keys, wrong types, a bad label/host/subnet/port, a key that is not a
    // WireGuard key, a peer address outside the subnet or not /32, and duplicate labels or addresses are refused. The
    // error names the field (never echoes a value that failed the key check).
    [[nodiscard]] std::expected<Record, std::string> parse_record(std::string_view json_text);
    [[nodiscard]] nlohmann::json record_to_json(const Record& record);
    [[nodiscard]] std::string record_text(const Record& record); // pretty JSON + '\n'

    // <kaarne_home_dir()>/remote-access.json.
    [[nodiscard]] std::filesystem::path default_record_path();

    // nullopt: the file does not exist. An error: it exists but cannot be read or parsed (the message names the path).
    [[nodiscard]] std::expected<std::optional<Record>, std::string> read_record(const std::filesystem::path& path);

    // Validates (round-trips through parse_record), then writes a sibling .tmp and renames it over `path`. For R3.
    [[nodiscard]] std::expected<void, std::string> write_record(const std::filesystem::path& path, const Record& record);
} // namespace kaarne::RemoteAccess
