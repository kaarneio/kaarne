// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include <cstdint>
#include <expected>
#include <filesystem>
#include <istream>
#include <optional>
#include <string>

// A bounded reader of a GGUF file's header and
// metadata key/value table -- NEVER the tensor info or the tensor data. Pure file code: no network, no process.
//
// What it reads: magic "GGUF", version (2 or 3 -- v1 and anything newer are refused), tensor count, KV count, then
// the KV table. From the table it keeps only: general.architecture, general.name, general.file_type,
// <arch>.context_length, <arch>.block_count and whether tokenizer.chat_template mentions "tools".
//
// Bounds (GgufLimits): the KV count, every string's length, an array's element count and the number of bytes the
// whole metadata region may span are capped; a file that exceeds a cap or ends inside the header is REFUSED with a
// reason, never partially trusted. Large arrays (tokenizer.ggml.tokens) are skipped by seeking, not stored.
namespace kaarne::ModelHost
{
    struct GgufLimits
    {
        std::uint64_t max_kv_count = 4096;
        std::uint64_t max_string_bytes = 1ull << 20;     // 1 MiB per string (a chat template is ~16 KB)
        std::uint64_t max_array_elements = 1ull << 24;   // 16M (a 262k-entry vocabulary is far below)
        std::uint64_t max_metadata_bytes = 256ull << 20; // 256 MiB from the first byte to the end of the KV table
    };

    struct GgufInfo
    {
        std::uint32_t version = 0;
        std::uint64_t tensor_count = 0;
        std::uint64_t kv_count = 0;
        std::string architecture;                    // general.architecture; empty when absent
        std::string name;                            // general.name; empty when absent
        std::optional<std::uint32_t> file_type;      // general.file_type
        std::optional<std::string> quant;            // label for file_type ("Q4_K_M"); "file_type_<n>" when unknown
        std::optional<std::uint64_t> context_length; // <architecture>.context_length
        std::optional<std::uint64_t> block_count;    // <architecture>.block_count (the layer count)
        bool has_chat_template = false;
        bool tool_template = false; // tokenizer.chat_template contains "tools"
    };

    // "Q4_K_M" for llama.cpp's LLAMA_FTYPE 15, ...; "file_type_<n>" for a number this table does not know.
    [[nodiscard]] std::string gguf_file_type_label(std::uint32_t file_type);

    // Parses from a stream positioned at the first byte of the file. The stream must be seekable.
    [[nodiscard]] std::expected<GgufInfo, std::string> parse_gguf_header(std::istream& in, const GgufLimits& limits = {});

    // Opens `path` read-only (binary) and parses it. The refusal text names the file.
    [[nodiscard]] std::expected<GgufInfo, std::string> read_gguf_header(
        const std::filesystem::path& path, const GgufLimits& limits = {});
} // namespace kaarne::ModelHost
