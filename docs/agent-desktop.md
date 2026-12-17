# The agents' private desktop (Windows)

On Windows, the daemon starts every agent-session harness (the
`AgentSessionRegistry::start()`/`restart()` spawn, and the agent host when `agent_host_backend` puts the session there)
on its own private desktop: `kaarne-agents-<daemon pid>`, created once in the daemon's window station on the first
launch (`CreateDesktopW`, default security, so it is the same user's only) and kept for the daemon's lifetime.
`STARTUPINFO.lpDesktop` names it, and every descendant that names no desktop of its own inherits it: a conhost console
window (a `CREATE_NEW_CONSOLE` child, a console program started by a `DETACHED_PROCESS` parent), a GUI window or a message
box opened anywhere in the session's tree is created there. Nobody ever switches to that desktop, so the window never
shows on the owner's screen and never takes the foreground. Builds, git, probes, the interrupt helper and the "open a
terminal" button (Terminal.cpp) keep the daemon's desktop. The console helper still delivers Ctrl+C across the two
desktops (`AttachConsole` by pid). The first launch logs `agent-desktop created
<winsta>\<desktop>` to server.log, and every agent spawn line carries `desktop=agents`. When the desktop cannot be created
(a service session with no usable window station), or when `KAARNE_AGENT_DESKTOP=off`
is set in the daemon's environment (read on every launch), the line says why, and sessions start on the daemon's own
desktop as before. **What it does not cover:** a new console that conhost hands off to the default terminal application.
With Windows' default "let Windows decide", that is Windows Terminal, and the handoff goes to the already running
WindowsTerminal.exe on the owner's desktop, which takes the foreground. That happens whatever desktop or window station
the console's client runs on (measured with a private desktop and a private window station). The owner closes that gap with Settings > System > For
developers > Terminal = "Windows Console Host"; after that, a new console is a conhost window, and it lands on the
private desktop like any other. Two side effects come with it: a program that waits for a click (a GUI credential
prompt, a new editor or viewer process) waits invisibly until it is stopped by pid, and windows on the private desktop
cannot be inspected by eye.
