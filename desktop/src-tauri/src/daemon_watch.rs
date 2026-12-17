// SPDX-License-Identifier: AGPL-3.0-or-later
// The daemon-down alert and restart: an alert and a one-click restart, a human
// in the loop -- nothing here ever restarts the daemon by itself.
//
// The desktop polls the daemon it shows and, when it stops answering, records
// WHAT happened (pid, exit code while the OS still has it, the last time it
// answered), writes one line to the desktop's own log and raises an alert.
// DETECTION IS NEVER MUTED: the mute setting only suppresses the alert
// (`handle_event`).
//
// Liveness is GET /api/version, the daemon's public identity route (there is
// no /api/health: HttpServer.cpp says so): it answers `pid`, `commit` and
// `startedAt` without a DB read. While the daemon is up the watcher keeps a
// process handle to that pid, which is what lets GetExitCodeProcess still
// answer after the process is gone.
//
// This file is the platform-neutral core (state machine, probe parsing, log
// and mute settings, alert text, the poll loop) plus, on Windows, the process
// tracker and the alert dialog (`native`). The start-only restart is
// daemon_start.rs.

use serde_json::Value;
use std::path::{Path, PathBuf};
use std::sync::atomic::{AtomicBool, Ordering};
use std::time::Duration;
use tauri::Url;

/// Poll period. 30 s keeps detection inside 60 s.
pub const DEFAULT_POLL: Duration = Duration::from_secs(30);
/// The override is clamped to this range (whole seconds).
pub const MIN_POLL: Duration = Duration::from_secs(30);
pub const MAX_POLL: Duration = Duration::from_secs(60);
/// Env var (restart::brand_env name) that overrides the poll period, in whole
/// seconds, clamped to 30..=60 (diagnostics; an unparseable value falls back to the default).
pub const POLL_ENV: &str = "DESKTOP_POLL_SECS";
/// Wait before the confirming second poll of a failed probe that has not yet
/// been judged (daemon never seen alive, or alive but silent). It keeps the
/// first detection inside 60 s even at the longest poll period.
pub const CONFIRM_DELAY: Duration = Duration::from_secs(5);
/// Env var (restart::brand_env name) that overrides where the desktop's own log is written.
pub const LOG_ENV: &str = "DESKTOP_LOG";
/// Env var (restart::brand_env name) that overrides where the desktop's settings file lives.
pub const SETTINGS_ENV: &str = "DESKTOP_SETTINGS";
/// Env var (restart::brand_env name) that forces the alert muted (detection and its log line stay).
pub const MUTE_ENV: &str = "DESKTOP_MUTE_DAEMON_ALERT";
pub const LOG_FILE_NAME: &str = "kaarne-desktop.log";
pub const SETTINGS_FILE_NAME: &str = "kaarne-desktop-settings.json";
const PROBE_TIMEOUT: Duration = Duration::from_secs(3);
const LOG_ROTATE_BYTES: u64 = 512 * 1024;

pub fn poll_interval_from(value: Option<&str>) -> Duration {
    value
        .and_then(|text| text.trim().parse::<u64>().ok())
        .map_or(DEFAULT_POLL, |secs| Duration::from_secs(secs).clamp(MIN_POLL, MAX_POLL))
}

// ---------------------------------------------------------------------------
// What the daemon says about itself.
// ---------------------------------------------------------------------------

#[derive(Debug, Clone, PartialEq)]
pub struct Identity {
    pub pid: Option<u64>,
    pub commit: Option<String>,
    pub started_at: Option<String>,
}

pub fn parse_identity(body: &str) -> Result<Identity, String> {
    let value: Value = serde_json::from_str(body).map_err(|err| format!("not JSON ({err})"))?;
    if !value.is_object() || value.get("version").is_none() {
        return Err("not a Kaarne identity answer".to_owned());
    }
    let text = |key: &str| value.get(key).and_then(Value::as_str).filter(|s| !s.is_empty()).map(str::to_owned);
    Ok(Identity { pid: value.get("pid").and_then(Value::as_u64), commit: text("commit"), started_at: text("startedAt") })
}

/// One probe of `GET <server>/api/version`.
pub fn fetch_identity(server_url: &Url) -> Result<Identity, String> {
    let endpoint = server_url.join("/api/version").map_err(|err| err.to_string())?;
    match ureq::get(endpoint.as_str()).timeout(PROBE_TIMEOUT).call() {
        Ok(response) => {
            let body = response.into_string().map_err(|err| format!("unreadable body ({err})"))?;
            parse_identity(&body)
        }
        Err(ureq::Error::Status(code, _)) => Err(format!("HTTP {code}")),
        Err(err) => Err(err.to_string()),
    }
}

// ---------------------------------------------------------------------------
// The state machine.
// ---------------------------------------------------------------------------

#[derive(Debug, Clone, PartialEq)]
pub enum ProcState {
    Alive,
    /// The process is gone; `code` is its exit code when the OS still gave it.
    Exited { code: Option<u32> },
    /// Could not be told (no pid known, or no access).
    Unknown,
}

/// Everything the watcher needs from the outside world; the tests drive it
/// with fakes, `native::WinEnv` is the real one.
pub trait Env {
    fn health(&mut self) -> Result<Identity, String>;
    /// The daemon answered with this pid: hold a handle on it so its exit
    /// code outlives it.
    fn track(&mut self, pid: u64);
    /// Called on every answered poll (the real env snapshots daemon-process.json here).
    fn healthy(&mut self, _identity: &Identity) {}
    fn process(&mut self, pid: u64) -> ProcState;
    /// The pid daemon-process.json names for this server, for a daemon that
    /// was never seen alive by this desktop.
    fn recorded_pid(&mut self) -> Option<u64>;
}

#[derive(Debug, Clone, PartialEq)]
pub struct Facts {
    pub pid: Option<u64>,
    pub exit_code: Option<u32>,
    pub last_heartbeat: Option<String>,
    pub detected_at: String,
    /// Why the probe failed (the transport error), for the log.
    pub reason: String,
}

#[derive(Debug, Clone, PartialEq)]
pub enum Event {
    /// The daemon process is gone (or nothing answers and no process is known).
    Down(Facts),
    /// The process is alive but has stopped answering (frozen or wedged).
    Unresponsive(Facts),
    /// It answers again.
    Recovered(Identity),
}

#[derive(Clone, Copy, PartialEq, Debug)]
enum State {
    Unknown,
    Up,
    Down,
    Unresponsive,
}

pub struct Watcher {
    state: State,
    failures: u32,
    last_up: Option<(Identity, String)>,
}

impl Default for Watcher {
    fn default() -> Self {
        Self::new()
    }
}

impl Watcher {
    pub fn new() -> Self {
        Self { state: State::Unknown, failures: 0, last_up: None }
    }

    /// True while a failed probe is waiting for its confirming second poll
    /// (no verdict yet, and nothing has been reported for this outage).
    pub fn confirming(&self) -> bool {
        self.failures > 0 && matches!(self.state, State::Unknown | State::Up)
    }

    /// One poll. Emits an event only on a transition, so a daemon that stays
    /// down is reported once, not every 30 s.
    pub fn tick(&mut self, now: &dyn Fn() -> String, env: &mut dyn Env) -> Option<Event> {
        match env.health() {
            Ok(identity) => {
                if let Some(pid) = identity.pid {
                    env.track(pid);
                }
                let was = self.state;
                self.state = State::Up;
                self.failures = 0;
                self.last_up = Some((identity.clone(), now()));
                env.healthy(&identity);
                matches!(was, State::Down | State::Unresponsive).then_some(Event::Recovered(identity))
            }
            Err(reason) => {
                self.failures += 1;
                let known_pid = self.last_up.as_ref().and_then(|(identity, _)| identity.pid);
                let pid = known_pid.or_else(|| env.recorded_pid());
                let process = pid.map_or(ProcState::Unknown, |pid| env.process(pid));
                let facts = |exit_code: Option<u32>| Facts {
                    pid,
                    exit_code,
                    last_heartbeat: self.last_up.as_ref().map(|(_, at)| at.clone()),
                    detected_at: now(),
                    reason: reason.clone(),
                };
                let (next, event) = match process {
                    // The process itself is gone: one failed poll is proof enough.
                    ProcState::Exited { code } => (State::Down, Some(Event::Down(facts(code)))),
                    // Alive but silent: two polls in a row before calling it wedged.
                    ProcState::Alive if self.failures >= 2 => (State::Unresponsive, Some(Event::Unresponsive(facts(None)))),
                    // No pid to check: two polls in a row.
                    ProcState::Unknown if self.failures >= 2 => (State::Down, Some(Event::Down(facts(None)))),
                    _ => (self.state, None),
                };
                if next == self.state {
                    return None;
                }
                self.state = next;
                event
            }
        }
    }
}

/// How long the loop sleeps after a tick: the full interval, except while a
/// failed probe awaits its confirming poll, which comes after `CONFIRM_DELAY`.
pub fn next_wait(watcher: &Watcher, interval: Duration) -> Duration {
    if watcher.confirming() {
        interval.min(CONFIRM_DELAY)
    } else {
        interval
    }
}

/// The poll loop: tick, sleep `next_wait` (in short steps, so `stop` is honoured
/// promptly), repeat.
pub fn run_loop(
    env: &mut dyn Env,
    interval: Duration,
    stop: &AtomicBool,
    now: &dyn Fn() -> String,
    sink: &mut dyn FnMut(Event),
) {
    let mut watcher = Watcher::new();
    while !stop.load(Ordering::SeqCst) {
        if let Some(event) = watcher.tick(now, env) {
            sink(event);
        }
        let wait = next_wait(&watcher, interval);
        let mut slept = Duration::ZERO;
        while slept < wait && !stop.load(Ordering::SeqCst) {
            let step = Duration::from_millis(50).min(wait - slept);
            std::thread::sleep(step);
            slept += step;
        }
    }
}

// ---------------------------------------------------------------------------
// Log lines, alert text, mute.
// ---------------------------------------------------------------------------

fn opt<T: std::fmt::Display>(value: &Option<T>) -> String {
    value.as_ref().map_or("unknown".to_owned(), ToString::to_string)
}

/// The desktop log line for an event (no timestamp; `append_log` adds it).
pub fn log_text(event: &Event, port: u16, muted: bool) -> String {
    match event {
        Event::Down(f) => format!(
            "daemon-down port={port} pid={} exitCode={} lastHeartbeat={} detectedAt={} reason=\"{}\" alert={}",
            opt(&f.pid),
            opt(&f.exit_code),
            f.last_heartbeat.as_deref().unwrap_or("never"),
            f.detected_at,
            f.reason,
            if muted { "muted" } else { "shown" }
        ),
        Event::Unresponsive(f) => format!(
            "daemon-unresponsive port={port} pid={} lastHeartbeat={} detectedAt={} reason=\"{}\" alert={}",
            opt(&f.pid),
            f.last_heartbeat.as_deref().unwrap_or("never"),
            f.detected_at,
            f.reason,
            if muted { "muted" } else { "shown" }
        ),
        Event::Recovered(id) => format!("daemon-up port={port} pid={} commit={}", opt(&id.pid), id.commit.as_deref().unwrap_or("unknown")),
    }
}

/// The alert for a dead daemon: every fact the log line has, plus what the
/// three buttons do.
/// Whether the alert can offer Restart, and if not why.
#[derive(Debug, Clone, Copy, PartialEq)]
pub enum Restartable {
    Yes,
    /// The server this window shows is on another computer.
    Remote,
    /// Local, but no daemon-process.json and none seen while the daemon was up.
    NoRecord,
}

pub fn down_alert_text(facts: &Facts, port: u16, restartable: Restartable) -> String {
    let exit = match facts.exit_code {
        Some(code) => format!("{code} (0x{code:X})"),
        None => "not available".to_owned(),
    };
    let mut text = format!(
        "The Kaarne daemon on port {port} is down.\n\n\
         Process id:      {}\n\
         Exit code:       {exit}\n\
         Detected:        {}\n\
         Last heartbeat:  {}\n",
        opt(&facts.pid),
        facts.detected_at,
        facts.last_heartbeat.as_deref().unwrap_or("never seen alive by this window"),
    );
    match restartable {
        Restartable::Yes => text.push_str(&[
            "",
            "Yes = Restart: start a new daemon the way the old one was started.",
            "      It only starts a process; it stops and kills nothing.",
            "No = Open log",
            "Cancel = Dismiss",
        ].join("
")),
        Restartable::Remote => text.push_str(
            "
This window shows a server on another computer: restart it on the machine it runs on.
Yes = Open log.  No / Cancel = Dismiss.",
        ),
        Restartable::NoRecord => text.push_str(
            "
There is no daemon-process.json and this window never saw the daemon running, so it does not know how the daemon was started.              Start it the way you normally do (scripts/dev/run-live-server.bat).
Yes = Open log.  No / Cancel = Dismiss.",
        ),
    }
    text
}

pub fn unresponsive_alert_text(facts: &Facts, port: u16) -> String {
    format!(
        "The Kaarne daemon on port {port} is running (pid {}) but has stopped answering since {}.\n\n\
         It is not dead, so a plain start would do nothing. If it stays stuck, use Server > Restart Kaarne server… \
         (that stops it and, if it is frozen, ends that one recorded process).",
        opt(&facts.pid),
        facts.last_heartbeat.as_deref().unwrap_or("it was first checked"),
    )
}

/// Event -> log line (always) and alert (unless muted). The two sinks are
/// injected so the rule "mute never suppresses detection" is a unit test.
pub fn handle_event(event: &Event, port: u16, muted: bool, log: &mut dyn FnMut(String), alert: &mut dyn FnMut(&Event)) {
    let alerting = matches!(event, Event::Down(_) | Event::Unresponsive(_));
    log(log_text(event, port, muted && alerting));
    if alerting && !muted {
        alert(event);
    }
}

pub fn parse_muted(text: &str) -> bool {
    serde_json::from_str::<Value>(text).ok().and_then(|v| v.get("muteDaemonAlert").and_then(Value::as_bool)).unwrap_or(false)
}

/// The saved setting alone (what the menu toggles).
pub fn file_muted(settings_path: &Path) -> bool {
    std::fs::read_to_string(settings_path).ok().is_some_and(|text| parse_muted(&text))
}

/// The saved setting, or the env override.
pub fn is_muted(settings_path: Option<&Path>) -> bool {
    let env_forced = crate::restart::brand_env(MUTE_ENV).is_some_and(|v| !v.is_empty() && v != "0");
    env_forced || settings_path.is_some_and(file_muted)
}

/// Rewrites only the `muteDaemonAlert` key, keeping any other key in the file.
pub fn write_muted(settings_path: &Path, muted: bool) -> std::io::Result<()> {
    let mut value = std::fs::read_to_string(settings_path)
        .ok()
        .and_then(|text| serde_json::from_str::<Value>(&text).ok())
        .filter(Value::is_object)
        .unwrap_or_else(|| serde_json::json!({}));
    value["muteDaemonAlert"] = Value::Bool(muted);
    if let Some(dir) = settings_path.parent() {
        std::fs::create_dir_all(dir)?;
    }
    std::fs::write(settings_path, serde_json::to_string_pretty(&value).unwrap_or_default())
}

/// Appends `<timestamp> <text>` to the desktop's own log (rotated to `.1`
/// past 512 KiB). Best effort: a failure goes to stderr, never to the caller.
pub fn append_log(path: &Path, timestamp: &str, text: &str) {
    use std::io::Write;
    if let Some(dir) = path.parent() {
        let _ = std::fs::create_dir_all(dir);
    }
    if std::fs::metadata(path).is_ok_and(|m| m.len() > LOG_ROTATE_BYTES) {
        let mut rotated = path.as_os_str().to_owned();
        rotated.push(".1");
        let _ = std::fs::rename(path, rotated);
    }
    let result = std::fs::OpenOptions::new().create(true).append(true).open(path).and_then(|mut file| writeln!(file, "{timestamp} {text}"));
    if let Err(err) = result {
        eprintln!("[kaarne-shell] cannot write {}: {err}", path.display());
    }
}

/// Where the desktop's own log and settings live: the env override, else the
/// app data directory the other desktop state files already use.
pub fn resolve_path(env_name: &str, app_data_dir: Option<PathBuf>, file_name: &str) -> Option<PathBuf> {
    crate::restart::brand_env(env_name).filter(|v| !v.is_empty()).map(PathBuf::from).or_else(|| app_data_dir.map(|dir| dir.join(file_name)))
}

#[cfg(windows)]
pub mod native {
    use super::*;
    use crate::daemon_start;
    use crate::daemon_tray::{self, AlertAck, AlertQueue, AlertSurface, BannerAction, BannerState, TrayAction, TrayAlert};
    use crate::restart;
    use std::collections::HashMap;
    use std::sync::atomic::AtomicBool;
    use std::sync::Arc;
    use tauri::Manager;
    use windows_sys::Win32::Foundation::{CloseHandle, GetLastError, FILETIME, HANDLE, WAIT_OBJECT_0};
    use windows_sys::Win32::System::Threading::{
        GetExitCodeProcess, GetProcessTimes, OpenProcess, WaitForSingleObject, PROCESS_QUERY_LIMITED_INFORMATION, PROCESS_SYNCHRONIZE,
    };
    use windows_sys::Win32::UI::Shell::{Shell_NotifyIconW, NIF_INFO, NIIF_ERROR, NIIF_WARNING, NIM_MODIFY, NOTIFYICONDATAW};
    use windows_sys::Win32::UI::WindowsAndMessaging::{
        MessageBoxW, IDNO, IDYES, MB_ICONERROR, MB_ICONINFORMATION, MB_ICONWARNING, MB_OK, MB_SETFOREGROUND, MB_TOPMOST, MB_YESNOCANCEL,
    };

    const ERROR_INVALID_PARAMETER: u32 = 87;
    const CAPTION_DOWN: &str = "Kaarne daemon down";
    const CAPTION_RESTART: &str = "Kaarne daemon restart";
    const CAPTION_UNRESPONSIVE: &str = "Kaarne daemon not responding";

    struct OwnedHandle(HANDLE);
    // SAFETY: a process handle is just a kernel object reference; the watcher
    // thread is its only user.
    unsafe impl Send for OwnedHandle {}
    impl Drop for OwnedHandle {
        fn drop(&mut self) {
            // SAFETY: the handle came from OpenProcess and is closed once.
            unsafe { CloseHandle(self.0) };
        }
    }

    fn filetime_value(time: FILETIME) -> u64 {
        (u64::from(time.dwHighDateTime) << 32) | u64::from(time.dwLowDateTime)
    }

    /// Opens a handle that can wait on and read the exit code of `pid`. `Err`
    /// carries the process state when it cannot be had: a pid that does not
    /// exist is `Exited`, anything else (access denied) is `Unknown`.
    fn open(pid: u64) -> Result<OwnedHandle, ProcState> {
        let Ok(pid) = u32::try_from(pid) else {
            return Err(ProcState::Unknown);
        };
        // SAFETY: plain Win32 call; a null result is checked.
        let handle = unsafe { OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_SYNCHRONIZE, 0, pid) };
        if handle.is_null() {
            // SAFETY: reads the calling thread's last error.
            return Err(if unsafe { GetLastError() } == ERROR_INVALID_PARAMETER { ProcState::Exited { code: None } } else { ProcState::Unknown });
        }
        Ok(OwnedHandle(handle))
    }

    fn creation_time(handle: &OwnedHandle) -> Option<u64> {
        let zero = FILETIME { dwLowDateTime: 0, dwHighDateTime: 0 };
        let (mut created, mut exited, mut kernel, mut user) = (zero, zero, zero, zero);
        // SAFETY: four valid out-pointers to FILETIMEs.
        let ok = unsafe { GetProcessTimes(handle.0, &mut created, &mut exited, &mut kernel, &mut user) };
        (ok != 0).then(|| filetime_value(created))
    }

    fn state_of(handle: &OwnedHandle) -> ProcState {
        // SAFETY: a zero-timeout wait on a valid handle.
        if unsafe { WaitForSingleObject(handle.0, 0) } != WAIT_OBJECT_0 {
            return ProcState::Alive;
        }
        let mut code = 0u32;
        // SAFETY: a valid out-pointer.
        let ok = unsafe { GetExitCodeProcess(handle.0, &mut code) };
        ProcState::Exited { code: (ok != 0).then_some(code) }
    }

    /// State of an arbitrary pid, optionally checked against the creation time
    /// the daemon record names (a reused pid is "gone").
    pub fn probe_pid(pid: u64, expected_creation: Option<u64>) -> ProcState {
        match open(pid) {
            Err(state) => state,
            Ok(handle) => {
                if let Some(expected) = expected_creation {
                    if creation_time(&handle).is_some_and(|actual| actual != expected) {
                        return ProcState::Exited { code: None };
                    }
                }
                state_of(&handle)
            }
        }
    }

    /// The real environment: HTTP probe, process handles, daemon-process.json.
    pub struct WinEnv {
        server_url: Url,
        local: bool,
        tracked: HashMap<u64, OwnedHandle>,
        expected_creation: HashMap<u64, u64>,
    }

    impl WinEnv {
        pub fn new(server_url: Url, local: bool) -> Self {
            Self { server_url, local, tracked: HashMap::new(), expected_creation: HashMap::new() }
        }
    }

    impl Env for WinEnv {
        fn health(&mut self) -> Result<Identity, String> {
            fetch_identity(&self.server_url)
        }

        fn track(&mut self, pid: u64) {
            if !self.local || self.tracked.contains_key(&pid) {
                return;
            }
            if let Ok(handle) = open(pid) {
                // A new daemon replaces the old one: drop the old handles.
                self.tracked.clear();
                self.tracked.insert(pid, handle);
            }
        }

        fn process(&mut self, pid: u64) -> ProcState {
            if let Some(handle) = self.tracked.get(&pid) {
                return state_of(handle);
            }
            if !self.local {
                return ProcState::Unknown;
            }
            probe_pid(pid, self.expected_creation.get(&pid).copied())
        }

        fn healthy(&mut self, _identity: &Identity) {
            // The daemon is up: keep a copy of how it was started, for the case
            // where it exits cleanly and takes daemon-process.json with it.
            if !self.local {
                return;
            }
            let Some(text) = restart::record_path().and_then(|path| std::fs::read_to_string(path).ok()) else {
                return;
            };
            if restart::parse_record(&text).is_ok_and(|record| Some(record.port) == self.server_url.port_or_known_default()) {
                if let Ok(mut snapshot) = SNAPSHOT.lock() {
                    *snapshot = Some(text);
                }
            }
        }

        fn recorded_pid(&mut self) -> Option<u64> {
            if !self.local {
                return None;
            }
            let text = std::fs::read_to_string(restart::record_path()?).ok()?;
            let record = restart::parse_record(&text).ok()?;
            if record.port != self.server_url.port_or_known_default()? {
                return None;
            }
            if let Some(created) = daemon_start::parse_launch_context(&text).creation_time {
                self.expected_creation.insert(record.pid, created);
            }
            Some(record.pid)
        }
    }

    fn message_box(caption: &str, text: &str, style: u32) -> i32 {
        let wide = |s: &str| s.encode_utf16().chain(std::iter::once(0)).collect::<Vec<u16>>();
        let (text, caption) = (wide(text), wide(caption));
        // SAFETY: both buffers are NUL-terminated and outlive the call; a null
        // owner is allowed (the box is top-most instead).
        unsafe { MessageBoxW(std::ptr::null_mut(), text.as_ptr(), caption.as_ptr(), style | MB_SETFOREGROUND | MB_TOPMOST) }
    }

    /// One alert is shown at a time, a later one waits its turn (never dropped).
    static ALERTS: AlertQueue = AlertQueue::new();
    /// Whether the current alert was acted on (tray, banner, recovery).
    static ACK: AlertAck = AlertAck::new();
    /// The watcher's context, for the banner buttons main.rs's navigation handler forwards.
    static CTX: std::sync::OnceLock<Arc<Ctx>> = std::sync::OnceLock::new();
    /// Whether the daemon is down (windows opened later get the banner too) and the windows the banner is on.
    static BANNER: BannerState = BannerState::new();
    static RESTARTING: AtomicBool = AtomicBool::new(false);
    /// daemon-process.json as last seen while the daemon was answering.
    static SNAPSHOT: std::sync::Mutex<Option<String>> = std::sync::Mutex::new(None);

    struct Ctx {
        app: tauri::AppHandle,
        server_url: Url,
        port: u16,
        log: Option<PathBuf>,
    }

    impl Ctx {
        fn log(&self, text: &str) {
            match &self.log {
                Some(path) => append_log(path, &crate::iso_now(), text),
                None => eprintln!("[kaarne-shell] {text}"),
            }
        }

        /// The record of how the daemon was started: daemon-process.json while
        /// it exists (a crash leaves it), else the copy taken while the daemon
        /// was up (a clean exit removes it).
        fn record_text(&self) -> Result<String, Restartable> {
            if !matches!(self.server_url.host_str().unwrap_or(""), "localhost" | "127.0.0.1" | "[::1]" | "::1") {
                return Err(Restartable::Remote);
            }
            let from_file = restart::record_path()
                .and_then(|path| std::fs::read_to_string(path).ok())
                .filter(|text| restart::parse_record(text).is_ok());
            from_file.or_else(|| SNAPSHOT.lock().ok().and_then(|snapshot| snapshot.clone())).ok_or(Restartable::NoRecord)
        }

        /// The restart is offered only for a server on this computer whose
        /// record (file or snapshot) names this window's port and a kaarne.exe.
        fn restartable(&self) -> Restartable {
            match self.record_text() {
                Ok(text) => match restart::parse_record(&text).map(|record| restart::check_target(&self.server_url, &record)) {
                    Ok(Ok(())) => Restartable::Yes,
                    _ => Restartable::NoRecord,
                },
                Err(reason) => reason,
            }
        }

        fn open_log(&self) {
            let target = self
                .record_text()
                .ok()
                .map(|text| daemon_start::parse_launch_context(&text))
                .and_then(|ctx| ctx.server_log.into_iter().chain(ctx.stdout_log).map(PathBuf::from).find(|p| p.exists()))
                .or_else(|| self.log.clone());
            match target {
                Some(path) => {
                    self.log(&format!("open-log {}", path.display()));
                    if let Err(err) = std::process::Command::new("notepad.exe").arg(&path).spawn() {
                        self.log(&format!("open-log-failed {err}"));
                    }
                }
                None => self.log("open-log-failed no log file known"),
            }
        }
    }

    /// Restart from the alert: START ONLY (daemon_start.rs), then re-poll.
    fn restart(ctx: &Ctx) {
        if RESTARTING.swap(true, Ordering::SeqCst) {
            message_box(CAPTION_RESTART, "A restart is already in progress.", MB_OK | MB_ICONINFORMATION);
            return;
        }
        let outcome = (|| -> Result<String, String> {
            let text = ctx.record_text().map_err(|_| "There is no record of how the daemon was started.".to_owned())?;
            let record = restart::parse_record(&text)?;
            restart::check_target(&ctx.server_url, &record)?;
            let launch = daemon_start::parse_launch_context(&text);
            let spec = daemon_start::build_start_spec(&record, &launch, daemon_start::installed_sibling_exe(), &|p| p.is_file(), &|p| p.is_dir())?;
            ctx.log(&format!("restart-requested port={} exe={} args={:?} cwd={:?}", record.port, spec.exe.display(), spec.args, spec.cwd));
            let mut env = daemon_start::RealStartEnv::new(ctx.server_url.clone(), record.pid, launch.creation_time);
            let result = daemon_start::start_after_down(&mut env, &spec, record.port, &daemon_start::Repoll::default());
            let (ok, text) = daemon_start::describe_start(&result, record.port);
            ctx.log(&format!("restart-result ok={ok} {text}"));
            if ok { Ok(text) } else { Err(text) }
        })();
        let (text, style) = match &outcome {
            Ok(text) => (text.clone(), MB_OK | MB_ICONINFORMATION),
            Err(text) => {
                ctx.log(&format!("restart-failed {text}"));
                (text.clone(), MB_OK | MB_ICONERROR)
            }
        };
        message_box(CAPTION_RESTART, &text, style);
        if outcome.is_ok() {
            hide_tray(&ctx.app);
            // Every window whose page the banner replaced goes back to what it showed (main included).
            if !lift_banners(ctx) {
                if let Some(window) = ctx.app.get_webview_window("main") {
                    let _ = window.navigate(ctx.server_url.clone());
                }
            }
        }
        RESTARTING.store(false, Ordering::SeqCst);
    }

    // ---- the tray surface (plan: desktop/docs/tray-alert-plan.md) ----

    const TRAY_ID: &str = "kaarne-daemon-alert";
    const TRAY_ICON_SIZE: u32 = 32;

    fn tray_err(err: impl std::fmt::Display) -> String {
        err.to_string()
    }

    /// Tray icon in alert state + balloon + a menu with the alert's actions.
    /// The tray is built once and re-used (hidden when the daemon is back).
    /// Every tauri tray call marshals itself onto the main thread.
    fn show_tray(ctx: &Arc<Ctx>, alert: &TrayAlert) -> Result<(), String> {
        use tauri::menu::{MenuBuilder, MenuItem};
        use tauri::tray::TrayIconBuilder;
        let app = &ctx.app;
        let mut menu = MenuBuilder::new(app);
        for action in &alert.actions {
            menu = menu.item(&MenuItem::with_id(app, action.menu_id(), action.label(), true, None::<&str>).map_err(tray_err)?);
        }
        let menu = menu.build().map_err(tray_err)?;
        let icon = tauri::image::Image::new_owned(daemon_tray::alert_icon_rgba(TRAY_ICON_SIZE), TRAY_ICON_SIZE, TRAY_ICON_SIZE);
        let tray = match app.tray_by_id(TRAY_ID) {
            Some(tray) => {
                tray.set_icon(Some(icon)).map_err(tray_err)?;
                tray.set_menu(Some(menu)).map_err(tray_err)?;
                tray.set_tooltip(Some(&alert.tooltip)).map_err(tray_err)?;
                tray.set_visible(true).map_err(tray_err)?;
                tray
            }
            None => {
                let handler_ctx = ctx.clone();
                TrayIconBuilder::with_id(TRAY_ID)
                    .icon(icon)
                    .tooltip(&alert.tooltip)
                    .menu(&menu)
                    .show_menu_on_left_click(true)
                    .on_menu_event(move |_app, event| {
                        // The event loop calls this: do the work on a thread of our own.
                        let (ctx, id) = (handler_ctx.clone(), event.id().as_ref().to_owned());
                        std::thread::spawn(move || on_tray_action(&ctx, &id));
                    })
                    .build(app)
                    .map_err(tray_err)?
            }
        };
        // The icon is up with its tooltip and menu either way; a balloon that
        // does not show is logged, not an error.
        let (title, text) = (alert.balloon_title.clone(), alert.balloon_text.clone());
        let severity = if alert.critical { NIIF_ERROR } else { NIIF_WARNING };
        match tray.with_inner_tray_icon(move |inner| balloon(inner.window_handle(), &title, &text, severity)) {
            Ok(true) => {}
            Ok(false) => ctx.log("balloon-failed Shell_NotifyIconW refused (the tooltip and menu are up)"),
            Err(err) => ctx.log(&format!("balloon-failed {err}")),
        }
        Ok(())
    }

    /// A balloon on the tray-icon crate's own icon. `Shell_NotifyIconW` keys an
    /// icon by (window, uID) and the crate does not expose its uID (an
    /// incrementing counter from 1, one per tray icon it ever builds); the
    /// window is unique to our one tray icon, so exactly one uID in the small
    /// range probed here matches it and every other attempt just returns FALSE.
    fn balloon(hwnd: *mut std::ffi::c_void, title: &str, text: &str, flags: u32) -> bool {
        fn fill<const N: usize>(target: &mut [u16; N], text: &str) {
            for (slot, unit) in target.iter_mut().zip(text.encode_utf16().take(N - 1)) {
                *slot = unit;
            }
        }
        for uid in 1..=64u32 {
            // SAFETY: an all-zero NOTIFYICONDATAW is a valid starting value; the
            // fields set below are what NIM_MODIFY + NIF_INFO reads.
            let mut data: NOTIFYICONDATAW = unsafe { std::mem::zeroed() };
            data.cbSize = std::mem::size_of::<NOTIFYICONDATAW>() as u32;
            data.hWnd = hwnd;
            data.uID = uid;
            data.uFlags = NIF_INFO;
            data.dwInfoFlags = flags;
            fill(&mut data.szInfoTitle, title);
            fill(&mut data.szInfo, text);
            // SAFETY: `data` is fully initialised and outlives the call.
            if unsafe { Shell_NotifyIconW(NIM_MODIFY, &data) } != 0 {
                return true;
            }
        }
        false
    }

    pub fn hide_tray(app: &tauri::AppHandle) {
        if let Some(tray) = app.tray_by_id(TRAY_ID) {
            let _ = tray.set_visible(false);
        }
    }

    fn on_tray_action(ctx: &Arc<Ctx>, menu_id: &str) {
        let Some(action) = TrayAction::from_menu_id(menu_id) else {
            return;
        };
        ctx.log(&format!("tray-action {action:?}"));
        ACK.acknowledge(&format!("tray-{action:?}"));
        match action {
            TrayAction::Restart => restart(ctx),
            TrayAction::OpenLog => ctx.open_log(),
            TrayAction::Dismiss => hide_tray(&ctx.app),
        }
    }

    /// The real surface: the tray first, the top-most dialog as the fallback.
    struct NativeSurface {
        ctx: Arc<Ctx>,
    }

    impl AlertSurface for NativeSurface {
        fn restartable(&mut self) -> Restartable {
            self.ctx.restartable()
        }
        fn tray(&mut self, alert: &TrayAlert) -> Result<(), String> {
            show_tray(&self.ctx, alert)
        }
        fn dialog(&mut self, event: &Event, restartable: Restartable) {
            show_dialog(&self.ctx, event, restartable);
        }
        fn log(&mut self, line: String) {
            self.ctx.log(&line);
        }
    }

    fn show_alert(ctx: &Arc<Ctx>, event: &Event, generation: u64) {
        daemon_tray::present_and_escalate(&mut NativeSurface { ctx: ctx.clone() }, event, ctx.port, &ACK, generation, daemon_tray::ESCALATE_AFTER);
    }

    // ---- the banner ----

    /// Replaces the page of every open window with the down banner. Shown
    /// whether or not the alert is muted: it is the page the dead daemon left,
    /// not an interruption.
    fn show_banner(ctx: &Arc<Ctx>, facts: &Facts) {
        // Remembered first: a window whose page finishes loading from now on gets the banner too (`page_loaded`).
        BANNER.go_down(facts);
        let script = banner_script_for(ctx, facts);
        let mut shown = Vec::new();
        let mut failed = Vec::new();
        for (label, window) in ctx.app.webview_windows() {
            let url = window.url().ok();
            match window.eval(&script) {
                Ok(()) => shown.push((label, url)),
                Err(err) => failed.push(format!("{label}: {err}")),
            }
        }
        let labels = shown.iter().map(|(label, _)| label.as_str()).collect::<Vec<_>>().join(",");
        ctx.log(&format!("banner-shown windows={} [{labels}]{}", shown.len(), if failed.is_empty() { String::new() } else { format!(" failed=[{}]", failed.join("; ")) }));
        for (label, url) in shown {
            BANNER.record_shown(label, url);
        }
    }

    /// The idempotent script that puts the banner on a page (a window that has it already is left alone).
    fn banner_script_for(ctx: &Ctx, facts: &Facts) -> String {
        let origin = ctx.server_url.origin().ascii_serialization();
        daemon_tray::banner_script_once(&daemon_tray::banner_html(facts, ctx.port, ctx.restartable(), &origin))
    }

    /// A page finished loading in `webview` (main.rs's app-wide page-load hook).
    /// While the daemon is down the page is the banner's, not the dead page's:
    /// this is what gives a window opened AFTER the death its banner.
    pub fn page_loaded(webview: &tauri::Webview) {
        let Some(ctx) = CTX.get() else {
            return;
        };
        let label = webview.label().to_owned();
        let Some(facts) = BANNER.window_loaded(&label, webview.url().ok()) else {
            return;
        };
        match webview.eval(&banner_script_for(ctx, &facts)) {
            Ok(()) => ctx.log(&format!("banner-shown-on-load window={label}")),
            Err(err) => ctx.log(&format!("banner-on-load-failed window={label}: {err}")),
        }
    }

    /// The daemon answers again: every bannered window goes back to the page
    /// it showed (a same-origin URL; anything else -> the server's root). True
    /// when there was a banner to lift.
    fn lift_banners(ctx: &Ctx) -> bool {
        let windows = BANNER.lift();
        if windows.is_empty() {
            return false;
        }
        let same_origin = |url: &Url| url.origin() == ctx.server_url.origin();
        for (label, url) in &windows {
            if let Some(window) = ctx.app.get_webview_window(label) {
                let target = url.clone().filter(same_origin).unwrap_or_else(|| ctx.server_url.clone());
                let _ = window.navigate(target);
            }
        }
        ctx.log(&format!("banner-lifted windows={}", windows.len()));
        true
    }

    /// A banner button (main.rs's navigation handler, on the window's UI
    /// thread): the work runs on a thread of its own, like a tray action.
    pub fn banner_action(action: BannerAction) {
        let Some(ctx) = CTX.get().cloned() else {
            return;
        };
        std::thread::spawn(move || {
            ctx.log(&format!("banner-action {action:?}"));
            ACK.acknowledge(&format!("banner-{action:?}"));
            match action {
                BannerAction::Restart => {
                    if ctx.restartable() == Restartable::Yes {
                        restart(&ctx);
                    } else {
                        ctx.log("banner-action Restart refused: not restartable from here");
                    }
                }
                BannerAction::OpenLog => ctx.open_log(),
            }
        });
    }

    fn show_dialog(ctx: &Arc<Ctx>, event: &Event, restartable: Restartable) {
        match event {
            Event::Down(facts) => {
                let can_restart = restartable == Restartable::Yes;
                loop {
                    let answer = message_box(CAPTION_DOWN, &down_alert_text(facts, ctx.port, restartable), MB_YESNOCANCEL | MB_ICONERROR);
                    match (can_restart, answer) {
                        (true, a) if a == IDYES => {
                            restart(ctx);
                            return;
                        }
                        (true, a) if a == IDNO => ctx.open_log(),
                        (false, a) if a == IDYES => ctx.open_log(),
                        _ => return,
                    }
                }
            }
            Event::Unresponsive(facts) => {
                message_box(CAPTION_UNRESPONSIVE, &unresponsive_alert_text(facts, ctx.port), MB_OK | MB_ICONWARNING);
            }
            Event::Recovered(_) => {}
        }
    }

    /// Starts the watcher thread for the life of the app.
    pub fn spawn(app: tauri::AppHandle, server_url: Url, log: Option<PathBuf>, settings: Option<PathBuf>) {
        let port = server_url.port_or_known_default().unwrap_or(80);
        let local = matches!(server_url.host_str().unwrap_or(""), "localhost" | "127.0.0.1" | "[::1]" | "::1");
        let interval = poll_interval_from(restart::brand_env(POLL_ENV).and_then(|value| value.into_string().ok()).as_deref());
        let ctx = Arc::new(Ctx { app, server_url: server_url.clone(), port, log, });
        let _ = CTX.set(ctx.clone());
        ctx.log(&format!("daemon-watch started server={server_url} pollSecs={}", interval.as_secs()));
        std::thread::spawn(move || {
            let mut env = WinEnv::new(server_url, local);
            let stop = AtomicBool::new(false);
            run_loop(&mut env, interval, &stop, &crate::iso_now, &mut |event| {
                let muted = is_muted(settings.as_deref());
                match &event {
                    Event::Recovered(_) => {
                        ALERTS.cancel_pending();
                        ACK.acknowledge("recovered");
                        hide_tray(&ctx.app);
                        lift_banners(&ctx);
                    }
                    Event::Down(facts) => show_banner(&ctx, facts),
                    Event::Unresponsive(_) => {}
                }
                let log_ctx = ctx.clone();
                let alert_ctx = ctx.clone();
                handle_event(&event, port, muted, &mut |line| log_ctx.log(&line), &mut |event| {
                    // One alert at a time; the dialog blocks, the poller must not. A later alert waits behind the
                    // running one instead of being dropped.
                    let ctx = alert_ctx.clone();
                    daemon_tray::dispatch_alert(&ALERTS, &ACK, event.clone(), move |event, generation| show_alert(&ctx, event, generation));
                });
            });
        });
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::io::{Read, Write};
    use std::net::TcpListener;
    use std::sync::atomic::AtomicU64;
    use std::sync::{Arc, Mutex};
    use std::time::Instant;

    // ---- a fake daemon: a real listener that answers /api/version --------

    struct FakeDaemon {
        port: u16,
        alive: Arc<AtomicBool>,
        thread: Option<std::thread::JoinHandle<()>>,
    }

    impl FakeDaemon {
        fn start(pid: u64) -> FakeDaemon {
            let listener = TcpListener::bind("127.0.0.1:0").unwrap();
            listener.set_nonblocking(true).unwrap();
            let port = listener.local_addr().unwrap().port();
            let alive = Arc::new(AtomicBool::new(true));
            let flag = alive.clone();
            let thread = std::thread::spawn(move || {
                while flag.load(Ordering::SeqCst) {
                    match listener.accept() {
                        Ok((mut stream, _)) => {
                            let mut buffer = [0u8; 1024];
                            let _ = stream.set_nonblocking(false);
                            let _ = stream.set_read_timeout(Some(Duration::from_millis(500)));
                            let _ = stream.read(&mut buffer);
                            let body = format!("{{\"version\":\"0.0.0\",\"commit\":\"abc1234\",\"pid\":{pid},\"startedAt\":\"2026-10-25T09:00:00Z\"}}");
                            let _ = write!(
                                stream,
                                "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: {}\r\nConnection: close\r\n\r\n{body}",
                                body.len()
                            );
                        }
                        Err(_) => std::thread::sleep(Duration::from_millis(5)),
                    }
                }
                // `listener` drops here: the port stops answering.
            });
            FakeDaemon { port, alive, thread: Some(thread) }
        }

        fn url(&self) -> Url {
            Url::parse(&format!("http://127.0.0.1:{}", self.port)).unwrap()
        }

        fn die(&mut self) {
            self.alive.store(false, Ordering::SeqCst);
            if let Some(thread) = self.thread.take() {
                thread.join().unwrap();
            }
        }
    }

    impl Drop for FakeDaemon {
        fn drop(&mut self) {
            self.die();
        }
    }

    /// Real HTTP probe against the fake daemon, scripted process table.
    struct FakeEnv {
        url: Url,
        process: Arc<Mutex<ProcState>>,
        tracked: Arc<Mutex<Vec<u64>>>,
        recorded: Option<u64>,
    }

    impl Env for FakeEnv {
        fn health(&mut self) -> Result<Identity, String> {
            fetch_identity(&self.url)
        }
        fn track(&mut self, pid: u64) {
            self.tracked.lock().unwrap().push(pid);
        }
        fn process(&mut self, _pid: u64) -> ProcState {
            self.process.lock().unwrap().clone()
        }
        fn recorded_pid(&mut self) -> Option<u64> {
            self.recorded
        }
    }

    fn at(time: &'static str) -> impl Fn() -> String {
        move || time.to_owned()
    }

    fn facts(pid: Option<u64>, exit_code: Option<u32>) -> Facts {
        Facts { pid, exit_code, last_heartbeat: Some("2026-10-25T10:00:00Z".to_owned()), detected_at: "2026-10-25T10:00:30Z".to_owned(), reason: "connection refused".to_owned() }
    }

    #[test]
    fn detection_fires_within_the_poll_interval_after_the_fake_daemon_dies() {
        let mut daemon = FakeDaemon::start(4242);
        let process = Arc::new(Mutex::new(ProcState::Alive));
        let tracked = Arc::new(Mutex::new(Vec::new()));
        let mut env = FakeEnv { url: daemon.url(), process: process.clone(), tracked: tracked.clone(), recorded: None };
        let interval = Duration::from_millis(300);
        let stop = Arc::new(AtomicBool::new(false));
        let (tx, rx) = std::sync::mpsc::channel::<(Event, Instant)>();
        let stop_for_loop = stop.clone();
        let counter = AtomicU64::new(0);
        let looper = std::thread::spawn(move || {
            let now = || format!("t{}", counter.fetch_add(1, Ordering::SeqCst));
            run_loop(&mut env, interval, &stop_for_loop, &now, &mut |event| {
                let _ = tx.send((event, Instant::now()));
            });
        });
        // Let it see the daemon alive for a couple of polls, then kill it.
        std::thread::sleep(interval * 3);
        assert!(rx.try_recv().is_err(), "a live daemon must raise nothing");
        *process.lock().unwrap() = ProcState::Exited { code: Some(3) };
        let died_at = Instant::now();
        daemon.die();
        let (event, seen_at) = rx.recv_timeout(Duration::from_secs(10)).expect("a Down event after the daemon died");
        stop.store(true, Ordering::SeqCst);
        looper.join().unwrap();
        assert!(matches!(event, Event::Down(_)), "{event:?}");
        // One interval of sleeping plus one probe; the slack is for a loaded machine.
        let elapsed = seen_at.duration_since(died_at);
        assert!(elapsed < interval + Duration::from_secs(2), "detected after {elapsed:?}");
        assert_eq!(tracked.lock().unwrap().first(), Some(&4242), "the live pid is tracked");
    }

    #[test]
    fn the_down_event_carries_exit_code_pid_and_the_last_heartbeat_time() {
        let mut daemon = FakeDaemon::start(777);
        let process = Arc::new(Mutex::new(ProcState::Alive));
        let mut env = FakeEnv { url: daemon.url(), process: process.clone(), tracked: Arc::default(), recorded: None };
        let mut watcher = Watcher::new();
        assert_eq!(watcher.tick(&at("2026-10-25T10:00:00Z"), &mut env), None);
        *process.lock().unwrap() = ProcState::Exited { code: Some(0xC0000005) };
        daemon.die();
        let Some(Event::Down(f)) = watcher.tick(&at("2026-10-25T10:00:30Z"), &mut env) else { panic!("expected Down") };
        assert_eq!(f.pid, Some(777));
        assert_eq!(f.exit_code, Some(0xC0000005));
        assert_eq!(f.last_heartbeat.as_deref(), Some("2026-10-25T10:00:00Z"));
        assert_eq!(f.detected_at, "2026-10-25T10:00:30Z");
        // ...and the alert and the log line say all of it.
        let alert = down_alert_text(&f, 8779, Restartable::Yes);
        assert!(alert.contains("777"), "{alert}");
        assert!(alert.contains("3221225477") && alert.contains("0xC0000005"), "{alert}");
        assert!(alert.contains("2026-10-25T10:00:30Z") && alert.contains("2026-10-25T10:00:00Z"), "{alert}");
        assert!(alert.contains("Restart") && alert.contains("Open log"), "{alert}");
        let line = log_text(&Event::Down(f), 8779, false);
        assert!(line.starts_with("daemon-down port=8779 pid=777 exitCode=3221225477"), "{line}");
    }

    #[test]
    fn a_daemon_that_stays_down_is_reported_once_and_recovery_once() {
        let mut daemon = FakeDaemon::start(5);
        let process = Arc::new(Mutex::new(ProcState::Exited { code: Some(1) }));
        let mut env = FakeEnv { url: daemon.url(), process, tracked: Arc::default(), recorded: None };
        let mut watcher = Watcher::new();
        assert_eq!(watcher.tick(&at("a"), &mut env), None);
        daemon.die();
        assert!(matches!(watcher.tick(&at("b"), &mut env), Some(Event::Down(_))));
        assert_eq!(watcher.tick(&at("c"), &mut env), None);
        assert_eq!(watcher.tick(&at("d"), &mut env), None);
        let again = FakeDaemon::start(6);
        env.url = again.url();
        assert!(matches!(watcher.tick(&at("e"), &mut env), Some(Event::Recovered(Identity { pid: Some(6), .. }))));
        assert_eq!(watcher.tick(&at("f"), &mut env), None);
    }

    #[test]
    fn a_live_but_silent_process_is_unresponsive_after_two_polls_not_down() {
        let mut daemon = FakeDaemon::start(9);
        let mut env = FakeEnv { url: daemon.url(), process: Arc::new(Mutex::new(ProcState::Alive)), tracked: Arc::default(), recorded: None };
        let mut watcher = Watcher::new();
        assert_eq!(watcher.tick(&at("a"), &mut env), None);
        daemon.die();
        assert_eq!(watcher.tick(&at("b"), &mut env), None, "one silent poll is not yet a verdict");
        let Some(Event::Unresponsive(f)) = watcher.tick(&at("c"), &mut env) else { panic!("expected Unresponsive") };
        assert_eq!(f.pid, Some(9));
        assert_eq!(f.exit_code, None);
    }

    #[test]
    fn a_daemon_never_seen_alive_is_judged_from_daemon_process_json_or_two_polls() {
        // No pid anywhere: two polls.
        let free = TcpListener::bind("127.0.0.1:0").unwrap();
        let url = Url::parse(&format!("http://127.0.0.1:{}", free.local_addr().unwrap().port())).unwrap();
        drop(free);
        let mut env = FakeEnv { url: url.clone(), process: Arc::new(Mutex::new(ProcState::Unknown)), tracked: Arc::default(), recorded: None };
        let mut watcher = Watcher::new();
        assert_eq!(watcher.tick(&at("a"), &mut env), None);
        let Some(Event::Down(f)) = watcher.tick(&at("b"), &mut env) else { panic!("expected Down") };
        assert_eq!((f.pid, f.exit_code, f.last_heartbeat), (None, None, None));
        // The record names a dead pid: the first poll is enough.
        let mut env = FakeEnv { url, process: Arc::new(Mutex::new(ProcState::Exited { code: None })), tracked: Arc::default(), recorded: Some(31) };
        let mut watcher = Watcher::new();
        let Some(Event::Down(f)) = watcher.tick(&at("a"), &mut env) else { panic!("expected Down") };
        assert_eq!(f.pid, Some(31));
    }

    #[test]
    fn the_alert_says_why_restart_is_not_offered() {
        let f = facts(Some(1), None);
        assert!(down_alert_text(&f, 8779, Restartable::Yes).contains("Yes = Restart"));
        assert!(down_alert_text(&f, 8779, Restartable::Remote).contains("another computer"));
        let no_record = down_alert_text(&f, 8779, Restartable::NoRecord);
        assert!(no_record.contains("no daemon-process.json") && !no_record.contains("Yes = Restart"), "{no_record}");
        assert!(unresponsive_alert_text(&f, 8779).contains("Server > Restart Kaarne server"));
    }

    #[test]
    fn muting_the_alert_never_mutes_the_detection_log_line() {
        let event = Event::Down(facts(Some(12), Some(1)));
        for muted in [false, true] {
            let (mut lines, mut alerts) = (Vec::new(), 0);
            handle_event(&event, 8779, muted, &mut |line| lines.push(line), &mut |_| alerts += 1);
            assert_eq!(lines.len(), 1, "one log line per detection (muted={muted})");
            assert!(lines[0].starts_with("daemon-down port=8779 pid=12"), "{}", lines[0]);
            assert_eq!(alerts, usize::from(!muted), "muted={muted}");
            assert!(lines[0].contains(if muted { "alert=muted" } else { "alert=shown" }), "{}", lines[0]);
        }
        let (mut lines, mut alerts) = (Vec::new(), 0);
        handle_event(&Event::Recovered(Identity { pid: Some(2), commit: Some("abc".into()), started_at: None }), 8779, false, &mut |l| lines.push(l), &mut |_| alerts += 1);
        assert_eq!((lines.len(), alerts), (1, 0), "a recovery is logged and never alerted");
        assert!(lines[0].contains("pid=2 commit=abc"));
    }

    #[test]
    fn the_mute_setting_round_trips_and_keeps_other_keys() {
        let dir = std::env::temp_dir().join(format!("kaarne-desktop-test-mute-{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&dir);
        let path = dir.join(SETTINGS_FILE_NAME);
        assert!(!is_muted(Some(&path)), "no file = not muted");
        std::fs::create_dir_all(&dir).unwrap();
        std::fs::write(&path, r#"{"other":1}"#).unwrap();
        write_muted(&path, true).unwrap();
        assert!(is_muted(Some(&path)));
        let text = std::fs::read_to_string(&path).unwrap();
        assert!(text.contains("\"other\"") && parse_muted(&text));
        write_muted(&path, false).unwrap();
        assert!(!is_muted(Some(&path)));
        assert!(!parse_muted("{not json"));
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[test]
    fn the_desktop_log_gets_one_timestamped_line_per_call() {
        let dir = std::env::temp_dir().join(format!("kaarne-desktop-test-log-{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&dir);
        let path = dir.join("nested").join(LOG_FILE_NAME);
        append_log(&path, "2026-10-25T10:00:00Z", "daemon-down port=1");
        append_log(&path, "2026-10-25T10:00:05Z", "restart-requested port=1");
        let text = std::fs::read_to_string(&path).unwrap();
        assert_eq!(text.lines().collect::<Vec<_>>(), ["2026-10-25T10:00:00Z daemon-down port=1", "2026-10-25T10:00:05Z restart-requested port=1"]);
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[test]
    fn identity_parsing_takes_the_daemons_own_fields_and_refuses_other_answers() {
        let id = parse_identity(r#"{"version":"1","commit":"deadbee","pid":4321,"startedAt":"2026-10-25T09:00:00Z","web":null}"#).unwrap();
        assert_eq!(id, Identity { pid: Some(4321), commit: Some("deadbee".into()), started_at: Some("2026-10-25T09:00:00Z".into()) });
        assert!(parse_identity("<html>").is_err());
        assert!(parse_identity(r#"{"hello":1}"#).is_err());
        assert!(parse_identity("[]").is_err());
    }

    #[test]
    fn identity_parsing_needs_the_version_key() {
        // Without the "version" key an answer is refused, even with the other identity fields present.
        assert!(parse_identity(r#"{"commit":"deadbee","pid":4321}"#).is_err());
        assert!(parse_identity(r#"{"build":"1","commit":"deadbee","pid":4321}"#).is_err());
    }

    #[test]
    fn the_poll_interval_defaults_to_30_seconds_and_clamps_the_override_to_30_to_60() {
        assert_eq!(poll_interval_from(None), Duration::from_secs(30));
        assert_eq!(poll_interval_from(Some("soon")), DEFAULT_POLL);
        assert_eq!(poll_interval_from(Some("-5")), DEFAULT_POLL);
        // Below the floor clamps up to 30 (zero included), above the ceiling clamps down to 60.
        assert_eq!(poll_interval_from(Some("0")), Duration::from_secs(30));
        assert_eq!(poll_interval_from(Some("5")), Duration::from_secs(30));
        assert_eq!(poll_interval_from(Some("29")), Duration::from_secs(30));
        assert_eq!(poll_interval_from(Some(" 45 ")), Duration::from_secs(45));
        assert_eq!(poll_interval_from(Some("60")), Duration::from_secs(60));
        assert_eq!(poll_interval_from(Some("61")), Duration::from_secs(60));
        assert_eq!(poll_interval_from(Some("86400")), Duration::from_secs(60));
    }

    #[test]
    fn a_never_seen_alive_daemon_is_judged_on_a_short_confirming_poll_at_the_longest_interval() {
        // Nothing answers and no pid is known: the first probe is not a verdict.
        let free = TcpListener::bind("127.0.0.1:0").unwrap();
        let url = Url::parse(&format!("http://127.0.0.1:{}", free.local_addr().unwrap().port())).unwrap();
        drop(free);
        let mut env = FakeEnv { url, process: Arc::new(Mutex::new(ProcState::Unknown)), tracked: Arc::default(), recorded: None };
        let mut watcher = Watcher::new();
        let longest = MAX_POLL;
        assert_eq!(watcher.tick(&at("a"), &mut env), None);
        assert!(watcher.confirming());
        let wait = next_wait(&watcher, longest);
        assert_eq!(wait, CONFIRM_DELAY);
        // First detection = the wait + the confirming probe (its own timeout is the worst case): inside 60 s.
        assert!(wait + PROBE_TIMEOUT <= Duration::from_secs(60), "{wait:?} + {PROBE_TIMEOUT:?}");
        assert!(matches!(watcher.tick(&at("b"), &mut env), Some(Event::Down(_))));
        // Once judged, the loop is back on the configured interval.
        assert!(!watcher.confirming());
        assert_eq!(next_wait(&watcher, longest), longest);
    }

    #[test]
    fn an_alive_but_silent_never_seen_daemon_is_also_judged_on_the_confirming_poll() {
        let free = TcpListener::bind("127.0.0.1:0").unwrap();
        let url = Url::parse(&format!("http://127.0.0.1:{}", free.local_addr().unwrap().port())).unwrap();
        drop(free);
        let mut env = FakeEnv { url, process: Arc::new(Mutex::new(ProcState::Alive)), tracked: Arc::default(), recorded: Some(40) };
        let mut watcher = Watcher::new();
        assert_eq!(watcher.tick(&at("a"), &mut env), None);
        assert_eq!(next_wait(&watcher, MAX_POLL), CONFIRM_DELAY);
        assert!(matches!(watcher.tick(&at("b"), &mut env), Some(Event::Unresponsive(_))));
        assert_eq!(next_wait(&watcher, MAX_POLL), MAX_POLL);
    }

    #[test]
    fn a_daemon_that_was_up_and_then_fails_one_probe_is_rechecked_soon_only_once() {
        let mut daemon = FakeDaemon::start(12);
        let mut env = FakeEnv { url: daemon.url(), process: Arc::new(Mutex::new(ProcState::Alive)), tracked: Arc::default(), recorded: None };
        let mut watcher = Watcher::new();
        assert_eq!(watcher.tick(&at("a"), &mut env), None);
        assert_eq!(next_wait(&watcher, MAX_POLL), MAX_POLL, "a healthy daemon waits the full interval");
        daemon.die();
        assert_eq!(watcher.tick(&at("b"), &mut env), None);
        assert_eq!(next_wait(&watcher, MAX_POLL), CONFIRM_DELAY);
        assert!(matches!(watcher.tick(&at("c"), &mut env), Some(Event::Unresponsive(_))));
        assert_eq!(next_wait(&watcher, MAX_POLL), MAX_POLL);
    }

    #[test]
    fn an_unresponsive_daemon_gets_an_info_box_and_never_a_restart_on_any_surface() {
        let event = Event::Unresponsive(facts(Some(9), None));
        for restartable in [Restartable::Yes, Restartable::Remote, Restartable::NoRecord] {
            let alert = crate::daemon_tray::tray_alert(&event, 8779, restartable).unwrap();
            assert_eq!(alert.actions, [crate::daemon_tray::TrayAction::OpenLog, crate::daemon_tray::TrayAction::Dismiss], "{restartable:?}");
            assert!(!alert.critical, "info, not an error");
        }
        let text = unresponsive_alert_text(&facts(Some(9), None), 8779);
        assert!(!text.contains("Yes = Restart") && text.contains("Restart Kaarne server"), "{text}");
    }

    #[cfg(windows)]
    #[test]
    fn the_real_process_probe_reads_an_exit_code_after_the_process_is_gone() {
        use std::process::Command;
        let mut child = Command::new("cmd").args(["/c", "exit 7"]).spawn().unwrap();
        let pid = u64::from(child.id());
        child.wait().unwrap();
        // `child` still holds its process handle, so the exited pid can be opened and its code read:
        assert_eq!(super::native::probe_pid(pid, None), ProcState::Exited { code: Some(7) });
        // A creation time that does not match the record means "a different process".
        assert_eq!(super::native::probe_pid(pid, Some(1)), ProcState::Exited { code: None });
        // A pid that does not exist at all is gone, with no code.
        assert_eq!(super::native::probe_pid(4_000_000_000, None), ProcState::Exited { code: None });
    }
}
