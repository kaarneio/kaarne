#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later
# kaarne-guard-kill.py -- the analysis core of the kill-guard PreToolUse hook.
#
# WHY THIS EXISTS: a process kill by an agent can take down things it did
# not own --
#   * `taskkill /IM` on the daemon image /F kills every
#     daemon process machine-wide, production included;
#   * A pid-reuse tree kill can take a user's
#     Firefox;
#   * `taskkill //PID <pid>
#     //F` of WindowsTerminal.exe, "identified" by a window title: Windows
#     Terminal hosts EVERY console window of the user; the desktop shell goes
#     down with it.
# Prose rules ("only a PID you captured at spawn") do not hold. This makes
# the rule mechanical at the PreToolUse layer, like kaarne-guard-git.sh.
#
# ONE SOURCE OF TRUTH: kaarne-guard-kill.sh (Git Bash -- what Claude Code runs
# a shell-form hook through) and kaarne-guard-kill.ps1 (a hook group with
# "shell": "powershell") are thin wrappers that prefilter and then run THIS
# file, so the parser/policy cannot drift between them. Without python both
# wrappers deny any command that looks like a kill (ownership cannot be
# verified) -- see their headers.
#
# CONTRACT: stdin = the PreToolUse JSON ({"tool_name", "tool_input":
# {"command"}}). Exit 2 + reason on stderr = DENY; exit 0 = allow. Optional
# `--msys-map <file>`: lines "<msys pid> <windows pid>" that the .sh wrapper
# resolved from /proc/<n>/winpid. Git Bash's builtin `kill` takes MSYS pids
# only (`kill <windows pid>` -> "No such process");
# /usr/bin/kill -W/-f takes Windows pids.
#
# POLICY, for every kill found in the command (taskkill, tskill, Stop-Process/
# spps, kill, pkill, killall, pskill, wmic process ... delete|terminate,
# Get-Process ... | Stop-Process, .Kill(), Win32_Process Terminate/Remove):
#   DENY  a name/filter/window-title selected kill (/IM, /FI, -Name, pkill,
#         killall, tskill/pskill <name>, Get-Process <name> | Stop-Process,
#         wmic without ProcessId=) -- the rule is PID-only;
#   DENY  `/T` (tree) without a PID; a remote kill (/S, \\host, /node:);
#   DENY  a taskkill/PowerShell/xargs target that is not a literal PID ($var,
#         %VAR%, $(...), piped) -- it cannot be checked before it runs;
#   DENY  a PID that is an ancestor of this hook: your own claude.exe, the
#         kaarne daemon that launched it, the terminal hosting it;
#   DENY  a PID whose image is a host/desktop/system process (TIER1 below);
#   DENY  a PID whose image is a shared name (SHARED below: claude, cmd,
#         powershell, kaarne, kaarne_tests, ping, node, ...) UNLESS its parent
#         chain -- creation-time checked, so a stale or reused parent pid
#         never counts -- reaches this session's own claude.exe;
#         ... OR the OWN-ORPHAN PROOF holds (a stop of the node child of its own
#         `(node --test ... > log) &` would otherwise be refused -- the tool's
#         per-call bash exits, the subshell's parent pid is dead, the chain never reaches claude.exe): see Context.orphan_refusal -- image in ORPHAN_PROOF_IMAGES, started AFTER this
#         session's claude.exe, a live chain that reaches no other claude.exe / kaarne daemon / agent host, and a
#         current directory (PEB) inside this session's own linked worktree. Still refused: any process outside that
#         (another directory, an older or reused pid, a daemon build job, claude/kaarne/agent-host/cmd/powershell
#         images, anything whose identity cannot be read), and every kill by name, tree or variable. The kill itself
#         stays by one literal pid.
#   DENY  from an agent session (AGENT_SESSION_ID set) a `node --test` without both
#         bounds -- one explicit test file, `--test-timeout` <= 600000, `--max-old-space-size` <= 4096 -- also behind
#         `timeout`, `env`, a subshell `( ... )`, `bash -c`; the message names `build action=webtest`. A human's
#         shell (no agent session id) is untouched. Residual: `npm test`, `node --run`, `npx`, a script that calls
#         node, and a command word filled at run time are not seen.
#   ALLOW everything else: a PID of any other image, a PID that is not
#         running, bash `kill $!` / `kill %1` job control (MSYS pids of this
#         shell's own jobs).
# Session root = the nearest claude.exe ancestor of THIS process (a hook runs
# as claude.exe -> bash -> python): no daemon round trip or token, works with
# the daemon down and for sessions kaarne did not launch.
# KAARNE_GUARD_KILL_SESSION_PID overrides it (test seam; a hook's environment
# is claude.exe's own, which a Bash command cannot change); KAARNE_GUARD_KILL_WORKTREE likewise names the session's
# worktree for the own-orphan proof (default: the cwd of that claude.exe, walked up to the nearest `.git` FILE).
#
# GATE-LOCK RULE: a script that runs `rm -rf <build root>/.gate-lock`
# (say, after its own `gate take` failed) removes a lock that may be HELD by a
# daemon full-gate job in its exclusive phase, which is then voided.
# DENY any rm/rmdir/unlink/rd/del/erase/
# Remove-Item/mv/move/ren/`find -delete` whose target is the machine-wide gate
# lock directory (KAARNE_GATE_LOCK_DIR > config.json gate_lock_dir > <build
# root>/.gate-lock, the build root being KAARNE_BUILD_ROOT > config.json
# build_root > the default under the home directory -- the daemon's own rule,
# RootsConfig.cpp resolve_gate_lock_dir, see gate_lock_sources), its `.queue` sibling,
# anything inside, an ancestor of it, or a glob that matches it -- for every
# caller, no role exemption. No path and no folder name is built in.
# The sanctioned release is `kaarne.exe gate release
# --owner "<who>"` (owner.txt-checked); the daemon's own removal
# is in-process C++ (std::filesystem), never a hook-visible command. See
# analyze_gate_removal.
#
# A `find`
# whose starting point is at/above the lock (or the lock itself) is judged FAIL
# CLOSED: it is a removal unless EVERY -exec/-execdir/-ok/-okdir in its whole
# expression runs an allowlisted read-only command (FIND_HARMLESS_COMMANDS: ls
# cat grep stat du echo wc head tail file test [ printf sha256sum md5sum, bare
# or /bin, /usr/bin) and `-delete` appears nowhere. Launchers in front of the
# exec command (env VAR=val, timeout DUR, nice -n N, sudo -u U, command, exec,
# time, nohup, xargs) are unwrapped with their own option tables and the real
# command is judged; an option the tables do not know, `{}` as the command, a
# shell/interpreter (`sh -c`, bash script, python, perl, powershell -enc), git,
# robocopy or any other executable is a removal. Every -exec occurrence is
# judged on its own. In bash the gate pass lexes with backslash escapes
# (lex(bash_escapes=True)): `-exec ls {} \; -delete`, `\( ... \) -delete` and
# `\<newline>` continuations stay ONE command; an -exec left unterminated by a
# dialect that splits at `\;` borrows the following commands' words. Also:
# find's leading -H/-L/-P/-O/-D options are skipped before the starting points,
# and no starting point means `.` (cwd-resolved). The same launcher unwrapping
# guards the plain verbs (`sudo -u root rm`, `env X=1 rm`, `nice -n 5 rm`,
# `xargs -n1 rm <lock>` -- the path is a literal argument). In bash a
# backslash-escaped name (`.gate\-lock`, `r\m`) is read both ways (escape
# removed / literal Windows separator), so both spellings are denied.
#
# SCOPE: this catches honest mistakes, not deliberate obfuscation -- a kill
# inside a script file, a `python -c` subprocess call, or text decoded at run
# time (other than powershell -EncodedCommand, which IS decoded) is not seen.
# `ionice` is a launcher (`ionice -c3 rm <lock>`); `find`
# -fprint/-fprint0/-fprintf/-fls are judged by their FILE argument (a file inside
# the lock is a write into it; any other FILE is an ordinary listing); and a
# removal fed by a pipe (`xargs [opts] rm|mv|...`, or any PowerShell pipe stage
# into Remove-Item) is denied when an EARLIER stage of the same pipeline names
# the lock, an ancestor of it (`find <build root> ... | xargs rm`) or a glob
# onto it (`ls -d <build root>/.g* | xargs rm -rf`). A pipeline whose earlier
# stages name only paths below the lock's parent (a session's own build dir)
# or no path at all is unaffected.
# RESIDUAL gate-lock bypasses (documented, deliberately not chased): a path that
# arrives on a pipe from a file or a variable (`cat list.txt | xargs rm`), a
# pipe-fed `xargs sh -c`/`while read` loop, a subshell stage; a removal inside a script file or a `python -c`/`perl -e`
# run directly (not under find -exec); a removal of a whole drive root, or of an
# ancestor above the build root reached only by `cd`/`..` (the .sh/.ps1 prefilter
# never starts python); the build root through its own variable
# (`find $KAARNE_BUILD_ROOT | xargs rm`: only a literal lock name is seen behind a
# variable); an ancestor of the lock while config.json cannot be read;
# writes INTO the lock that are not removals (`> .gate-lock/owner.txt`); a launcher's unknown value-taking option at top level (it is
# skipped as a flag, so its value is taken for the command).
import base64
import fnmatch
import functools
import json
import os
import re
import sys

def brand_env(name, default=""):
    """C2b: who the caller is, which daemon it reports to and the test seams come from KAARNE_<name>
    only."""
    return os.environ.get("KAARNE_" + name, default)


def protective_env(name, default=""):
    """A source of what this guard PROTECTS (the gate lock, the production daemon's port): KAARNE_<name> only (N9: the
    old spelling is no longer a source). Never used for identity, authority or addressing."""
    return os.environ.get("KAARNE_" + name, default)


def user_profile():
    return os.environ.get("USERPROFILE", "") or os.path.expanduser("~")


def brand_homes():
    """The home directory whose records protect something: the one the
    environment names, else the default home (N9: the new name only)."""
    home = protective_env("HOME")
    if home:
        return [home]
    profile = user_profile()
    return [os.path.join(profile, ".kaarne")] if profile else []


LESSONS = ("Past cases behind this rule: killing WindowsTerminal.exe took the whole desktop down; taskkill /IM "
           "killed 8 daemon processes including production; a tree kill closed a user's Firefox.")

# Never a kill target, owned or not (lower-case image names).
TIER1 = {
    # console hosts -- one WindowsTerminal.exe hosts every console window of the user
    "windowsterminal.exe", "openconsole.exe", "conhost.exe", "wt.exe",
    # a user's desktop
    "kaarne-desktop.exe", "msedgewebview2.exe", "explorer.exe",
    # browsers / IDEs (the ProcessSupervisor.cpp is_hard_blocked_image floor, plus a few)
    "firefox.exe", "chrome.exe", "msedge.exe", "brave.exe", "opera.exe", "iexplore.exe",
    "clion64.exe", "clion.exe", "devenv.exe", "code.exe", "rider64.exe", "idea64.exe",
    # the shared compiler cache server (standing rule: never stop it)
    "sccache.exe",
    # Windows session/system processes
    "system", "[system process]", "registry", "smss.exe", "csrss.exe", "wininit.exe", "winlogon.exe",
    "services.exe", "lsass.exe", "svchost.exe", "dwm.exe", "sihost.exe", "fontdrvhost.exe", "ctfmon.exe",
    "taskhostw.exe", "runtimebroker.exe", "startmenuexperiencehost.exe", "shellexperiencehost.exe",
    "searchhost.exe", "textinputhost.exe",
}

# Image names many sessions and users run at once -- only a PROVEN
# descendant of this session's own claude.exe may be killed.
SHARED = {
    "claude.exe", "kaarne.exe", "kaarned.exe", "kaarne_tests.exe", "kaarne-interrupt-helper.exe",
    # One kaarne-agent-host.exe per agent session; a worker may
    # kill only a host it provably spawned -- in practice never. A host still running a deploy-renamed image
    # (kaarne-agent-host.exe.old-<ts>) counts too: see is_shared_image.
    "kaarne-agent-host.exe",
    "kaarne-fake-claude-harness.exe", "cmd.exe", "powershell.exe", "pwsh.exe", "bash.exe", "sh.exe",
    "mintty.exe", "node.exe", "python.exe", "pythonw.exe", "py.exe", "git.exe", "ping.exe", "ninja.exe",
    "cmake.exe", "cl.exe", "link.exe", "timeout.exe", "ssh.exe",
}

HOST_OLD_IMAGE_PREFIX = ("kaarne-agent-host.exe.old-",)

# OWN-ORPHAN PROOF (Context.orphan_refusal): the shared images a session's own Bash call leaves behind and may stop by
# pid when its parent chain is gone. Deliberately NOT here: claude, kaarne (the daemon), an agent host, cmd,
# powershell/pwsh, mintty -- those stay ancestry-only.
ORPHAN_PROOF_IMAGES = {
    "node.exe", "python.exe", "pythonw.exe", "py.exe", "git.exe", "ninja.exe", "cmake.exe", "cl.exe", "link.exe",
    "ping.exe", "timeout.exe", "ssh.exe", "bash.exe", "sh.exe", "kaarne_tests.exe",
}
# A live ancestor with one of these images means the process belongs to ANOTHER session or to the daemon.
DAEMON_IMAGES = {"claude.exe", "kaarne.exe", "kaarned.exe", "kaarne-agent-host.exe"}


def is_shared_image(exe):
    return exe in SHARED or exe.startswith(HOST_OLD_IMAGE_PREFIX)


# Anything that could hide a kill. `powershell`/`pwsh` are here because an
# -EncodedCommand payload is base64 and would otherwise never match.
KILL_WORD_RE = re.compile(
    r"kill|stop-process|spps|wmic|terminate|remove-ciminstance|remove-wmiobject|rwmi|powershell|pwsh"
    r"|--stop|--restart|--detach",
    re.IGNORECASE)

# `timeout` as a command word. Not a kill and never a deny --
# the analyzer only ADVISES on it (see ADVICE below); the wrappers route such an input here for that alone.
TIMEOUT_WORD_RE = re.compile(r"(?<![\w.-])timeout\s", re.IGNORECASE)

# `node` and `--test` in one text. Like `timeout`, never a kill -- see analyze_node_test.
NODE_TEST_RE = re.compile(r"node(?:\.exe)?\b.*--test", re.IGNORECASE | re.DOTALL)

# Anything that could name the gate lock by its words or by a hidden-name glob
# (`.g*`). A cheap pre-test only -- gate_shaped adds the configured directories,
# the exact match is analyze_gate_removal.
GATE_WORD_RE = re.compile(r"gate|\.[a-z]*[*?\[]", re.IGNORECASE)

# `kaarne.exe --stop|--restart|--detach`
# is a daemon STOP (or a daemon start on a port) -- for example a
# scratch script's `kaarne.exe --stop --port $PORT` with PORT=8779 inherited
# from the daemon. From an agent session these flags need `--port <N>` with N
# a literal number that is not a production port.
DAEMON_EXES = {"kaarne", "kaarned"}
DAEMON_CONTROL_FLAGS = {"--stop", "--restart", "--detach", "--detached-child"}
FALLBACK_PRODUCTION_PORT = 8779  # only when no live source names the production port

PREFIX_LAUNCHERS = {"sudo", "exec", "command", "builtin", "nohup", "env", "time", "nice", "stdbuf", "setsid",
                    "winpty", "watch", "call", "busybox", "runas", "psexec", "psexec64"}
SHELLS_BASH = {"bash", "sh", "zsh", "dash", "wsl"}
SHELLS_PS = {"powershell", "pwsh"}
KILL_COMMANDS = {"taskkill", "tskill", "kill", "stop-process", "spps", "pkill", "killall", "pskill", "pskill64",
                 "wmic"}


# ADVICE: in Git Bash,
# when `timeout <n> <program>` fires, or `kill` signals a native Windows program (`kill <pid>`, `kill $!`, `kill %1`,
# `xargs kill`), the MSYS runtime ends that program AND every process whose parent-pid NUMBER leads to it, without
# comparing creation times -- so a process whose real parent exited long ago and whose parent pid number was handed
# out again (for example the detached daemon, exit 143) can be swept up. Such a command is the session's own and is
# ALLOWED; the hook adds this advice to the model's context (a PreToolUse `additionalContext` on stdout, exit 0, no
# permissionDecision -- the normal permission flow is untouched). A denied command gets its deny reason only.
ADVICE_TEXT = {
    "timeout": (
        "kaarne-guard-kill: ADVICE [timeout-wrapper] This command runs under the Git Bash `timeout` wrapper. When it "
        "fires, Git Bash ends the program together with every process whose parent-pid number leads to it, and a "
        "stale parent pid can place an unrelated process (the live kaarne daemon included) in that tree. Bound a "
        "native program with its own time limit instead -- `node --test --test-timeout=<ms>`, the harness's "
        "`timeoutMs`, `curl --max-time <s>` -- or run it as a build job (build action=test|webtest). This is "
        "required for anything that starts a browser or a daemon, and it holds inside a script you write too."
    ),
    "kill": (
        "kaarne-guard-kill: ADVICE [single-pid-stop] Git Bash `kill` (also `kill $!`, `kill %1`, `xargs kill`) on a "
        "native Windows program ends that program together with every process whose parent-pid number leads to it. "
        "Stop a native process you spawned by its one Windows pid, with no tree: read it with "
        "`cat /proc/<msys pid>/winpid`, then run `taskkill //PID <that number> //F` without //T. `kill` stays right "
        "for an MSYS program (sleep, a bash subshell). This holds inside a script you write too."
    ),
}


def advice_output(kinds):
    """The PreToolUse stdout for an allowed command that earned advice: one JSON object, ASCII only (the .ps1
    wrapper passes it through Windows PowerShell 5.1)."""
    text = " ".join(ADVICE_TEXT[k] for k in ("timeout", "kill") if k in kinds)
    return json.dumps({"hookSpecificOutput": {"hookEventName": "PreToolUse", "additionalContext": text}},
                      ensure_ascii=True)


class Deny(Exception):
    def __init__(self, rule, detail):
        super().__init__(rule)
        self.rule = rule
        self.detail = detail


# --------------------------------------------------------------------------
# Process table: one toolhelp snapshot (pid, parent pid, image name for every
# process), creation times on demand. Windows only; elsewhere `available` is
# False and a literal-PID kill is denied as unverifiable.
# --------------------------------------------------------------------------
class ProcessTable:
    def __init__(self):
        self.procs = {}  # pid -> (ppid, lower-case exe name)
        self._ctimes = {}
        self._cwds = {}
        self.available = False
        if os.name != "nt":
            return
        import ctypes
        import ctypes.wintypes as w
        self._ctypes = ctypes
        self._w = w
        k32 = ctypes.WinDLL("kernel32", use_last_error=True)
        self._k32 = k32

        class PROCESSENTRY32W(ctypes.Structure):
            _fields_ = [("dwSize", w.DWORD), ("cntUsage", w.DWORD), ("th32ProcessID", w.DWORD),
                        ("th32DefaultHeapID", ctypes.c_size_t), ("th32ModuleID", w.DWORD),
                        ("cntThreads", w.DWORD), ("th32ParentProcessID", w.DWORD),
                        ("pcPriClassBase", ctypes.c_long), ("dwFlags", w.DWORD),
                        ("szExeFile", ctypes.c_wchar * 260)]

        k32.CreateToolhelp32Snapshot.restype = w.HANDLE
        k32.CreateToolhelp32Snapshot.argtypes = [w.DWORD, w.DWORD]
        k32.Process32FirstW.argtypes = [w.HANDLE, ctypes.POINTER(PROCESSENTRY32W)]
        k32.Process32NextW.argtypes = [w.HANDLE, ctypes.POINTER(PROCESSENTRY32W)]
        k32.CloseHandle.argtypes = [w.HANDLE]
        k32.OpenProcess.restype = w.HANDLE
        k32.OpenProcess.argtypes = [w.DWORD, w.BOOL, w.DWORD]
        k32.GetProcessTimes.argtypes = [w.HANDLE] + [ctypes.POINTER(w.FILETIME)] * 4
        snapshot = k32.CreateToolhelp32Snapshot(0x2, 0)  # TH32CS_SNAPPROCESS
        if not snapshot or snapshot == ctypes.c_void_p(-1).value:
            return
        entry = PROCESSENTRY32W()
        entry.dwSize = ctypes.sizeof(PROCESSENTRY32W)
        ok = k32.Process32FirstW(snapshot, ctypes.byref(entry))
        while ok:
            self.procs[int(entry.th32ProcessID)] = (int(entry.th32ParentProcessID), entry.szExeFile.lower())
            ok = k32.Process32NextW(snapshot, ctypes.byref(entry))
        k32.CloseHandle(snapshot)
        self.available = bool(self.procs)

    def exe(self, pid):
        entry = self.procs.get(pid)
        return entry[1] if entry else None

    def ctime(self, pid):
        if pid not in self._ctimes:
            value = None
            handle = self._k32.OpenProcess(0x1000, False, pid)  # PROCESS_QUERY_LIMITED_INFORMATION
            if handle:
                times = [self._w.FILETIME() for _ in range(4)]
                if self._k32.GetProcessTimes(handle, *[self._ctypes.byref(t) for t in times]):
                    value = (times[0].dwHighDateTime << 32) | times[0].dwLowDateTime
                self._k32.CloseHandle(handle)
            self._ctimes[pid] = value
        return self._ctimes[pid]

    def cwd(self, pid):
        """The current directory of `pid` (a Windows path string), read from its PEB, or None when it cannot be read
        -- a protected process, a 32-bit one, a pid that just exited. None is never a proof (an identity in doubt is
        a refusal). Offsets are the documented 64-bit RTL_USER_PROCESS_PARAMETERS layout (PEB+0x20 ->
        ProcessParameters, +0x38 -> CurrentDirectory.DosPath); a 32-bit python reads nothing."""
        if pid in self._cwds:
            return self._cwds[pid]
        value = None
        try:
            value = self._read_cwd(pid)
        except Exception:
            value = None
        self._cwds[pid] = value
        return value

    def _read_cwd(self, pid):
        if not self.available or self._ctypes.sizeof(self._ctypes.c_void_p) != 8:
            return None
        ctypes, w, k32 = self._ctypes, self._w, self._k32
        ntdll = ctypes.WinDLL("ntdll")
        ntdll.NtQueryInformationProcess.argtypes = [w.HANDLE, w.ULONG, ctypes.c_void_p, w.ULONG, ctypes.POINTER(w.ULONG)]
        k32.ReadProcessMemory.argtypes = [w.HANDLE, w.LPCVOID, w.LPVOID, ctypes.c_size_t, ctypes.POINTER(ctypes.c_size_t)]

        class PROCESS_BASIC_INFORMATION(ctypes.Structure):
            _fields_ = [("Reserved1", ctypes.c_void_p), ("PebBaseAddress", ctypes.c_void_p),
                        ("Reserved2", ctypes.c_void_p * 2), ("UniqueProcessId", ctypes.c_void_p),
                        ("Reserved3", ctypes.c_void_p)]

        def read(handle, address, size):
            buffer = ctypes.create_string_buffer(size)
            got = ctypes.c_size_t()
            if not k32.ReadProcessMemory(handle, ctypes.c_void_p(address), buffer, size, ctypes.byref(got)) \
                    or got.value != size:
                return None
            return buffer.raw

        handle = k32.OpenProcess(0x0410, False, pid)  # PROCESS_QUERY_INFORMATION | PROCESS_VM_READ
        if not handle:
            return None
        try:
            info = PROCESS_BASIC_INFORMATION()
            returned = w.ULONG()
            if ntdll.NtQueryInformationProcess(handle, 0, ctypes.byref(info), ctypes.sizeof(info),
                                               ctypes.byref(returned)) != 0 or not info.PebBaseAddress:
                return None
            params = read(handle, info.PebBaseAddress + 0x20, 8)
            if not params or not int.from_bytes(params, "little"):
                return None
            header = read(handle, int.from_bytes(params, "little") + 0x38, 16)  # a UNICODE_STRING
            if not header:
                return None
            length = int.from_bytes(header[0:2], "little")
            pointer = int.from_bytes(header[8:16], "little")
            if length == 0 or length > 65534 or length % 2 or not pointer:
                return None
            data = read(handle, pointer, length)
            return data.decode("utf-16-le") if data else None
        finally:
            k32.CloseHandle(handle)

    def ancestors(self, pid):
        """Live ancestors of `pid`, nearest first. Stops at the first parent
        that is gone, unreadable, or NEWER than its child: that parent pid is
        stale (the real parent exited, the number was reused), so nothing
        above it is really an ancestor."""
        chain = []
        current = pid
        for _ in range(64):
            entry = self.procs.get(current)
            if not entry:
                break
            parent = entry[0]
            if parent == 0 or parent == current or parent not in self.procs:
                break
            parent_ct = self.ctime(parent)
            child_ct = self.ctime(current)
            if parent_ct is None or child_ct is None or parent_ct > child_ct:
                break
            chain.append(parent)
            current = parent
        return chain


class Context:
    def __init__(self, msys_map, cwd=None):
        self.msys_map = msys_map
        self.gate_state = GateState(cwd)
        self._table = None
        self._self_chain = None
        self._root = None
        self._production_ports = None
        self._memo = {}
        self.advice = set()  # ADVICE_TEXT keys this command earned

    def production_ports(self):
        """The port(s) the production daemon serves, from what this hook's own
        environment (claude.exe's, inherited from the daemon that launched the
        session) says: the daemon URL's port, the daemon record
        <home>\\daemon-process.json in each of brand_homes(), and the HTTP
        port variable, each read by brand_env. 8779 only when none of them
        names one. Each is a protective source (protective_env)."""
        if self._production_ports is None:
            ports = set()
            match = re.match(r"^[a-z][a-z0-9+.\-]*://(?:\[[^\]]*\]|[^/:@]+):(\d{1,5})(?:/|$)",
                             protective_env("DAEMON_URL").strip(), re.IGNORECASE)
            if match:
                ports.add(int(match.group(1)))
            for home in brand_homes():
                try:
                    with open(os.path.join(home, "daemon-process.json"), "r", encoding="utf-8") as f:
                        port = json.load(f).get("port")
                    if isinstance(port, int) and 0 < port < 65536:
                        ports.add(port)
                except Exception:
                    pass  # no record (no daemon in this home) -- the other sources still count
            http_port = protective_env("HTTP_PORT").strip()
            if http_port.isdigit() and 0 < int(http_port) < 65536:
                ports.add(int(http_port))
            if not ports:
                ports.add(FALLBACK_PRODUCTION_PORT)
            self._production_ports = ports
        return self._production_ports

    def agent_session(self):
        """True for a kaarne agent session (the daemon sets AGENT_SESSION_ID in claude.exe's environment), false for a
        human's own shell -- BARE-NODE-TEST only ever refuses the former."""
        return bool(brand_env("AGENT_SESSION_ID").strip())

    @property
    def table(self):
        if self._table is None:
            self._table = ProcessTable()
        return self._table

    def self_chain(self):
        if self._self_chain is None:
            self._self_chain = [os.getpid()] + self.table.ancestors(os.getpid())
        return self._self_chain

    def session_root(self):
        if self._root is None:
            override = brand_env("GUARD_KILL_SESSION_PID")
            self._root = 0
            if override.isdigit():
                self._root = int(override)
            else:
                for pid in self.self_chain()[1:]:
                    if self.table.exe(pid) == "claude.exe":
                        self._root = pid
                        break
        return self._root or None

    def check_pid(self, pid, how):
        table = self.table
        if not table.available:
            raise Deny("process-table-unavailable",
                       f"{how} targets PID {pid} but the process table could not be read, so its image and owner "
                       "cannot be verified")
        exe = table.exe(pid)
        if exe is None:
            return  # not running -- nothing to kill
        if pid in self.self_chain():
            raise Deny("own-session-or-host",
                       f"{how} targets PID {pid} ({exe}), an ancestor of this very command -- your own claude.exe, "
                       "the kaarne daemon that launched it, or the terminal hosting it")
        if exe in TIER1:
            raise Deny("protected-image",
                       f"{how} targets PID {pid} whose image is {exe} -- a console host / desktop / browser / IDE / "
                       "system process is never a kill target, whoever started it (one WindowsTerminal.exe hosts "
                       "every console window of the user)")
        if is_shared_image(exe):
            root = self.session_root()
            if root is None or root not in table.ancestors(pid):
                refusal = self.orphan_refusal(pid, exe)
                if refusal is not None:
                    owner = f"this session's claude.exe (PID {root})" if root else "a claude.exe (none found above this hook)"
                    raise Deny("shared-image-not-yours",
                               f"{how} targets PID {pid} ({exe}), an image other sessions and the owner run too, and "
                               f"its parent chain does not reach {owner} -- it is not provably yours; the "
                               f"own-orphan proof (see below) also fails: {refusal}")

    def session_worktree(self):
        """The path components (lower-case) of this session's own linked worktree, or None. Source: the
        KAARNE_GUARD_KILL_WORKTREE seam (a hook's environment is claude.exe's own, which a Bash command cannot change),
        else the current directory of the session's claude.exe, walked up to the nearest directory that holds a `.git`
        FILE (a linked worktree; a primary checkout has a `.git` directory and a stray folder has none, and neither
        ever counts)."""
        if "worktree" not in self._memo:
            found = None
            start = brand_env("GUARD_KILL_WORKTREE").strip()
            if not start:
                root = self.session_root()
                start = (self.table.cwd(root) or "") if root else ""
            absolute, components = split_path(start) if start else (False, [])
            if absolute and components:
                head = start.replace("\\", "/").rstrip("/")
                for _ in range(len(components)):
                    if len(split_path(head)[1]) < 2:
                        break
                    if os.path.isfile(head + "/.git"):
                        found = split_path(head)[1]
                        break
                    if os.path.exists(head + "/.git"):
                        break  # a primary checkout: never a session worktree
                    head = head.rsplit("/", 1)[0]
            self._memo["worktree"] = found
        return self._memo["worktree"]

    def orphan_refusal(self, pid, exe):
        """The OWN-ORPHAN PROOF (incident 2026-11-19 10:05:50Z): a process this
        session's own Bash call started can lose its parent chain -- the tool's per-call bash exits, and a
        `( cmd > log ) &` subshell, `nohup`, `setsid` or `start` leaves the child with a dead or reused parent pid --
        so the ancestry proof above fails for the very process the agent must be able to stop. This is the second
        proof, for ONE pid at a time. ALL of it must hold, else the first failing step is returned (None = proven):
          1. the image is a tool a session's own run leaves behind (ORPHAN_PROOF_IMAGES: node, python, git, ninja,
             a test binary, bash/sh ... never claude, kaarne, an agent host, cmd or powershell);
          2. this session's claude.exe is known, and BOTH creation times are readable and the target started AFTER
             it (a pid number reused by an older process, or one started before this session, never qualifies);
          3. its LIVE parent chain (creation-time checked) reaches no other claude.exe and no kaarne daemon / agent
             host -- a process whose chain reaches the daemon is a build job and is ended with build action=cancel;
          4. its current directory (read from its PEB; unreadable = refused) is inside this session's own linked
             worktree (session_worktree) -- a worktree belongs to one session, so a process working there is that
             session's; a reused pid now owned by a process in another directory is refused.
        Not proven by this and still refused: any process whose cwd is elsewhere, an image outside the list, a pid
        whose identity cannot be read, and anything that started before this session. Residual: the owner, or another
        session that runs a listed tool with its cwd inside THIS worktree, and a pid that is reused between this
        hook's process snapshot and the kill itself, look the same."""
        if exe not in ORPHAN_PROOF_IMAGES:
            return f"{exe} is not an image a session's own tool run leaves behind (node, python, git, ninja, test binaries, bash/sh ...)"
        table = self.table
        root = self.session_root()
        if root is None:
            return "no claude.exe was found above this hook, so there is no session start time to compare with"
        root_started, pid_started = table.ctime(root), table.ctime(pid)
        if root_started is None or pid_started is None:
            return "a creation time could not be read, so the process identity is in doubt"
        if pid_started <= root_started:
            return "it started BEFORE this session did (a pid number reused by an older process)"
        worktree = self.session_worktree()
        if worktree is None:
            return "this session's own linked worktree could not be determined (no `.git` file at or above its claude.exe's cwd)"
        cwd = table.cwd(pid)
        if cwd is None:
            return "its current directory could not be read, so the process identity is in doubt"
        components = split_path(cwd)[1]
        if components[:len(worktree)] != worktree:
            return f"its current directory ({cwd}) is not inside this session's worktree ({'/'.join(worktree)})"
        for ancestor in table.ancestors(pid):
            ancestor_exe = table.exe(ancestor) or ""
            if ancestor != root and (ancestor_exe in DAEMON_IMAGES or ancestor_exe.startswith(HOST_OLD_IMAGE_PREFIX)):
                return (f"its parent chain reaches {ancestor_exe} (PID {ancestor}), which is another session or the "
                        "daemon (a build job is ended with build action=\"cancel\")")
        return None


# --------------------------------------------------------------------------
# Lexer: shell-ish words and separators, good enough for Bash, cmd and
# PowerShell command lines. Not a full parser -- it errs toward seeing MORE
# kills (a false-positive deny), never fewer.
# --------------------------------------------------------------------------
class Word:
    __slots__ = ("text", "quoted", "live")

    def __init__(self, text, quoted, live):
        self.text = text
        self.quoted = quoted
        # `text` minus its single-quoted parts: the only places a `$(...)` or
        # backtick substitution actually runs (single quotes are literal in
        # bash and PowerShell alike).
        self.live = live


class Command:
    __slots__ = ("words", "piped_in", "heredocs", "end")

    def __init__(self, words, piped_in, end=0):
        self.words = words
        self.piped_in = piped_in  # the previous command's words when joined by a single `|`
        self.heredocs = []
        self.end = end  # offset in the lexed text where this command ended


def lex(text, bash_escapes=False):
    """`bash_escapes` (the gate pass in bash dialect): an unquoted backslash escapes the next character
    as bash does -- `\\;`, `\\(`, `\\|`, `\\'`, `\\ ` stay inside the word (backslash kept, for the both-readings path
    check) instead of ending a command or opening a quote, and backslash-newline is a line continuation."""
    commands = []
    state = {"words": [], "buf": [], "live": [], "quoted": False, "active": False, "pipe": None}
    heredoc_delims = []
    i = 0
    n = len(text)

    def flush_word():
        if state["active"]:
            state["words"].append(Word("".join(state["buf"]), state["quoted"], "".join(state["live"])))
        state["buf"], state["live"], state["quoted"], state["active"] = [], [], False, False

    def end_command(pipe):
        flush_word()
        if state["words"]:
            commands.append(Command(state["words"], state["pipe"], i))
            state["pipe"] = state["words"] if pipe else None
        else:
            state["pipe"] = None
        state["words"] = []

    def add(chunk, quoted=False, literal=False):
        state["buf"].append(chunk)
        state["live"].append(" " if literal else chunk)
        state["active"] = True
        state["quoted"] = state["quoted"] or quoted

    while i < n:
        c = text[i]
        if bash_escapes and c == "\\":
            if text.startswith("\\\n", i) or text.startswith("\\\r\n", i):
                i += 2 if text[i + 1] == "\n" else 3
                continue
            add(text[i:i + 2])
            i += 2
            continue
        if c == "'":
            j = text.find("'", i + 1)
            j = n if j < 0 else j
            add(text[i + 1:j], True, literal=True)
            i = j + 1
            continue
        if c == '"':
            j = i + 1
            chunk = []
            while j < n and text[j] != '"':
                if text[j] in "\\`" and j + 1 < n and text[j + 1] in '"\\`$':
                    chunk.append(text[j + 1])
                    j += 2
                    continue
                chunk.append(text[j])
                j += 1
            add("".join(chunk), True)
            i = j + 1
            continue
        if c == "$" and text.startswith("${", i):
            j = text.find("}", i)
            j = n if j < 0 else j
            add(text[i:j + 1])
            i = j + 1
            continue
        if c in " \t\r":
            flush_word()
            i += 1
            continue
        if c == "\n":
            owner = len(commands)
            end_command(False)
            i += 1
            while heredoc_delims:  # heredoc bodies start on the next line
                delim = heredoc_delims.pop(0)
                body = []
                while i < n:
                    j = text.find("\n", i)
                    j = n if j < 0 else j
                    line = text[i:j]
                    i = j + 1
                    if line.strip() == delim:
                        break
                    body.append(line)
                if owner < len(commands):
                    commands[owner].heredocs.append("\n".join(body))
            continue
        if text.startswith("<<", i) and not text.startswith("<<<", i):
            flush_word()
            i += 2
            if i < n and text[i] == "-":
                i += 1
            while i < n and text[i] in " \t":
                i += 1
            m = re.match(r"""['"]?([A-Za-z0-9_.\-]+)['"]?""", text[i:])
            if m:
                heredoc_delims.append(m.group(1))
                i += m.end()
            continue
        if c in "<>" or (c == "&" and text.startswith("&>", i)):
            # A redirection: drop an fd-number prefix (`2>`) and the target word.
            if state["active"] and not state["quoted"] and "".join(state["buf"]).isdigit():
                state["buf"], state["live"], state["active"] = [], [], False
            flush_word()
            while i < n and text[i] in "<>&":
                i += 1
            while i < n and text[i] in " \t":
                i += 1
            if i < n and text[i] in "'\"":
                j = text.find(text[i], i + 1)
                i = n if j < 0 else j + 1
            else:
                while i < n and text[i] not in " \t\r\n;&|()":
                    i += 1
            continue
        if c == "{" and (i + 1 >= n or text[i + 1] in " \t\r\n"):
            end_command(False)  # a script block / brace group -- `{}` stays a word (xargs -I{})
            i += 1
            continue
        if c == "}" and not state["active"]:
            end_command(False)
            i += 1
            continue
        if c == "$" and text.startswith("$(", i):
            # A command substitution stays INSIDE its word (`//PID $(cat f)` is a
            # non-literal PID, not an empty one); analyze_command re-analyzes
            # its contents separately.
            j, depth = i + 2, 1
            while j < n and depth:
                depth += {"(": 1, ")": -1}.get(text[j], 0)
                j += 1
            add(text[i:j])
            i = j
            continue
        if c == "`":
            if i + 1 < n and text[i + 1] in "\r\n":
                i += 2  # PowerShell line continuation
                continue
            j = text.find("`", i + 1)
            if j < 0:
                i += 1  # a lone PowerShell escape character
                continue
            add(text[i:j + 1])
            i = j + 1
            continue
        if c in ";&|()":
            pipe = c == "|" and not text.startswith("||", i)
            if text.startswith("&&", i) or text.startswith("||", i):
                i += 1
            end_command(pipe)
            i += 1
            continue
        add(c)
        i += 1
    end_command(False)
    return commands


def substitutions(word):
    """The inner text of every `$( ... )` (balanced) and `` `...` `` in `word`."""
    found = []
    i = 0
    while i < len(word):
        if word.startswith("$(", i):
            j, depth = i + 2, 1
            while j < len(word) and depth:
                depth += {"(": 1, ")": -1}.get(word[j], 0)
                j += 1
            found.append(word[i + 2:j - 1] if depth == 0 else word[i + 2:])
            i = j
            continue
        if word[i] == "`":
            j = word.find("`", i + 1)
            if j > i:
                found.append(word[i + 1:j])
                i = j + 1
                continue
        i += 1
    return found


def base_name(word):
    name = word.replace("\\", "/").rstrip("/").split("/")[-1].lower()
    return name[:-4] if name.endswith(".exe") else name


def slash_flag(word):
    """taskkill-style `/PID`, `//PID`, `-PID` -> 'pid'; anything else -> None."""
    m = re.match(r"^(?:/{1,2}|-)([A-Za-z?]+)$", word)
    return m.group(1).lower() if m else None


def ps_param(word):
    """PowerShell `-Name`, `-Id:5` -> ('-name', None), ('-id', '5'); a value -> (None, None)."""
    m = re.match(r"^-([A-Za-z][A-Za-z0-9]*)(?::(.*))?$", word)
    if not m:
        return None, None
    return "-" + m.group(1).lower(), m.group(2)


def is_literal_pid(word):
    return re.fullmatch(r"\d{1,10}", word) is not None


def abbrev_of(param, full, minimum):
    return param is not None and len(param) >= minimum and full.startswith(param)


def literal_pids(values, how):
    pids = []
    if not any(value.strip(" ,") for value in values):
        raise Deny("unresolved-target", f"{how} has no PID value (a substitution or pipe fills it at run time), so "
                                        "it cannot be checked before it runs")
    for value in values:
        for part in value.split(","):
            part = part.strip()
            if not part:
                continue
            if not is_literal_pid(part):
                raise Deny("unresolved-target", f"{how} target {part!r} is not a literal PID, so it cannot be checked "
                                                "before it runs")
            pids.append((int(part), how))
    return pids


# --------------------------------------------------------------------------
# Per-command analyzers: raise Deny, or return (pid, how) pairs to verify.
# --------------------------------------------------------------------------
def analyze_taskkill(args, from_pipe, how="taskkill"):
    pids = []
    tree = False
    i = 0
    while i < len(args):
        flag = slash_flag(args[i])
        value = args[i + 1] if i + 1 < len(args) else ""
        if flag == "?":
            return []
        if flag == "pid":
            pids += literal_pids([value], how + " /PID")
            i += 2
            continue
        if flag == "im":
            raise Deny("kill-by-name", f"{how} /IM {value} selects processes by IMAGE NAME, machine-wide -- every "
                                       "session's and the owner's")
        if flag == "fi":
            raise Deny("kill-by-filter", f"{how} /FI {value!r} selects processes by a filter (window title, name, "
                                         "status ...), not by a PID you own")
        if flag == "s":
            raise Deny("remote-kill", f"{how} /S {value} kills on another machine")
        if flag in ("u", "p"):
            i += 2
            continue
        if flag == "t":
            tree = True
        i += 1
    if from_pipe:
        raise Deny("unresolved-target", f"{how} fed by xargs/a pipe cannot be checked before it runs")
    if tree and not pids:
        raise Deny("tree-kill-without-pid", f"{how} /T with no /PID")
    return pids


def analyze_tskill(args, from_pipe):
    for a in args:
        if a.lower().startswith(("/server", "-server")):
            raise Deny("remote-kill", "tskill /SERVER kills on another machine")
        if a.startswith(("/", "-")):
            continue
        if is_literal_pid(a):
            return [(int(a), "tskill")]
        raise Deny("kill-by-name", f"tskill {a} selects processes by NAME")
    if from_pipe:
        raise Deny("unresolved-target", "tskill fed by xargs/a pipe cannot be checked before it runs")
    return []


def analyze_get_process_source(words, how):
    """The upstream of `... | Stop-Process`: only `Get-Process -Id <literal>` is checkable."""
    args = [w.text for w in words[1:]]
    ids = []
    i = 0
    while i < len(args):
        param, attached = ps_param(args[i])
        if param is not None and abbrev_of(param, "-id", 2):
            if attached is not None:
                ids.append(attached)
                i += 1
                continue
            j = i + 1
            while j < len(args) and ps_param(args[j])[0] is None:
                ids.append(args[j])
                j += 1
            i = j
            continue
        raise Deny("kill-by-name", f"{how} fed by `{words[0].text} {' '.join(args)}` selects processes by NAME (or all "
                                   "of them)")
    if not ids:
        raise Deny("kill-by-name", f"{how} fed by a bare {words[0].text} targets EVERY process")
    return literal_pids(ids, how)


def analyze_stop_process(words, piped_in, how):
    args = [w.text for w in words[1:]]
    ids = []
    id_param_seen = False
    i = 0
    positional_taken = False
    while i < len(args):
        param, attached = ps_param(args[i])
        if param is None:
            if positional_taken:
                i += 1
                continue
            positional_taken = True  # Stop-Process's position 0 is -Id
            while i < len(args) and ps_param(args[i])[0] is None:
                ids.append(args[i])
                i += 1
            continue
        if abbrev_of(param, "-id", 2) or param == "-pid":
            id_param_seen = True
            if attached is not None:
                ids.append(attached)
                i += 1
                continue
            i += 1
            while i < len(args) and ps_param(args[i])[0] is None:
                ids.append(args[i])
                i += 1
            continue
        if abbrev_of(param, "-name", 2) or abbrev_of(param, "-processname", 2):
            raise Deny("kill-by-name", f"{how} {' '.join(args)} selects processes by NAME")
        if abbrev_of(param, "-inputobject", 3):
            raise Deny("unresolved-target", f"{how} -InputObject cannot be checked before it runs; use Stop-Process "
                                            "-Id <literal PID>")
        i += 1
    if ids or id_param_seen:
        return literal_pids(ids, how)
    if piped_in:
        if base_name(piped_in[0].text) in ("get-process", "gps", "ps"):
            return analyze_get_process_source(piped_in, how)
        raise Deny("unresolved-target", f"{how} fed by a pipeline (`{piped_in[0].text} ...`) cannot be checked before "
                                        "it runs")
    return []


def analyze_bash_kill(args, ctx, from_pipe):
    winpid_mode = False
    signal_seen = False
    options_done = False
    pids = []
    explicit_targets = 0
    i = 0
    while i < len(args):
        a = args[i]
        if not options_done and a == "--":
            options_done = True
            i += 1
            continue
        if not options_done and re.fullmatch(r"-\d+", a) and not signal_seen:
            signal_seen = True  # `kill -9 ...`: a signal number, not a process group
            i += 1
            continue
        if re.fullmatch(r"-\d+", a):
            raise Deny("process-group-kill", f"kill {a} signals a whole process group (-1 = every process you can "
                                             "reach)")
        if not options_done and a.startswith("-"):
            if a in ("-l", "-L", "--list", "-h", "--help", "-V", "--version"):
                return []
            if a in ("-s", "-n", "--signal"):
                signal_seen = True
                i += 2
                continue
            if a in ("--winpid", "--force") or re.fullmatch(r"-[fW]+", a):
                winpid_mode = True
            else:
                signal_seen = True  # -KILL, -SIGTERM, ...
            i += 1
            continue
        explicit_targets += 1
        if a.startswith("%"):
            i += 1
            continue  # a job of this very shell
        if is_literal_pid(a):
            number = int(a)
            if winpid_mode:
                pids.append((number, f"kill -W {number}"))
            elif number in ctx.msys_map:
                pids.append((ctx.msys_map[number], f"kill {number} (MSYS pid of Windows PID {ctx.msys_map[number]})"))
            # else: not a live MSYS pid -- bash's kill cannot reach a Windows pid by number.
            i += 1
            continue
        if from_pipe or winpid_mode:
            raise Deny("unresolved-target", f"kill {'-W ' if winpid_mode else ''}{a} "
                                            f"{'fed by xargs/a pipe ' if from_pipe else ''}cannot be checked before "
                                            "it runs")
        i += 1  # `kill $pid` of this shell's own background job: an MSYS pid, allowed
    if from_pipe and explicit_targets == 0:
        raise Deny("unresolved-target", "kill fed by xargs/a pipe cannot be checked before it runs")
    return pids


def analyze_pskill(args, from_pipe):
    for a in args:
        if a.startswith("\\\\"):
            raise Deny("remote-kill", f"pskill {a} kills on another machine")
        if a.startswith("-"):
            continue
        if is_literal_pid(a):
            return [(int(a), "pskill")]
        raise Deny("kill-by-name", f"pskill {a} selects processes by NAME")
    if from_pipe:
        raise Deny("unresolved-target", "pskill fed by xargs/a pipe cannot be checked before it runs")
    return []


def analyze_wmic(args):
    lowered = " ".join(args).lower()
    if "/node" in lowered:
        raise Deny("remote-kill", "wmic /node: kills on another machine")
    if "process" not in lowered or not re.search(r"\b(delete|terminate)\b", lowered):
        return []
    found = re.findall(r"(?:processid|handle)\s*=\s*['\"]?(\d+)", lowered)
    if not found:
        raise Deny("kill-by-name", f"wmic {' '.join(args)} selects processes by something other than ProcessId")
    return [(int(p), "wmic process delete") for p in found]


def is_unresolved_command_word(word):
    """A command word filled at run time ($EXE, ${EXE}, %EXE%, $(...)): it may
    be kaarne.exe, and nothing here can prove it is not."""
    return "$" in word or "%" in word or "`" in word


# `node --test` run by hand from an agent session can run away: outside the build
# tool there is no timeout, no tree record, no job log and no memory limit. The build tool's `webtest` job has all four,
# but takes no targets today (ToolsBuild.cpp: "`targets` does not apply to a web test run"), so ONE file cannot be run
# through it; the one hand-run form still allowed is therefore a BOUNDED single file: an explicit file operand (no glob,
# no directory), `--test-timeout` <= 600000 ms and `--max-old-space-size` <= 4096 MB (the per-process cap of the web
# test job). Anything else from an agent session (AGENT_SESSION_ID set) is refused with the
# message in deny_message; a human's shell (no agent session id) is untouched.
NODE_VALUE_OPTIONS = {"-r", "--require", "--import", "--loader", "--experimental-loader", "-e", "--eval", "-p",
                      "--print", "-C", "--conditions", "--env-file", "--test-name-pattern", "--test-skip-pattern",
                      "--test-reporter", "--test-reporter-destination", "--test-concurrency", "--test-timeout",
                      "--test-shard", "--max-old-space-size", "--stack-size", "--inspect-port", "--title"}
NODE_TEST_MAX_TIMEOUT_MS = 600000
NODE_TEST_MAX_HEAP_MB = 4096
NODE_TEST_FILE_RE = re.compile(r"\.[cm]?[jt]sx?$", re.IGNORECASE)


def analyze_node_test(args, ctx):
    if not ctx.agent_session():
        return
    test_mode = False
    values = {}
    operands = []
    i = 0
    while i < len(args):
        a = args[i]
        if operands or not a.startswith("-"):
            operands.append(a)  # the script / test files; after the first one, node passes everything on
            i += 1
            continue
        name, equals, value = a.partition("=")
        if name == "--test":
            test_mode = True
        elif name in NODE_VALUE_OPTIONS:
            if not equals:
                i += 1
                value = args[i] if i < len(args) else ""
            values[name] = value
        i += 1
    if not test_mode:
        return  # `node x.mjs` is not a test run
    problems = []
    for option, limit, unit in (("--test-timeout", NODE_TEST_MAX_TIMEOUT_MS, "ms"),
                                ("--max-old-space-size", NODE_TEST_MAX_HEAP_MB, "MB")):
        value = values.get(option, "")
        if not re.fullmatch(r"\d{1,9}", value) or not 0 < int(value) <= limit:
            problems.append(f"no `{option}=<n>` of at most {limit} {unit}" if not value else
                            f"`{option}={value}` is not a number in 1..{limit} {unit}")
    if not operands:
        problems.append("no test file operand (a bare `node --test` finds and runs every test file below the "
                        "current directory)")
    for operand in operands:
        if "$" in operand or "`" in operand or "%" in operand:
            problems.append(f"the operand {operand!r} is filled at run time, so it cannot be checked")
        elif any(c in operand for c in GLOB_CHARS):
            problems.append(f"the operand {operand!r} is a glob, i.e. a suite, not one file")
        elif not NODE_TEST_FILE_RE.search(operand):
            problems.append(f"the operand {operand!r} is not a single .mjs/.js/.cjs/.ts test file (a directory runs "
                            "every test file below it)")
    if problems:
        raise Deny("bare-node-test", "this `node --test` from an agent session has no bound: " + "; ".join(problems))


def analyze_daemon_control(exe_word, args, ctx):
    """`kaarne.exe --stop|--restart|--detach ...`: allowed only with `--port N`,
    N a literal number that is not a production port (the incident of 2026-10-20)."""
    flags = [a for a in args if a.lower() in DAEMON_CONTROL_FLAGS]
    if not flags:
        return
    flag = flags[0]
    shown = f"{exe_word} {flag}"
    production = ctx.production_ports()
    prod_text = ", ".join(str(p) for p in sorted(production))
    values = []
    i = 0
    while i < len(args):
        a = args[i]
        if a.lower().startswith("--port="):
            raise Deny("daemon-control-port-unproven", f"`{shown}` gives its port as {a!r}; kaarne takes `--port N` with "
                                                       "N a literal number, and only that form can be checked")
        if a == "--port":
            values.append(args[i + 1] if i + 1 < len(args) else "")
            i += 2
            continue
        i += 1
    if not values:
        raise Deny("daemon-control-port-unproven", f"`{shown}` names no --port, so it acts on whatever port its "
                                                   f"environment resolves -- the production port ({prod_text}) "
                                                   "included")
    for value in values:
        if not re.fullmatch(r"\d{1,5}", value or ""):
            raise Deny("daemon-control-port-unproven", f"`{shown} --port {value!r}` has a port that is empty or filled "
                                                       "at run time (a variable or substitution), so it cannot be "
                                                       f"proven not to be the production port ({prod_text})")
        if int(value) in production:
            raise Deny("daemon-control-production-port", f"`{shown} --port {value}` targets the PRODUCTION daemon's "
                                                         f"port ({prod_text})")


def analyze_ps_objects(text):
    """PowerShell/.NET object kills, matched over a whole command string (the
    lexer splits `(Get-Process -Id 5).Kill()` apart): `.Kill()` and
    Win32_Process Terminate/Remove."""
    lower = text.lower()
    pids = []
    if re.search(r"\.kill\s*\(", lower):
        by_id = re.findall(r"getprocessbyid\s*\(\s*(\d+)\s*\)", lower)
        by_id += re.findall(r"\b(?:get-process|gps)\s+-id[:\s]\s*(\d+)\b", lower)
        other_source = re.search(r"\b(?:get-process|gps)\b(?!\s+-id[:\s]\s*\d)", lower) or \
            re.search(r"getprocessesbyname|getprocesses\s*\(", lower)
        if not by_id or other_source:
            raise Deny("unresolved-target", ".Kill() on a process object that is not Get-Process -Id <literal PID> / "
                                            "GetProcessById(<literal PID>)")
        pids += [(int(p), ".Kill()") for p in by_id]
    if "win32_process" in lower and re.search(r"terminate|remove-ciminstance|remove-wmiobject|\brwmi\b", lower):
        found = re.findall(r"(?:processid|handle)\s*=\s*['\"]?(\d+)", lower)
        if not found:
            raise Deny("kill-by-name", "Win32_Process Terminate/Remove selected by something other than ProcessId")
        pids += [(int(p), "Win32_Process Terminate") for p in found]
    return pids


# --------------------------------------------------------------------------
# Gate-lock rule: nothing but the
# lock's holder removes the machine-wide gate-lock directory, and the holder
# does it with `kaarne.exe gate release`, not with a shell command.
# --------------------------------------------------------------------------
GATE_LOCK_ENV_SUFFIX = "GATE_LOCK_DIR"
GATE_LOCK_ENV_NAMES = {"kaarne_gate_lock_dir"}
GATE_LOCK_LEAF = ".gate-lock"  # RootsConfig.hpp kGateLockDirName: the leaf under a build root, not renamed
GATE_LOCK_NAMES = (GATE_LOCK_LEAF, GATE_LOCK_LEAF + ".queue")
GATE_REMOVAL_COMMANDS = {"rm", "rmdir", "unlink", "rd", "del", "erase", "remove-item", "ri", "shred",
                         "mv", "move", "move-item", "mi", "ren", "rename", "rename-item", "rni"}
# Pipeline stages that list a directory (no path word: the working directory) and the PowerShell cmdlets that take
# their target from the pipe.
PIPE_LISTERS = {"find", "ls", "dir", "gci", "get-childitem", "tree", "du"}
PIPE_CMDLETS = {"remove-item", "ri", "move-item", "mi", "rename-item", "rni"}
SHELL_KEYWORDS = {"if", "then", "else", "elif", "do", "while", "until", "!"}
GATE_CD_COMMANDS = {"cd", "chdir", "pushd", "set-location", "sl"}
GLOB_CHARS = "*?["


def split_path(text):
    """A path word -> (absolute, [lower-case components]). Backslashes and
    forward slashes alike; Git Bash `/d/x` and `/cygdrive/d/x` fold to `d:`;
    `.` and `..` are resolved where they can be."""
    p = text.replace("\\", "/").strip()
    m = re.match(r"^/(?:cygdrive/)?([A-Za-z])(?:/|$)(.*)$", p)
    if m:
        p = m.group(1) + ":/" + m.group(2)
    p = p.lower()
    absolute = p.startswith("/") or re.match(r"^[a-z]:", p) is not None
    components = []
    for part in p.split("/"):
        if part in ("", "."):
            continue
        if part == "..":
            if components and components[-1] != ".." and not (absolute and len(components) == 1 and components[0].endswith(":")):
                components.pop()
            elif not absolute:
                components.append("..")
            continue
        components.append(part)
    return absolute, components


def component_matches(pattern, name):
    """One path component, shell-glob style: a wildcard-led pattern does not
    match a dot-name (bash's default), everything else is fnmatch."""
    if not any(c in pattern for c in GLOB_CHARS):
        return pattern == name
    if pattern[0] in GLOB_CHARS and name.startswith("."):
        return False
    return fnmatch.fnmatchcase(name, pattern)


def paths_overlap(target, protected):
    """True when the shorter component list is a (glob-matching) prefix of the
    longer one: the target IS the protected path, is inside it, or is an
    ancestor of it (removing an ancestor removes it)."""
    count = min(len(target), len(protected))
    return all(component_matches(target[i], protected[i]) for i in range(count))


class GateState:
    """What the walk has learned so far about shell state: variable
    assignments in this command and the working directory."""

    def __init__(self, cwd):
        self.variables = {}
        # The first gate-ish word seen in the pipeline stages up to the previous command (text), else None:
        # what a `| xargs rm` / `| Remove-Item` is fed with is judged by it.
        self.pipe_source = None
        # The working directory as a path string, or None when it is not known (no `cwd` in the hook input, or a
        # `cd` to something filled at run time).
        self.cwd = cwd if cwd and split_path(cwd)[0] else None


def read_home_config(home):
    """(the config.json object of `home`, True), read as the daemon reads it (RootsConfig.cpp read_config_json_object: a
    BOM is skipped, text after the first value is ignored). A missing file is ({}, True); one that is there but cannot
    be read as an object is ({}, False)."""
    try:
        with open(os.path.join(home, "config.json"), "r", encoding="utf-8-sig") as f:
            loaded, _ = json.JSONDecoder().raw_decode(f.read().lstrip())
        return (loaded, True) if isinstance(loaded, dict) else ({}, False)
    except (FileNotFoundError, NotADirectoryError):
        return {}, True
    except Exception:
        return {}, False


def default_build_root():
    """RootsConfig.cpp root_default_value(RootKind::Build): the new-name root only."""
    return os.path.join(user_profile(), ".kaarne", "build")


@functools.lru_cache(maxsize=None)
def gate_lock_sources():
    """(every directory that may be the live gate lock, whether every source could be read). The sources and their order
    are the daemon's (RootsConfig.cpp resolve_gate_lock_dir): the lock variable, config.json's gate_lock_dir, then
    .gate-lock under the build root -- the root variable, config.json's build_root, the default. The first entry is the
    daemon's answer. ALL of them are protected, not only that one: the environment this hook inherited may name a
    different root than the one the daemon runs with, and one more protected path costs nothing. The default counts
    only when nothing names a build root."""
    locks = [protective_env(GATE_LOCK_ENV_SUFFIX).strip()]
    roots = [protective_env("BUILD_ROOT").strip()]
    complete = True
    for home in brand_homes():
        config, readable = read_home_config(home)
        complete = complete and readable
        for key, found in (("gate_lock_dir", locks), ("build_root", roots)):
            if isinstance(config.get(key), str):
                found.append(config[key].strip())
    roots = [root for root in roots if root] or [default_build_root()]
    found = [lock for lock in locks if lock] + [root.rstrip("/\\") + "/" + GATE_LOCK_LEAF for root in roots]
    # A relative source is resolved against the daemon's working directory, which a hook does not know.
    return found, complete and all(split_path(directory)[0] for directory in found)


def gate_lock_dirs():
    return gate_lock_sources()[0]


def protected_gate_paths():
    paths = []
    for directory in gate_lock_dirs():
        absolute, components = split_path(directory)
        if absolute and components and components not in paths:
            paths.append(components)
            paths.append(components[:-1] + [components[-1] + ".queue"])
    return paths


def gate_shaped(text):
    """The wrappers' prefilter on one command text: could it name the gate lock? A gate word or hidden-name glob, the
    last two names of a protected path (the lock, its build root) as words, or a directory above them at the end of a
    path word."""
    if GATE_WORD_RE.search(text):
        return True
    folded = text.replace("\\", "/").lower()
    for path in protected_gate_paths():
        for i, name in enumerate(path):
            if re.fullmatch(r"[a-z]:", name):
                continue  # a whole drive
            if i >= len(path) - 2:
                pattern = r"(?<![a-z0-9_.-])" + re.escape(name) + r"(?![a-z0-9_.-])"
            else:
                parent = re.escape(path[i - 1].rstrip(":")) + ":?" if i else ""
                pattern = (r"(?<![a-z0-9_.-])" + parent + "/+" + re.escape(name) +
                           r"/*(?:$|[^a-z0-9_./-]|[a-z0-9_.-]*[*?\[])")
            if re.search(pattern, folded):
                return True
    return False


def expand_shell_variables(text, state):
    """$NAME ${NAME} %NAME% $env:NAME with the gate-lock variable and this
    command's own assignments resolved; unknown ones are left as written."""
    def replace(match):
        name = next(g for g in match.groups() if g)
        lowered = name.lower()
        if lowered in GATE_LOCK_ENV_NAMES:
            return gate_lock_dirs()[0]
        return state.variables.get(lowered, match.group(0))

    pattern = re.compile(r"\$\{(?:env:)?([A-Za-z_]\w*)[^}]*\}|\$(?:env:)?([A-Za-z_]\w*)|%([A-Za-z_]\w*)%", re.IGNORECASE)
    for _ in range(3):
        expanded = pattern.sub(replace, text)
        if expanded == text:
            break
        text = expanded
    return text


def gate_target_hit(raw, state, protected):
    """The protected path `raw` reaches, as text, or None."""
    text = re.sub(r"^~(?=[/\\]|$)", lambda _: user_profile(), expand_shell_variables(raw, state))
    lowered = text.lower()
    if any(marker in text for marker in ("$(", "`")) or re.search(r"\$[A-Za-z_{]|%[A-Za-z_]", text):
        # Filled at run time: only a literal lock name in it can still be recognised.
        return text if any(name in lowered for name in GATE_LOCK_NAMES) else None
    absolute, components = split_path(text)
    if not absolute and state.cwd is not None:
        absolute, components = split_path(state.cwd + "/" + text)
    if absolute:
        if not components:
            return text  # `/` itself is an ancestor of everything
        for path in protected:
            if paths_overlap(components, path):
                return "/".join(path)
        if gate_lock_sources()[1]:
            return None
    # A relative path whose working directory is not known, or a source of the lock path that could not be read: only
    # its names can be judged.
    for component in components:
        for name in GATE_LOCK_NAMES:
            if component_matches(component, name):
                return text
    return None


def record_gate_state(words, state):
    """Track `NAME=value` / `$name = value` assignments and `cd <literal>`."""
    texts = [w.text for w in words]
    if not texts:
        return
    i = 0
    if base_name(texts[0]) in ("export", "local", "declare", "typeset", "readonly", "set", "setx"):
        i = 1
    for j in range(i, len(texts)):
        m = re.fullmatch(r"\$?(?:env:)?([A-Za-z_]\w*)=(.*)", texts[j], re.IGNORECASE)
        if m:
            state.variables[m.group(1).lower()] = expand_shell_variables(m.group(2), state)
        elif j + 2 < len(texts) and texts[j + 1] == "=" and texts[j].startswith("$"):
            m = re.fullmatch(r"\$(?:env:)?([A-Za-z_]\w*)", texts[j], re.IGNORECASE)
            if m:
                state.variables[m.group(1).lower()] = expand_shell_variables(texts[j + 2], state)
    if base_name(texts[0]) in GATE_CD_COMMANDS:
        args = [t for t in texts[1:] if not t.startswith("-") and not slash_flag(t)]
        target = expand_shell_variables(args[0], state) if args else ""
        if not target or target == "-" or re.search(r"[$%`~]", target):
            state.cwd = None
        elif split_path(target)[0]:
            state.cwd = target
        elif state.cwd is not None:
            state.cwd = state.cwd + "/" + target


# Launchers that run the command after their own options/operands, with the options that take a VALUE (separate or
# attached) and the ones that do not. Anything else that starts with '-' is an option this table does not know.
LAUNCHER_VALUE_OPTIONS = {
    "env": {"-u", "--unset", "-C", "--chdir"},
    "timeout": {"-s", "--signal", "-k", "--kill-after"},
    "nice": {"-n", "--adjustment"},
    "sudo": {"-u", "--user", "-g", "--group", "-C", "--close-from", "-D", "--chdir", "-h", "--host", "-p", "--prompt",
             "-r", "--role", "-t", "--type", "-U", "--other-user", "-T", "--command-timeout", "-R", "--chroot"},
    "command": set(),
    "exec": {"-a"},
    "time": {"-f", "--format", "-o", "--output"},
    "nohup": set(),
    "ionice": {"-c", "--class", "-n", "--classdata", "-p", "--pid", "-P", "--pgid", "-u", "--uid"},
    # GNU xargs: every option that takes a separate value; -e/-i/-l take only an attached one.
    "xargs": {"-a", "--arg-file", "-d", "--delimiter", "-E", "-I", "-L", "--max-lines", "-n", "--max-args", "-P",
              "--max-procs", "-s", "--max-chars", "--process-slot-var"},
}
LAUNCHER_FLAG_OPTIONS = {
    "env": {"-i", "--ignore-environment", "-", "-0", "--null", "-v", "--debug"},
    "timeout": {"--preserve-status", "--foreground", "-v", "--verbose"},
    "nice": set(),  # plus the old `-N` spelling, below
    "sudo": {"-A", "--askpass", "-b", "--background", "-B", "--bell", "-E", "--preserve-env", "-H", "--set-home",
             "-i", "--login", "-K", "--remove-timestamp", "-k", "--reset-timestamp", "-n", "--non-interactive", "-P",
             "--preserve-groups", "-S", "--stdin", "-s", "--shell"},
    "command": {"-p"},
    "exec": {"-c", "-l"},
    "time": {"-p", "--portability", "-a", "--append", "-v", "--verbose", "-q", "--quiet"},
    "nohup": set(),
    "ionice": {"-t", "--ignore"},
    "xargs": None,  # every other dash word is a flag (all of xargs' value options are listed above)
}
ENV_ASSIGNMENT_RE = re.compile(r"[A-Za-z_][A-Za-z0-9_]*=.*", re.DOTALL)


def unwrap_launchers(texts, i, strict):
    """(index of the real command word, texts) after the launchers starting at texts[i] -- env/sudo/timeout/nice/
    command/exec/time/nohup/xargs with their own options, option values (`-n 5`, `-u root`, `--signal=KILL`),
    `VAR=val` operands and timeout's DURATION skipped; `env -S 'a b'` is split into words in place. `strict` (a find
    -exec command, judged against an allowlist): an option the tables do not know returns index -1 (unparseable).
    Otherwise (the top-level gate rule) an unknown dash word is skipped as a flag, and the other PREFIX_LAUNCHERS
    keep their old skip-the-dash-words handling."""
    texts = list(texts)
    while i < len(texts):
        base = base_name(texts[i])
        if base not in LAUNCHER_VALUE_OPTIONS:
            if strict or base not in PREFIX_LAUNCHERS:
                return i, texts
            i += 1
            while i < len(texts) and texts[i].startswith("-"):
                i += 1
            continue
        values, flags = LAUNCHER_VALUE_OPTIONS[base], LAUNCHER_FLAG_OPTIONS[base]
        i += 1
        while i < len(texts):
            word = texts[i]
            if word == "--":
                i += 1
                break
            if base == "env" and ENV_ASSIGNMENT_RE.fullmatch(word):
                i += 1
                continue
            if base == "env" and word in ("-S", "--split-string"):
                texts[i:i + 2] = texts[i + 1].split() if i + 1 < len(texts) else []
                continue
            if base == "env" and (word.startswith("--split-string=") or (word.startswith("-S") and len(word) > 2)):
                texts[i:i + 1] = word.split("=", 1)[1].split() if word.startswith("--") else word[2:].split()
                continue
            if not word.startswith("-") or (word == "-" and base != "env"):
                break
            if strict and base == "time" and (word.startswith("-o") or word.startswith("--output")):
                return -1, texts  # `-exec time -o {} ls` overwrites every file it finds
            if word in values:
                i += 2
            elif word.startswith("--") and "=" in word and word.split("=", 1)[0] in values | (flags or set()):
                i += 1  # --signal=KILL, --preserve-env=PATH
            elif any(len(v) == 2 and word.startswith(v) for v in values):
                i += 1  # -n5, -uroot
            elif flags is None or word in flags or (base == "nice" and re.fullmatch(r"-\d+", word)) or \
                    (base == "xargs" and re.fullmatch(r"-[eil].*", word)):
                i += 1
            elif strict:
                return -1, texts
            else:
                i += 1
        if base == "timeout":
            i += 1  # DURATION
    return i, texts


FIND_EXEC_PRIMARIES = ("-exec", "-execdir", "-ok", "-okdir")
FIND_FILE_OUTPUT_PRIMARIES = ("-fprint", "-fprint0", "-fprintf", "-fls")
# What a `find <dir at/above the lock> -exec CMD` may run: commands that only read or print. Everything else -- an
# unknown executable, an interpreter or shell (`sh -c`, python, perl, powershell), a script, git, robocopy, `{}`
# itself -- is judged a removal (fail closed).
FIND_HARMLESS_COMMANDS = {"ls", "cat", "grep", "stat", "du", "echo", "wc", "head", "tail", "file", "test", "[",
                          "printf", "sha256sum", "md5sum"}


def bash_unescape(text):
    """What bash makes of an unquoted word: every backslash escape dropped (`\\;` is `;`, `r\\m` is `rm`)."""
    return re.sub(r"\\(.)", r"\1", text, flags=re.DOTALL)


def find_exec_end(tokens, j):
    """Index of the terminator of the -exec at tokens[j] (`;`, or `+` right after `{}`), len(tokens) if none."""
    end = j + 1
    while end < len(tokens) and not (tokens[end] == ";" or (tokens[end] == "+" and tokens[end - 1] == "{}")):
        end += 1
    return end


def find_exec_unterminated(tokens):
    j = 0
    while j < len(tokens):
        if tokens[j] in FIND_EXEC_PRIMARIES:
            j = find_exec_end(tokens, j)
            if j >= len(tokens):
                return True
        j += 1
    return False


def find_exec_harmless(tokens, j):
    """True only when the command of the -exec/-execdir/-ok/-okdir at tokens[j], launchers unwrapped, is a bare (or
    /bin, /usr/bin) FIND_HARMLESS_COMMANDS name. Unparseable or empty is not harmless."""
    command = tokens[j + 1:find_exec_end(tokens, j)]
    k, command = unwrap_launchers(command, 0, strict=True)
    if k < 0 or k >= len(command):
        return False
    word = command[k].replace("\\", "/")
    if "/" in word and not re.match(r"^/(?:usr/)?bin/[^/]+$", word):
        return False
    return base_name(word) in FIND_HARMLESS_COMMANDS


def find_removes(tokens):
    """A find expression is a removal when `-delete` appears ANYWHERE in it, or ANY -exec/-execdir/-ok/-okdir in it
    (each occurrence judged on its own, even one inside another's argument list) runs a non-allowlisted command."""
    return any(t == "-delete" or (t in FIND_EXEC_PRIMARIES and not find_exec_harmless(tokens, j))
               for j, t in enumerate(tokens))


def analyze_gate_removal(command, dialect, state, following=()):
    """Raise Deny when `command` removes or moves the gate lock. `following`: the commands lexed after it (a find
    -exec left unterminated by a separator borrows their words, see below)."""
    words = command.words
    texts = [w.text for w in words]
    i = 0
    while i < len(words) and not words[i].quoted and re.fullmatch(r"[A-Za-z_][A-Za-z0-9_]*=.*", words[i].text):
        i += 1
    while i < len(words) and words[i].text in SHELL_KEYWORDS and not words[i].quoted:
        i += 1  # `if ! cmd; then rm ...; fi`
    # sudo -u root / env X=1 / nice -n 5 / timeout 5 / xargs -n1 rm <path>: the command after the launchers.
    launcher_start = i
    i, texts = unwrap_launchers(texts, i, strict=False)
    # `find <build root> ... | xargs rm`, `ls -d <build root>/.g* | xargs rm -rf`,
    # `Get-ChildItem <build root> | Remove-Item`: the path arrives on a pipe. The earlier stages of the pipeline are
    # searched for the lock (a word that is, is inside, is an ancestor of, or globs onto it); a removal fed by the pipe
    # (xargs in front of it, or any PowerShell pipe stage) after such a stage is denied -- the stage's output can
    # contain the lock and nothing can be checked before it runs.
    upstream = state.pipe_source if command.piped_in is not None else None
    protected = protected_gate_paths()
    arguments = texts[:i] + texts[i + 1:]
    if i < len(texts) and base_name(texts[i]) in PIPE_LISTERS:
        # `cd <build root> && ls -a | ...`, `find -name x | ...`: no path word means the working directory.
        leading = []
        for t in texts[i + 1:]:
            if t.startswith("-") and (base_name(texts[i]) == "find" and t not in ("-H", "-L", "-P")):
                break
            if not t.startswith("-"):
                leading.append(t)
        arguments += [] if leading else ["."]
    own = next((t for t in arguments if gate_target_hit(t, state, protected) is not None or (
        dialect == "bash" and "\\" in t and gate_target_hit(bash_unescape(t), state, protected) is not None)), None)
    state.pipe_source = upstream or own
    if i < len(texts) and upstream is not None and base_name(texts[i]) in GATE_REMOVAL_COMMANDS and (
            dialect == "ps" or base_name(texts[i]) in PIPE_CMDLETS
            or any(base_name(t) == "xargs" for t in texts[launcher_start:i])):
        raise Deny("gate-lock-removal", f"`{' '.join(texts)}` is fed by a pipe from a stage that names the machine-wide "
                                        f"gate lock or a directory above it ({upstream!r}); its removals cannot be "
                                        "checked before they run and may include the lock")
    if i >= len(texts):
        record_gate_state(words, state)
        return
    base = base_name(texts[i])
    if dialect == "bash" and "\\" in texts[i]:
        # `r\m`, `fi\nd`: bash drops the backslash, so the verb is what is left.
        unescaped = base_name(bash_unescape(texts[i]))
        if unescaped in GATE_REMOVAL_COMMANDS or unescaped == "find":
            base = unescaped
    rest = texts[i + 1:]
    candidates = []
    if base in GATE_REMOVAL_COMMANDS:
        for argument in rest:
            if argument == "--" or (argument.startswith("-") and not argument.startswith("-:")) or \
                    re.fullmatch(r"/[A-Za-z?](?::.*)?", argument):
                if dialect == "ps" or base in ("remove-item", "ri", "move-item", "mi", "rename-item", "rni"):
                    attached = re.match(r"^-(?:literal)?path:(.*)$", argument, re.IGNORECASE)
                    if attached:
                        candidates.append(attached.group(1))
                continue
            candidates += [p for p in argument.split(",")] if dialect == "ps" or base in ("remove-item", "ri") else [argument]
    elif base == "find":
        # Fail closed. A find over a path at/above the lock is a removal unless EVERY -exec in its
        # expression runs an allowlisted read-only command and there is no -delete (find_removes). In bash the
        # gate pass lexes with backslash escapes, so `-exec ls {} \; -delete` is ONE command here; an -exec still
        # unterminated at the end of this command (a dialect that split at `\;`) borrows the words of every
        # following command -- extra words can only add a -delete or an -exec, never allow more.
        unescape = bash_unescape if dialect == "bash" else (lambda t: t)
        tokens = [unescape(t) for t in rest]
        if find_exec_unterminated(tokens):
            for later in following:
                tokens += [unescape(w.text) for w in later.words]
        # -fprint FILE / -fprint0 FILE / -fprintf FILE FORMAT / -fls FILE create or truncate FILE, wherever
        # the search starts: a file named like the lock or inside it is judged as a removal target. (Any other FILE,
        # a scratch listing for instance, is an ordinary use.)
        for k, token in enumerate(tokens[:-1]):
            if token in FIND_FILE_OUTPUT_PRIMARIES:
                candidates.append(rest[k + 1] if k + 1 < len(rest) else tokens[k + 1])
        if find_removes(tokens):
            j = 0  # find's own leading options: -H -L -P -O<n> -D <debug opts>
            while j < len(rest) and (tokens[j] in ("-H", "-L", "-P") or re.fullmatch(r"-O\d*", tokens[j]) or tokens[j] == "-D"):
                j += 2 if tokens[j] == "-D" else 1
            paths = []
            while j < len(rest) and not tokens[j].startswith(("-", "!", "(", ")", ",")):
                paths.append(rest[j])
                j += 1
            candidates += paths or ["."]  # no starting point: find walks the working directory
    if dialect == "bash":
        # Bash drops a backslash escape (`.gate\-lock` is `.gate-lock`) but a Windows path uses it as a separator:
        # judge both readings.
        candidates += [bash_unescape(c) for c in candidates if "\\" in c]
    for candidate in candidates:
        hit = gate_target_hit(candidate, state, protected_gate_paths())
        if hit is not None:
            raise Deny("gate-lock-removal", f"`{base} {' '.join(rest)}` would delete or move the machine-wide gate lock "
                                            f"({hit}) -- {candidate!r} is that directory, something inside it, its "
                                            ".queue sibling, an ancestor of it, or a pattern that matches it")
    record_gate_state(words, state)


# --------------------------------------------------------------------------
# Walk one command string, recursing into cmd /c, bash -c, powershell
# -Command/-EncodedCommand, Start-Process, Invoke-Expression, xargs,
# $(...)/backtick substitutions inside quotes, and heredocs fed to a shell.
# --------------------------------------------------------------------------
def analyze_text(text, dialect, ctx, depth=0):
    if depth > 6 or not (KILL_WORD_RE.search(text) or TIMEOUT_WORD_RE.search(text) or NODE_TEST_RE.search(text)
                         or gate_shaped(text)):
        return []
    targets = []
    commands = lex(text)
    # The gate pass reads bash text as bash does (backslash escapes); the kill pass keeps the plain
    # lexing. Both walk the text in order, interleaved by offset, so a `cd` is seen before a later `bash -c '...'`.
    gate_commands = lex(text, bash_escapes=True) if dialect == "bash" else commands
    g = 0
    for command in commands:
        while g < len(gate_commands) and gate_commands[g].end <= command.end:
            analyze_gate_removal(gate_commands[g], dialect, ctx.gate_state, gate_commands[g + 1:])
            g += 1
        targets += analyze_command(command, dialect, ctx, depth)
    for k in range(g, len(gate_commands)):
        analyze_gate_removal(gate_commands[k], dialect, ctx.gate_state, gate_commands[k + 1:])
    if dialect == "ps" or re.search(r"get-process|\bgps\b|getprocessbyid|diagnostics\.process|win32_process", text,
                                    re.IGNORECASE):
        targets += analyze_ps_objects(text)
    return targets


def analyze_command(command, dialect, ctx, depth):
    words = command.words
    targets = []
    # `$(taskkill ...)` / `` `kill ...` `` inside any word -- quoted or not,
    # an assignment's value included -- still runs.
    for word in words:
        for inner in substitutions(word.live):
            targets += analyze_text(inner, dialect, ctx, depth + 1)
    from_pipe = False
    i = 0
    while i < len(words) and not words[i].quoted and re.fullmatch(r"[A-Za-z_][A-Za-z0-9_]*=.*", words[i].text):
        i += 1  # FOO=bar prefix assignments
    while i < len(words):
        base = base_name(words[i].text)
        rest = [w.text for w in words[i + 1:]]
        if base in PREFIX_LAUNCHERS:
            i += 1
            while i < len(words) and (words[i].text.startswith("-") or (
                    base == "env" and not words[i].quoted and re.fullmatch(r"[A-Za-z_][A-Za-z0-9_]*=.*", words[i].text))):
                i += 1  # a launcher's options, and `env`'s NAME=value words: the command word follows them
            continue
        if base == "node":
            analyze_node_test(rest, ctx)
            break
        if base == "timeout":
            if dialect == "bash":
                ctx.advice.add("timeout")  # the Git Bash wrapper -- PowerShell/cmd `timeout` is timeout.exe, a wait
            i += 1
            while i < len(words) and (words[i].text.startswith(("-", "/")) or re.fullmatch(r"[\d.]+[smhd]?", words[i].text)):
                i += 1
            continue
        if base == "xargs":
            from_pipe = True
            i += 1
            while i < len(words) and words[i].text.startswith("-"):
                i += 2 if words[i].text in ("-n", "-I", "-L", "-P", "-d", "-a", "-s", "-E") else 1
            continue
        if base == "start" and dialect != "ps":  # cmd's `start ["title"] [/b] [/wait] command`
            i += 1
            if i < len(words) and words[i].quoted and not slash_flag(words[i].text):
                i += 1
            while i < len(words) and slash_flag(words[i].text):
                i += 1
            continue
        if base == "cmd":
            for j, w in enumerate(rest):
                if w.lower() in ("/c", "/k", "//c", "//k"):
                    return targets + analyze_text(" ".join(rest[j + 1:]), "cmd", ctx, depth + 1)
            return targets
        if base in SHELLS_BASH:
            for j, w in enumerate(rest):
                if re.fullmatch(r"-[a-z]*c", w):
                    targets += analyze_text(" ".join(rest[j + 1:j + 2]), "bash", ctx, depth + 1)
                    break
            for body in command.heredocs:
                targets += analyze_text(body, "bash", ctx, depth + 1)
            return targets
        if base in SHELLS_PS:
            for j, w in enumerate(rest):
                lower = w.lower()
                if lower in ("-e", "-ec") or abbrev_of(lower, "-encodedcommand", 3):
                    try:
                        decoded = base64.b64decode(rest[j + 1]).decode("utf-16-le")
                    except Exception:
                        raise Deny("unresolved-target", "powershell -EncodedCommand payload could not be decoded to "
                                                        "be checked")
                    return targets + analyze_text(decoded, "ps", ctx, depth + 1)
                if lower in ("-c", "/c") or abbrev_of(lower, "-command", 3):
                    return targets + analyze_text(" ".join(rest[j + 1:]), "ps", ctx, depth + 1)
            if rest and not rest[0].startswith("-"):
                targets += analyze_text(" ".join(rest), "ps", ctx, depth + 1)
            for body in command.heredocs:
                targets += analyze_text(body, "ps", ctx, depth + 1)
            return targets
        if base in ("invoke-expression", "iex"):
            return targets + analyze_text(" ".join(rest), "ps", ctx, depth + 1)
        if base in ("start-process", "saps") or (base == "start" and dialect == "ps"):
            file_path, arg_list = None, []
            j = 0
            while j < len(rest):
                param, _ = ps_param(rest[j])
                if abbrev_of(param, "-filepath", 3):
                    file_path = rest[j + 1] if j + 1 < len(rest) else None
                    j += 2
                    continue
                if abbrev_of(param, "-argumentlist", 3) or param == "-args":
                    j += 1
                    while j < len(rest) and ps_param(rest[j])[0] is None:
                        arg_list.append(rest[j])
                        j += 1
                    continue
                if param is None and file_path is None:
                    file_path = rest[j]
                elif param is None and not arg_list:
                    arg_list.append(rest[j])
                j += 1
            if file_path:
                args_text = " ".join(a.replace(",", " ") for a in arg_list)
                targets += analyze_text(file_path + " " + args_text, "ps", ctx, depth + 1)
            return targets
        if base in DAEMON_EXES or is_unresolved_command_word(words[i].text):
            analyze_daemon_control(words[i].text, rest, ctx)
            break
        if base in KILL_COMMANDS:
            if base == "taskkill":
                targets += analyze_taskkill(rest, from_pipe)
            elif base == "tskill":
                targets += analyze_tskill(rest, from_pipe)
            elif base in ("stop-process", "spps") or (base == "kill" and (dialect == "ps" or any(
                    (ps_param(a)[0] or "") in ("-id", "-name", "-processname", "-inputobject") for a in rest))):
                how = "Stop-Process" if base != "kill" else "kill (Stop-Process)"
                targets += analyze_stop_process(words[i:], command.piped_in, how)
            elif base == "kill":
                targets += analyze_bash_kill(rest, ctx, from_pipe)
                if not any(a in ("-l", "-L", "--list", "-h", "--help", "-V", "--version") for a in rest):
                    ctx.advice.add("kill")
            elif base in ("pkill", "killall"):
                raise Deny("kill-by-name", f"{base} {' '.join(rest)} selects processes by NAME/pattern")
            elif base in ("pskill", "pskill64"):
                targets += analyze_pskill(rest, from_pipe)
            elif base == "wmic":
                targets += analyze_wmic(rest)
        break  # the command word is found; anything after it is its arguments
    return targets


def deny_message(deny):
    if deny.rule == "gate-lock-removal":
        return (
            f"kaarne-guard-kill: DENIED [{deny.rule}] {deny.detail}. "
            "The machine-wide gate lock belongs to whoever holds it -- usually ANOTHER session's daemon gate job, "
            "which a raw rm/rmdir/Remove-Item/mv voids mid-run (incident 2026-10-21 10:53Z: an Implementer's "
            "`rm -rf` of the lock directory after its own failed `gate take` voided another lane's full gate in "
            "its exclusive phase; cancelled 10:55:03Z, restarted 11:01Z). Release ONLY a lock you took yourself, with "
            "`kaarne.exe gate release --owner \"<the text your gate take --owner used>\" [--dir <gate-lock dir>]` "
            "(it refuses a non-holder, a daemon job's lock and a lock with no owner.txt), and only when your own "
            "`gate take` succeeded (strict if/else, never a trailing unconditional release). A daemon job's lock is "
            "released by that job or by `build(action=\"cancel\")` on YOUR OWN job. A lock that looks stuck is the "
            "owner's call: report it, do not delete it. Implementers never touch the gate protocol or the gate-lock "
            "directory beyond `gate take` / `gate release`; the task Verifier and the daemon job do."
        )
    if deny.rule.startswith("daemon-control"):
        return (
            f"kaarne-guard-kill: DENIED [{deny.rule}] {deny.detail}. "
            "Sanctioned for scratch daemons: run kaarne.exe --stop / --restart / --detach with `--port <N>`, N a "
            "literal scratch port written in the command (e.g. `--port 38627`, never `$PORT`, `${PORT:-...}` or "
            "empty), and KAARNE_HOME set to your own scratch home; check a recorded pid is ^[0-9]+$ before you use "
            "it. The production daemon is stopped, restarted and started only by the owner "
            "(scripts/dev/deploy-build.bat, scripts/dev/run-live-server.bat). The incident of 2026-10-20: a scratch script's "
            "`kaarne.exe --stop --port $PORT` with an inherited PORT=8779 stopped production for 31 min."
        )
    if deny.rule == "bare-node-test":
        return (
            f"kaarne-guard-kill: DENIED [{deny.rule}] {deny.detail}. "
            "A hand-run `node --test` has no memory cap, no timeout, no tree record and no job log (incident "
            "2026-11-19: ten of them, one reached 113 GB and took the session down). Run the web suite "
            "as a build job instead: `build(action=\"webtest\")` (the whole suite, seconds; `build(action=\"wait\", "
            "jobId=..., until=\"terminal\")` for the verdict), and `scope=\"browser\"` for the browser scenarios. "
            "The build tool cannot run ONE file or a name pattern today (webtest takes no targets). "
            "Until it can, one explicit file is allowed when it carries both "
            "bounds, e.g. `node --max-old-space-size=2048 --test --test-timeout=120000 web/<name>.test.mjs` "
            f"(a file, no glob or directory, --test-timeout <= {NODE_TEST_MAX_TIMEOUT_MS} ms, --max-old-space-size "
            f"<= {NODE_TEST_MAX_HEAP_MB} MB; `timeout <n>` alone is not a bound: under Git Bash it did not end the "
            "native node). If a test hangs: do not start it again -- report it with the job id (or the pid), read the "
            "code, and stop only a process you started, by its pid, never by image name or window title."
        )
    unresolved_target_guidance = ""
    if deny.rule == "unresolved-target":
        unresolved_target_guidance = (
            "For a worker's OWN stand-in (a process YOU spawned in THIS shell), the documented pattern is "
            "`kill $!` / `kill $SP` on the MSYS pid captured at spawn time when it is an MSYS program (sleep, a bash "
            "subshell); a native Windows program is stopped by its one Windows pid, with no tree: read "
            "`cat /proc/$SP/winpid`, then `taskkill //PID <that number> //F` written as a literal, without //T. Never "
            "`taskkill //PID <shell-variable>`, which this guard refuses as an unresolved target it cannot verify "
            "before it runs. "
        )
    if deny.rule == "shared-image-not-yours":
        unresolved_target_guidance = (
            "OWN-ORPHAN PROOF: a runaway child of YOUR OWN Bash call (a `( cmd > log ) &` subshell, "
            "nohup, setsid) may be stopped by its one literal pid, `taskkill //PID <pid> //F` without //T, when ALL "
            "hold: its image is a tool (node, python, git, ninja, a test binary, bash/sh), it started after this "
            "session's claude.exe, its live parent chain reaches no other claude.exe and no kaarne daemon/agent host, "
            "and its current directory is inside THIS session's worktree. A process in another directory, an older "
            "one (a reused pid), a daemon build job (use build action=\"cancel\") or an image outside that list stays "
            "refused. "
        )
    return (
        f"kaarne-guard-kill: DENIED [{deny.rule}] {deny.detail}. "
        "Standing rule: kill ONLY a PID you captured when YOU spawned the process "
        "(`taskkill //PID <pid> //F`, `kill $!`); never by image name, window title or filter; never a console "
        "host (WindowsTerminal/OpenConsole/conhost), explorer, kaarne-desktop, a browser/IDE, sccache, the live "
        "kaarne daemon, or a cmd/powershell/claude/kaarne/kaarne_tests you did not spawn. "
        f"{unresolved_target_guidance}"
        "To test console-close/"
        "Ctrl behaviour, own the console: spawn it yourself with CREATE_NEW_CONSOLE (or conhost.exe) from the "
        "test and act only on that PID. If you cannot prove ownership, leave it running and report the PID. "
        f"{LESSONS}"
    )


def report_refusal(reason, command):
    """Best-effort audit line via the daemon, same route kaarne-guard-git.sh uses."""
    url = brand_env("DAEMON_URL")
    token = brand_env("DAEMON_TOKEN")
    if not url or not token:
        return
    try:
        import urllib.request
        payload = json.dumps({
            "sessionId": brand_env("AGENT_SESSION_ID"),
            "role": brand_env("AGENT_ROLE"),
            "reason": reason,
            "command": command,
        }).encode("utf-8")
        request = urllib.request.Request(url.rstrip("/") + "/internal/agent-session-guard-refusals", data=payload,
                                         headers={"Authorization": "Bearer " + token,
                                                  "Content-Type": "application/json",
                                                  # Own-client handshake: the daemon only
                                                  # advises on a mismatch; a test pins 1 == kInternalProtocol.
                                                  "X-Kaarne-Client-Build": "hooks/kaarne-guard-kill.py",
                                                  "X-Kaarne-Client-Protocol": "1"}, method="POST")
        urllib.request.urlopen(request, timeout=3).read()
    except Exception:
        pass  # audit trail only -- never changes the decision


def read_msys_map(argv):
    msys_map = {}
    if "--msys-map" in argv and argv.index("--msys-map") + 1 < len(argv):
        try:
            with open(argv[argv.index("--msys-map") + 1], "r", encoding="utf-8") as f:
                for line in f:
                    parts = line.split()
                    if len(parts) == 2 and parts[0].isdigit() and parts[1].isdigit():
                        msys_map[int(parts[0])] = int(parts[1])
        except OSError:
            pass
    return msys_map


def main(argv):
    raw = sys.stdin.buffer.read().decode("utf-8", errors="replace")
    tool_name = ""
    command = raw  # unparseable input: scan the raw blob -- over-inclusive on purpose
    cwd = None
    try:
        data = json.loads(raw)
        tool_name = data.get("tool_name", "") or ""
        if isinstance(data.get("cwd"), str):
            cwd = data["cwd"]
        tool_input = data.get("tool_input", {})
        if isinstance(tool_input, dict) and isinstance(tool_input.get("command"), str):
            command = tool_input["command"]
    except Exception:
        pass
    if tool_name and tool_name not in ("Bash", "PowerShell"):
        return 0
    ctx = Context(read_msys_map(argv), cwd)
    try:
        for pid, how in analyze_text(command, "ps" if tool_name == "PowerShell" else "bash", ctx):
            ctx.check_pid(pid, how)
    except Deny as deny:
        reason = deny_message(deny)
        report_refusal(reason, command)
        sys.stderr.write(reason + "\n")
        return 2
    except Exception as error:  # a guard bug fails toward safety -- for a kill- or gate-shaped command
        try:
            judged = KILL_WORD_RE.search(command) or gate_shaped(command)
        except Exception:
            judged = True
        if not judged:
            return 0  # reached the analyzer only for ADVICE (`timeout`): advice is not a safety gate
        sys.stderr.write(deny_message(Deny("guard-internal-error", f"the kill guard could not analyze this command "
                                                                   f"({type(error).__name__}: {error})")) + "\n")
        return 2
    if ctx.advice:
        sys.stdout.write(advice_output(ctx.advice) + "\n")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
