// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// The OS mechanisms the freeze trap
// (Mcp/FreezeTrap.hpp) needs. Policy (when, what order, the file format)
// stays portable in the trap; this only answers "how". Backends:
// win32/FreezeDump.cpp (x64 thread stacks, minidump, DbgHelp symbols) and
// posix/FreezeDump.cpp (raw file and thread id only; stacks, dump and
// symbols honestly report unsupported).
//
// Everything that can allocate does so in init()/open(), at startup, while
// the process is healthy. The capture-time calls touch only memory reserved
// here, so a trap firing in a process whose heap or loader lock is wedged
// does not wedge on it. Symbolizer::symbolize is the documented exception:
// DbgHelp allocates and takes its own lock, so the trap runs it last.

#include <cstddef>
#include <cstdint>
#include <filesystem>

namespace kaarne::Platform
{
    // The OS thread id (the one a debugger and the stack dump show).
    [[nodiscard]] std::uint32_t current_os_thread_id() noexcept;

    // An append-only file opened once and kept open, written with raw OS
    // calls: no CRT stream, no heap, no lock, no per-line open (the shared
    // server.log reopens its file on every line, and that per-line open is
    // one of the suspects in a past freeze).
    class RawAppendFile
    {
    public:
        RawAppendFile() = default;
        ~RawAppendFile();
        RawAppendFile(const RawAppendFile&) = delete;
        RawAppendFile& operator=(const RawAppendFile&) = delete;

        bool open(const std::filesystem::path& path);
        bool write(const char* data, std::size_t size) noexcept;
        void flush() noexcept;
        void close() noexcept;
        [[nodiscard]] bool is_open() const noexcept;

    private:
        std::intptr_t native_ = -1;
    };

    inline constexpr std::size_t kFreezeMaxFrames = 64;

    struct CapturedThread
    {
        std::uint32_t tid = 0;
        std::uint32_t error = 0;   // OS error when the thread could not be captured
        std::uint32_t prior_suspend_count = 0; // non-zero = someone else had it suspended
        bool captured = false;     // registers read
        bool stack_truncated = false;
        std::uint64_t pc = 0;
        std::uint64_t sp = 0;
        std::uint64_t fp = 0;
        std::uint64_t stack_bytes = 0; // bytes of stack copied from sp upward
        std::uint32_t frame_count = 0;
        std::uint64_t frames[kFreezeMaxFrames] = {};
    };

    struct CapturedModule
    {
        std::uint64_t base = 0;
        std::uint64_t size = 0;
        char name[64] = {};
    };

    // Every thread of this process except the caller: phase 1 suspends each
    // thread only long enough to read its registers and copy its stack,
    // and calls nothing that takes a lock while it is suspended. Phase 2
    // unwinds the COPIES with every thread already running again.
    class ThreadStackCapture
    {
    public:
        static constexpr std::size_t kMaxThreads = 512;
        static constexpr std::size_t kMaxModules = 512;
        static constexpr std::size_t kStackCopyBytes = 128 * 1024;

        ThreadStackCapture() = default;
        ~ThreadStackCapture();
        ThreadStackCapture(const ThreadStackCapture&) = delete;
        ThreadStackCapture& operator=(const ThreadStackCapture&) = delete;

        bool init();
        [[nodiscard]] bool supported() const noexcept;

        void refresh_modules() noexcept;
        std::size_t capture_registers() noexcept; // phase 1; returns the captured-thread count
        void unwind() noexcept;                   // phase 2
        void release_copies() noexcept;           // returns the stack-copy pages to the OS

        [[nodiscard]] std::size_t thread_count() const noexcept;
        [[nodiscard]] std::size_t threads_seen() const noexcept; // more than thread_count() + 1 = some were skipped
        [[nodiscard]] const CapturedThread& thread(std::size_t index) const noexcept;
        [[nodiscard]] std::size_t module_count() const noexcept;
        [[nodiscard]] const CapturedModule* find_module(std::uint64_t address) const noexcept;

    private:
        struct Impl;
        Impl* impl_ = nullptr;
    };

    // A minidump of this process (normal + thread info + handle data + the
    // full memory-region map, not the memory itself). False when
    // unsupported or failed (a failed file is removed).
    bool write_process_minidump(const std::filesystem::path& path, std::uint64_t& bytes) noexcept;

    // Address -> function / file:line, from the PDB beside the executable.
    class Symbolizer
    {
    public:
        Symbolizer() = default;
        ~Symbolizer();
        Symbolizer(const Symbolizer&) = delete;
        Symbolizer& operator=(const Symbolizer&) = delete;

        bool init(const std::filesystem::path& search_dir);
        [[nodiscard]] bool ready() const noexcept;
        void refresh_modules() noexcept;
        bool symbolize(std::uint64_t address, char* name, std::size_t name_cap, std::uint64_t& displacement, char* file,
            std::size_t file_cap, std::uint32_t& line) noexcept;

    private:
        std::intptr_t process_ = 0;
        bool ready_ = false;
    };
} // namespace kaarne::Platform
