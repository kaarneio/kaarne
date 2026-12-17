// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// Platform::NamedText -- a short UTF-8 text published under a name that other processes of the same user and
// logon session can read, for exactly as long as the publisher holds the returned object
// (the daemon publishes its KAARNE_HOME so
// `kaarne --stop` can tell whose daemon a port is).
//
//   Windows: a pagefile-backed named section `Local\<name>` (this logon session only), fixed size
//            (kNamedTextMaxBytes + 8), laid out as "KNT1", a 4-byte little-endian length, then the bytes. The
//            magic is written last, so a reader never sees half a text. A section a stale reader handle kept
//            alive is simply overwritten by the next publisher (fixed size: it always fits).
//   POSIX:   not supported -- publish returns nullopt with an error, read returns nullopt (the daemon's
//            stop listener is Windows-only too; the systemd unit is the stop path there).
//
// No OS type crosses this header (Platform/README.md).

#include <cstddef>
#include <optional>
#include <string>

namespace kaarne::Platform
{
    inline constexpr std::size_t kNamedTextMaxBytes = 64 * 1024 - 8;

    class NamedText
    {
    public:
        NamedText() = default;
        NamedText(const NamedText&) = delete;
        NamedText& operator=(const NamedText&) = delete;
        NamedText(NamedText&& other) noexcept : handle_(other.handle_) { other.handle_ = nullptr; }
        NamedText& operator=(NamedText&& other) noexcept;
        ~NamedText();

        [[nodiscard]] bool published() const { return handle_ != nullptr; }

    private:
        friend std::optional<NamedText> publish_named_text(const std::string& name, const std::string& text, std::string& error);
        void* handle_ = nullptr;
    };

    // `name` without any namespace prefix (e.g. "Kaarne-daemon-home-8779"). `error` is set on nullopt.
    [[nodiscard]] std::optional<NamedText> publish_named_text(const std::string& name, const std::string& text, std::string& error);

    // The text currently published under `name`, nullopt when nothing is (or it is unreadable).
    [[nodiscard]] std::optional<std::string> read_named_text(const std::string& name);
} // namespace kaarne::Platform
