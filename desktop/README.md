# kaarne desktop shell

A thin [Tauri 2](https://v2.tauri.app) window around the Kaarne dashboard.
It bundles **no frontend**: the webview loads
`http://<server>:8779` straight off `kaarned`, so the SPA in `web/` and the
`/api/*` surface are the single implementation for browser and desktop
alike. Rust exists only in this directory, at build time — `kaarned` stays
pure C++.

## Server address resolution (most explicit wins)

1. `KAARNE_URL` environment variable — same variable the team-shape MCP
   client config uses.
2. `kaarne-desktop.json` next to the executable: `{"serverUrl": "http://nas.lan:8779"}`
3. Default: `http://127.0.0.1:8779`

## Cache, versions and recovery

The shell self-heals through a version-aware cache, dirty-state
recovery and a launch guard — the incident this closes: a plain
Cache-Control-less static mount let WebView2 keep serving a cached
`app.js` that imported a module `web/` had since deleted, so a server
update silently blanked the dashboard until someone found and cleared
`%LOCALAPPDATA%\io.kaarne.desktop\EBWebView`'s cache by hand. Five
independent layers now cover that failure class and its neighbors —
each stands alone, so losing any one of them still leaves the others
in place:

- **Layer A — server sends `Cache-Control: no-cache`.** `kaarned`'s `/`
  static mount (`src/kaarne/Mcp/HttpServer.cpp`) sends `Cache-Control:
  no-cache` on every response under the mount — `web/` assets and
  `index.html` alike, one header for the whole mount, not a separate
  `no-store` for `index.html`. ETag/Last-Modified still come from
  httplib as before, so a revalidated request is a cheap 304, not a
  full re-fetch. This protects every client (browser or shell) forever
  after, independent of the shell-side layers below.
- **Layer B — version-aware launch.** Before the main window becomes
  visible, the shell does a `GET {server_url}/api/version` (3s
  timeout) and compares the response against what it last recorded for
  that server's origin. `/api/version` is public/unauthenticated (same
  posture as `/healthz`) and returns, among other keys:
  ```json
  {"version": "<kaarne::kVersion>", "web": {"fingerprint": "<hex>", "computedAt": "<iso8601>"} }
  ```
  The launch check compares the daemon's version and `web.fingerprint`.
  `web` is `null` when the server has no `web/` mounted at all
  (web-less `kaarned`). `web.fingerprint` is a stat-hash (relative path
  + size + mtime of every file under the mounted web root, not file
  content) recomputed on a cheap re-scan and cached for 2s server-side;
  the same object is echoed at `/api/status`'s `version.web` for the
  dashboard's own Status page. On a mismatch (or no prior record for
  this origin), the shell clears the **web caches** of the WebView2
  profile (`clear_web_caches()`, see "What a clear removes" below)
  before navigating — the stored preferences in `localStorage` are
  kept — and only persists
  the new record once that reload actually finishes loading — a load
  that never finishes leaves nothing persisted, so the next launch
  retries the clear rather than assuming it worked. A 404 (an older
  server that predates this route, or the mock harness) is treated as
  "unknown version": cleared once, then remembered as unknown so it
  isn't re-cleared on every single launch.
- **Layer C — dirty-state detector.** An `initialization_script`
  (`SHELL_GUARD_JS`) runs on every page the shell loads — the main
  window and every "Open in kaarne window" popup alike. It watches for
  two symptoms of a stale profile slipping past Layer B: a
  `<script type=module>` load failure (a capturing `error` listener,
  since module load failures don't bubble) and, as a backstop, the
  `#app` root still being empty 4 seconds after load. Either one
  redirects same-origin to `/__kaarne-shell/stale`, a path the shell's
  `on_navigation` handler intercepts before it ever reaches `kaarned` —
  first time, it clears the web caches (storage kept) and reloads; a
  second failure in the same window (tracked per-window in the shell,
  not globally — one counter per main window and per popup; the script
  itself only makes sure one page reports once) shows a minimal inline
  "kaarne couldn't load" page instead of looping. That page has two
  links: **Reload**, and **Clear all data and reload (also resets saved
  preferences)** — the one full clear the shell still does.
- **Layer D — View menu.** Reload (`Ctrl+R` and `F5` — one accelerator
  per `MenuItem`, both dispatch identically), Hard reload / clear
  cache (`Ctrl+Shift+R`; the web caches only, storage kept), and DevTools (`F12`) — DevTools only appears
  in a debug build or when `KAARNE_DESKTOP_DEVTOOLS` is set in the
  environment (an escape hatch for troubleshooting a release build
  without rebuilding). The same menu is shared by the main window and
  every popup.
- **Layer E — launch guard.** If the `/api/version` probe never
  reaches a listening server at all (connection refused, timed out, or
  the host didn't resolve — not a 404, which is a different case
  above), the window's very first navigation goes to a tiny built-in
  page instead of ever giving WebView2 a chance to show its own grey
  connection-error screen. That page is served from a registered
  `kaarne-shell://` custom protocol, not a `data:` URL — the vendored
  `wry`/`tauri` sources reject `data:` as a top-level webview
  navigation outright, and a custom protocol needs no new dependency.
  Its **Retry** button re-probes `/api/version` via
  `/__kaarne-shell/retry`; still unreachable re-shows the guard page,
  anything else (including a 404 — Layer B/C's problem, not this
  layer's) navigates to the real server.

The `/__kaarne-shell/*` pseudo-paths `on_navigation` actually
intercepts (never reaching `kaarned` — the handler returns `false` for
all of them): `stale`, `hard-reload`, `reload`, `retry`. These are not
real server routes; they exist only inside the shell's own navigation
handler. The shell's own pages and scripts navigate to this prefix only. It
sets the marks `window.__kaarneShellOpenHtml` / `window.__kaarneShellBuild`
and answers with the event `kaarne-shell-open-html`. `web/` must never link to them directly.

**What a clear removes.**
The dashboard keeps its preferences in `localStorage` of the WebView2
profile: the menu's open and pinned areas, the theme, the menu width
and the rest. The shell used to clear the whole profile
(`ICoreWebView2Profile2::ClearBrowsingDataAll`), so every update of
the web files reset all of them. Now:

| Trigger | What is cleared |
|---|---|
| Layer B: the server's version or web fingerprint changed (or no record yet) | web caches only |
| Layer C: first stale report in a window | web caches only |
| Layer D: View → Hard reload (`Ctrl+Shift+R`) | web caches only |
| The failure page's link "Clear all data and reload (also resets saved preferences)" (`/__kaarne-shell/hard-reload`) | everything: caches, `localStorage`, IndexedDB, cookies |

"Web caches only" is `ICoreWebView2Profile2::ClearBrowsingData` with
the kinds `DISK_CACHE | CACHE_STORAGE | SERVICE_WORKERS` (`0x8110`;
`WEB_CACHE_KINDS` in `main.rs`, pinned by a test that no storage kind
is in it). If the WebView2 runtime refuses that call, the shell falls
back to the full clear. Each clear writes one `shell: web clear in
<window>: …` line to the shell's log file (see "Daemon-down alert and restart") saying which it did: `caches
only … stored preferences kept`, `FULL clear, stored preferences reset
-- the caches-only call was not available: <why>`, or `NOTHING cleared
-- <why>`.

What this gives up: a stale module that some storage held, and not the
HTTP cache, survives a caches-only clear. Layer C still catches the
page that then fails to load, and its failure page offers the full
clear. A page that loads but misbehaves because of a stored value has
no menu item that resets storage; DevTools (Application → Storage) or
removing `%LOCALAPPDATA%\io.kaarne.desktop\EBWebView` by hand does.

**State file:** a JSON file in the shell's data directory, one directory below
[`app.path().app_data_dir()`](https://docs.rs/tauri/2/tauri/path/struct.PathResolver.html#method.app_data_dir)
— the same directory `tauri-plugin-window-state` already writes its
own file to. On Windows this resolves through the `dirs` crate's
`data_dir()`, which is `FOLDERID_RoamingAppData`, i.e.
**`%APPDATA%\io.kaarne.desktop\`** — the
**roaming** profile directory, *not* `%LOCALAPPDATA%` (confirmed by
reading `tauri-2.11.5/src/path/desktop.rs` and the vendored `dirs`/
`dirs-sys` crates directly; an earlier draft of this doc assumed
`%LOCALAPPDATA%` by analogy with the WebView2 cache itself, which
*does* live under `%LOCALAPPDATA%\io.kaarne.desktop\EBWebView` — a
different directory entirely). Shape:
```json
{
  "servers": {
    "http://127.0.0.1:8779": {
      "<version key>": "0.3.0",
      "web": "<hex fingerprint>",
      "seenAt": "2026-09-22T06:40:00Z"
    }
  }
}
```
keyed by server origin (the field holding the daemon version is shown as
`<version key>` above), so one shell pointed at multiple servers over
time (via `KAARNE_URL`/`kaarne-desktop.json`) keeps a separate record
per origin without clobbering the others. Best-effort: a write failure
(locked file, missing directory) is logged and otherwise ignored — the
next launch's probe simply mismatches again and retries the clear.

**Existing installs, upgrading into this shell for the first time,
will see exactly one WebView2 cache clear** on first launch: there is
no prior entry for the server's origin in a state file that doesn't
exist yet, so Layer B's "no prior record" branch fires once, clears,
and persists — every launch after that is a normal version-compare
against the now-recorded entry.

## Menu bar: hide it, peek at it

The native menu bar (View, Server) can be hidden: **View -> Hide menu bar**.
The choice is saved as `hideMenuBar` in the desktop settings file
(the shell's settings file, next to the daemon-alert mute) and applies to
every window, including pop-outs opened later; it is honoured at startup.

- **Alt** (pressed and released alone, as in a browser) or **F10** shows the bar
  again; the next click, key press, menu action or loss of window focus hides it
  once more. The webview owns the keyboard, so the page reports those keys to the
  shell through the same cancelled `/__kaarne-shell/...` navigation the failure page
  links use (`MENU_BAR_KEY_JS`, `menu_bar.rs`); the page still has no IPC. The
  peeked bar is for the mouse; it is not put into keyboard menu mode.
- **Accelerators keep working while the bar is hidden** (F5, Ctrl+R, Ctrl+Shift+R,
  F12 with DevTools): they run from the menu's accelerator table, which hiding the
  bar (`SetMenu(NULL)`) does not touch. `menu_bar::accelerator_with_the_bar_hidden`
  pins that against muda. That work also found that **no accelerator of this menu
  ever fired before**: muda only binds an item's accelerator when the item is added
  to a submenu that is already attached, and the menu was built the other way round.
  `build_view_menu` now attaches the empty View submenu first.
- **Restart Kaarne server... / Mute the daemon-down alert** are in the Server menu, so
  a hidden bar means Alt -> Server. There is no web-UI copy of them: the page has no
  IPC to the shell, so one would need a new shell bridge.

## Links and new windows

A link that asks for a new window (`target=_blank`, `window.open()`, Shift+click,
the context menu's "Open link in new window") is classified in
`src/new_window.rs`, pure URL logic with its own tests:

| The link points at | What the shell does |
|---|---|
| the session pop-out route (`#/orchestrator/<id>/standalone`) | the transcript pop-out window |
| any other `#/` route of the server the shell is connected to | a second shell window, in the opener's scope |
| an `http(s)` URL of **another** origin | opens it in the **OS default browser**; no shell window |
| anything else: `/api/*`, `/__kaarne-shell/*` and other non-route paths on the server, `file:`, `javascript:`, `data:`, `blob:`, custom protocols | nothing (denied) |

The external hand-off is done by the shell itself (`open_in_os_browser` in
`main.rs`, the `open` crate; on Windows one `ShellExecuteExW` call with the
URL). No plugin is registered and `capabilities/default.json` is still empty.
Another port, another scheme or another spelling of the server's host
(`localhost` for `127.0.0.1`) is another origin, so such a link opens in the
browser. The shell cannot tell a click from a script's `window.open()` (the
webview layer does not pass that on), so both are handed off alike. Manual
check: with the shell running, click an `https://` link in a transcript or a
work item; the default browser opens it and the shell window stays where it was.

## Daemon-down alert and restart

The shell polls the server it shows: `GET <server>/api/version` (the daemon's public
identity route — `pid`, `commit`, `startedAt`; there is no `/api/health`) every 30 s
(`KAARNE_DESKTOP_POLL_SECS` overrides, whole seconds, clamped to 30–60 s). A daemon that was never
seen alive is judged on a confirming poll 5 s after the first failed probe, so its first alert lands
within 60 s even at the longest poll period. While the daemon answers, the shell
holds a process handle on its pid, so when it stops answering the shell can still read the
exit code. On failure it logs one line to the desktop's own log and raises an alert:

- **daemon-down** — the process is gone (one failed poll is enough), or nothing answers and
  no process is known (two polls). The alert shows pid, exit code, detection time and the
  last time the daemon answered, with **Yes = Restart**, **No = Open log**, **Cancel**.
- **daemon-unresponsive** — the process is alive but silent for two polls. Informational:
  a plain start would do nothing; use *Server > Restart Kaarne server…* (below).
- **daemon-up** — it answers again (logged only).

**Restart is start-only.** It runs `<kaarne.exe> --detach --port <p>` — what
`scripts/dev/run-live-server.bat` / `scripts/dev/deploy-build.bat` run — with the cwd and `KAARNE_*` launch
context the dead daemon recorded in `daemon-process.json` in the daemon's home folder
(a copy taken while the daemon was up is used when a clean exit removed the file). The home folder
is `KAARNE_HOME`, taken as it stands, when it is set and not empty; else `%USERPROFILE%\.kaarne`.
No other folder or variable spelling is looked at, and no pointer file in the folder is followed.
The exe is the one the record names, else the `kaarne.exe` beside `kaarne-desktop.exe`; nothing is hard-coded
to a build directory. It never signals or ends a process: before spawning it re-checks that
`/api/version` is silent and the record's pid (checked against its creation time) is not alive,
and it refuses otherwise. It does **not** use `kaarne.exe --restart`, which stops the old daemon
and, when that is stuck, ends the recorded process — that stays the explicit
*Server > Restart Kaarne server…* menu item. After the start the shell re-polls `/api/version`
and reports `back on :<port> pid <p> commit <c>`.

Nothing here restarts the daemon by itself; a person clicks Restart.

**Log** — the shell's log file, beside its state file (`%APPDATA%\io.kaarne.desktop\`),
one timestamped line per detection (`daemon-down`, `daemon-unresponsive`, `daemon-up`) and per
restart (`restart-requested`, `restart-result`), rotated to `.1` past 512 KiB. The daemon's own
startup line records its parent chain.

**Mute** — *Server > Mute the daemon-down alert* (saved as `muteDaemonAlert` in
the settings file in the same directory). It suppresses the alert only; detection and
its log line (`alert=muted`) stay. Diagnostic overrides: `KAARNE_DESKTOP_LOG`,
`KAARNE_DESKTOP_SETTINGS` (paths), `KAARNE_DESKTOP_MUTE_DAEMON_ALERT=1`.

**The alert is a tray notification.** On daemon-down the shell shows a red
"!" tray icon with a tooltip (pid, exit code), a Windows balloon, and a tray menu (right-click or
left-click the icon) with **Restart Kaarne daemon** (the same start-only restart as above, offered
only where the dialog's Yes = Restart is), **Open log**, and **Dismiss**. daemon-unresponsive
shows the same surface with Open log / Dismiss only, and its dialog is OK-only: no Restart, because a
frozen daemon still holds the port (the explicit *Server > Restart Kaarne server…* item is the path). The icon hides when the daemon answers again,
on Dismiss, and after a successful restart. If the tray cannot be created the alert falls back to
the original top-most dialog (Yes = Restart, No = Open log, Cancel), and the log records
`alert-surface=tray` or `alert-surface=dialog tray-unavailable: <why>`. The mute setting covers both
surfaces. The balloon is raised with `Shell_NotifyIconW` on the tray icon's window; if Windows
refuses it (Focus Assist / notifications off) the log says `balloon-failed` and the icon, tooltip
and menu are still there. Manual proof: run the shell against a scratch daemon, kill the daemon
(`KAARNE_DESKTOP_POLL_SECS=30`, the floor), watch for the icon + balloon, use each menu item.

**An alert that cannot be missed** (see the plan doc's follow-up section). On
daemon-down every open window's page is replaced by a plain banner (what happened, when, exit code,
**Restart** / **Open log**; shown even when muted), and a tray alert nobody acts on within 60 s raises
the top-most dialog (`alert-surface=dialog reason=unacknowledged`). When the daemon answers again the
windows go back to their pages. The daemon's next start posts one Inbox thread about an unexpected
death (pid, exit code, time, minutes down, daemon-control.log), never after a `--stop`.

Tests: `cargo test` in `desktop/src-tauri` (hermetic: a fake daemon endpoint, scripted process
states, a stand-in for `kaarne.exe`, a fake alert surface for the tray-or-dialog decision;
`.kaarne/build.json` lists the directory as a secondary cargo system). The real tray and balloon
need a desktop session and are not covered by cargo tests.

## Building

Prerequisites: a Rust toolchain (`rustup`, stable) and on Windows the
WebView2 runtime (ships with Windows 11). On Linux: `webkit2gtk-4.1` dev
packages — and note the verified caveat that Linux webview GPU
performance is the weak leg (NVIDIA/Wayland workarounds may apply).

```sh
cd desktop/src-tauri
cargo build          # debug binary: target/debug/kaarne-desktop.exe
cargo run            # build + launch against the resolved server URL
cargo build --release   # target/release/kaarne-desktop.exe
```

On Windows the build embeds the exe manifest/icon with the Windows SDK's
`rc.exe`. `build.rs` finds it by itself (newest `Windows Kits\10\bin\10.0.*\x64\rc.exe`,
`%WindowsSdkDir%`/`%WindowsSDKVersion%` first when set) unless you already set
`RC`/`RC_<target>` or have `rc.exe` on `PATH` — no hand-edited `PATH` is needed
from an IDE or cmd. (Without this, tauri-winres panics with "Are you sure you have
RC.EXE in your $PATH …": embed-resource only reads the 64-bit registry view, where
some machines point `KitsRoot10` at a folder with no `bin`.) The
`package.metadata does not exist` line in a failed build log is harmless upstream
tauri-winres output, not part of the failure.

Installers (NSIS on Windows) additionally need the Tauri CLI:

```sh
cargo install tauri-cli --locked   # once
cargo tauri build                  # produces target/release/bundle/
```

## Icon

The shell's icon is the kaarne mark (mark B, the raven head on a rounded
tile). Its source of truth is `web/assets/brand/kaarne-mark.svg`
(`web/assets/brand/README.md` has the brand rules); everything under
`icons/` is generated from it by `tools/brand/render.mjs` and committed:
`icon.ico` (16/24/32/48/64/128/256), `icon.png` (512), `32x32.png`,
`128x128.png`, `128x128@2x.png` and the `Square*Logo.png` / `StoreLogo.png`
set. To change it, edit the SVG and run `node tools/brand/render.mjs`
(`--check` verifies the committed set without rewriting it); `cargo tauri icon`
is not used and `icon.icns` / mobile sets are not generated (Windows is the
only supported platform).

Where the icon is used, all from `tauri.conf.json`:

- `bundle.icon` lists the PNGs and `icon.ico`. `tauri-build` embeds the first
  `.ico` as the executable's resource icon (Explorer, taskbar, Alt-Tab); the
  same file is Tauri's default window icon.
- Every window gets that default icon from Tauri itself
  (`manager/window.rs` sets it on any window built without an explicit
  `.icon()`), so the main window and every orchestrator popup built in
  `main.rs` carry it without code of their own.
- `bundle.windows.nsis.installerIcon` / `uninstallerIcon` give the NSIS installer
  and uninstaller the same icon.

## Security posture

The dashboard is a remote-origin page inside the webview, and
`capabilities/default.json` grants it **zero** permissions — no IPC, no
plugins, no filesystem. The shell is exactly a browser tab with its own
window and icon; sign-in and token storage remain the SPA's Screen 0 +
sessionStorage. Any future grant (e.g. an OS-keychain plugin for tokens)
is a per-platform decision that goes through a plan doc first.

The `tray-icon` cargo feature was reviewed that way: it adds Rust-side tray APIs and `core:tray:*`
permissions that no capability grants, so the remote origin still has zero IPC. Two tests pin
that (`capability_file_grants_nothing_to_the_remote_origin`,
`cargo_enables_the_tray_feature_but_no_notification_plugin`).
