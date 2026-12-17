// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// The wire format between kaarne-agent-host and its one attached client (the daemon).
// Pure: no I/O, no clock, no OS.
//
// One frame, both directions, over a byte-stream pipe / unix socket:
//
//     u32 len (LE)  = 1 + 8 + payload bytes
//     u8  kind
//     u64 arg (LE)
//     payload[len - 9]
//
// A payload is at most kMaxFramePayload bytes (the same 1 MiB the child's stdin pipe buffer holds,
// ProcessSupervisor.cpp kStdinPipeBufferBytes). The decoder never buffers an oversized payload: it reports the
// header once (DecodeEvent::Type::oversized) and then skips the payload bytes as they arrive, so a peer that
// sends an INPUT larger than the cap gets an INPUT_FAIL instead of a host that allocates whatever it was told.
// A declared length below 9 cannot be resynchronised -- DecodeEvent::Type::malformed, the connection must go.
//
// The payloads are opaque bytes except the few structured ones below (HELLO, WELCOME/STATUS_REPLY, REFUSED(2),
// PROCS_REPLY), each with an encoder and a decoder here so the host and the client can never drift apart.

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace kaarne::AgentHost
{
    inline constexpr std::uint64_t kProtocolVersion = 1;
    inline constexpr std::size_t kFrameHeaderBytes = 13; // u32 len + u8 kind + u64 arg
    inline constexpr std::uint32_t kFrameLenOverhead = 9; // kind + arg, counted by `len`
    inline constexpr std::size_t kMaxFramePayload = 1024 * 1024;
    inline constexpr std::size_t kTokenChars = 64; // 32 random bytes, hex

    enum class FrameKind : std::uint8_t
    {
        // client -> host
        hello = 0x01,
        read = 0x02,
        ack = 0x03,
        input = 0x04,
        close_input = 0x05,
        interrupt = 0x06,
        kill = 0x07,
        status = 0x08,
        detach = 0x09,
        rotate = 0x0A,
        procs = 0x0B,
        // host -> client
        welcome = 0x81,
        refused = 0x82,
        data = 0x83,
        stderr_data = 0x84,
        input_ok = 0x85,
        input_fail = 0x86,
        interrupt_result = 0x87,
        exited = 0x88,
        output_closed = 0x89,
        status_reply = 0x8A,
        rotated = 0x8B,
        procs_reply = 0x8C,
    };

    // REFUSED's arg.
    enum class RefuseReason : std::uint64_t
    {
        bad_token = 1,
        already_attached = 2,
        version = 3,
        bad_offset = 4,
        shutting_down = 5,
    };

    // INTERRUPT_RESULT's arg.
    enum class InterruptResultCode : std::uint64_t
    {
        control_request_acked = 0,
        console_helper = 1,
        already_exited = 2,
        failed = 3,
    };

    [[nodiscard]] const char* frame_kind_name(FrameKind kind);

    struct Frame
    {
        FrameKind kind = FrameKind::status;
        std::uint64_t arg = 0;
        std::string payload;
    };

    // The whole frame as bytes. `payload` larger than kMaxFramePayload is the caller's bug: the encoder still
    // writes it (the length field is honest), the peer's decoder will report it oversized.
    [[nodiscard]] std::string encode_frame(FrameKind kind, std::uint64_t arg, std::string_view payload = {});

    struct DecodeEvent
    {
        enum class Type
        {
            frame,
            oversized, // header of a frame whose payload exceeds kMaxFramePayload; the payload is being skipped
            malformed, // declared length < 9: the stream cannot be resynchronised
        };
        Type type = Type::frame;
        Frame frame;                    // type == frame: the whole frame; oversized: kind + arg, empty payload
        std::uint64_t payload_bytes = 0; // the declared payload size (oversized / frame)
    };

    // Incremental decoder: feed() any split of the byte stream, then drain next() until nullopt.
    class FrameDecoder
    {
    public:
        void feed(std::string_view bytes);
        [[nodiscard]] std::optional<DecodeEvent> next();
        // Bytes received but not yet returned as a frame (excludes skipped oversized payload bytes).
        [[nodiscard]] std::size_t buffered() const { return buffer_.size() - read_pos_; }
        [[nodiscard]] bool broken() const { return broken_; }

    private:
        void compact();
        std::string buffer_;
        std::size_t read_pos_ = 0;
        std::uint64_t skip_remaining_ = 0;
        bool broken_ = false;
    };

    // ---- little-endian helpers ---------------------------------------------------------------------------
    void put_u16(std::string& out, std::uint16_t value);
    void put_u32(std::string& out, std::uint32_t value);
    void put_u64(std::string& out, std::uint64_t value);
    [[nodiscard]] std::uint16_t get_u16(std::string_view in, std::size_t at);
    [[nodiscard]] std::uint32_t get_u32(std::string_view in, std::size_t at);
    [[nodiscard]] std::uint64_t get_u64(std::string_view in, std::size_t at);

    // ---- structured payloads -------------------------------------------------------------------------------

    // HELLO: clientPid u64 . token[64]
    struct HelloPayload
    {
        std::uint64_t client_pid = 0;
        std::string token;
    };
    [[nodiscard]] std::string encode_hello(const HelloPayload& hello);
    [[nodiscard]] std::optional<HelloPayload> decode_hello(std::string_view payload);

    // WELCOME / STATUS_REPLY: hostPid u64 . hostStart u64 . childPid u64 . childStart u64 . exited u8 .
    // exitCode i32 . spoolFull u8 . ackedOffset u64 . attachedBefore u8 (47 bytes). The frame's arg is the
    // spool end offset.
    struct HostStatus
    {
        std::uint64_t host_pid = 0;
        std::uint64_t host_start = 0;
        std::uint64_t child_pid = 0;
        std::uint64_t child_start = 0;
        bool exited = false;
        std::int32_t exit_code = 0;
        bool spool_full = false;
        std::uint64_t acked_offset = 0;
        bool attached_before = false;
    };
    inline constexpr std::size_t kHostStatusBytes = 47;
    [[nodiscard]] std::string encode_host_status(const HostStatus& status);
    [[nodiscard]] std::optional<HostStatus> decode_host_status(std::string_view payload);

    // REFUSED(already_attached): attachedClientPid u64
    [[nodiscard]] std::string encode_attached_pid(std::uint64_t pid);
    [[nodiscard]] std::optional<std::uint64_t> decode_attached_pid(std::string_view payload);

    // PROCS_REPLY: count x (pid u64 . startToken u64 . imageLen u16 . image); arg = count
    struct ProcEntry
    {
        std::uint64_t pid = 0;
        std::uint64_t start_token = 0;
        std::string image;
    };
    [[nodiscard]] std::string encode_procs(const std::vector<ProcEntry>& procs);
    [[nodiscard]] std::optional<std::vector<ProcEntry>> decode_procs(std::string_view payload, std::uint64_t count);

    // True when `token` is exactly kTokenChars hex digits (either case).
    [[nodiscard]] bool is_well_formed_token(std::string_view token);

    // Constant-time equality for tokens: the time taken depends on the lengths only, never on where the first
    // differing byte is.
    [[nodiscard]] bool tokens_equal(std::string_view a, std::string_view b);
} // namespace kaarne::AgentHost
