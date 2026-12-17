// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace kaarne
{
    // SHA-256 hex digest of `data`. Self-contained (no new dependency) —
    // used only to derive stable, content-addressed identifiers (blob_id,
    // symbol_id, body_hash), not for
    // anything security-sensitive, so a vendored crypto library would be
    // more dependency than the need justifies.
    [[nodiscard]] std::string sha256_hex(std::string_view data);

    // The same digest fed in pieces (a multi-GB model blob is
    // hashed while it is read, never held in memory). update() any number of
    // times, then hex_digest() once; the object is spent afterwards.
    class Sha256
    {
    public:
        Sha256();
        void update(const void* data, std::size_t size);
        [[nodiscard]] std::string hex_digest();

    private:
        std::array<std::uint32_t, 8> h_;
        std::array<unsigned char, 64> buffer_{};
        std::size_t buffered_ = 0;
        std::uint64_t total_bytes_ = 0;
    };
} // namespace kaarne
