# src/kaarne/Platform -- the one place the operating system is allowed to show

**The rule:** no `_WIN32`, no `#include <windows.h>` (or any other OS header the lint knows about)
and no Win32 identifier (`HANDLE`, `DWORD`, `CreateProcessW`, `GetLastError`, `WSA*`, ...) outside
`src/kaarne/Platform/**`. A lint in the maintainers' test suite enforces it over `src/`; its allowlist of the
files that still break it can only shrink.

**Layout:** one backend file per OS per interface.

    Platform/Paths.hpp            the interface (OS-agnostic signatures, plain std types)
    Platform/PathRules.cpp        portable parts (the ASCII fold rule, the list joiner)
    Platform/win32/Paths.cpp      Windows backend
    Platform/posix/Paths.cpp      POSIX backend (Linux today; a darwin/ or linux/ dir can be added later
                                  without touching any caller)
    Platform/Time.hpp             the same split for time (win32/Time.cpp, posix/Time.cpp)
    Platform/Process.hpp          CommandSpec: a child process as an argv (W1-C1); CommandLine.cpp is the
                                  portable, pure renderer (Windows command line + POSIX argv, golden-tested
                                  on every OS), win32/Process.cpp and posix/Process.cpp pick the native
                                  form. COMMANDSPEC.md lists every spawn site, migrated or not.
    Platform/ChildProcess.hpp     one spawned child: argv spawn on a long-lived spawner
                                  thread, pipes, a poll() reader, a deadline-bounded stdin writer, exit
                                  observed without reaping, containment = a cgroup v2 leaf when this process
                                  has a delegated cgroup, else the process group + PR_SET_PDEATHSIG (PLAT-Q4 =
                                  C). posix/ChildProcess.cpp only: on Windows AgentProcess still carries its
                                  own CreateProcessW/job-object arm (an honest gap; nothing calls it there).
                                  Escapees on the process-group fallback: a double-fork +
                                  setsid descendant whose intermediate parent already exited is outside the
                                  pgid, the ppid walk and PDEATHSIG, but it IS found by an env-tag sweep --
                                  every child's environment carries a unique KAARNE_CONTAINMENT_<pid>_<token
                                  hex>_<n>=1, and contained_processes() also lists each process started at
                                  or after the child whose /proc/<pid>/environ holds it ((pid, token) proven
                                  across the read; never by image name). Still NOT reached on the pgid path
                                  (pinned and documented in ChildProcess.hpp; only the cgroup v2 leaf
                                  catches them): a descendant that scrubbed its environment before an exec
                                  (`env -i ...`), and one whose environ this user may not read (setuid
                                  image). The tag is an inherited environment entry, so a detached process
                                  an agent launches carries it too and is listed as contained -- the same
                                  semantics as cgroup-leaf membership. Exit status: a normal exit reports
                                  {code = N, signal = 0}; a death by signal N reports {code = 128 + N,
                                  signal = N} (SIGTERM 143, SIGKILL 137); `code` alone cannot tell a signal
                                  death from a plain `exit 143`, `signal` is the field to test. Windows has
                                  no signals: the Windows AgentProcess arm reports the process's own exit
                                  code (a process Kaarne kills reports the TerminateProcess code, 1).
    Platform/ProcessTable.hpp     the process table + identity (W2): (pid, start token), the token OPAQUE per
                                  OS (Q6 = A, no migration), and signal_process -- the one identity-proven
                                  kill (Linux: pidfd_open + token re-check + pidfd_send_signal).
                                  posix/ProcessTable.cpp reads /proc; win32/ProcessTable.cpp holds the Toolhelp
                                  / OpenProcess sequences the six identity/kill copies used (W2-b moved them
                                  here unchanged: AgentSessionStore, BuildJobStore, BuildJobRegistry, Worktree,
                                  DaemonControl's record identity, ToolsBuild). ProcessHandle pins one process
                                  for a stop by a recorded pid (Windows HANDLE / Linux pidfd).
    Platform/DynamicLibrary.hpp   load_library / library_symbol: the
                                  Postgres driver loads libpq at runtime (win32: LoadLibraryExW with
                                  LOAD_WITH_ALTERED_SEARCH_PATH for an absolute path; posix: dlopen). Never unloads.
    Platform/Daemon.hpp           the daemon lifecycle on POSIX:
                                  InstanceLock = flock(LOCK_EX|LOCK_NB) on a 0600 file in instance_lock_dir()
                                  ($XDG_RUNTIME_DIR/kaarne, else <tmp>/kaarne-run-<uid>; 0700, owner-checked, never
                                  a symlink) holding the owner's identity text, believed only while locked;
                                  probe_instance_lock reads it without ever owning it. spawn_daemon = fork, setsid,
                                  fork: stdin /dev/null, stdout+stderr appended to a log, every other fd closed,
                                  signal mask/dispositions reset, KAARNE_CONTAINMENT_* dropped from the environment
                                  (the CREATE_BREAKAWAY_FROM_JOB counterpart: a `kaarne --detach` an agent runs is
                                  NOT swept with that agent's job), exec errors reported back. DaemonControl's
                                  POSIX arm (--detach, --stop = identity-proven SIGTERM, the port / model-host
                                  singleton) is built on it; win32/Daemon.cpp is an honest no-op -- Windows keeps
                                  its named mutex / named event / CreateProcessW arm in DaemonControl.
    Platform/Environment.hpp      the environment a child inherits: the ONE startup snapshot (names +
                                  values; values in-process only, never logged), name semantics (Windows ASCII case fold,
                                  POSIX exact) and child allow-list construction (env_removals for a governed prefix; the
                                  policy is the caller's data). win32/Environment.cpp owns the Windows snapshot that
                                  Orchestrator::EnvironmentSnapshot forwards to (no second live read);
                                  posix/Environment.cpp reads Platform::inherited_environment()'s snapshot.
    Platform/SystemInfo.hpp       machine facts for the model host: RAM total/available
                                  (win32: GlobalMemoryStatusEx; posix: /proc/meminfo), host name, the logical
                                  CPU count and the strict nvidia-smi CSV parser (portable SystemInfo.cpp). The
                                  nvidia-smi RUN lives in ModelHost/DeviceSampler.cpp (Platform sits below the
                                  process spawner); no GPU / no nvidia-smi is nullopt, never an error.
    Platform/TreeWalk.hpp         the folder census' disk-usage walk: logical bytes,
                                  file count and newest mtime under a directory, never entering a reparse point
                                  (win32: FindFirstFileEx basic + large fetch over `\\?\` paths; posix:
                                  std::filesystem, symlinks not followed), and one path's own attributes.

CMake (the `Platform` block next to `kaarne_discovery`) compiles `win32/*.cpp` when `WIN32`, otherwise
`posix/*.cpp`. The portable `*.cpp` files directly under `Platform/` are always compiled.

The process-STOP policy (which images are never stopped, per OS) is portable code outside this directory:
`src/kaarne/Orchestrator/StopPolicy.{hpp,cpp}`.

**What belongs here:** mechanisms only -- "how do I read my own exe path", "how do I create a file only
the owner can read". **Policy stays portable**, outside this directory: which paths matter, which image
names are protected, what to do when a secret file is too open.

**Honest no-ops are allowed.** A backend that has no equivalent (e.g. owner-only ACLs on Windows, where
the profile ACL already does the job) documents that in its own file and does nothing; it never fakes a
result. Interfaces stay OS-agnostic: no `HANDLE`, no `pid_t`, no `wchar_t` in a header here.

macOS is not a target; nothing here forbids adding `darwin/` later.
