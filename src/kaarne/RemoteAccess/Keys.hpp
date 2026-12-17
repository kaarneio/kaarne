// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include "kaarne/RemoteAccess/Detect.hpp"

#include <array>
#include <chrono>
#include <cstddef>
#include <expected>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

// WireGuard key pairs, made by the user's
// own installed `wg` -- Kaarne adds no crypto library (ruling Q-F2-3 = A).
//
//   private: `wg genkey`                       (no input; the key arrives on the child's stdout)
//   public:  `wg pubkey`  <- private on STDIN   (never on a command line: argv is visible to every process)
//
// A private key lives in a SecretKey: a fixed 44-byte buffer that is zeroed by wipe() and by its destructor, so the
// bytes never move through a growing heap string Kaarne does not control. The child's stdout string that carried it
// is wiped right after the copy. What Kaarne cannot wipe is disclosed in Wizard.hpp.
namespace kaarne::RemoteAccess
{
    // A WireGuard key as text: 32 bytes in standard base64 = 43 characters from [A-Za-z0-9+/] and one trailing '='.
    inline constexpr std::size_t kKeyTextLength = 44;
    [[nodiscard]] bool valid_key_text(std::string_view text);

    // Zeroes every byte of `text`'s buffer (through a volatile pointer, so the store is not elided), then clears it.
    void secure_wipe(std::string& text) noexcept;
    void secure_wipe(char* data, std::size_t size) noexcept;

    class SecretKey
    {
    public:
        SecretKey() = default;
        ~SecretKey();
        SecretKey(const SecretKey&) = delete;
        SecretKey& operator=(const SecretKey&) = delete;
        SecretKey(SecretKey&& other) noexcept;
        SecretKey& operator=(SecretKey&& other) noexcept;

        // nullopt unless `text` (surrounding whitespace ignored) is valid_key_text.
        [[nodiscard]] static std::optional<SecretKey> from_text(std::string_view text);

        // The key text, or empty once wiped / never set. Valid while this object lives and is not wiped.
        [[nodiscard]] std::string_view view() const;
        [[nodiscard]] bool empty() const { return !set_; }

        // Zeroes the buffer. Idempotent.
        void wipe() noexcept;
        // True when every byte of the buffer is zero (the wipe proof a test reads).
        [[nodiscard]] bool all_zero() const;

    private:
        std::array<char, kKeyTextLength> bytes_{};
        bool set_ = false;
    };

    struct KeyPair
    {
        SecretKey private_key;
        std::string public_key;
    };

    // The real one: AgentProcess with stdout and stderr kept apart (only stdout is returned), stdin written once and
    // closed, bounded by `timeout` (killed at the bound).
    [[nodiscard]] RunResult run_process_with_input(const std::filesystem::path& program, const std::vector<std::string>& args,
        std::string_view input, std::chrono::milliseconds timeout);

    // `wg genkey`, then `wg pubkey` fed the private key on stdin. The error names the step and the exit code or start
    // failure -- never the child's output (it may hold a key).
    [[nodiscard]] std::expected<KeyPair, std::string> generate_key_pair(
        const std::filesystem::path& wg, const RunInputFn& run, std::chrono::milliseconds timeout);
} // namespace kaarne::RemoteAccess
