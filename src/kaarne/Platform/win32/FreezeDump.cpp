// SPDX-License-Identifier: AGPL-3.0-or-later
// Platform::FreezeDump -- Windows backend.
//
// Lock discipline, from the trap's point of view (the reason this file is
// shaped the way it is):
// - init()/open()/Symbolizer::init() run at startup and may allocate.
// - capture_registers(): Toolhelp32 thread snapshot, then per thread
//   VirtualAlloc(commit) -> OpenThread -> SuspendThread -> GetThreadContext
//   -> VirtualQuery + memcpy of the stack -> ResumeThread. Between suspend
//   and resume only syscalls and a memcpy run: no heap, no CRT, no loader
//   lock. So a suspended thread holding one of those cannot deadlock the
//   trap.
// - unwind(): RtlLookupFunctionEntry/RtlVirtualUnwind over the COPIES, with
//   every thread running again, under SEH. RtlLookupFunctionEntry takes the
//   loader's inverted-function-table SRW lock SHARED, so only a thread
//   stuck forever in the middle of a DLL load could block it, and by then
//   phase 1 is already on disk.
// - write_process_minidump() and Symbolizer::symbolize() call DbgHelp,
//   which allocates and has its own (non-thread-safe) state. The trap runs
//   them last, after the raw evidence is flushed.

#include "kaarne/Platform/FreezeDump.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <dbghelp.h>
#include <psapi.h>
#include <tlhelp32.h>

#include <cstring>

#pragma comment(lib, "Dbghelp.lib")

namespace kaarne::Platform
{
    std::uint32_t current_os_thread_id() noexcept
    {
        return static_cast<std::uint32_t>(GetCurrentThreadId());
    }

    // ---- RawAppendFile -----------------------------------------------------------------------------

    RawAppendFile::~RawAppendFile()
    {
        close();
    }

    bool RawAppendFile::open(const std::filesystem::path& path)
    {
        close();
        // FILE_APPEND_DATA only: every WriteFile lands at the current end,
        // atomically against other appenders. Not inheritable (null
        // security attributes), so no spawned child ever holds it.
        const HANDLE h = CreateFileW(path.c_str(), FILE_APPEND_DATA | SYNCHRONIZE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE)
        {
            return false;
        }
        native_ = reinterpret_cast<std::intptr_t>(h);
        return true;
    }

    bool RawAppendFile::write(const char* data, std::size_t size) noexcept
    {
        if (native_ == -1)
        {
            return false;
        }
        const HANDLE h = reinterpret_cast<HANDLE>(native_);
        while (size > 0)
        {
            const DWORD chunk = size > 0x40000000U ? 0x40000000U : static_cast<DWORD>(size);
            DWORD written = 0;
            if (!WriteFile(h, data, chunk, &written, nullptr) || written == 0)
            {
                return false;
            }
            data += written;
            size -= written;
        }
        return true;
    }

    void RawAppendFile::flush() noexcept
    {
        if (native_ != -1)
        {
            (void)FlushFileBuffers(reinterpret_cast<HANDLE>(native_));
        }
    }

    void RawAppendFile::close() noexcept
    {
        if (native_ != -1)
        {
            CloseHandle(reinterpret_cast<HANDLE>(native_));
            native_ = -1;
        }
    }

    bool RawAppendFile::is_open() const noexcept
    {
        return native_ != -1;
    }

    // ---- ThreadStackCapture ------------------------------------------------------------------------

#if defined(_M_X64)
    namespace
    {
        constexpr bool kStacksSupported = true;
    }
#else
    namespace
    {
        constexpr bool kStacksSupported = false;
    }
#endif

    struct ThreadStackCapture::Impl
    {
        CapturedThread* threads = nullptr; // [kMaxThreads], VirtualAlloc'd
        CONTEXT* contexts = nullptr;       // [kMaxThreads], VirtualAlloc'd (page aligned >= 16)
        CapturedModule* modules = nullptr; // [kMaxModules], VirtualAlloc'd
        unsigned char* arena = nullptr;    // kMaxThreads * kStackCopyBytes, RESERVED; committed per capture
        std::size_t thread_count = 0;
        std::size_t threads_seen = 0;
        std::size_t module_count = 0;
        CapturedThread empty{};
    };

    namespace
    {
        void* commit_pages(std::size_t bytes) noexcept
        {
            return VirtualAlloc(nullptr, bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        }

        bool readable(DWORD protect) noexcept
        {
            if ((protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0)
            {
                return false;
            }
            return (protect & (PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)) != 0;
        }

        // SEH-guarded copy: POD only (no object unwinding in a __try function).
        std::uint64_t copy_guarded(unsigned char* dst, const unsigned char* src, std::uint64_t n) noexcept
        {
            __try
            {
                std::memcpy(dst, src, static_cast<std::size_t>(n));
                return n;
            }
            __except (EXCEPTION_EXECUTE_HANDLER)
            {
                return 0;
            }
        }

#if defined(_M_X64)
        // Rebase every register that points into the thread's original
        // stack window onto the copy, so RtlVirtualUnwind reads the copy.
        void rebase(CONTEXT& c, std::uint64_t orig_sp, std::uint64_t n, std::uint64_t copy) noexcept
        {
            DWORD64* regs[] = {&c.Rax, &c.Rcx, &c.Rdx, &c.Rbx, &c.Rsp, &c.Rbp, &c.Rsi, &c.Rdi, &c.R8, &c.R9, &c.R10, &c.R11, &c.R12,
                &c.R13, &c.R14, &c.R15};
            for (DWORD64* r : regs)
            {
                if (*r >= orig_sp && *r < orig_sp + n)
                {
                    *r = *r - orig_sp + copy;
                }
            }
        }

        void walk_body(CONTEXT* ctx, std::uint64_t orig_sp, unsigned char* copy, std::uint64_t n, CapturedThread* t) noexcept
        {
            const std::uint64_t lo = reinterpret_cast<std::uint64_t>(copy);
            const std::uint64_t hi = lo + n;
            rebase(*ctx, orig_sp, n, lo);
            std::uint32_t k = 0;
            while (k < kFreezeMaxFrames)
            {
                t->frames[k++] = ctx->Rip;
                t->frame_count = k;
                DWORD64 image_base = 0;
                PRUNTIME_FUNCTION fn = RtlLookupFunctionEntry(ctx->Rip, &image_base, nullptr);
                if (fn == nullptr)
                {
                    // Leaf function: the return address is at [rsp].
                    if (ctx->Rsp < lo || ctx->Rsp + 8 > hi)
                    {
                        break;
                    }
                    ctx->Rip = *reinterpret_cast<const DWORD64*>(ctx->Rsp);
                    ctx->Rsp += 8;
                }
                else
                {
                    PVOID handler_data = nullptr;
                    DWORD64 establisher = 0;
                    RtlVirtualUnwind(UNW_FLAG_NHANDLER, image_base, ctx->Rip, fn, ctx, &handler_data, &establisher, nullptr);
                }
                if (ctx->Rip == 0)
                {
                    break;
                }
                rebase(*ctx, orig_sp, n, lo);
                if (ctx->Rsp < lo || ctx->Rsp > hi)
                {
                    if (k < kFreezeMaxFrames)
                    {
                        t->frames[k++] = ctx->Rip;
                        t->frame_count = k;
                    }
                    break;
                }
            }
        }

        void walk_guarded(CONTEXT* ctx, std::uint64_t orig_sp, unsigned char* copy, std::uint64_t n, CapturedThread* t) noexcept
        {
            __try
            {
                walk_body(ctx, orig_sp, copy, n, t);
            }
            __except (EXCEPTION_EXECUTE_HANDLER)
            {
                // A wild frame pointer: keep the frames walked so far.
            }
        }
#endif
    } // namespace

    ThreadStackCapture::~ThreadStackCapture()
    {
        if (impl_ != nullptr)
        {
            if (impl_->threads != nullptr)
            {
                VirtualFree(impl_->threads, 0, MEM_RELEASE);
            }
            if (impl_->contexts != nullptr)
            {
                VirtualFree(impl_->contexts, 0, MEM_RELEASE);
            }
            if (impl_->modules != nullptr)
            {
                VirtualFree(impl_->modules, 0, MEM_RELEASE);
            }
            if (impl_->arena != nullptr)
            {
                VirtualFree(impl_->arena, 0, MEM_RELEASE);
            }
            delete impl_;
        }
    }

    bool ThreadStackCapture::init()
    {
        if (impl_ != nullptr)
        {
            return true;
        }
        impl_ = new Impl();
        impl_->threads = static_cast<CapturedThread*>(commit_pages(sizeof(CapturedThread) * kMaxThreads));
        impl_->contexts = static_cast<CONTEXT*>(commit_pages(sizeof(CONTEXT) * kMaxThreads));
        impl_->modules = static_cast<CapturedModule*>(commit_pages(sizeof(CapturedModule) * kMaxModules));
        impl_->arena = static_cast<unsigned char*>(VirtualAlloc(nullptr, kStackCopyBytes * kMaxThreads, MEM_RESERVE, PAGE_READWRITE));
        return impl_->threads != nullptr && impl_->contexts != nullptr && impl_->modules != nullptr;
    }

    bool ThreadStackCapture::supported() const noexcept
    {
        return kStacksSupported && impl_ != nullptr && impl_->threads != nullptr;
    }

    void ThreadStackCapture::refresh_modules() noexcept
    {
        if (impl_ == nullptr || impl_->modules == nullptr)
        {
            return;
        }
        const HANDLE process = GetCurrentProcess();
        HMODULE mods[kMaxModules];
        DWORD needed = 0;
        if (!K32EnumProcessModules(process, mods, sizeof(mods), &needed))
        {
            return;
        }
        std::size_t count = needed / sizeof(HMODULE);
        if (count > kMaxModules)
        {
            count = kMaxModules;
        }
        std::size_t out = 0;
        for (std::size_t i = 0; i < count; ++i)
        {
            MODULEINFO info{};
            if (!K32GetModuleInformation(process, mods[i], &info, sizeof(info)))
            {
                continue;
            }
            CapturedModule& m = impl_->modules[out];
            m.base = reinterpret_cast<std::uint64_t>(info.lpBaseOfDll);
            m.size = info.SizeOfImage;
            wchar_t wide[64] = {};
            const DWORD len = K32GetModuleBaseNameW(process, mods[i], wide, 63);
            std::size_t j = 0;
            for (; j < len && j < sizeof(m.name) - 1; ++j)
            {
                m.name[j] = (wide[j] > 0x20 && wide[j] < 0x7F) ? static_cast<char>(wide[j]) : '?';
            }
            m.name[j] = '\0';
            ++out;
        }
        impl_->module_count = out;
    }

    std::size_t ThreadStackCapture::capture_registers() noexcept
    {
        if (!supported())
        {
            return 0;
        }
        impl_->thread_count = 0;
        impl_->threads_seen = 0;
#if defined(_M_X64)
        const DWORD self = GetCurrentThreadId();
        const DWORD pid = GetCurrentProcessId();
        const HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
        if (snap == INVALID_HANDLE_VALUE)
        {
            return 0;
        }
        THREADENTRY32 entry{};
        entry.dwSize = sizeof(entry);
        for (BOOL ok = Thread32First(snap, &entry); ok; ok = Thread32Next(snap, &entry))
        {
            if (entry.th32OwnerProcessID != pid)
            {
                continue;
            }
            ++impl_->threads_seen;
            if (entry.th32ThreadID == self || impl_->thread_count >= kMaxThreads)
            {
                continue;
            }
            const std::size_t i = impl_->thread_count++;
            CapturedThread& t = impl_->threads[i];
            std::memset(&t, 0, sizeof(t));
            t.tid = entry.th32ThreadID;
            unsigned char* copy = nullptr;
            if (impl_->arena != nullptr)
            {
                copy = static_cast<unsigned char*>(VirtualAlloc(impl_->arena + i * kStackCopyBytes, kStackCopyBytes, MEM_COMMIT, PAGE_READWRITE));
            }
            const HANDLE h = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_LIMITED_INFORMATION, FALSE, t.tid);
            if (h == nullptr)
            {
                t.error = GetLastError();
                continue;
            }
            const DWORD prior = SuspendThread(h);
            if (prior == static_cast<DWORD>(-1))
            {
                t.error = GetLastError();
                CloseHandle(h);
                continue;
            }
            t.prior_suspend_count = prior;
            CONTEXT& ctx = impl_->contexts[i];
            std::memset(&ctx, 0, sizeof(ctx));
            ctx.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
            if (GetThreadContext(h, &ctx))
            {
                t.captured = true;
                t.pc = ctx.Rip;
                t.sp = ctx.Rsp;
                t.fp = ctx.Rbp;
                MEMORY_BASIC_INFORMATION mbi{};
                if (copy != nullptr && VirtualQuery(reinterpret_cast<LPCVOID>(ctx.Rsp), &mbi, sizeof(mbi)) != 0 && mbi.State == MEM_COMMIT
                    && readable(mbi.Protect))
                {
                    const std::uint64_t end = reinterpret_cast<std::uint64_t>(mbi.BaseAddress) + mbi.RegionSize;
                    std::uint64_t n = end - ctx.Rsp;
                    if (n > kStackCopyBytes)
                    {
                        n = kStackCopyBytes;
                        t.stack_truncated = true;
                    }
                    t.stack_bytes = copy_guarded(copy, reinterpret_cast<const unsigned char*>(ctx.Rsp), n);
                }
            }
            else
            {
                t.error = GetLastError();
            }
            ResumeThread(h);
            CloseHandle(h);
        }
        CloseHandle(snap);
#endif
        return impl_->thread_count;
    }

    void ThreadStackCapture::unwind() noexcept
    {
        if (!supported())
        {
            return;
        }
#if defined(_M_X64)
        for (std::size_t i = 0; i < impl_->thread_count; ++i)
        {
            CapturedThread& t = impl_->threads[i];
            if (!t.captured)
            {
                continue;
            }
            if (t.stack_bytes == 0)
            {
                t.frames[0] = t.pc;
                t.frame_count = 1;
                continue;
            }
            CONTEXT ctx = impl_->contexts[i];
            walk_guarded(&ctx, t.sp, impl_->arena + i * kStackCopyBytes, t.stack_bytes, &t);
        }
#endif
    }

    void ThreadStackCapture::release_copies() noexcept
    {
        if (impl_ != nullptr && impl_->arena != nullptr)
        {
            VirtualFree(impl_->arena, kStackCopyBytes * kMaxThreads, MEM_DECOMMIT);
        }
    }

    std::size_t ThreadStackCapture::thread_count() const noexcept
    {
        return impl_ == nullptr ? 0 : impl_->thread_count;
    }

    std::size_t ThreadStackCapture::threads_seen() const noexcept
    {
        return impl_ == nullptr ? 0 : impl_->threads_seen;
    }

    const CapturedThread& ThreadStackCapture::thread(std::size_t index) const noexcept
    {
        return index < thread_count() ? impl_->threads[index] : impl_->empty;
    }

    std::size_t ThreadStackCapture::module_count() const noexcept
    {
        return impl_ == nullptr ? 0 : impl_->module_count;
    }

    const CapturedModule* ThreadStackCapture::find_module(std::uint64_t address) const noexcept
    {
        if (impl_ == nullptr)
        {
            return nullptr;
        }
        for (std::size_t i = 0; i < impl_->module_count; ++i)
        {
            const CapturedModule& m = impl_->modules[i];
            if (address >= m.base && address < m.base + m.size)
            {
                return &m;
            }
        }
        return nullptr;
    }

    // ---- minidump ----------------------------------------------------------------------------------

    bool write_process_minidump(const std::filesystem::path& path, std::uint64_t& bytes) noexcept
    {
        bytes = 0;
        const HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file == INVALID_HANDLE_VALUE)
        {
            return false;
        }
        // Chief addendum: + handle data and the full memory-region map
        // (FullMemoryInfo is the region list, not the memory itself).
        const auto type = static_cast<MINIDUMP_TYPE>(MiniDumpNormal | MiniDumpWithThreadInfo | MiniDumpWithHandleData | MiniDumpWithFullMemoryInfo);
        const BOOL ok = MiniDumpWriteDump(GetCurrentProcess(), GetCurrentProcessId(), file, type, nullptr, nullptr, nullptr);
        LARGE_INTEGER size{};
        if (ok && GetFileSizeEx(file, &size))
        {
            bytes = static_cast<std::uint64_t>(size.QuadPart);
        }
        CloseHandle(file);
        if (!ok)
        {
            (void)DeleteFileW(path.c_str());
            return false;
        }
        return true;
    }

    // ---- Symbolizer --------------------------------------------------------------------------------

    Symbolizer::~Symbolizer()
    {
        if (ready_)
        {
            SymCleanup(reinterpret_cast<HANDLE>(process_));
        }
        if (process_ != 0)
        {
            CloseHandle(reinterpret_cast<HANDLE>(process_));
        }
    }

    bool Symbolizer::init(const std::filesystem::path& search_dir)
    {
        if (ready_)
        {
            return true;
        }
        // A duplicated real handle, not the pseudo-handle: DbgHelp keys its
        // per-process state on the handle VALUE, so this session cannot
        // collide with any other in-process DbgHelp user.
        HANDLE dup = nullptr;
        if (!DuplicateHandle(GetCurrentProcess(), GetCurrentProcess(), GetCurrentProcess(), &dup, 0, FALSE, DUPLICATE_SAME_ACCESS))
        {
            return false;
        }
        process_ = reinterpret_cast<std::intptr_t>(dup);
        SymSetOptions(SymGetOptions() | SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS | SYMOPT_LOAD_LINES | SYMOPT_FAIL_CRITICAL_ERRORS | SYMOPT_NO_PROMPTS);
        ready_ = SymInitializeW(dup, search_dir.empty() ? nullptr : search_dir.c_str(), TRUE) != FALSE;
        return ready_;
    }

    bool Symbolizer::ready() const noexcept
    {
        return ready_;
    }

    void Symbolizer::refresh_modules() noexcept
    {
        if (ready_)
        {
            (void)SymRefreshModuleList(reinterpret_cast<HANDLE>(process_));
        }
    }

    bool Symbolizer::symbolize(std::uint64_t address, char* name, std::size_t name_cap, std::uint64_t& displacement, char* file,
        std::size_t file_cap, std::uint32_t& line) noexcept
    {
        if (name_cap > 0)
        {
            name[0] = '\0';
        }
        if (file_cap > 0)
        {
            file[0] = '\0';
        }
        displacement = 0;
        line = 0;
        if (!ready_)
        {
            return false;
        }
        const HANDLE process = reinterpret_cast<HANDLE>(process_);
        alignas(SYMBOL_INFO) unsigned char buffer[sizeof(SYMBOL_INFO) + 512] = {};
        auto* symbol = reinterpret_cast<SYMBOL_INFO*>(buffer);
        symbol->SizeOfStruct = sizeof(SYMBOL_INFO);
        symbol->MaxNameLen = 511;
        DWORD64 disp = 0;
        if (!SymFromAddr(process, address, &disp, symbol))
        {
            return false;
        }
        displacement = disp;
        std::size_t i = 0;
        for (; i + 1 < name_cap && i < symbol->NameLen && symbol->Name[i] != '\0'; ++i)
        {
            name[i] = symbol->Name[i];
        }
        if (name_cap > 0)
        {
            name[i] = '\0';
        }
        IMAGEHLP_LINE64 info{};
        info.SizeOfStruct = sizeof(info);
        DWORD line_disp = 0;
        if (SymGetLineFromAddr64(process, address, &line_disp, &info) && info.FileName != nullptr)
        {
            const char* base = info.FileName;
            for (const char* p = info.FileName; *p != '\0'; ++p)
            {
                if (*p == '\\' || *p == '/')
                {
                    base = p + 1;
                }
            }
            std::size_t j = 0;
            for (; j + 1 < file_cap && base[j] != '\0'; ++j)
            {
                file[j] = base[j];
            }
            if (file_cap > 0)
            {
                file[j] = '\0';
            }
            line = info.LineNumber;
        }
        return true;
    }
} // namespace kaarne::Platform
