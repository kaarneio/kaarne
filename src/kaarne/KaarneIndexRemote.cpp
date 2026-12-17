// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/KaarneIndexRemote.hpp"

#include "kaarne/Discovery/GitDiscovery.hpp"
#include "kaarne/Hash.hpp"
#include "kaarne/Indexing/DirectoryWalk.hpp"
#include "kaarne/Indexing/IndexConfig.hpp"
#include "kaarne/Mcp/BuildInfo.hpp" // client headers + protocol numbers (header-only use)
#include "kaarne/Version.hpp" // kVersion: kaarne-index's own build label

// Same MSVC /W4 C4127 workaround as every other httplib.h consumer in this
// codebase (Embedding/HttpProvider.cpp, Mcp/HttpServer.cpp) — httplib's own
// `if (SOME_TIMEOUT_MACRO > 0)` pattern, not something a vendored header
// can be edited to avoid.
#pragma warning(push)
#pragma warning(disable : 4127)
#include <httplib.h>
#pragma warning(pop)

#include <nlohmann/json.hpp>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <thread>
#include <unordered_map>
#include <vector>

namespace kaarne
{
    namespace
    {
        struct ManifestFile
        {
            std::string relative_path; // forward-slash, repo-relative — the wire format
            std::string blob_id;
            std::string content;
        };

        // Same discovery pair plan_directory_index itself uses
        // (Discovery::discover_git_tracked_files -> Indexing::
        // find_matching_files), minus the local-DB deletion diff: for
        // remote mode, the SERVER computes deletions (RemoteIngestJob.cpp's
        // plan_remote_ingest, diffing this manifest against what it
        // already has) — a bare walk of what's on disk right now is
        // everything the client side needs to build.
        [[nodiscard]] std::vector<ManifestFile> build_manifest(const std::filesystem::path& root, const std::string& extension)
        {
            auto git_tracked_files = Discovery::discover_git_tracked_files(root);
            if (!git_tracked_files)
            {
                std::cerr << "kaarne-index: "
                          << (Indexing::has_git_ancestor(root)
                                     ? "found a git boundary but could not consult git — falling back to the built-in exclusion list"
                                     : "no .git found — falling back to the built-in exclusion list")
                          << std::endl;
            }
            const auto files = Indexing::find_matching_files(root, extension, git_tracked_files ? &*git_tracked_files : nullptr);

            std::vector<ManifestFile> manifest;
            manifest.reserve(files.size());
            std::size_t refused = 0;
            for (const auto& file : files)
            {
                std::error_code relative_ec;
                const std::filesystem::path relative = std::filesystem::relative(file, root, relative_ec);
                if (relative_ec)
                {
                    std::cerr << "kaarne-index: could not compute a relative path for " << file.string() << " — skipped" << std::endl;
                    continue;
                }
                // The hard
                // dotfile rule and the secrets denylist, client-side — a
                // refused file is never read, hashed or uploaded (the server
                // refuses it again at negotiate/blob).
                // std::filesystem::relative resolves both sides through
                // weakly_canonical, so `relative` is already the REAL file's
                // path (a symlink `notes.txt -> .env` reads ".env" here). A
                // real location outside the root (empty or ".."-first — a
                // file symlink pointing out of the repo) is refused too.
                const bool outside_root = relative.empty() || relative.has_root_name() || relative.is_absolute() ||
                    relative.begin()->native() == std::filesystem::path("..").native();
                if (outside_root || Indexing::classify_path_for_index(relative.generic_string()) != Indexing::IndexRefusal::None)
                {
                    ++refused;
                    continue;
                }

                std::ifstream in(file, std::ios::binary);
                if (!in)
                {
                    std::cerr << "kaarne-index: could not open " << file.string() << " — skipped" << std::endl;
                    continue;
                }
                std::ostringstream buffer;
                buffer << in.rdbuf();
                std::string content = buffer.str();
                if (Indexing::is_denied_secret_content(relative.generic_string(), content))
                {
                    ++refused;
                    continue;
                }

                ManifestFile entry;
                entry.blob_id = sha256_hex(content);
                entry.relative_path = relative.generic_string(); // forward slashes on every platform
                entry.content = std::move(content);
                manifest.push_back(std::move(entry));
            }
            if (refused > 0)
            {
                std::cerr << "kaarne-index: " << refused << " file(s) refused by the hard dotfile rule / secrets denylist — not uploaded"
                          << std::endl;
            }
            return manifest;
        }

        [[nodiscard]] httplib::Headers bearer(const std::string& token)
        {
            // Own-client handshake: build + runner protocol
            // number (the remote-machine surface, /v1/ingest included). The
            // daemon only advises on a mismatch. kaarne-index does not link
            // BuildInfo.cpp, so its build is "<version>+unknown".
            return httplib::Headers{{"Authorization", "Bearer " + token},
                {kClientBuildHeaderNew, client_build_label(std::string(kVersion) + "+unknown")},
                {kClientProtocolHeaderNew, std::to_string(kRunnerProtocol)}};
        }

        // Bounded poll, same shape tests/ingest_test.cpp's own end-to-end
        // fixture uses: a raw JSON-RPC tools/call envelope over POST /mcp —
        // this CLI speaks the wire as a plain HTTP/JSON client, the same
        // way any other MCP client would, never linking kaarne::Mcp types
        // (kaarne_core only; see KaarneIndex.cpp's own comment on why).
        [[nodiscard]] bool poll_task_status(httplib::Client& client, const std::string& token, const std::string& task_id)
        {
            const nlohmann::json request_body{
                {"jsonrpc", "2.0"},
                {"id", 1},
                {"method", "tools/call"},
                {"params",
                 nlohmann::json{{"name", "index"}, {"arguments", nlohmann::json{{"action", "status"}, {"taskId", task_id}}}}},
            };

            // ~500 attempts at 200ms apart is a 100-second ceiling —
            // generous for a bulk commit without hanging the CLI forever
            // on a server that stopped responding mid-job.
            for (int attempt = 0; attempt < 500; ++attempt)
            {
                auto response = client.Post("/mcp", bearer(token), request_body.dump(), "application/json");
                if (!response)
                {
                    std::cerr << "kaarne-index: lost connection to the server while polling index(action=\"status\")" << std::endl;
                    return false;
                }
                auto body = nlohmann::json::parse(response->body, nullptr, false);
                if (body.is_discarded() || !body.contains("result"))
                {
                    std::cerr << "kaarne-index: index(action=\"status\") returned an unexpected response: " << response->body << std::endl;
                    return false;
                }
                const auto& structured = body.at("result").at("structuredContent");
                const std::string status = structured.at("status").get<std::string>();

                if (status == "completed" || status == "completed_with_warnings" || status == "completed_with_errors" || status == "failed")
                {
                    std::cout << "kaarne-index: " << structured.at("filesProcessed").get<std::size_t>() << "/"
                              << structured.at("filesTotal").get<std::size_t>() << " file(s) processed, status=" << status << std::endl;
                    for (const auto& warning : structured.at("warnings"))
                    {
                        std::cout << "kaarne-index: WARNING: " << warning.get<std::string>() << std::endl;
                    }
                    for (const auto& error : structured.at("errors"))
                    {
                        std::cerr << "kaarne-index: ERROR: " << error.get<std::string>() << std::endl;
                    }
                    return status == "completed" || status == "completed_with_warnings";
                }

                std::this_thread::sleep_for(std::chrono::milliseconds(200));
            }

            std::cerr << "kaarne-index: gave up polling after 100s — the job may still be running server-side; check index(action=\"status\") "
                          "yourself with taskId="
                      << task_id << std::endl;
            return false;
        }
    } // namespace

    int run_remote_index(
        const std::string& server_url,
        const std::string& token,
        const std::string& workspace,
        const std::string& repo,
        const std::string& extension,
        const std::string& /*language*/,
        const std::string& path)
    {
        const std::filesystem::path root{path};
        std::error_code exists_ec;
        if (!std::filesystem::is_directory(root, exists_ec) || exists_ec)
        {
            std::cerr << "kaarne-index: not a directory: " << path << std::endl;
            return 1;
        }

        std::cout << "kaarne-index: scanning " << path << " for *" << extension << " files..." << std::endl;
        const auto manifest = build_manifest(root, extension);
        std::cout << "kaarne-index: found " << manifest.size() << " file(s)" << std::endl;

        httplib::Client client(server_url);
        // httplib::Client(url) leaves its impl null for a URL it
        // cannot use (port 0 / out of range / non-numeric); every setter and
        // request on such a client dereferences that null (SIGSEGV). The URL is
        // operator-supplied, so refuse it before touching the client.
        if (!client.is_valid())
        {
            std::cerr << "kaarne-index: invalid server URL \"" << server_url << "\"" << std::endl;
            return 1;
        }
        client.set_connection_timeout(10);
        client.set_read_timeout(60);
        client.set_write_timeout(60);

        nlohmann::json manifest_json = nlohmann::json::array();
        std::unordered_map<std::string, const ManifestFile*> by_blob_id;
        for (const auto& file : manifest)
        {
            manifest_json.push_back(nlohmann::json{
                {"path", file.relative_path},
                {"blobId", file.blob_id},
                {"byteLen", file.content.size()},
            });
            by_blob_id.emplace(file.blob_id, &file);
        }

        const nlohmann::json negotiate_body{{"repo", workspace + "/" + repo}, {"manifest", manifest_json}};
        auto negotiated = client.Post("/v1/ingest/negotiate", bearer(token), negotiate_body.dump(), "application/json");
        if (!negotiated)
        {
            std::cerr << "kaarne-index: could not reach " << server_url << " (negotiate)" << std::endl;
            return 1;
        }
        if (negotiated->status != 200)
        {
            std::cerr << "kaarne-index: negotiate failed (" << negotiated->status << "): " << negotiated->body << std::endl;
            return 1;
        }
        const auto negotiate_response = nlohmann::json::parse(negotiated->body);
        const std::string session_id = negotiate_response.at("sessionId").get<std::string>();
        const auto want_blobs = negotiate_response.at("wantBlobs").get<std::vector<std::string>>();

        std::cout << "kaarne-index: server wants " << want_blobs.size() << "/" << manifest.size() << " blob(s) (the rest are already there)"
                  << std::endl;

        for (const auto& blob_id : want_blobs)
        {
            auto it = by_blob_id.find(blob_id);
            if (it == by_blob_id.end())
            {
                // Should be unreachable — wantBlobs is a subset of what we
                // just sent — but a server bug here shouldn't crash the CLI.
                std::cerr << "kaarne-index: server asked for an unknown blobId " << blob_id << " — skipped" << std::endl;
                continue;
            }
            auto uploaded = client.Post(
                "/v1/ingest/blob/" + session_id + "/" + blob_id, bearer(token), it->second->content, "application/octet-stream");
            if (!uploaded || uploaded->status != 200)
            {
                std::cerr << "kaarne-index: uploading " << it->second->relative_path << " failed ("
                          << (uploaded ? std::to_string(uploaded->status) : std::string("no response")) << ")" << std::endl;
                return 1;
            }
        }

        auto committed = client.Post("/v1/ingest/commit/" + session_id, bearer(token), "", "application/octet-stream");
        if (!committed || committed->status != 200)
        {
            std::cerr << "kaarne-index: commit failed (" << (committed ? std::to_string(committed->status) : std::string("no response"))
                      << "): " << (committed ? committed->body : std::string{}) << std::endl;
            return 1;
        }
        const std::string task_id = nlohmann::json::parse(committed->body).at("taskId").get<std::string>();
        std::cout << "kaarne-index: commit enqueued, taskId=" << task_id << " — polling..." << std::endl;

        return poll_task_status(client, token, task_id) ? 0 : 1;
    }
} // namespace kaarne
