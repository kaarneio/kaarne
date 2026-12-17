// SPDX-License-Identifier: AGPL-3.0-or-later
// The daemon-down alert as a tray notification.
//
// Plan and capability review: desktop/docs/tray-alert-plan.md. The shell shows
// an alert-state tray icon (tooltip with the facts), a balloon, and a tray menu
// with the dialog's two actions -- Restart (start-only) and Open log -- plus
// Dismiss. The top-most MessageBox stays as the fallback for when no tray can
// be had. Muting is decided before any of this (`daemon_watch::handle_event`),
// so a muted alert touches neither surface.
//
// This file is the platform-neutral part: the content, the action <-> menu-id
// mapping, the alert icon pixels and the tray-or-dialog decision
// (`present_alert`). The real tray (`tauri::tray`, `Shell_NotifyIconW`) is in
// `daemon_watch::native`.
//
// Also here: the escalation (`present_and_escalate`:
// a down alert nobody acts on within ESCALATE_AFTER raises the dialog) and the
// banner that replaces the dead page in every window (`banner_html`).

use crate::daemon_watch::{Event, Facts, Restartable};

/// Win32 limits (NOTIFYICONDATAW): `szTip` 128, `szInfoTitle` 64, `szInfo` 256
/// UTF-16 units including the terminating NUL.
pub const MAX_TOOLTIP: usize = 127;
pub const MAX_BALLOON_TITLE: usize = 63;
pub const MAX_BALLOON_TEXT: usize = 255;

pub const MENU_RESTART: &str = "daemon-tray-restart";
pub const MENU_OPEN_LOG: &str = "daemon-tray-open-log";
pub const MENU_DISMISS: &str = "daemon-tray-dismiss";

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum TrayAction {
    Restart,
    OpenLog,
    Dismiss,
}

impl TrayAction {
    pub fn menu_id(self) -> &'static str {
        match self {
            TrayAction::Restart => MENU_RESTART,
            TrayAction::OpenLog => MENU_OPEN_LOG,
            TrayAction::Dismiss => MENU_DISMISS,
        }
    }

    pub fn label(self) -> &'static str {
        match self {
            TrayAction::Restart => "Restart Kaarne daemon",
            TrayAction::OpenLog => "Open log",
            TrayAction::Dismiss => "Dismiss",
        }
    }

    pub fn from_menu_id(id: &str) -> Option<TrayAction> {
        [TrayAction::Restart, TrayAction::OpenLog, TrayAction::Dismiss].into_iter().find(|action| action.menu_id() == id)
    }
}

/// Everything the tray surface shows for one alert.
#[derive(Debug, Clone, PartialEq)]
pub struct TrayAlert {
    pub tooltip: String,
    pub balloon_title: String,
    pub balloon_text: String,
    pub actions: Vec<TrayAction>,
    /// The daemon is gone (error balloon), as opposed to silent (warning balloon).
    pub critical: bool,
}

/// Cuts `text` to at most `max` UTF-16 units, on a char boundary.
pub fn clamp_utf16(text: &str, max: usize) -> String {
    let mut units = 0;
    let mut out = String::new();
    for ch in text.chars() {
        units += ch.len_utf16();
        if units > max {
            break;
        }
        out.push(ch);
    }
    out
}

fn actions_for(restartable: Restartable) -> Vec<TrayAction> {
    match restartable {
        Restartable::Yes => vec![TrayAction::Restart, TrayAction::OpenLog, TrayAction::Dismiss],
        Restartable::Remote | Restartable::NoRecord => vec![TrayAction::OpenLog, TrayAction::Dismiss],
    }
}

fn exit_text(facts: &Facts) -> String {
    facts.exit_code.map_or("exit code not available".to_owned(), |code| format!("exit code {code} (0x{code:X})"))
}

fn pid_text(facts: &Facts) -> String {
    facts.pid.map_or("unknown".to_owned(), |pid| pid.to_string())
}

/// The tray content for an alerting event; `None` for a recovery.
pub fn tray_alert(event: &Event, port: u16, restartable: Restartable) -> Option<TrayAlert> {
    let (tooltip, title, text, actions, critical) = match event {
        Event::Down(facts) => {
            let how = match restartable {
                Restartable::Yes => "Right-click the Kaarne tray icon: Restart or Open log.",
                Restartable::Remote => "This is a server on another computer: restart it there. Right-click the tray icon: Open log.",
                Restartable::NoRecord => "How the daemon was started is unknown: start it the way you normally do. Right-click the tray icon: Open log.",
            };
            (
                format!("Kaarne daemon down on port {port} (pid {}, {})", pid_text(facts), exit_text(facts)),
                "Kaarne daemon down".to_owned(),
                format!("Port {port}: pid {} gone, {}. Detected {}. {how}", pid_text(facts), exit_text(facts), facts.detected_at),
                actions_for(restartable),
                true,
            )
        }
        Event::Unresponsive(facts) => (
            format!("Kaarne daemon on port {port} is not responding (pid {})", pid_text(facts)),
            "Kaarne daemon not responding".to_owned(),
            format!(
                "Port {port}: pid {} is running but silent since {}. It is not dead, so a plain start would do nothing: use Server > Restart Kaarne server… if it stays stuck.",
                pid_text(facts),
                facts.last_heartbeat.as_deref().unwrap_or("it was first checked"),
            ),
            vec![TrayAction::OpenLog, TrayAction::Dismiss],
            false,
        ),
        Event::Recovered(_) => return None,
    };
    Some(TrayAlert {
        tooltip: clamp_utf16(&tooltip, MAX_TOOLTIP),
        balloon_title: clamp_utf16(&title, MAX_BALLOON_TITLE),
        balloon_text: clamp_utf16(&text, MAX_BALLOON_TEXT),
        actions,
        critical,
    })
}

/// A `size` x `size` RGBA image for the alert-state tray icon: a red disc with
/// a white exclamation mark.
pub fn alert_icon_rgba(size: u32) -> Vec<u8> {
    let mut pixels = vec![0u8; (size * size * 4) as usize];
    let centre = (size as f32 - 1.0) / 2.0;
    let radius = size as f32 / 2.0 - 0.5;
    for y in 0..size {
        for x in 0..size {
            let (dx, dy) = (x as f32 - centre, y as f32 - centre);
            if dx * dx + dy * dy > radius * radius {
                continue;
            }
            let unit = |v: f32| v / size as f32;
            let on_bar = unit(dx.abs()) < 0.07 && unit(y as f32) > 0.2 && unit(y as f32) < 0.6;
            let on_dot = unit(dx.abs()) < 0.08 && unit(y as f32) > 0.68 && unit(y as f32) < 0.8;
            let colour: [u8; 4] = if on_bar || on_dot { [255, 255, 255, 255] } else { [200, 30, 30, 255] };
            let at = ((y * size + x) * 4) as usize;
            pixels[at..at + 4].copy_from_slice(&colour);
        }
    }
    pixels
}

/// What the alert code needs from the outside world; the tests fake it, the
/// real one is `daemon_watch::native::NativeSurface`.
pub trait AlertSurface {
    fn restartable(&mut self) -> Restartable;
    /// Shows the tray alert; `Err` says why no tray could be had.
    fn tray(&mut self, alert: &TrayAlert) -> Result<(), String>;
    /// The fallback: the native top-most dialog (blocks until answered).
    fn dialog(&mut self, event: &Event, restartable: Restartable);
    fn log(&mut self, line: String);
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Presented {
    Tray,
    Dialog,
    /// The tray first, then the dialog: nobody acted on the tray in time.
    Escalated,
}

// ---------------------------------------------------------------------------
// The tray balloon alone is easy to miss, so there are two more surfaces:
// the dead page in every window is replaced by a banner (below), and a tray
// alert that nobody acts on within ESCALATE_AFTER raises the top-most dialog.
// "Acted on" = any tray menu item, either banner button, or the daemon
// answering again. Still no automatic restart.
// ---------------------------------------------------------------------------

/// How long a down alert may sit on the tray, unanswered, before the dialog.
pub const ESCALATE_AFTER: std::time::Duration = std::time::Duration::from_secs(60);

#[derive(Debug, Default)]
struct AckState {
    generation: u64,
    acknowledged_by: Option<String>,
}

/// Whether the current alert has been acted on. `raise` starts a new alert
/// (a new generation, unacknowledged); `acknowledge` marks the current one;
/// `wait` blocks until it is acknowledged, superseded, or the time is up.
#[derive(Debug, Default)]
pub struct AlertAck {
    state: std::sync::Mutex<AckState>,
    changed: std::sync::Condvar,
}

impl AlertAck {
    pub const fn new() -> Self {
        Self { state: std::sync::Mutex::new(AckState { generation: 0, acknowledged_by: None }), changed: std::sync::Condvar::new() }
    }

    pub fn raise(&self) -> u64 {
        let mut state = self.state.lock().unwrap_or_else(std::sync::PoisonError::into_inner);
        state.generation += 1;
        state.acknowledged_by = None;
        self.changed.notify_all();
        state.generation
    }

    pub fn acknowledge(&self, how: &str) {
        let mut state = self.state.lock().unwrap_or_else(std::sync::PoisonError::into_inner);
        if state.acknowledged_by.is_none() {
            state.acknowledged_by = Some(how.to_owned());
        }
        self.changed.notify_all();
    }

    /// `Some(how)` once alert `generation` is acknowledged (or a newer alert
    /// replaced it: "superseded"); `None` when `timeout` passed without either.
    pub fn wait(&self, generation: u64, timeout: std::time::Duration) -> Option<String> {
        let deadline = std::time::Instant::now() + timeout;
        let mut state = self.state.lock().unwrap_or_else(std::sync::PoisonError::into_inner);
        loop {
            if state.generation != generation {
                return Some("superseded".to_owned());
            }
            if let Some(how) = &state.acknowledged_by {
                return Some(how.clone());
            }
            let now = std::time::Instant::now();
            if now >= deadline {
                return None;
            }
            state = self.changed.wait_timeout(state, deadline - now).unwrap_or_else(std::sync::PoisonError::into_inner).0;
        }
    }
}

/// `present_alert`, then -- for a daemon that is DOWN and went to the tray --
/// the escalation: nobody acted on alert `generation` within `after`, so the
/// top-most dialog is raised (`alert-surface=dialog reason=unacknowledged`).
/// An unresponsive (alive) daemon is not escalated: it is informational.
pub fn present_and_escalate(
    surface: &mut dyn AlertSurface,
    event: &Event,
    port: u16,
    ack: &AlertAck,
    generation: u64,
    after: std::time::Duration,
) -> Option<Presented> {
    let presented = present_alert(surface, event, port)?;
    if presented != Presented::Tray || !matches!(event, Event::Down(_)) {
        return Some(presented);
    }
    match ack.wait(generation, after) {
        Some(how) => {
            surface.log(format!("alert-acknowledged via={how}"));
            Some(Presented::Tray)
        }
        None => {
            surface.log(format!("alert-surface=dialog reason=unacknowledged after={}s", after.as_secs()));
            let restartable = surface.restartable();
            surface.dialog(event, restartable);
            Some(Presented::Escalated)
        }
    }
}

// ---- one alert at a time, none dropped -----------------

/// Alerts are shown one at a time (the dialog blocks), but an alert that
/// arrives while one is still being shown is not dropped: the newest
/// waits its turn. A bare "an alert is open" flag held through the
/// whole 60 s wait and the dialog would lose the second tray alert of a fast
/// Down -> Recovered -> Down while the first thread was still winding down.
#[derive(Debug, Default)]
pub struct AlertQueue {
    state: std::sync::Mutex<QueueState>,
}

#[derive(Debug, Default)]
struct QueueState {
    running: bool,
    pending: Option<Event>,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Submitted {
    /// Nothing was being shown: the caller runs the alert on a thread of its own.
    Start,
    /// An alert is still being shown: this one follows it (replacing an older waiting one).
    Queued,
}

impl AlertQueue {
    pub const fn new() -> Self {
        Self { state: std::sync::Mutex::new(QueueState { running: false, pending: None }) }
    }

    pub fn submit(&self, event: &Event) -> Submitted {
        let mut state = self.state.lock().unwrap_or_else(std::sync::PoisonError::into_inner);
        if state.running {
            state.pending = Some(event.clone());
            Submitted::Queued
        } else {
            state.running = true;
            Submitted::Start
        }
    }

    /// The daemon answered again: an alert still waiting for its turn is stale.
    pub fn cancel_pending(&self) {
        self.state.lock().unwrap_or_else(std::sync::PoisonError::into_inner).pending = None;
    }

    /// The running alert is done: the waiting one (which now runs), or `None` (nothing runs any more).
    pub fn next(&self) -> Option<Event> {
        let mut state = self.state.lock().unwrap_or_else(std::sync::PoisonError::into_inner);
        let next = state.pending.take();
        state.running = next.is_some();
        next
    }
}

/// Shows `first`, then whatever waited behind it, each under a generation of
/// its own (`ack.raise()` before it is shown, so a click that races the start still counts).
pub fn run_alerts(queue: &AlertQueue, ack: &AlertAck, first: Event, first_generation: u64, show: &dyn Fn(&Event, u64)) {
    let (mut event, mut generation) = (first, first_generation);
    loop {
        show(&event, generation);
        match queue.next() {
            Some(next) => {
                event = next;
                generation = ack.raise();
            }
            None => return,
        }
    }
}

/// Hands an alert over: a thread of its own when nothing is being shown, else
/// it waits behind the running one -- whose own wait it ends at once
/// (superseded), so the newer alert is not held back by the 60 s of the older.
pub fn dispatch_alert(queue: &'static AlertQueue, ack: &'static AlertAck, event: Event, show: impl Fn(&Event, u64) + Send + 'static) {
    match queue.submit(&event) {
        Submitted::Queued => {
            ack.raise();
        }
        Submitted::Start => {
            // A new alert, unacknowledged, before the thread starts: a click that races it still counts.
            let generation = ack.raise();
            std::thread::spawn(move || run_alerts(queue, ack, event, generation, &show));
        }
    }
}

// ---- the banner that replaces the dead page --------------------------------

/// The two banner buttons are links to `<server origin>/__kaarne-shell/<path>`:
/// main.rs's navigation handler intercepts them before they reach the (dead)
/// server, exactly like the failure page's Reload links.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum BannerAction {
    Restart,
    OpenLog,
}

impl BannerAction {
    pub fn path(self) -> &'static str {
        match self {
            BannerAction::Restart => "daemon-restart",
            BannerAction::OpenLog => "daemon-open-log",
        }
    }

    /// The part after `/__kaarne-shell/`.
    pub fn from_path(path: &str) -> Option<BannerAction> {
        [BannerAction::Restart, BannerAction::OpenLog].into_iter().find(|action| action.path() == path)
    }
}

fn html_escape(text: &str) -> String {
    let mut out = String::with_capacity(text.len());
    for ch in text.chars() {
        match ch {
            '&' => out.push_str("&amp;"),
            '<' => out.push_str("&lt;"),
            '>' => out.push_str("&gt;"),
            '"' => out.push_str("&quot;"),
            '\'' => out.push_str("&#39;"),
            _ => out.push(ch),
        }
    }
    out
}

/// The plain page that replaces the dashboard in every window when the daemon
/// is down: what happened, when, the exit code, and Restart (only where the
/// dialog and the tray offer it) / Open log. Its root is `<div id="app">` with
/// content, so the shell guard's empty-root check never mistakes it for a
/// stale page.
pub fn banner_html(facts: &Facts, port: u16, restartable: Restartable, origin: &str) -> String {
    let exit = facts.exit_code.map_or("not available".to_owned(), |code| format!("{code} (0x{code:X})"));
    let link = |action: BannerAction, label: &str| {
        format!(
            "<a href=\"{}/__kaarne-shell/{}\" style=\"display:inline-block;margin-right:1rem;padding:.5rem 1rem;border:1px solid #900;border-radius:4px;color:#900;text-decoration:none\">{label}</a>",
            html_escape(origin),
            action.path()
        )
    };
    let actions = match restartable {
        Restartable::Yes => format!("{}{}", link(BannerAction::Restart, "Restart"), link(BannerAction::OpenLog, "Open log")),
        Restartable::Remote => format!(
            "<p>This window shows a server on another computer: restart it on the machine it runs on.</p>{}",
            link(BannerAction::OpenLog, "Open log")
        ),
        Restartable::NoRecord => format!(
            "<p>How the daemon was started is unknown (no daemon-process.json): start it the way you normally do.</p>{}",
            link(BannerAction::OpenLog, "Open log")
        ),
    };
    format!(
        "<!doctype html><html><head><title>Kaarne daemon down</title></head>\
         <body style=\"font-family:system-ui,sans-serif;margin:0;color:#111\"><div id=\"app\">\
         <div data-kaarne-banner=\"1\" style=\"background:#fdecea;border-bottom:3px solid #c81e1e;padding:1.5rem 2rem\">\
         <h1 style=\"margin:0 0 .5rem;color:#c81e1e\">The Kaarne daemon on port {port} is down</h1>\
         <p style=\"margin:0\">This page needed it; nothing here works until it runs again. Nothing restarts it by itself.</p></div>\
         <div style=\"padding:1.5rem 2rem\"><table style=\"border-collapse:collapse;margin-bottom:1.5rem\">\
         <tr><td style=\"padding:.2rem 1rem .2rem 0\">Process id</td><td>{pid}</td></tr>\
         <tr><td style=\"padding:.2rem 1rem .2rem 0\">Exit code</td><td>{exit}</td></tr>\
         <tr><td style=\"padding:.2rem 1rem .2rem 0\">Detected</td><td>{detected}</td></tr>\
         <tr><td style=\"padding:.2rem 1rem .2rem 0\">Last answered</td><td>{heartbeat}</td></tr>\
         <tr><td style=\"padding:.2rem 1rem .2rem 0\">Why</td><td>{reason}</td></tr></table>\
         {actions}<p style=\"margin-top:1.5rem;color:#555\">The page comes back by itself when the daemon answers again.</p>\
         </div></div></body></html>",
        pid = facts.pid.map_or("unknown".to_owned(), |pid| pid.to_string()),
        exit = html_escape(&exit),
        detected = html_escape(&facts.detected_at),
        heartbeat = html_escape(facts.last_heartbeat.as_deref().unwrap_or("never seen alive by this window")),
        reason = html_escape(&facts.reason),
    )
}

/// The script that swaps the current document for `html` (the same
/// document.open/write the shell's failure page uses: no navigation, so it
/// works while the server is gone).
pub fn banner_script(html: &str) -> String {
    let literal = serde_json::to_string(html).unwrap_or_else(|_| "\"\"".to_owned());
    format!("document.open(); document.write({literal}); document.close();")
}

/// `banner_script`, run only where no banner is on the page yet: a page-load
/// hook may run it for a window that already has one (the banner's own
/// document.write can fire a load), and a reload of a bannered window shows the
/// failure page again, which this brings the banner back over.
pub fn banner_script_once(html: &str) -> String {
    format!("if (!document.querySelector('[data-kaarne-banner]')) {{ {} }}", banner_script(html))
}

/// What the shell knows about the banner: whether the
/// daemon is down right now -- so a window opened AFTER the death gets the
/// banner when its page loads, not just the windows open at the moment of the
/// death -- and the windows the banner is on, so a recovery sends each back to
/// the page it showed.
#[derive(Debug, Default)]
pub struct BannerState {
    inner: std::sync::Mutex<BannerInner>,
}

#[derive(Debug, Default)]
struct BannerInner {
    down: Option<Facts>,
    shown: Vec<(String, Option<tauri::Url>)>,
}

impl BannerState {
    pub const fn new() -> Self {
        Self { inner: std::sync::Mutex::new(BannerInner { down: None, shown: Vec::new() }) }
    }

    fn lock(&self) -> std::sync::MutexGuard<'_, BannerInner> {
        self.inner.lock().unwrap_or_else(std::sync::PoisonError::into_inner)
    }

    /// The daemon is down: new page loads get the banner until `lift`.
    pub fn go_down(&self, facts: &Facts) {
        self.lock().down = Some(facts.clone());
    }

    pub fn facts(&self) -> Option<Facts> {
        self.lock().down.clone()
    }

    /// The banner is on window `label`, which showed `url` before it.
    pub fn record_shown(&self, label: String, url: Option<tauri::Url>) {
        let mut inner = self.lock();
        if !inner.shown.iter().any(|(known, _)| *known == label) {
            inner.shown.push((label, url));
        }
    }

    /// A page finished loading in window `label` (showing `url`): the facts of
    /// the banner it needs while the daemon is down, else `None`.
    pub fn window_loaded(&self, label: &str, url: Option<tauri::Url>) -> Option<Facts> {
        let mut inner = self.lock();
        let facts = inner.down.clone()?;
        if !inner.shown.iter().any(|(known, _)| known == label) {
            inner.shown.push((label.to_owned(), url));
        }
        Some(facts)
    }

    /// The daemon answers again: no more banners, and the windows that had one.
    pub fn lift(&self) -> Vec<(String, Option<tauri::Url>)> {
        let mut inner = self.lock();
        inner.down = None;
        std::mem::take(&mut inner.shown)
    }
}

/// Tray first, the dialog only when the tray cannot be shown. A recovery is
/// not an alert (`None`).
pub fn present_alert(surface: &mut dyn AlertSurface, event: &Event, port: u16) -> Option<Presented> {
    let restartable = surface.restartable();
    let content = tray_alert(event, port, restartable)?;
    match surface.tray(&content) {
        Ok(()) => {
            surface.log("alert-surface=tray".to_owned());
            Some(Presented::Tray)
        }
        Err(why) => {
            surface.log(format!("alert-surface=dialog tray-unavailable: {why}"));
            surface.dialog(event, restartable);
            Some(Presented::Dialog)
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::daemon_watch::{handle_event, Identity};

    fn facts(pid: Option<u64>, exit_code: Option<u32>) -> Facts {
        Facts { pid, exit_code, last_heartbeat: Some("2026-10-25T10:00:00Z".to_owned()), detected_at: "2026-10-25T10:00:30Z".to_owned(), reason: "connection refused".to_owned() }
    }

    struct FakeSurface {
        restartable: Restartable,
        tray_result: Result<(), String>,
        trays: Vec<TrayAlert>,
        dialogs: Vec<(Event, Restartable)>,
        lines: Vec<String>,
    }

    impl FakeSurface {
        fn new(restartable: Restartable, tray_result: Result<(), String>) -> Self {
            Self { restartable, tray_result, trays: Vec::new(), dialogs: Vec::new(), lines: Vec::new() }
        }
    }

    impl AlertSurface for FakeSurface {
        fn restartable(&mut self) -> Restartable {
            self.restartable
        }
        fn tray(&mut self, alert: &TrayAlert) -> Result<(), String> {
            self.trays.push(alert.clone());
            self.tray_result.clone()
        }
        fn dialog(&mut self, event: &Event, restartable: Restartable) {
            self.dialogs.push((event.clone(), restartable));
        }
        fn log(&mut self, line: String) {
            self.lines.push(line);
        }
    }

    #[test]
    fn a_down_alert_offers_restart_and_open_log_on_the_tray_and_names_the_facts() {
        let event = Event::Down(facts(Some(777), Some(0xC0000005)));
        let alert = tray_alert(&event, 8779, Restartable::Yes).unwrap();
        assert_eq!(alert.actions, [TrayAction::Restart, TrayAction::OpenLog, TrayAction::Dismiss]);
        assert_eq!(alert.balloon_title, "Kaarne daemon down");
        assert!(alert.critical);
        for text in [&alert.tooltip, &alert.balloon_text] {
            assert!(text.contains("8779") && text.contains("777") && text.contains("3221225477"), "{text}");
        }
        assert!(alert.balloon_text.contains("Restart") && alert.balloon_text.contains("Open log"), "{}", alert.balloon_text);
    }

    #[test]
    fn restart_is_offered_on_the_tray_only_where_the_dialog_offers_it() {
        let event = Event::Down(facts(Some(1), None));
        for restartable in [Restartable::Remote, Restartable::NoRecord] {
            let alert = tray_alert(&event, 8779, restartable).unwrap();
            assert_eq!(alert.actions, [TrayAction::OpenLog, TrayAction::Dismiss], "{restartable:?}");
            assert!(!alert.balloon_text.contains("Restart or Open log"), "{}", alert.balloon_text);
        }
        assert!(tray_alert(&event, 8779, Restartable::Remote).unwrap().balloon_text.contains("another computer"));
        assert!(tray_alert(&event, 8779, Restartable::NoRecord).unwrap().balloon_text.contains("unknown"));
    }

    #[test]
    fn an_unresponsive_alert_never_offers_a_start_and_a_recovery_is_no_alert() {
        let alert = tray_alert(&Event::Unresponsive(facts(Some(9), None)), 8779, Restartable::Yes).unwrap();
        assert_eq!(alert.actions, [TrayAction::OpenLog, TrayAction::Dismiss]);
        assert!(alert.balloon_text.contains("Server > Restart Kaarne server"), "{}", alert.balloon_text);
        let recovered = Event::Recovered(Identity { pid: Some(2), commit: None, started_at: None });
        assert_eq!(tray_alert(&recovered, 8779, Restartable::Yes), None);
    }

    #[test]
    fn tray_text_fits_the_win32_limits_even_for_long_facts() {
        let mut long = facts(Some(u64::MAX), Some(u32::MAX));
        long.detected_at = "x".repeat(600);
        let alert = tray_alert(&Event::Down(long), 65535, Restartable::NoRecord).unwrap();
        assert!(alert.tooltip.encode_utf16().count() <= MAX_TOOLTIP);
        assert!(alert.balloon_title.encode_utf16().count() <= MAX_BALLOON_TITLE);
        assert!(alert.balloon_text.encode_utf16().count() <= MAX_BALLOON_TEXT);
        // Cuts on a char boundary and counts UTF-16 units (an astral char is 2).
        assert_eq!(clamp_utf16("ab😀cd", 3), "ab");
        assert_eq!(clamp_utf16("ab😀cd", 4), "ab😀");
        assert_eq!(clamp_utf16("short", 127), "short");
    }

    #[test]
    fn menu_ids_map_back_to_their_actions_and_other_ids_are_ignored() {
        for action in [TrayAction::Restart, TrayAction::OpenLog, TrayAction::Dismiss] {
            assert_eq!(TrayAction::from_menu_id(action.menu_id()), Some(action));
            assert!(!action.label().is_empty());
        }
        for other in ["", "reload", "restart-kaarne-server", "mute-daemon-alert"] {
            assert_eq!(TrayAction::from_menu_id(other), None, "{other}");
        }
        // No tray id may collide with another menu's id (they share one event stream).
        let ids = [MENU_RESTART, MENU_OPEN_LOG, MENU_DISMISS];
        assert!(ids.iter().all(|id| id.starts_with("daemon-tray-")));
    }

    #[test]
    fn the_alert_icon_is_a_red_disc_with_a_transparent_corner() {
        let size = 32;
        let pixels = alert_icon_rgba(size);
        assert_eq!(pixels.len(), (size * size * 4) as usize);
        let px = |x: u32, y: u32| &pixels[((y * size + x) * 4) as usize..][..4];
        assert_eq!(px(0, 0)[3], 0, "the corner is outside the disc");
        assert_eq!(px(5, 16), [200, 30, 30, 255], "disc body is red and opaque");
        assert_eq!(px(16, 10), [255, 255, 255, 255], "the exclamation bar is white");
    }

    #[test]
    fn a_working_tray_is_the_only_surface_and_the_log_says_so() {
        let event = Event::Down(facts(Some(5), Some(1)));
        let mut surface = FakeSurface::new(Restartable::Yes, Ok(()));
        assert_eq!(present_alert(&mut surface, &event, 8779), Some(Presented::Tray));
        assert_eq!(surface.trays.len(), 1);
        assert!(surface.dialogs.is_empty(), "no dialog when the tray worked");
        assert_eq!(surface.lines, ["alert-surface=tray"]);
    }

    #[test]
    fn a_tray_that_cannot_be_shown_falls_back_to_the_dialog_with_the_reason_logged() {
        let event = Event::Down(facts(Some(5), Some(1)));
        let mut surface = FakeSurface::new(Restartable::Yes, Err("no system tray".to_owned()));
        assert_eq!(present_alert(&mut surface, &event, 8779), Some(Presented::Dialog));
        assert_eq!(surface.dialogs, [(event.clone(), Restartable::Yes)]);
        assert_eq!(surface.lines, ["alert-surface=dialog tray-unavailable: no system tray"]);
        // The dialog still carries Restart / Open log, as before the tray.
        let Event::Down(f) = &event else { unreachable!() };
        let text = crate::daemon_watch::down_alert_text(f, 8779, Restartable::Yes);
        assert!(text.contains("Yes = Restart") && text.contains("No = Open log"), "{text}");
    }

    #[test]
    fn a_recovery_presents_nothing() {
        let mut surface = FakeSurface::new(Restartable::Yes, Ok(()));
        let recovered = Event::Recovered(Identity { pid: Some(2), commit: None, started_at: None });
        assert_eq!(present_alert(&mut surface, &recovered, 8779), None);
        assert!(surface.trays.is_empty() && surface.dialogs.is_empty() && surface.lines.is_empty());
    }

    #[test]
    fn muting_suppresses_the_tray_and_the_dialog_alike_and_keeps_the_log_line() {
        let event = Event::Down(facts(Some(12), Some(1)));
        for muted in [false, true] {
            let mut surface = FakeSurface::new(Restartable::Yes, Err("no tray".to_owned()));
            let mut lines = Vec::new();
            handle_event(&event, 8779, muted, &mut |line| lines.push(line), &mut |event| {
                present_alert(&mut surface, event, 8779);
            });
            assert_eq!(lines.len(), 1, "one detection line (muted={muted})");
            assert_eq!(surface.trays.len(), usize::from(!muted), "tray attempted iff not muted");
            assert_eq!(surface.dialogs.len(), usize::from(!muted), "dialog fallback iff not muted");
        }
    }

    // ---- Escalation and banner ----

    use std::time::{Duration, Instant};

    #[test]
    fn an_unacknowledged_tray_alert_raises_the_dialog_after_the_wait_and_the_log_says_why() {
        let event = Event::Down(facts(Some(5), Some(7)));
        let ack = AlertAck::new();
        let generation = ack.raise();
        let mut surface = FakeSurface::new(Restartable::Yes, Ok(()));
        let started = Instant::now();
        assert_eq!(present_and_escalate(&mut surface, &event, 8779, &ack, generation, Duration::from_millis(300)), Some(Presented::Escalated));
        assert!(started.elapsed() >= Duration::from_millis(300), "the dialog waits the full time: {:?}", started.elapsed());
        assert_eq!(surface.trays.len(), 1, "the tray first");
        assert_eq!(surface.dialogs, [(event.clone(), Restartable::Yes)], "then the top-most dialog, with Restart");
        assert_eq!(surface.lines, ["alert-surface=tray", "alert-surface=dialog reason=unacknowledged after=0s"]);
        // The production wait is 60 s.
        assert_eq!(ESCALATE_AFTER, Duration::from_secs(60));
    }

    #[test]
    fn an_alert_acted_on_in_time_never_raises_the_dialog() {
        let event = Event::Down(facts(Some(5), Some(7)));
        for how in ["tray-Dismiss", "tray-OpenLog", "banner-OpenLog", "recovered"] {
            let ack = std::sync::Arc::new(AlertAck::new());
            let generation = ack.raise();
            let acker = ack.clone();
            let how_owned = how.to_owned();
            let clicker = std::thread::spawn(move || {
                std::thread::sleep(Duration::from_millis(50));
                acker.acknowledge(&how_owned);
            });
            let mut surface = FakeSurface::new(Restartable::Yes, Ok(()));
            let started = Instant::now();
            assert_eq!(present_and_escalate(&mut surface, &event, 8779, &ack, generation, Duration::from_secs(20)), Some(Presented::Tray));
            clicker.join().unwrap();
            assert!(started.elapsed() < Duration::from_secs(10), "returns on the acknowledgement, not the deadline");
            assert!(surface.dialogs.is_empty(), "{how}: no dialog");
            assert_eq!(surface.lines, ["alert-surface=tray".to_owned(), format!("alert-acknowledged via={how}")]);
        }
    }

    #[test]
    fn a_newer_alert_supersedes_the_wait_and_an_old_acknowledgement_does_not_carry_over() {
        let ack = AlertAck::new();
        let first = ack.raise();
        ack.acknowledge("tray-Dismiss");
        assert_eq!(ack.wait(first, Duration::ZERO).as_deref(), Some("tray-Dismiss"));
        let second = ack.raise();
        assert_eq!(ack.wait(second, Duration::from_millis(50)), None, "a new alert starts unacknowledged");
        assert_eq!(ack.wait(first, Duration::ZERO).as_deref(), Some("superseded"));
        ack.acknowledge("banner-Restart");
        ack.acknowledge("recovered");
        assert_eq!(ack.wait(second, Duration::ZERO).as_deref(), Some("banner-Restart"), "the first answer is kept");
    }

    #[test]
    fn only_a_down_alert_on_the_tray_is_escalated() {
        // Unresponsive (alive, silent): informational, no dialog after the wait.
        let ack = AlertAck::new();
        let generation = ack.raise();
        let mut surface = FakeSurface::new(Restartable::Yes, Ok(()));
        let unresponsive = Event::Unresponsive(facts(Some(9), None));
        assert_eq!(present_and_escalate(&mut surface, &unresponsive, 8779, &ack, generation, Duration::from_millis(10)), Some(Presented::Tray));
        assert!(surface.dialogs.is_empty());
        // No tray: the dialog at once, and only once.
        let mut surface = FakeSurface::new(Restartable::Yes, Err("no tray".to_owned()));
        let down = Event::Down(facts(Some(5), Some(7)));
        assert_eq!(present_and_escalate(&mut surface, &down, 8779, &ack, generation, Duration::from_millis(10)), Some(Presented::Dialog));
        assert_eq!(surface.dialogs.len(), 1);
        // A recovery presents nothing and waits for nothing.
        let mut surface = FakeSurface::new(Restartable::Yes, Ok(()));
        let recovered = Event::Recovered(Identity { pid: Some(2), commit: None, started_at: None });
        assert_eq!(present_and_escalate(&mut surface, &recovered, 8779, &ack, generation, Duration::from_secs(20)), None);
        assert!(surface.lines.is_empty());
    }

    #[test]
    fn the_banner_says_what_happened_when_and_the_exit_code_with_restart_and_open_log() {
        let mut f = facts(Some(43640), Some(7));
        f.reason = "connection refused <&>".to_owned();
        let html = banner_html(&f, 8779, Restartable::Yes, "http://127.0.0.1:8779");
        assert!(html.contains("The Kaarne daemon on port 8779 is down"), "{html}");
        assert!(html.contains("43640") && html.contains("7 (0x7)"), "{html}");
        assert!(html.contains("2026-10-25T10:00:30Z") && html.contains("2026-10-25T10:00:00Z"), "detected + last answered: {html}");
        assert!(html.contains("connection refused &lt;&amp;&gt;"), "facts are escaped: {html}");
        assert!(html.contains("href=\"http://127.0.0.1:8779/__kaarne-shell/daemon-restart\""), "{html}");
        assert!(html.contains("href=\"http://127.0.0.1:8779/__kaarne-shell/daemon-open-log\""), "{html}");
        assert!(html.contains("<div id=\"app\"><div"), "a non-empty #app: the stale guard leaves it alone");
        assert!(!html.contains("<script"), "no script: nothing the stale guard's error listener could trip on");
        // No Restart where the dialog and the tray do not offer it.
        for restartable in [Restartable::Remote, Restartable::NoRecord] {
            let html = banner_html(&facts(Some(1), None), 8779, restartable, "http://127.0.0.1:8779");
            assert!(!html.contains("daemon-restart"), "{restartable:?}");
            assert!(html.contains("daemon-open-log") && html.contains("not available"), "{restartable:?}");
        }
    }

    #[test]
    fn the_banner_script_writes_the_html_as_one_json_string_and_banner_paths_map_back() {
        let script = banner_script("<p>\"x\"</p>\n</script>");
        assert!(script.starts_with("document.open(); document.write(\"<p>\\\"x\\\"</p>\\n</script>\"); document.close();"), "{script}");
        for action in [BannerAction::Restart, BannerAction::OpenLog] {
            assert_eq!(BannerAction::from_path(action.path()), Some(action));
        }
        for other in ["", "reload", "hard-reload", "stale", "retry", "daemon-tray-restart"] {
            assert_eq!(BannerAction::from_path(other), None, "{other}");
        }
    }

    // ---- A second alert is not dropped; a late window gets the banner ----

    fn down(pid: u64) -> Event {
        Event::Down(facts(Some(pid), Some(1)))
    }

    #[test]
    fn an_alert_that_arrives_while_one_is_open_waits_its_turn_and_the_newest_waiting_one_wins() {
        let queue = AlertQueue::new();
        assert_eq!(queue.submit(&down(1)), Submitted::Start);
        assert_eq!(queue.submit(&down(2)), Submitted::Queued, "an alert is open: this one waits");
        assert_eq!(queue.submit(&down(3)), Submitted::Queued);
        assert_eq!(queue.next(), Some(down(3)), "the newest waiting alert runs, the older waiting one is stale");
        assert_eq!(queue.next(), None, "nothing waits: nothing runs any more");
        assert_eq!(queue.submit(&down(4)), Submitted::Start, "idle again");
        // A recovery cancels an alert that has not started yet.
        assert_eq!(queue.submit(&down(5)), Submitted::Queued);
        queue.cancel_pending();
        assert_eq!(queue.next(), None);
    }

    #[test]
    fn the_alerts_that_waited_are_shown_in_order_each_under_a_generation_of_its_own() {
        let queue = AlertQueue::new();
        let ack = AlertAck::new();
        assert_eq!(queue.submit(&down(1)), Submitted::Start);
        let first = ack.raise();
        assert_eq!(queue.submit(&down(2)), Submitted::Queued);
        let seen = std::cell::RefCell::new(Vec::new());
        run_alerts(&queue, &ack, down(1), first, &|event, generation| seen.borrow_mut().push((event.clone(), generation)));
        assert_eq!(*seen.borrow(), [(down(1), first), (down(2), first + 1)]);
        assert_eq!(queue.submit(&down(3)), Submitted::Start, "the queue is idle after the last alert");
    }

    #[test]
    fn a_fast_down_recovered_down_shows_both_tray_alerts_even_while_the_first_thread_is_still_open() {
        use std::sync::{Arc, Mutex};
        let queue: &'static AlertQueue = Box::leak(Box::new(AlertQueue::new()));
        let ack: &'static AlertAck = Box::leak(Box::new(AlertAck::new()));
        // (pid, dialogs raised) per alert shown, in the order they were shown.
        let shown: Arc<Mutex<Vec<(u64, usize)>>> = Arc::new(Mutex::new(Vec::new()));
        let (release, gate) = std::sync::mpsc::channel::<()>();
        let gate = Arc::new(Mutex::new(gate));
        let calls = Arc::new(std::sync::atomic::AtomicUsize::new(0));
        // Alerts that reached the tray (counted before their wait for an acknowledgement).
        let on_tray = Arc::new(std::sync::atomic::AtomicUsize::new(0));
        let make_show = || {
            let (shown, gate, calls, on_tray) = (shown.clone(), gate.clone(), calls.clone(), on_tray.clone());
            move |event: &Event, generation: u64| {
                on_tray.fetch_add(1, std::sync::atomic::Ordering::SeqCst);
                let mut surface = FakeSurface::new(Restartable::Yes, Ok(()));
                // The production wait is 60 s; the test acknowledges long before.
                present_and_escalate(&mut surface, event, 8779, ack, generation, Duration::from_secs(20));
                let Event::Down(facts) = event else { unreachable!() };
                shown.lock().unwrap().push((facts.pid.unwrap(), surface.dialogs.len()));
                // The first alert's thread stays open after its alert was acknowledged (winding down, or sitting in
                // the dialog): the old single flag held "an alert is open" over exactly this time.
                if calls.fetch_add(1, std::sync::atomic::Ordering::SeqCst) == 0 {
                    let _ = gate.lock().unwrap().recv_timeout(Duration::from_secs(10));
                }
            }
        };
        let wait_for = |count: usize| {
            let started = Instant::now();
            while shown.lock().unwrap().len() < count && started.elapsed() < Duration::from_secs(10) {
                std::thread::sleep(Duration::from_millis(10));
            }
        };
        let wait_for_tray = |count: usize| {
            let started = Instant::now();
            while on_tray.load(std::sync::atomic::Ordering::SeqCst) < count && started.elapsed() < Duration::from_secs(10) {
                std::thread::sleep(Duration::from_millis(10));
            }
        };

        // Down: the tray alert, then the daemon answers again (the watcher acknowledges and cancels what waits) ...
        dispatch_alert(queue, ack, down(1), make_show());
        wait_for_tray(1);
        ack.acknowledge("recovered");
        queue.cancel_pending();
        // ... and dies again before the first alert's thread has finished.
        dispatch_alert(queue, ack, down(2), make_show());
        wait_for(1); // the first alert's wait ended with the acknowledgement; its thread is held open by the gate
        release.send(()).unwrap();
        wait_for_tray(2);
        assert_eq!(on_tray.load(std::sync::atomic::Ordering::SeqCst), 2, "the second alert reached the tray");
        ack.acknowledge("tray-Dismiss");
        wait_for(2);
        assert_eq!(*shown.lock().unwrap(), [(1, 0), (2, 0)], "both alerts reached the tray, neither raised a dialog");
    }

    #[test]
    fn a_window_opened_after_the_death_gets_the_banner_and_a_recovery_sends_it_back() {
        let state = BannerState::new();
        let page = |path: &str| tauri::Url::parse(&format!("http://127.0.0.1:8779/{path}")).ok();
        // Daemon up: no banner on a page load.
        assert_eq!(state.window_loaded("main", page("")), None);
        // The death: the windows open at that moment get theirs from the watcher.
        let dead = facts(Some(43640), Some(7));
        state.go_down(&dead);
        state.record_shown("main".to_owned(), page(""));
        // A window opened afterwards gets it when its page finishes loading, with the same facts.
        assert_eq!(state.window_loaded("new-window-1", page("#/orchestrator")), Some(dead.clone()));
        assert_eq!(state.window_loaded("new-window-1", page("#/orchestrator")), Some(dead.clone()), "a second load is still bannered, once on record");
        assert_eq!(state.facts(), Some(dead));
        // The recovery lifts every one of them, the late window included, and ends the banner for new loads.
        let lifted = state.lift();
        assert_eq!(lifted.iter().map(|(label, _)| label.as_str()).collect::<Vec<_>>(), ["main", "new-window-1"]);
        assert_eq!(lifted[1].1, page("#/orchestrator"), "it goes back to the page it showed");
        assert_eq!(state.window_loaded("new-window-2", page("")), None, "daemon up again: no banner");
        assert!(state.lift().is_empty());
    }

    #[test]
    fn the_banner_marks_itself_and_its_script_leaves_a_page_that_has_it_alone() {
        let html = banner_html(&facts(Some(1), Some(7)), 8779, Restartable::Yes, "http://127.0.0.1:8779");
        assert!(html.contains("data-kaarne-banner"), "{html}");
        let script = banner_script_once(&html);
        assert!(script.starts_with("if (!document.querySelector('[data-kaarne-banner]')) { document.open(); document.write("), "{script}");
        assert!(script.ends_with("document.close(); }"), "{script}");
    }

    // ---- the security posture, pinned (plan doc: desktop/docs/tray-alert-plan.md) ----

    #[test]
    fn capability_file_grants_nothing_to_the_remote_origin() {
        let text = include_str!("../capabilities/default.json");
        let value: serde_json::Value = serde_json::from_str(text).unwrap();
        assert_eq!(value["permissions"], serde_json::json!([]), "the dashboard origin gets zero permissions");
        assert!(value.get("remote").is_none(), "no remote.urls block: a remote origin gets no IPC at all");
        assert!(!text.contains("core:"), "no core:* grant (core:default would include core:tray:default)");
        assert_eq!(value["windows"], serde_json::json!(["main"]));
    }

    #[test]
    fn cargo_enables_the_tray_feature_but_no_notification_plugin() {
        let cargo = include_str!("../Cargo.toml");
        let tauri_line = cargo.lines().find(|line| line.trim_start().starts_with("tauri = {")).expect("a tauri dependency line");
        assert!(tauri_line.contains("\"tray-icon\""), "{tauri_line}");
        assert!(!cargo.contains("tauri-plugin-notification"), "toasts come from the tray, not a webview-reachable plugin");
        let conf: serde_json::Value = serde_json::from_str(include_str!("../tauri.conf.json")).unwrap();
        assert!(conf["app"].get("trayIcon").is_none(), "the tray is built in Rust on demand, not declared in config");
        assert!(conf["app"].get("withGlobalTauri").is_none(), "no global tauri object for the remote page");
    }
}
