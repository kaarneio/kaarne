// SPDX-License-Identifier: AGPL-3.0-or-later
// Detached-daemon job measurement harness.
//
// Question: when `kaarne.exe --detach` runs inside a Job Object that has JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE and does NOT
// allow breakaway (the shape of a launching app's per-session job), does the detached daemon survive the job closing?
//
//   detach-job-harness.exe <kaarne.exe> <scratch-home-dir> <port> [--breakaway-ok] [--no-relay] [--keep]
//   --no-relay sets KAARNE_DETACH_RELAY=0 for the launcher: the behaviour before the WMI relay (fail-before evidence).
//
// What it does (Windows only; everything it touches it spawned itself):
//   1. Creates a Job with KILL_ON_JOB_CLOSE (and BREAKAWAY_OK only with --breakaway-ok -- the control run).
//   2. Starts `<kaarne.exe> --detach --port <port>` SUSPENDED, assigns it to the job, resumes it: the launcher is now a
//      job member exactly like a process an app started inside its session job.
//   3. Reads the launcher's stdout (the `pid=` line), waits for it to exit, GETs /api/version on 127.0.0.1:<port>
//      (printed verbatim: inJob / breakaway / detachMode), and records whether the daemon pid is IN the job.
//   4. CloseHandle(job), then watches the daemon pid (a handle it opened itself) for 8 s: survived or killed.
//   5. Unless --keep, TerminateProcess on that daemon handle (the PID it spawned) -- never by name.
//
// SAFETY: refuses port 8779 and a missing/non-directory scratch home; removes every KAARNE_* variable, PORT
// and CLAUDE_PROJECT_DIR from the child's environment and then sets KAARNE_HOME + KAARNE_HTTP_PORT itself (install.md
// "Never start a daemon ... without a scratch home"). The live instance and any checkout's .kaarne are never read.
//
// Output: human lines, then exactly one machine line:
//   RESULT inJobAtLaunch=1 limits=0x2000 breakawayOk=0 launcherExit=0 daemonPid=N daemonInJob=1 survivedJobClose=0|1 detachMode=...

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

namespace
{
    std::wstring widen(const std::string& s)
    {
        if (s.empty()) return {};
        int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
        std::wstring w(static_cast<size_t>(n), L'\0');
        MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
        return w;
    }

    std::wstring env_block(const std::wstring& home, const std::wstring& port, bool no_relay)
    {
        std::wstring block;
        wchar_t* env = GetEnvironmentStringsW();
        for (const wchar_t* p = env; *p;)
        {
            std::wstring entry(p);
            p += entry.size() + 1;
            std::wstring name = entry.substr(0, entry.find(L'='));
            if (name.empty()) { block += entry; block.push_back(L'\0'); continue; } // "=C:=..." drive entries
            std::wstring upper = name;
            for (auto& c : upper) c = static_cast<wchar_t>(towupper(c));
            if (upper.rfind(L"KAARNE_", 0) == 0 || upper == L"PORT" || upper == L"CLAUDE_PROJECT_DIR") continue;
            block += entry;
            block.push_back(L'\0');
        }
        FreeEnvironmentStringsW(env);
        block += L"KAARNE_HOME=" + home;
        block.push_back(L'\0');
        if (no_relay)
        {
            block += L"KAARNE_DETACH_RELAY=0"; // the pre-fix behaviour: breakaway refused -> stay in the job
            block.push_back(L'\0');
        }
        block += L"KAARNE_HTTP_PORT=" + port;
        block.push_back(L'\0');
        block.push_back(L'\0');
        return block;
    }

    std::string http_get(int port, const char* path)
    {
        WSADATA wsa;
        if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return {};
        std::string out;
        SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(static_cast<u_short>(port));
        inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
        DWORD timeout_ms = 3000;
        setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout_ms), sizeof(timeout_ms));
        if (connect(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0)
        {
            std::string req = std::string("GET ") + path + " HTTP/1.0\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n";
            send(s, req.data(), static_cast<int>(req.size()), 0);
            char buf[4096];
            int got;
            while ((got = recv(s, buf, sizeof(buf), 0)) > 0) out.append(buf, static_cast<size_t>(got));
        }
        closesocket(s);
        WSACleanup();
        auto body = out.find("\r\n\r\n");
        return body == std::string::npos ? std::string() : out.substr(body + 4);
    }

    // Extracts the string/number after `"key":` crudely -- enough for the flat fields printed on the RESULT line.
    std::string json_field(const std::string& json, const std::string& key)
    {
        auto at = json.find("\"" + key + "\":");
        if (at == std::string::npos) return "absent";
        at += key.size() + 3;
        auto end = json.find_first_of(",}", at);
        std::string v = json.substr(at, end - at);
        if (!v.empty() && v.front() == '"') v = v.substr(1, v.size() >= 2 ? v.size() - 2 : 0);
        return v;
    }
} // namespace

int main(int argc, char** argv)
{
    if (argc < 4)
    {
        std::fprintf(stderr, "usage: %s <kaarne.exe> <scratch-home> <port> [--breakaway-ok] [--keep]\n", argv[0]);
        return 2;
    }
    const std::string daemon_exe = argv[1];
    const std::string home = argv[2];
    const int port = std::atoi(argv[3]);
    bool breakaway_ok = false, keep = false, no_relay = false;
    for (int i = 4; i < argc; ++i)
    {
        if (std::string(argv[i]) == "--breakaway-ok") breakaway_ok = true;
        else if (std::string(argv[i]) == "--keep") keep = true;
        else if (std::string(argv[i]) == "--no-relay") no_relay = true;
    }
    if (port <= 0 || port == 8779)
    {
        std::fprintf(stderr, "refusing port %d (must be a literal non-production port)\n", port);
        return 2;
    }
    const DWORD attrs = GetFileAttributesW(widen(home).c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES || !(attrs & FILE_ATTRIBUTE_DIRECTORY))
    {
        std::fprintf(stderr, "scratch home %s is not an existing directory\n", home.c_str());
        return 2;
    }

    HANDLE job = CreateJobObjectW(nullptr, nullptr);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE | (breakaway_ok ? JOB_OBJECT_LIMIT_BREAKAWAY_OK : 0);
    if (!SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof(limits)))
    {
        std::fprintf(stderr, "SetInformationJobObject failed %lu\n", GetLastError());
        return 3;
    }
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION readback{};
    QueryInformationJobObject(job, JobObjectExtendedLimitInformation, &readback, sizeof(readback), nullptr);
    char limit_text[32];
    std::snprintf(limit_text, sizeof(limit_text), "0x%lx", static_cast<unsigned long>(readback.BasicLimitInformation.LimitFlags));
    std::printf("job: KILL_ON_JOB_CLOSE limits=%s breakawayOk=%d\n", limit_text, breakaway_ok ? 1 : 0);

    SECURITY_ATTRIBUTES inh{sizeof(inh), nullptr, TRUE};
    HANDLE out_read = nullptr, out_write = nullptr;
    CreatePipe(&out_read, &out_write, &inh, 0);
    SetHandleInformation(out_read, HANDLE_FLAG_INHERIT, 0);
    HANDLE nul = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &inh, OPEN_EXISTING, 0, nullptr);

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = nul;
    si.hStdOutput = out_write;
    si.hStdError = out_write;
    std::wstring cmd = L"\"" + widen(daemon_exe) + L"\" --detach --port " + std::to_wstring(port);
    std::wstring env = env_block(widen(home), std::to_wstring(port), no_relay);
    PROCESS_INFORMATION pi{};
    // CREATE_NO_WINDOW keeps a visible console out of the way; no CREATE_BREAKAWAY_FROM_JOB: this is the app's launch.
    if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE, CREATE_SUSPENDED | CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT,
            env.data(), nullptr, &si, &pi))
    {
        std::fprintf(stderr, "CreateProcess launcher failed %lu\n", GetLastError());
        return 3;
    }
    CloseHandle(out_write);
    CloseHandle(nul);
    if (!AssignProcessToJobObject(job, pi.hProcess))
    {
        std::fprintf(stderr, "AssignProcessToJobObject failed %lu\n", GetLastError());
        TerminateProcess(pi.hProcess, 1);
        return 3;
    }
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);
    std::printf("launcher: pid=%lu (in the job)\n", pi.dwProcessId);

    std::string launcher_out;
    {
        char buf[4096];
        DWORD got = 0;
        while (ReadFile(out_read, buf, sizeof(buf), &got, nullptr) && got > 0) launcher_out.append(buf, got);
    }
    WaitForSingleObject(pi.hProcess, 60000);
    DWORD launcher_exit = 0;
    GetExitCodeProcess(pi.hProcess, &launcher_exit);
    CloseHandle(pi.hProcess);
    std::printf("launcher exit=%lu, output:\n%s\n", launcher_exit, launcher_out.c_str());

    unsigned long daemon_pid = 0;
    {
        const std::string marker = "detached: pid=";
        auto at = launcher_out.find(marker);
        if (at != std::string::npos) daemon_pid = std::strtoul(launcher_out.c_str() + at + marker.size(), nullptr, 10);
    }
    const bool stayed_in_job_warning = launcher_out.find("does not allow breakaway") != std::string::npos;
    if (daemon_pid == 0)
    {
        std::printf("RESULT error=no-daemon-pid launcherExit=%lu\n", launcher_exit);
        CloseHandle(job);
        return 4;
    }

    HANDLE daemon = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_TERMINATE, FALSE, daemon_pid);
    if (!daemon)
    {
        std::printf("RESULT error=cannot-open-daemon pid=%lu\n", daemon_pid);
        CloseHandle(job);
        return 4;
    }
    BOOL in_job = FALSE;
    IsProcessInJob(daemon, job, &in_job);
    const std::string version = http_get(port, "/api/version");
    std::printf("GET /api/version -> %s\n", version.empty() ? "(no answer)" : version.c_str());
    const std::string job_json = [&] {
        auto at = version.find("\"job\":");
        return at == std::string::npos ? std::string() : version.substr(at);
    }();
    const std::string detach_mode = json_field(job_json, "detachMode");
    const std::string breakaway = json_field(job_json, "breakaway");
    const bool alive_before = WaitForSingleObject(daemon, 0) == WAIT_TIMEOUT;

    std::printf("closing the job now (KILL_ON_JOB_CLOSE)...\n");
    CloseHandle(job);
    const DWORD waited = WaitForSingleObject(daemon, 8000);
    const bool survived = alive_before && waited == WAIT_TIMEOUT;

    std::printf(
        "RESULT breakawayOk=%d limits=%s launcherExit=%lu launcherNotedJobRefusal=%d daemonPid=%lu daemonInJob=%d aliveBeforeClose=%d "
        "survivedJobClose=%d reportedBreakaway=%s reportedDetachMode=%s\n",
        breakaway_ok ? 1 : 0, limit_text, launcher_exit, stayed_in_job_warning ? 1 : 0, daemon_pid, in_job ? 1 : 0, alive_before ? 1 : 0,
        survived ? 1 : 0, breakaway.c_str(), detach_mode.c_str());

    if (survived && !keep)
    {
        TerminateProcess(daemon, 1); // the PID this harness spawned, via the handle it opened -- nothing by name
        WaitForSingleObject(daemon, 5000);
        std::printf("cleanup: terminated daemon pid %lu\n", daemon_pid);
    }
    CloseHandle(daemon);
    return survived ? 0 : 1;
}
