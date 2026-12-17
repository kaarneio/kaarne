// SPDX-License-Identifier: AGPL-3.0-or-later
// Platform::DetachedChild, Windows backend. See
// Platform/DetachedLaunch.hpp.

#include "kaarne/Platform/DetachedLaunch.hpp"

#include "kaarne/Platform/ProcessTable.hpp"
#include "kaarne/Platform/win32/ChildStdio.hpp"

// WMI through COM (plain <wbemidl.h>; only the wbemuuid GUIDs need a lib).
#include <wbemidl.h>
#pragma comment(lib, "wbemuuid.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "oleaut32.lib")

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <future>
#include <memory>
#include <optional>
#include <thread>
#include <utility>

namespace kaarne::Platform
{
    namespace
    {
        [[nodiscard]] std::wstring widen(std::string_view text)
        {
            if (text.empty())
            {
                return {};
            }
            const int needed = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
            std::wstring wide(static_cast<std::size_t>(needed > 0 ? needed : 0), L'\0');
            if (needed > 0)
            {
                MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), wide.data(), needed);
            }
            return wide;
        }

        void close_handle(HANDLE& handle)
        {
            if (handle != nullptr && handle != INVALID_HANDLE_VALUE)
            {
                CloseHandle(handle);
            }
            handle = nullptr;
        }

        [[nodiscard]] std::string os_error_text(const char* step, DWORD error)
        {
            return std::string(step) + " failed (error " + std::to_string(error) + ")";
        }
    } // namespace

    struct DetachedChild::Impl
    {
        HANDLE process = nullptr;
        HANDLE stdout_read = nullptr;
        long long pid = 0;
        unsigned long long start = 0;
        std::string pending;

        ~Impl()
        {
            close_handle(stdout_read);
            close_handle(process); // closing our handle never affects the process
        }
    };

    DetachedChild::DetachedChild(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
    DetachedChild::~DetachedChild() = default;

    std::expected<std::unique_ptr<DetachedChild>, std::string> DetachedChild::launch(
        const CommandSpec& command, std::string_view stdin_document, std::chrono::milliseconds write_timeout)
    {
        SECURITY_ATTRIBUTES inheritable{};
        inheritable.nLength = sizeof(inheritable);
        inheritable.bInheritHandle = TRUE;

        HANDLE stdin_read = nullptr;
        HANDLE stdin_write = nullptr;
        // Sized so the whole document normally fits the pipe buffer: the write below never waits on a child that
        // has not started reading yet (a stuck child is caught by the caller's READY timeout, not by a hung write).
        const DWORD stdin_buffer = static_cast<DWORD>(std::max<std::size_t>(stdin_document.size() + 4096, 64 * 1024));
        if (!CreatePipe(&stdin_read, &stdin_write, &inheritable, stdin_buffer))
        {
            return std::unexpected(os_error_text("CreatePipe (stdin)", GetLastError()));
        }
        HANDLE stdout_read = nullptr;
        HANDLE stdout_write = nullptr;
        if (!CreatePipe(&stdout_read, &stdout_write, &inheritable, 0))
        {
            const DWORD error = GetLastError();
            close_handle(stdin_read);
            close_handle(stdin_write);
            return std::unexpected(os_error_text("CreatePipe (stdout)", error));
        }
        // Our ends stay ours.
        SetHandleInformation(stdin_write, HANDLE_FLAG_INHERIT, 0);
        SetHandleInformation(stdout_read, HANDLE_FLAG_INHERIT, 0);

        PROCESS_INFORMATION info{};
        DWORD spawn_error = 0;
        {
            Win32::InheritOnlyStartup startup(stdin_read, stdout_write, nullptr);
            // The agent host (and so its harness, which inherits it) on the
            // daemon's private agents desktop when the caller names one.
            const std::wstring desktop = widen(command.desktop);
            if (!desktop.empty())
            {
                startup.set_desktop(desktop.c_str());
            }
            if (!startup.ok())
            {
                spawn_error = startup.error();
            }
            else
            {
                std::wstring command_line = widen(render_windows_command_line(command));
                const std::wstring cwd = command.cwd.empty() ? std::wstring() : command.cwd.wstring();
                DWORD flags = CREATE_NO_WINDOW | CREATE_BREAKAWAY_FROM_JOB | CREATE_UNICODE_ENVIRONMENT | startup.creation_flags();
                BOOL started = CreateProcessW(nullptr, command_line.data(), nullptr, nullptr, startup.inherit_handles(), flags, nullptr,
                    cwd.empty() ? nullptr : cwd.c_str(), startup.startup_info(), &info);
                if (!started && GetLastError() == ERROR_ACCESS_DENIED)
                {
                    // The job this process runs in forbids breakaway (a test runner's job, a CI sandbox): the child
                    // then stays in that job -- it still does not join the daemon's per-agent Job tracker.
                    flags &= ~static_cast<DWORD>(CREATE_BREAKAWAY_FROM_JOB);
                    started = CreateProcessW(nullptr, command_line.data(), nullptr, nullptr, startup.inherit_handles(), flags, nullptr,
                        cwd.empty() ? nullptr : cwd.c_str(), startup.startup_info(), &info);
                }
                if (!started)
                {
                    spawn_error = GetLastError();
                }
            }
        }
        // The child's ends are the child's now (or nobody's).
        close_handle(stdin_read);
        close_handle(stdout_write);
        if (spawn_error != 0)
        {
            close_handle(stdin_write);
            close_handle(stdout_read);
            return std::unexpected(os_error_text("CreateProcessW", spawn_error));
        }
        close_handle(info.hThread);
        // The child (an agent host) outlives this process (the daemon). Holding a
        // handle on this process, it keeps the daemon's pid number -- its own parent pid for ever -- from being handed
        // to a stranger while it lives. Best effort: a refusal changes nothing else about the launch.
        (void)lend_own_process_handle(info.hProcess);

        auto impl = std::make_unique<Impl>();
        impl->process = info.hProcess;
        impl->stdout_read = stdout_read;
        impl->pid = static_cast<long long>(info.dwProcessId);
        impl->start = start_token_of_any(impl->pid).value_or(0);
        auto child = std::make_unique<DetachedChild>(std::move(impl));

        // The document, then EOF. A synchronous WriteFile on an anonymous pipe cannot be given a deadline, so it
        // runs on a helper thread and is cancelled (CancelSynchronousIo) if it outlives `write_timeout`.
        bool write_ok = true;
        DWORD write_error = 0;
        {
            std::atomic<bool> done{false};
            std::thread writer([&] {
                std::size_t offset = 0;
                while (offset < stdin_document.size())
                {
                    DWORD wrote = 0;
                    const DWORD chunk = static_cast<DWORD>(std::min<std::size_t>(stdin_document.size() - offset, 1 << 20));
                    if (!WriteFile(stdin_write, stdin_document.data() + offset, chunk, &wrote, nullptr))
                    {
                        write_ok = false;
                        write_error = GetLastError();
                        break;
                    }
                    offset += wrote;
                }
                done.store(true);
            });
            const auto deadline = std::chrono::steady_clock::now() + write_timeout;
            while (!done.load() && std::chrono::steady_clock::now() < deadline)
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }
            while (!done.load())
            {
                (void)CancelSynchronousIo(writer.native_handle());
                write_ok = false;
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
            writer.join();
        }
        close_handle(stdin_write);
        if (!write_ok)
        {
            (void)child->terminate(std::chrono::milliseconds(5000));
            return std::unexpected(write_error != 0 ? os_error_text("WriteFile (launch document)", write_error)
                                                    : std::string("WriteFile (launch document) timed out"));
        }
        return child;
    }

    long long DetachedChild::pid() const { return impl_->pid; }
    unsigned long long DetachedChild::start_token() const { return impl_->start; }

    DetachedChild::LineStatus DetachedChild::read_line(std::chrono::milliseconds timeout, std::string& line)
    {
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        for (;;)
        {
            if (const auto eol = impl_->pending.find('\n'); eol != std::string::npos)
            {
                line = impl_->pending.substr(0, eol);
                if (!line.empty() && line.back() == '\r')
                {
                    line.pop_back();
                }
                impl_->pending.erase(0, eol + 1);
                return LineStatus::line;
            }
            if (impl_->stdout_read == nullptr)
            {
                line = impl_->pending;
                return LineStatus::eof;
            }
            DWORD available = 0;
            if (!PeekNamedPipe(impl_->stdout_read, nullptr, 0, nullptr, &available, nullptr))
            {
                line = impl_->pending; // broken pipe: every writer is gone
                return LineStatus::eof;
            }
            if (available > 0)
            {
                char buffer[4096];
                DWORD got = 0;
                if (!ReadFile(impl_->stdout_read, buffer, std::min<DWORD>(available, sizeof(buffer)), &got, nullptr) || got == 0)
                {
                    line = impl_->pending;
                    return LineStatus::eof;
                }
                impl_->pending.append(buffer, got);
                continue;
            }
            if (std::chrono::steady_clock::now() >= deadline)
            {
                line = impl_->pending;
                return LineStatus::timeout;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    }

    void DetachedChild::close_stdout() { close_handle(impl_->stdout_read); }

    bool DetachedChild::terminate(std::chrono::milliseconds bound)
    {
        if (impl_->process == nullptr)
        {
            return true;
        }
        if (WaitForSingleObject(impl_->process, 0) == WAIT_OBJECT_0)
        {
            return true;
        }
        (void)TerminateProcess(impl_->process, 1);
        return WaitForSingleObject(impl_->process, static_cast<DWORD>(bound.count())) == WAIT_OBJECT_0;
    }

    bool DetachedChild::exited() const
    {
        return impl_->process == nullptr || WaitForSingleObject(impl_->process, 0) == WAIT_OBJECT_0;
    }

    // ---- WMI Win32_Process.Create ----
    namespace
    {
        template <class T>
        struct ComRelease
        {
            void operator()(T* p) const noexcept
            {
                if (p != nullptr)
                {
                    p->Release();
                }
            }
        };
        template <class T>
        using ComPtr = std::unique_ptr<T, ComRelease<T>>;

        [[nodiscard]] std::string hresult_text(const char* step, HRESULT hr)
        {
            char buffer[48];
            std::snprintf(buffer, sizeof(buffer), " failed (HRESULT 0x%08lx)", static_cast<unsigned long>(hr));
            return std::string(step) + buffer;
        }

        // The COM session one WMI call runs in -- the apartment, the
        // locator and the service connection with its proxy blanket. ok() false = `error` names the failing step.
        struct WmiSession
        {
            bool must_uninit = false;
            ComPtr<IWbemLocator> locator;
            ComPtr<IWbemServices> services;
            std::string error;

            WmiSession()
            {
                const HRESULT init = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
                must_uninit = SUCCEEDED(init);
                if (FAILED(init) && init != RPC_E_CHANGED_MODE)
                {
                    error = hresult_text("CoInitializeEx", init);
                    return;
                }
                // Process-wide and settable once; a "too late" answer means somebody already chose, which is fine.
                (void)CoInitializeSecurity(nullptr, -1, nullptr, nullptr, RPC_C_AUTHN_LEVEL_DEFAULT, RPC_C_IMP_LEVEL_IMPERSONATE, nullptr,
                    EOAC_NONE, nullptr);
                IWbemLocator* locator_raw = nullptr;
                HRESULT hr = CoCreateInstance(CLSID_WbemLocator, nullptr, CLSCTX_INPROC_SERVER, IID_IWbemLocator, reinterpret_cast<void**>(&locator_raw));
                locator.reset(locator_raw);
                if (FAILED(hr))
                {
                    error = hresult_text("CoCreateInstance(WbemLocator)", hr);
                    return;
                }
                BSTR root = SysAllocString(L"ROOT\\CIMV2");
                IWbemServices* services_raw = nullptr;
                hr = locator->ConnectServer(root, nullptr, nullptr, nullptr, 0, nullptr, nullptr, &services_raw);
                SysFreeString(root);
                services.reset(services_raw);
                if (FAILED(hr))
                {
                    error = hresult_text("WMI ConnectServer(ROOT\\CIMV2)", hr);
                    return;
                }
                hr = CoSetProxyBlanket(services.get(), RPC_C_AUTHN_WINNT, RPC_C_AUTHZ_NONE, nullptr, RPC_C_AUTHN_LEVEL_CALL,
                    RPC_C_IMP_LEVEL_IMPERSONATE, nullptr, EOAC_NONE);
                if (FAILED(hr))
                {
                    error = hresult_text("CoSetProxyBlanket", hr);
                    services.reset();
                }
            }
            ~WmiSession()
            {
                services.reset(); // every interface goes before the apartment does
                locator.reset();
                if (must_uninit)
                {
                    CoUninitialize();
                }
            }
            WmiSession(const WmiSession&) = delete;
            WmiSession& operator=(const WmiSession&) = delete;

            [[nodiscard]] bool ok() const { return error.empty() && services != nullptr; }
        };

        [[nodiscard]] HRESULT put_bstr(IWbemClassObject* object, const wchar_t* name, const std::wstring& value)
        {
            VARIANT v;
            VariantInit(&v);
            v.vt = VT_BSTR;
            v.bstrVal = SysAllocString(value.c_str());
            const HRESULT hr = object->Put(name, 0, &v, 0);
            VariantClear(&v);
            return hr;
        }

        // The in-parameters of Win32_Process.Create -- the one assembly both
        // start_process_outside_job (which executes it) and describe_outside_job_create (which only reads it back) use:
        // CommandLine, CurrentDirectory (when given) and ProcessStartupInformation = a Win32_ProcessStartup instance with
        // ShowWindow = kOutsideJobShowWindow (SW_HIDE). Without that instance the service started the process with a
        // default STARTUPINFO on the INTERACTIVE desktop (WinSta0\Default), not on the caller's: the relay (kaarne.exe, a
        // console program) opened a visible console window there -- a Windows Terminal window through the default-terminal
        // hand-off -- and took the foreground. SW_HIDE starts that console hidden.
        // Nothing else about the start changes: no CreateFlags (the documented Win32_ProcessStartup.CreateFlags values do
        // not include CREATE_NO_WINDOW, and a value the provider refuses -- ReturnValue 21 -- would put --detach back into
        // the job), so the relay keeps a console of its own, now hidden, as before. Nothing is started here; a failing
        // step leaves its name in `step`.
        [[nodiscard]] HRESULT build_create_in_params(IWbemServices* services, const std::wstring& command_line, const std::wstring& cwd,
            ComPtr<IWbemClassObject>& in_params, const char*& step)
        {
            BSTR process_class = SysAllocString(L"Win32_Process");
            BSTR method_name = SysAllocString(L"Create");
            BSTR startup_class = SysAllocString(L"Win32_ProcessStartup");
            step = "WMI GetObject(Win32_Process)";
            IWbemClassObject* cls_raw = nullptr;
            HRESULT hr = services->GetObject(process_class, 0, nullptr, &cls_raw, nullptr);
            ComPtr<IWbemClassObject> cls(cls_raw);
            IWbemClassObject* in_sig_raw = nullptr;
            if (SUCCEEDED(hr))
            {
                step = "WMI Win32_Process.GetMethod(Create)";
                hr = cls->GetMethod(method_name, 0, &in_sig_raw, nullptr);
            }
            ComPtr<IWbemClassObject> in_sig(in_sig_raw);
            IWbemClassObject* in_raw = nullptr;
            if (SUCCEEDED(hr))
            {
                step = "WMI SpawnInstance(Create in-parameters)";
                hr = in_sig->SpawnInstance(0, &in_raw);
            }
            in_params.reset(in_raw);
            if (SUCCEEDED(hr))
            {
                step = "WMI Put(CommandLine)";
                hr = put_bstr(in_params.get(), L"CommandLine", command_line);
            }
            if (SUCCEEDED(hr) && !cwd.empty())
            {
                step = "WMI Put(CurrentDirectory)";
                hr = put_bstr(in_params.get(), L"CurrentDirectory", cwd);
            }
            IWbemClassObject* startup_cls_raw = nullptr;
            if (SUCCEEDED(hr))
            {
                step = "WMI GetObject(Win32_ProcessStartup)";
                hr = services->GetObject(startup_class, 0, nullptr, &startup_cls_raw, nullptr);
            }
            ComPtr<IWbemClassObject> startup_cls(startup_cls_raw);
            IWbemClassObject* startup_raw = nullptr;
            if (SUCCEEDED(hr))
            {
                step = "WMI SpawnInstance(Win32_ProcessStartup)";
                hr = startup_cls->SpawnInstance(0, &startup_raw);
            }
            ComPtr<IWbemClassObject> startup(startup_raw);
            if (SUCCEEDED(hr))
            {
                step = "WMI Put(Win32_ProcessStartup.ShowWindow)";
                VARIANT show;
                VariantInit(&show);
                show.vt = VT_I4; // a CIM uint16 travels as VT_I4
                show.lVal = static_cast<LONG>(kOutsideJobShowWindow);
                hr = startup->Put(L"ShowWindow", 0, &show, 0);
                VariantClear(&show);
            }
            if (SUCCEEDED(hr))
            {
                step = "WMI Put(ProcessStartupInformation)";
                VARIANT embedded;
                VariantInit(&embedded);
                embedded.vt = VT_UNKNOWN;
                embedded.punkVal = startup.get();
                embedded.punkVal->AddRef(); // VariantClear releases this reference; `startup` keeps its own
                hr = in_params->Put(L"ProcessStartupInformation", 0, &embedded, 0);
                VariantClear(&embedded);
            }
            SysFreeString(process_class);
            SysFreeString(method_name);
            SysFreeString(startup_class);
            return hr;
        }

        // Blocking; run through start_process_outside_job, which bounds it.
        [[nodiscard]] OutsideJobStart wmi_create_process(const std::wstring& command_line, const std::wstring& cwd)
        {
            OutsideJobStart result;
            WmiSession session;
            if (!session.ok())
            {
                result.error = session.error;
                return result;
            }
            ComPtr<IWbemClassObject> in_params;
            const char* step = "";
            HRESULT hr = build_create_in_params(session.services.get(), command_line, cwd, in_params, step);
            if (FAILED(hr))
            {
                result.error = hresult_text(step, hr);
                return result;
            }
            BSTR class_name = SysAllocString(L"Win32_Process");
            BSTR method_name = SysAllocString(L"Create");
            IWbemClassObject* out_raw = nullptr;
            hr = session.services->ExecMethod(class_name, method_name, 0, nullptr, in_params.get(), &out_raw, nullptr);
            ComPtr<IWbemClassObject> out_params(out_raw);
            SysFreeString(class_name);
            SysFreeString(method_name);
            if (FAILED(hr) || !out_params)
            {
                result.error = hresult_text("WMI Win32_Process.Create", FAILED(hr) ? hr : E_FAIL);
                return result;
            }
            VARIANT code;
            VARIANT pid;
            VariantInit(&code);
            VariantInit(&pid);
            out_params->Get(L"ReturnValue", 0, &code, nullptr, nullptr);
            out_params->Get(L"ProcessId", 0, &pid, nullptr, nullptr);
            if (code.vt == VT_I4 || code.vt == VT_UI4)
            {
                if (code.lVal != 0)
                {
                    // 2 access denied, 3 insufficient privilege, 8 unknown failure, 9 path not found, 21 invalid parameter
                    result.error = "WMI Win32_Process.Create returned " + std::to_string(code.lVal);
                }
                else if ((pid.vt == VT_I4 || pid.vt == VT_UI4) && pid.ulVal != 0)
                {
                    result.ok = true;
                    result.pid = static_cast<long long>(pid.ulVal);
                }
                else
                {
                    result.error = "WMI Win32_Process.Create returned no process id";
                }
            }
            else
            {
                result.error = "WMI Win32_Process.Create returned no ReturnValue";
            }
            VariantClear(&code);
            VariantClear(&pid);
            return result;
        }

        [[nodiscard]] std::optional<std::string> get_string(IWbemClassObject* object, const wchar_t* name)
        {
            VARIANT v;
            VariantInit(&v);
            std::optional<std::string> out;
            if (SUCCEEDED(object->Get(name, 0, &v, nullptr, nullptr)) && v.vt == VT_BSTR && v.bstrVal != nullptr)
            {
                const UINT length = SysStringLen(v.bstrVal);
                const int needed = WideCharToMultiByte(CP_UTF8, 0, v.bstrVal, static_cast<int>(length), nullptr, 0, nullptr, nullptr);
                std::string text(static_cast<std::size_t>(needed > 0 ? needed : 0), '\0');
                if (needed > 0)
                {
                    WideCharToMultiByte(CP_UTF8, 0, v.bstrVal, static_cast<int>(length), text.data(), needed, nullptr, nullptr);
                }
                out = std::move(text);
            }
            VariantClear(&v);
            return out;
        }

        // Blocking; run through describe_outside_job_create, which bounds it. Builds and reads back; never executes.
        [[nodiscard]] OutsideJobCreateParams wmi_describe_create(const std::wstring& command_line, const std::wstring& cwd)
        {
            OutsideJobCreateParams result;
            WmiSession session;
            if (!session.ok())
            {
                result.error = session.error;
                return result;
            }
            ComPtr<IWbemClassObject> in_params;
            const char* step = "";
            if (const HRESULT hr = build_create_in_params(session.services.get(), command_line, cwd, in_params, step); FAILED(hr))
            {
                result.error = hresult_text(step, hr);
                return result;
            }
            result.ok = true;
            result.command_line = get_string(in_params.get(), L"CommandLine");
            result.current_directory = get_string(in_params.get(), L"CurrentDirectory");
            VARIANT embedded;
            VariantInit(&embedded);
            if (SUCCEEDED(in_params->Get(L"ProcessStartupInformation", 0, &embedded, nullptr, nullptr)) && embedded.vt == VT_UNKNOWN
                && embedded.punkVal != nullptr)
            {
                IWbemClassObject* startup_raw = nullptr;
                if (SUCCEEDED(embedded.punkVal->QueryInterface(IID_IWbemClassObject, reinterpret_cast<void**>(&startup_raw))))
                {
                    ComPtr<IWbemClassObject> startup(startup_raw);
                    result.startup_class = get_string(startup.get(), L"__CLASS");
                    VARIANT show;
                    VariantInit(&show);
                    if (SUCCEEDED(startup->Get(L"ShowWindow", 0, &show, nullptr, nullptr)) && (show.vt == VT_I4 || show.vt == VT_UI4))
                    {
                        result.show_window = static_cast<long long>(show.lVal);
                    }
                    VariantClear(&show);
                    VARIANT flags;
                    VariantInit(&flags);
                    result.create_flags_set
                        = SUCCEEDED(startup->Get(L"CreateFlags", 0, &flags, nullptr, nullptr)) && flags.vt != VT_NULL && flags.vt != VT_EMPTY;
                    VariantClear(&flags);
                }
            }
            VariantClear(&embedded);
            return result;
        }

        // Runs `work` on a thread of its own (so its own MTA apartment) and waits at most `budget` for it: a wedged service
        // is abandoned, not waited for.
        template <class Result, class Work>
        [[nodiscard]] Result bounded_wmi_call(Work work, std::chrono::milliseconds budget, const char* what)
        {
            auto promise = std::make_shared<std::promise<Result>>();
            auto future = promise->get_future();
            std::thread([promise, work = std::move(work)]() mutable { promise->set_value(work()); }).detach();
            if (future.wait_for(budget) != std::future_status::ready)
            {
                Result timed_out;
                timed_out.error = std::string(what) + " did not answer within " + std::to_string(budget.count() / 1000) + " s";
                return timed_out;
            }
            return future.get();
        }
    } // namespace

    OutsideJobStart start_process_outside_job(const std::string& command_line, const std::filesystem::path& cwd, std::chrono::milliseconds budget)
    {
        return bounded_wmi_call<OutsideJobStart>(
            [wide_command = widen(command_line), wide_cwd = cwd.wstring()] { return wmi_create_process(wide_command, wide_cwd); }, budget,
            "WMI Win32_Process.Create");
    }

    OutsideJobCreateParams describe_outside_job_create(
        const std::string& command_line, const std::filesystem::path& cwd, std::chrono::milliseconds budget)
    {
        return bounded_wmi_call<OutsideJobCreateParams>(
            [wide_command = widen(command_line), wide_cwd = cwd.wstring()] { return wmi_describe_create(wide_command, wide_cwd); }, budget,
            "WMI Win32_Process.Create (describe)");
    }

    long long lend_own_process_handle(void* child_process)
    {
        HANDLE in_child = nullptr; // a value in the CHILD's handle table: never ours to close
        if (DuplicateHandle(GetCurrentProcess(), GetCurrentProcess(), static_cast<HANDLE>(child_process), &in_child,
                SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, 0))
        {
            return 0;
        }
        const DWORD error = GetLastError();
        return error != 0 ? static_cast<long long>(error) : -1;
    }

    void* open_process_for_wait(long long pid)
    {
        return OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, static_cast<DWORD>(pid));
    }

    void set_environment_utf8(const std::vector<std::pair<std::string, std::string>>& entries)
    {
        for (const auto& [name, value] : entries)
        {
            (void)_wputenv_s(widen(name).c_str(), widen(value).c_str());
        }
    }

    bool resume_if_outside_every_job(void*& process, void*& thread)
    {
        BOOL in_job = TRUE;
        const bool outside = IsProcessInJob(static_cast<HANDLE>(process), nullptr, &in_job) && !in_job;
        if (outside && ResumeThread(static_cast<HANDLE>(thread)) != static_cast<DWORD>(-1))
        {
            return true;
        }
        TerminateProcess(static_cast<HANDLE>(process), 1); // the caller's own, never-resumed child, by its creation handle
        WaitForSingleObject(static_cast<HANDLE>(process), 5000);
        CloseHandle(static_cast<HANDLE>(thread));
        CloseHandle(static_cast<HANDLE>(process));
        process = nullptr;
        thread = nullptr;
        return false;
    }
} // namespace kaarne::Platform
