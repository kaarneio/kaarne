// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/AgentHost/Frames.hpp"

#include <algorithm>

namespace kaarne::AgentHost
{
    const char* frame_kind_name(FrameKind kind)
    {
        switch (kind)
        {
        case FrameKind::hello: return "HELLO";
        case FrameKind::read: return "READ";
        case FrameKind::ack: return "ACK";
        case FrameKind::input: return "INPUT";
        case FrameKind::close_input: return "CLOSE_INPUT";
        case FrameKind::interrupt: return "INTERRUPT";
        case FrameKind::kill: return "KILL";
        case FrameKind::status: return "STATUS";
        case FrameKind::detach: return "DETACH";
        case FrameKind::rotate: return "ROTATE";
        case FrameKind::procs: return "PROCS";
        case FrameKind::welcome: return "WELCOME";
        case FrameKind::refused: return "REFUSED";
        case FrameKind::data: return "DATA";
        case FrameKind::stderr_data: return "STDERR";
        case FrameKind::input_ok: return "INPUT_OK";
        case FrameKind::input_fail: return "INPUT_FAIL";
        case FrameKind::interrupt_result: return "INTERRUPT_RESULT";
        case FrameKind::exited: return "EXITED";
        case FrameKind::output_closed: return "OUTPUT_CLOSED";
        case FrameKind::status_reply: return "STATUS_REPLY";
        case FrameKind::rotated: return "ROTATED";
        case FrameKind::procs_reply: return "PROCS_REPLY";
        }
        return "UNKNOWN";
    }

    void put_u16(std::string& out, std::uint16_t value)
    {
        out.push_back(static_cast<char>(value & 0xFF));
        out.push_back(static_cast<char>((value >> 8) & 0xFF));
    }

    void put_u32(std::string& out, std::uint32_t value)
    {
        for (int i = 0; i < 4; ++i)
        {
            out.push_back(static_cast<char>((value >> (8 * i)) & 0xFF));
        }
    }

    void put_u64(std::string& out, std::uint64_t value)
    {
        for (int i = 0; i < 8; ++i)
        {
            out.push_back(static_cast<char>((value >> (8 * i)) & 0xFF));
        }
    }

    std::uint16_t get_u16(std::string_view in, std::size_t at)
    {
        return static_cast<std::uint16_t>(static_cast<unsigned char>(in[at]) | (static_cast<unsigned char>(in[at + 1]) << 8));
    }

    std::uint32_t get_u32(std::string_view in, std::size_t at)
    {
        std::uint32_t value = 0;
        for (int i = 3; i >= 0; --i)
        {
            value = (value << 8) | static_cast<unsigned char>(in[at + static_cast<std::size_t>(i)]);
        }
        return value;
    }

    std::uint64_t get_u64(std::string_view in, std::size_t at)
    {
        std::uint64_t value = 0;
        for (int i = 7; i >= 0; --i)
        {
            value = (value << 8) | static_cast<unsigned char>(in[at + static_cast<std::size_t>(i)]);
        }
        return value;
    }

    std::string encode_frame(FrameKind kind, std::uint64_t arg, std::string_view payload)
    {
        std::string out;
        out.reserve(kFrameHeaderBytes + payload.size());
        put_u32(out, static_cast<std::uint32_t>(kFrameLenOverhead + payload.size()));
        out.push_back(static_cast<char>(kind));
        put_u64(out, arg);
        out.append(payload);
        return out;
    }

    void FrameDecoder::feed(std::string_view bytes)
    {
        if (broken_)
        {
            return;
        }
        // Skipping an oversized payload consumes input before it is ever buffered.
        if (skip_remaining_ > 0 && buffered() == 0)
        {
            const std::size_t skip = static_cast<std::size_t>(std::min<std::uint64_t>(skip_remaining_, bytes.size()));
            skip_remaining_ -= skip;
            bytes.remove_prefix(skip);
        }
        buffer_.append(bytes);
    }

    void FrameDecoder::compact()
    {
        if (read_pos_ > 0 && (read_pos_ >= buffer_.size() || read_pos_ > 64 * 1024))
        {
            buffer_.erase(0, read_pos_);
            read_pos_ = 0;
        }
    }

    std::optional<DecodeEvent> FrameDecoder::next()
    {
        if (broken_)
        {
            return std::nullopt;
        }
        if (skip_remaining_ > 0)
        {
            const std::size_t skip = static_cast<std::size_t>(std::min<std::uint64_t>(skip_remaining_, buffered()));
            skip_remaining_ -= skip;
            read_pos_ += skip;
            compact();
            if (skip_remaining_ > 0)
            {
                return std::nullopt;
            }
        }
        const std::string_view view = std::string_view(buffer_).substr(read_pos_);
        if (view.size() < kFrameHeaderBytes)
        {
            compact();
            return std::nullopt;
        }
        const std::uint32_t len = get_u32(view, 0);
        if (len < kFrameLenOverhead)
        {
            broken_ = true;
            DecodeEvent event;
            event.type = DecodeEvent::Type::malformed;
            return event;
        }
        const std::uint64_t payload_bytes = len - kFrameLenOverhead;
        DecodeEvent event;
        event.frame.kind = static_cast<FrameKind>(static_cast<unsigned char>(view[4]));
        event.frame.arg = get_u64(view, 5);
        event.payload_bytes = payload_bytes;
        if (payload_bytes > kMaxFramePayload)
        {
            event.type = DecodeEvent::Type::oversized;
            read_pos_ += kFrameHeaderBytes;
            skip_remaining_ = payload_bytes;
            const std::size_t skip = static_cast<std::size_t>(std::min<std::uint64_t>(skip_remaining_, buffered()));
            skip_remaining_ -= skip;
            read_pos_ += skip;
            compact();
            return event;
        }
        if (view.size() < kFrameHeaderBytes + payload_bytes)
        {
            compact();
            return std::nullopt;
        }
        event.type = DecodeEvent::Type::frame;
        event.frame.payload.assign(view.substr(kFrameHeaderBytes, static_cast<std::size_t>(payload_bytes)));
        read_pos_ += kFrameHeaderBytes + static_cast<std::size_t>(payload_bytes);
        compact();
        return event;
    }

    std::string encode_hello(const HelloPayload& hello)
    {
        std::string out;
        put_u64(out, hello.client_pid);
        out.append(hello.token);
        return out;
    }

    std::optional<HelloPayload> decode_hello(std::string_view payload)
    {
        if (payload.size() != 8 + kTokenChars)
        {
            return std::nullopt;
        }
        HelloPayload hello;
        hello.client_pid = get_u64(payload, 0);
        hello.token.assign(payload.substr(8));
        return hello;
    }

    std::string encode_host_status(const HostStatus& status)
    {
        std::string out;
        out.reserve(kHostStatusBytes);
        put_u64(out, status.host_pid);
        put_u64(out, status.host_start);
        put_u64(out, status.child_pid);
        put_u64(out, status.child_start);
        out.push_back(status.exited ? 1 : 0);
        put_u32(out, static_cast<std::uint32_t>(status.exit_code));
        out.push_back(status.spool_full ? 1 : 0);
        put_u64(out, status.acked_offset);
        out.push_back(status.attached_before ? 1 : 0);
        return out;
    }

    std::optional<HostStatus> decode_host_status(std::string_view payload)
    {
        if (payload.size() != kHostStatusBytes)
        {
            return std::nullopt;
        }
        HostStatus status;
        status.host_pid = get_u64(payload, 0);
        status.host_start = get_u64(payload, 8);
        status.child_pid = get_u64(payload, 16);
        status.child_start = get_u64(payload, 24);
        status.exited = payload[32] != 0;
        status.exit_code = static_cast<std::int32_t>(get_u32(payload, 33));
        status.spool_full = payload[37] != 0;
        status.acked_offset = get_u64(payload, 38);
        status.attached_before = payload[46] != 0;
        return status;
    }

    std::string encode_attached_pid(std::uint64_t pid)
    {
        std::string out;
        put_u64(out, pid);
        return out;
    }

    std::optional<std::uint64_t> decode_attached_pid(std::string_view payload)
    {
        if (payload.size() != 8)
        {
            return std::nullopt;
        }
        return get_u64(payload, 0);
    }

    std::string encode_procs(const std::vector<ProcEntry>& procs)
    {
        std::string out;
        for (const ProcEntry& proc : procs)
        {
            put_u64(out, proc.pid);
            put_u64(out, proc.start_token);
            const std::size_t len = std::min<std::size_t>(proc.image.size(), 0xFFFF);
            put_u16(out, static_cast<std::uint16_t>(len));
            out.append(proc.image.data(), len);
        }
        return out;
    }

    std::optional<std::vector<ProcEntry>> decode_procs(std::string_view payload, std::uint64_t count)
    {
        std::vector<ProcEntry> procs;
        std::size_t at = 0;
        for (std::uint64_t i = 0; i < count; ++i)
        {
            if (payload.size() - at < 18)
            {
                return std::nullopt;
            }
            ProcEntry proc;
            proc.pid = get_u64(payload, at);
            proc.start_token = get_u64(payload, at + 8);
            const std::uint16_t len = get_u16(payload, at + 16);
            at += 18;
            if (payload.size() - at < len)
            {
                return std::nullopt;
            }
            proc.image.assign(payload.substr(at, len));
            at += len;
            procs.push_back(std::move(proc));
        }
        if (at != payload.size())
        {
            return std::nullopt;
        }
        return procs;
    }

    bool is_well_formed_token(std::string_view token)
    {
        if (token.size() != kTokenChars)
        {
            return false;
        }
        return std::all_of(token.begin(), token.end(), [](char c) {
            return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
        });
    }

    bool tokens_equal(std::string_view a, std::string_view b)
    {
        if (a.size() != b.size())
        {
            return false;
        }
        unsigned char diff = 0;
        for (std::size_t i = 0; i < a.size(); ++i)
        {
            diff = static_cast<unsigned char>(diff | (static_cast<unsigned char>(a[i]) ^ static_cast<unsigned char>(b[i])));
        }
        return diff == 0;
    }
} // namespace kaarne::AgentHost
