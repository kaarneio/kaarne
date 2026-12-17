// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Orchestrator/WaitAttachments.hpp"

#include "kaarne/Env.hpp"
#include "kaarne/Orchestrator/RootsConfig.hpp"
#include "kaarne/Storage/ChannelStore.hpp" // decode_attachment_base64
#include "kaarne/Utf8Path.hpp"

#include <atomic>
#include <chrono>
#include <fstream>
#include <random>
#include <system_error>

namespace kaarne::Orchestrator
{
    namespace
    {
        // A plain single component: no separators, no drive, not "."/"..".
        [[nodiscard]] bool plain_component(const std::string& value)
        {
            if (value.empty() || value.size() > 128 || value == "." || value == "..")
            {
                return false;
            }
            for (const char c : value)
            {
                const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.';
                if (!ok)
                {
                    return false;
                }
            }
            return true;
        }

        [[nodiscard]] std::string extension_for(const std::string& media_type)
        {
            if (media_type == "image/png")
            {
                return ".png";
            }
            if (media_type == "image/jpeg" || media_type == "image/jpg")
            {
                return ".jpg";
            }
            if (media_type == "image/gif")
            {
                return ".gif";
            }
            if (media_type == "image/webp")
            {
                return ".webp";
            }
            if (media_type == "image/svg+xml")
            {
                return ".svg";
            }
            if (media_type == "image/bmp")
            {
                return ".bmp";
            }
            return ".bin";
        }

        // The sender's display name reduced to a safe file-name tail:
        // [A-Za-z0-9._-] kept, anything else '_', at most 60 characters,
        // an extension from the media type when the name has none.
        [[nodiscard]] std::string safe_file_tail(const std::string& name, const std::string& media_type)
        {
            std::string out;
            for (const char c : name)
            {
                const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.';
                out.push_back(ok ? c : '_');
                if (out.size() >= 60)
                {
                    break;
                }
            }
            for (auto at = out.find(".."); at != std::string::npos; at = out.find(".."))
            {
                out.replace(at, 2, "_");
            }
            while (!out.empty() && out.front() == '.')
            {
                out.erase(out.begin());
            }
            if (out.empty())
            {
                out = "attachment";
            }
            if (out.find('.') == std::string::npos)
            {
                out += extension_for(media_type);
            }
            return out;
        }

        [[nodiscard]] std::string unique_prefix()
        {
            static std::atomic<unsigned long long> counter{0};
            static const unsigned salt = [] {
                std::random_device device;
                return static_cast<unsigned>(device() & 0xFFFFu);
            }();
            const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
            return std::to_string(ms) + "-" + std::to_string(salt) + "-" + std::to_string(counter.fetch_add(1));
        }
    } // namespace

    std::filesystem::path wait_attachments_root()
    {
        if (auto root = brand_env("ATTACHMENTS_ROOT"); root && !root->empty())
        {
            return path_from_utf8(*root);
        }
        return kaarne_home_dir() / "attachments";
    }

    std::expected<std::filesystem::path, Error> wait_attachments_dir(const std::filesystem::path& root, const std::string& session_id)
    {
        if (root.empty())
        {
            return std::unexpected(Error{.code = 0, .message = "wait attachments: no attachments root"});
        }
        if (!plain_component(session_id))
        {
            return std::unexpected(Error{.code = 0, .message = "wait attachments: session id is not a plain directory name"});
        }
        return root / session_id;
    }

    std::expected<std::vector<SavedWaitAttachment>, Error> save_wait_attachments(
        const std::filesystem::path& root, const std::string& session_id, const std::vector<UserImageAttachment>& images)
    {
        auto dir = wait_attachments_dir(root, session_id);
        if (!dir)
        {
            return std::unexpected(dir.error());
        }
        std::vector<SavedWaitAttachment> saved;
        std::vector<std::filesystem::path> written;
        const auto fail = [&written](std::string message) -> std::expected<std::vector<SavedWaitAttachment>, Error> {
            for (const auto& path : written)
            {
                std::error_code ignored;
                std::filesystem::remove(path, ignored);
            }
            return std::unexpected(Error{.code = 0, .message = std::move(message)});
        };
        if (images.empty())
        {
            return saved;
        }
        std::error_code ec;
        std::filesystem::create_directories(*dir, ec);
        if (ec)
        {
            return fail("wait attachments: cannot create " + utf8_string(*dir) + ": " + ec.message());
        }
        const std::string prefix = unique_prefix();
        for (std::size_t i = 0; i < images.size(); ++i)
        {
            const auto& image = images[i];
            auto decoded = Storage::decode_attachment_base64(image.data);
            if (!decoded)
            {
                return fail("wait attachments: image " + std::to_string(i) + " is not valid base64");
            }
            const std::filesystem::path target = *dir / path_from_utf8(prefix + "-" + std::to_string(i) + "-" + safe_file_tail(image.name, image.media_type));
            std::filesystem::path temp = target;
            temp += ".part";
            {
                std::ofstream out(temp, std::ios::binary | std::ios::trunc);
                if (!out)
                {
                    return fail("wait attachments: cannot open " + utf8_string(temp));
                }
                out.write(decoded->data(), static_cast<std::streamsize>(decoded->size()));
                out.close();
                if (!out)
                {
                    std::filesystem::remove(temp, ec);
                    return fail("wait attachments: cannot write " + utf8_string(temp));
                }
            }
            std::filesystem::rename(temp, target, ec);
            if (ec)
            {
                std::error_code ignored;
                std::filesystem::remove(temp, ignored);
                return fail("wait attachments: cannot rename to " + utf8_string(target) + ": " + ec.message());
            }
            written.push_back(target);
            saved.push_back(SavedWaitAttachment{
                .name = image.name.empty() ? image.media_type : image.name,
                .bytes = decoded->size(),
                .kind = image.media_type,
                .path = utf8_string(std::filesystem::absolute(target, ec)),
            });
            if (ec || saved.back().path.empty())
            {
                saved.back().path = utf8_string(target);
            }
        }
        return saved;
    }

    std::string wait_attachment_lines(const std::vector<SavedWaitAttachment>& saved)
    {
        std::string out;
        for (const auto& attachment : saved)
        {
            out += "\n[attachment saved for you: " + attachment.name + " (" + attachment.kind + ", " + std::to_string(attachment.bytes) +
                " bytes): " + attachment.path + " -- open it with your Read tool]";
        }
        return out;
    }

    bool remove_wait_attachments_dir(const std::filesystem::path& root, const std::string& session_id)
    {
        auto dir = wait_attachments_dir(root, session_id);
        if (!dir)
        {
            return false;
        }
        std::error_code ec;
        if (std::filesystem::is_symlink(*dir, ec))
        {
            return false; // never follow a link out of the root
        }
        std::filesystem::remove_all(*dir, ec);
        return !ec && !std::filesystem::exists(*dir, ec);
    }
} // namespace kaarne::Orchestrator
