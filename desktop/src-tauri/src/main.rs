// SPDX-License-Identifier: AGPL-3.0-or-later
// The whole shell. The window IS the product:
// everything the user sees is served by kaarned (web/ + /api/*), so this
// file's only real job is deciding WHICH server to point the webview at.
//
// Resolution order, most explicit wins:
//   1. KAARNE_URL environment variable — the same variable
//      the MCP client config already uses for the team shape, so one
//      setting names the server for both tools.
//   2. `kaarne-desktop.json` next to the executable, `{"serverUrl": "..."}`
//      — the installed-app path, where env vars are awkward to set.
//   3. http://127.0.0.1:8779 — the same-machine default.
//
// Sign-in stays the SPA's own job (Screen 0 + sessionStorage): the shell
// has no keychain, no IPC, no state — see capabilities/default.json for
// why that is a decision and not an omission.

#![cfg_attr(not(debug_assertions), windows_subsystem = "windows")]

mod daemon_start;
#[cfg_attr(not(windows), allow(dead_code))]
mod daemon_tray;
mod daemon_watch;
mod menu_bar;
mod new_window;
mod restart;

use std::fs;
use std::path::{Path, PathBuf};
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::{Arc, Mutex};
use std::time::{Duration, Instant};

use serde_json::{json, Value};
use tauri::menu::{CheckMenuItem, Menu, MenuBuilder, MenuEvent, MenuItem, Submenu, SubmenuBuilder};
use tauri::webview::{NewWindowFeatures, NewWindowResponse};
use tauri::{http, Manager, Url, WebviewUrl, WebviewWindow, WebviewWindowBuilder, Wry};
use tauri_plugin_window_state::{StateFlags, WindowExt};

const DEFAULT_SERVER_URL: &str = "http://127.0.0.1:8779";

/// The installed-app config file next to the executable.
const CONFIG_FILE_NAMES: [&str; 1] = ["kaarne-desktop.json"];

fn config_path() -> Option<PathBuf> {
    let dir = std::env::current_exe().ok()?.parent()?.to_path_buf();
    config_path_in(&dir)
}

fn config_path_in(dir: &Path) -> Option<PathBuf> {
    CONFIG_FILE_NAMES.iter().map(|name| dir.join(name)).find(|p| p.is_file())
}

fn url_from_config_file() -> Option<String> {
    let text = fs::read_to_string(config_path()?).ok()?;
    let parsed: serde_json::Value = serde_json::from_str(&text).ok()?;
    Some(parsed.get("serverUrl")?.as_str()?.to_owned())
}

fn resolve_server_url() -> String {
    restart::brand_env("URL")
        .and_then(|value| value.into_string().ok())
        .filter(|value| !value.is_empty())
        .or_else(url_from_config_file)
        .unwrap_or_else(|| DEFAULT_SERVER_URL.to_owned())
}

// ---------------------------------------------------------------------------
// Layer B — version-aware launch.
//
// Before the main window becomes visible, probe GET {server_url}/api/version
// (route in src/kaarne/Mcp/HttpServer.cpp: unauthenticated,
// no DB read; read here: the daemon's version and `"web": {"fingerprint", "computedAt"} |
// null`) and compare against what was persisted for this server's origin last
// time. A mismatch (or no prior record) means the WebView2 profile may be
// holding cached assets from a different web/ build than the server now
// serves — clear it before anything renders. Persisted state lives at
// app_data_dir()/kaarne-desktop-state.json, the same directory
// tauri-plugin-window-state already writes to.
// ---------------------------------------------------------------------------

const STATE_FILE_NAME: &str = "kaarne-desktop-state.json";
const VERSION_PROBE_TIMEOUT: Duration = Duration::from_secs(3);

/// What `/api/version` told us, reshaped for comparison against the
/// persisted record — only the two fields decide_launch actually compares.
struct VersionResponse {
    version: String,
    web_fingerprint: Option<String>,
}

enum ProbeError {
    /// 404 — an older server (pre-cb133347) or the mock harness. Distinct
    /// from every other failure because the decision differs: clear once,
    /// then remember "unknown" so it isn't cleared on every single launch.
    NotFound,
    /// The request never reached a listening server at all: refused,
    /// timed out connecting, or the host didn't resolve — ureq's own
    /// `ErrorKind::ConnectionFailed`/`ErrorKind::Dns` (confirmed against
    /// the vendored ureq-2.12.1 source: `stream.rs`'s
    /// `TcpStream::connect`/`connect_timeout` failure path wraps into
    /// exactly `ConnectionFailed`, and DNS resolution failures into
    /// `Dns` — nothing else reaches this arm). This is Layer E's
    /// case: the built-in launch-guard page, never WebView2's
    /// own grey error page.
    Unreachable,
    /// A read timeout after connecting, malformed body, an unparseable
    /// JSON shape, anything else — proceed normally. The server answered
    /// (or at least accepted the connection), just not usefully; WebView2
    /// showing whatever real page kaarned serves is fine for that case.
    Other,
}

/// The version string of an `/api/version` body or of a persisted launch record: the "version" key only.
fn version_field(value: &Value) -> Option<&str> {
    value.get("version").and_then(Value::as_str)
}

fn parse_version_body(body: &str) -> Result<VersionResponse, ProbeError> {
    let parsed: Value = serde_json::from_str(body).map_err(|_| ProbeError::Other)?;
    let version = version_field(&parsed).ok_or(ProbeError::Other)?.to_owned();
    let web_fingerprint = parsed
        .get("web")
        .and_then(|web| web.get("fingerprint"))
        .and_then(Value::as_str)
        .map(str::to_owned);
    Ok(VersionResponse { version, web_fingerprint })
}

fn fetch_version(server_url: &Url) -> Result<VersionResponse, ProbeError> {
    let endpoint = server_url.join("/api/version").map_err(|_| ProbeError::Other)?;
    match ureq::get(endpoint.as_str()).timeout(VERSION_PROBE_TIMEOUT).call() {
        Ok(response) => {
            let body = response.into_string().map_err(|_| ProbeError::Other)?;
            parse_version_body(&body)
        }
        Err(ureq::Error::Status(404, _)) => Err(ProbeError::NotFound),
        Err(ureq::Error::Transport(transport))
            if matches!(transport.kind(), ureq::ErrorKind::ConnectionFailed | ureq::ErrorKind::Dns) =>
        {
            Err(ProbeError::Unreachable)
        }
        Err(_) => Err(ProbeError::Other),
    }
}

enum LaunchDecision {
    /// Either the probe matched the persisted record, or nothing useful was
    /// learned (connection error, or a 404 already recorded before) — leave
    /// the WebView2 profile alone.
    Normal,
    /// Clear the profile, then — only once the reload actually succeeds —
    /// persist this entry so a repeat launch against the same build doesn't
    /// clear again.
    ClearAndPersist(Value),
}

fn decide_launch(existing: Option<&Value>, probe: Result<VersionResponse, ProbeError>) -> LaunchDecision {
    match probe {
        Ok(response) => {
            let matches = existing.is_some_and(|entry| {
                version_field(entry) == Some(response.version.as_str())
                    && entry.get("web").and_then(Value::as_str) == response.web_fingerprint.as_deref()
            });
            if matches {
                LaunchDecision::Normal
            } else {
                LaunchDecision::ClearAndPersist(json!({
                    "version": response.version,
                    "web": response.web_fingerprint,
                }))
            }
        }
        // Already recorded "unknown" once — an older server stays unknown
        // forever, not re-cleared on every single launch.
        Err(ProbeError::NotFound) if existing.is_some() => LaunchDecision::Normal,
        Err(ProbeError::NotFound) => LaunchDecision::ClearAndPersist(json!({ "web": Value::Null })),
        // Nothing was learned about cache staleness either way — Layer E
        // (below) decides what the window actually shows for Unreachable;
        // this decision is purely about the WebView2 profile, and leaving
        // it alone is safe in both cases (a repeat launch's probe simply
        // tries again).
        Err(ProbeError::Unreachable) | Err(ProbeError::Other) => LaunchDecision::Normal,
    }
}

fn load_state(path: &Path) -> Value {
    fs::read_to_string(path)
        .ok()
        .and_then(|text| serde_json::from_str::<Value>(&text).ok())
        .filter(Value::is_object)
        .unwrap_or_else(|| json!({ "servers": {} }))
}

/// Minimal UTC "YYYY-MM-DDTHH:MM:SSZ" formatter for `SystemTime::now()` —
/// no chrono/time dependency added for one human-readable audit field that
/// `decide_launch` never compares (only the version and `web` are). Howard Hinnant's
/// well-known civil_from_days algorithm (public domain), pure integer math.
fn iso_now() -> String {
    let secs = std::time::SystemTime::now()
        .duration_since(std::time::UNIX_EPOCH)
        .map(|d| d.as_secs())
        .unwrap_or(0);
    let days = (secs / 86_400) as i64;
    let time_of_day = secs % 86_400;
    let (h, m, s) = (time_of_day / 3600, (time_of_day % 3600) / 60, time_of_day % 60);
    let z = days + 719_468;
    let era = if z >= 0 { z } else { z - 146_096 } / 146_097;
    let doe = (z - era * 146_097) as u64;
    let yoe = (doe - doe / 1460 + doe / 36_524 - doe / 146_096) / 365;
    let y = yoe as i64 + era * 400;
    let doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    let mp = (5 * doy + 2) / 153;
    let d = doy - (153 * mp + 2) / 5 + 1;
    let m2 = if mp < 10 { mp + 3 } else { mp - 9 };
    let y2 = if m2 <= 2 { y + 1 } else { y };
    format!("{y2:04}-{m2:02}-{d:02}T{h:02}:{m:02}:{s:02}Z")
}

/// Rewrites just this origin's entry, best-effort — a write failure (locked
/// file, missing dir) is logged and otherwise ignored: worst case, the next
/// launch's probe mismatches again and clears again, which is safe, just
/// redundant. Re-reads from disk rather than reusing an earlier in-memory
/// copy so a concurrent second shell instance's entry for a DIFFERENT origin
/// isn't clobbered.
fn persist_server_state(state_path: Option<&Path>, origin_key: &str, entry: &Value) {
    let Some(path) = state_path else {
        return;
    };
    let mut state = load_state(path);
    let mut with_seen = entry.clone();
    if let Some(obj) = with_seen.as_object_mut() {
        obj.insert("seenAt".to_owned(), json!(iso_now()));
    }
    let servers = state
        .as_object_mut()
        .expect("load_state always returns an object")
        .entry("servers")
        .or_insert_with(|| json!({}));
    if let Some(servers) = servers.as_object_mut() {
        servers.insert(origin_key.to_owned(), with_seen);
    }
    if let Some(parent) = path.parent() {
        if let Err(err) = fs::create_dir_all(parent) {
            eprintln!("[kaarne-shell] failed to create state dir {}: {err}", parent.display());
            return;
        }
    }
    if let Err(err) = fs::write(path, serde_json::to_string_pretty(&state).unwrap_or_default()) {
        eprintln!("[kaarne-shell] failed to persist desktop state to {}: {err}", path.display());
    }
}

// ---------------------------------------------------------------------------
// Layer C — dirty-state detector.
//
// SHELL_GUARD_JS runs as an initialization_script on every top document the main
// window AND every orchestrator popup load; a subframe returns at once
// (see shell_guard_js) (main.rs's own `on_new_window`
// wires the same script + handler onto each popup).
// It watches for two symptoms of a stale WebView2 cache serving
// an old web/ against a newer kaarned: a <script type=module> load failure
// (which does not bubble, hence the capturing listener) and — belt and
// braces — the shell root staying empty 4s after load. Either one redirects
// same-origin to /__kaarne-shell/stale, a path on_navigation below intercepts
// before it ever reaches kaarned. The script reports once per DOCUMENT (the
// `reported` latch: two failing scripts in one page must not send a second
// report that would cancel the recovery navigation). Whether a report recovers
// or shows the failure page is decided by the Rust-side once-per-window counter
// (`recovered` below), so a second failure shows the minimal failure page
// instead of looping.
//
// The latch is not a sessionStorage
// key. A key there outlives the document, so the failure page would be
// reachable only as long as the recovery's clear also wiped sessionStorage.
// The recovery clears the caches only (clear_web_caches), which leaves
// sessionStorage alone; a latch kept there would make the second failure
// silent and the failure page (the one full clear left) unreachable.
// ---------------------------------------------------------------------------

const SHELL_GUARD_PATH_PREFIX: &str = "/__kaarne-shell/";

/// The one reader of a shell pseudo-path: the action after the prefix, else None (the path is
/// then not the shell's). Called once, in make_on_navigation_handler (tests pin that).
fn shell_guard_action(path: &str) -> Option<&str> {
    path.strip_prefix(SHELL_GUARD_PATH_PREFIX)
}

// The build sha (build.rs -> KAARNE_BUILD_SHA) is exposed to the page as
// window.__kaarneShellBuild (shell_guard_js) and its first 7 characters are appended to the
// window title. option_env!, not env!: a build whose script output is missing still compiles
// and reads "unknown" rather than failing.
const BUILD_SHA: &str = match option_env!("KAARNE_BUILD_SHA") {
    Some(sha) => sha,
    None => "unknown",
};

fn build_sha_short() -> &'static str {
    BUILD_SHA.get(..7).unwrap_or(BUILD_SHA)
}

/// The initialization script every window gets: the build stamp, the open-html mark, then SHELL_GUARD_JS.
/// `window.__kaarneShellOpenHtml=1` tells web/ui/viewer.js that this shell takes
/// new_window::OPEN_HTML_PATH ("Open in browser" on an HTML file). A plain browser tab has no such
/// mark; an older shell has none either, so the page never offers a button nothing would answer.
/// web/ui/viewer.js shellOpenHtmlNames reads the mark.
///
/// On Windows every initialization script also runs in every subframe
/// (tauri 2.11.5 webview_window.rs: "Windows: scripts are always added to subframes"), the content
/// viewer's Interactive frame included. Each block therefore returns at once when it is not the top
/// document, as MENU_BAR_KEY_JS does: the guard would otherwise send that frame to
/// /__kaarne-shell/stale after 4 s, and the frame would get the marks. A new init script follows
/// the same rule (tests::every_initialization_script_returns_at_once_in_a_subframe).
fn shell_guard_js() -> String {
    format!(
        "(function () {{\n  if (window.top !== window) {{\n    return;\n  }}\n  window.__kaarneShellBuild='{BUILD_SHA}';\n  window.__kaarneShellOpenHtml=1;\n}})();{SHELL_GUARD_JS}"
    )
}

const SHELL_GUARD_JS: &str = r#"(function () {
  if (window.top !== window) {
    return;
  }
  var reported = false;
  function stale() {
    if (reported) {
      return;
    }
    reported = true;
    location.replace(location.origin + '/__kaarne-shell/stale');
  }
  window.addEventListener('error', function (e) {
    if (e && e.target && e.target.tagName === 'SCRIPT') {
      stale();
    }
  }, true);
  setTimeout(function () {
    var app = document.getElementById('app');
    var hasContent = app && app.firstChild;
    var hasSidebarVar = document.documentElement.style.getPropertyValue('--sidebar-width');
    if (!hasContent && !hasSidebarVar) {
      stale();
    }
  }, 4000);
})();"#;

// ---------------------------------------------------------------------------
// What a clear
// removes.
//
// The dashboard keeps its preferences (the menu's open and pinned areas, the
// theme, the menu width, ...) in localStorage of the WebView2 profile.
// `WebviewWindow::clear_all_browsing_data()` is ICoreWebView2Profile2::
// ClearBrowsingDataAll (wry-0.55.1 src/webview2/mod.rs): it removes
// that storage together with the caches, so every update of the web files
// reset every stored preference. The three automatic or routine clears — the
// version-aware launch (Layer B), the stale recovery (Layer C) and the View
// menu's Hard reload (Layer D) — now clear the CACHES only, through
// ICoreWebView2Profile2::ClearBrowsingData(WEB_CACHE_KINDS). The full clear
// stays in one place: the failure page's link, which says what it resets.
//
// What is given up: a stale module held by some storage rather than by the
// HTTP cache survives a caches-only clear. Layer C's detector still catches
// the page that fails to load, and its second report shows the failure page
// with the full clear.
// ---------------------------------------------------------------------------

/// COREWEBVIEW2_BROWSING_DATA_KINDS bits, as plain numbers so the mask and its
/// tests need no window (WebView2.h; webview2-com-sys-0.38.2 src/bindings.rs:
/// 139-170). `web_cache_kinds_are_the_webview2_constants` ties them to the
/// crate's own names on Windows.
const KIND_CACHE_STORAGE: i32 = 16;
const KIND_DISK_CACHE: i32 = 256;
const KIND_SERVICE_WORKERS: i32 = 32768;

/// What a cache clear removes: the HTTP disk cache, the Cache API's storage
/// and the service workers that would serve from it. No storage kind: not
/// local storage, IndexedDB, cookies, nor the umbrella kinds (all DOM storage,
/// all site, all profile) that include them.
const WEB_CACHE_KINDS: i32 = KIND_DISK_CACHE | KIND_CACHE_STORAGE | KIND_SERVICE_WORKERS;

/// What a cache clear ended up doing. Written to the desktop log.
#[derive(Debug, PartialEq, Eq)]
enum CacheClear {
    /// ClearBrowsingData(WEB_CACHE_KINDS) was accepted; storage is untouched.
    CachesOnly,
    /// The caches-only call was not available (an old WebView2 runtime), so
    /// the full clear ran, as before this task: stored preferences reset.
    FullFallback { why: String },
    /// Neither call was accepted: nothing was cleared.
    Failed { selective: String, full: String },
}

impl CacheClear {
    fn log_line(&self, label: &str) -> String {
        match self {
            CacheClear::CachesOnly => format!(
                "web clear in {label}: caches only (ClearBrowsingData kinds={WEB_CACHE_KINDS:#x}: disk cache, cache storage, service workers); stored preferences kept"
            ),
            CacheClear::FullFallback { why } => format!(
                "web clear in {label}: FULL clear, stored preferences reset -- the caches-only call was not available: {why}"
            ),
            CacheClear::Failed { selective, full } => {
                format!("web clear in {label}: NOTHING cleared -- caches-only: {selective}; full: {full}")
            }
        }
    }
}

/// The fallback decision, free of any window: try the caches-only clear with
/// WEB_CACHE_KINDS; run the full clear only when that call is refused.
fn clear_caches_or_fall_back(
    selective: impl FnOnce(i32) -> Result<(), String>,
    full: impl FnOnce() -> Result<(), String>,
) -> CacheClear {
    match selective(WEB_CACHE_KINDS) {
        Ok(()) => CacheClear::CachesOnly,
        Err(why) => match full() {
            Ok(()) => CacheClear::FullFallback { why },
            Err(full) => CacheClear::Failed { selective: why, full },
        },
    }
}

fn log_clear(app: &tauri::AppHandle, line: &str) {
    eprintln!("[kaarne-shell] {line}");
    log_shell(app, line);
}

/// Clears the web caches of the window's WebView2 profile and keeps its
/// storage. Like `clear_all_browsing_data()` it only STARTS the clear (WebView2
/// completes it asynchronously) and goes through the same dispatcher, so a
/// `navigate` issued right after it keeps today's clear-then-navigate order.
///
/// ClearBrowsingData and ClearBrowsingDataAll are methods of the same
/// interface, so a runtime too old for ICoreWebView2Profile2 can do neither
/// (`Failed`, as silently before); the fallback is for a runtime that has the
/// interface and refuses the kinds mask.
#[cfg(windows)]
fn clear_web_caches(window: &WebviewWindow) {
    use webview2_com::ClearBrowsingDataCompletedHandler;
    use webview2_com::Microsoft::Web::WebView2::Win32::{
        ICoreWebView2Profile2, ICoreWebView2_13, COREWEBVIEW2_BROWSING_DATA_KINDS,
    };
    use windows_core::Interface;

    let app = window.app_handle().clone();
    let label = window.label().to_owned();
    let dispatched = window.with_webview({
        let app = app.clone();
        let label = label.clone();
        move |webview| {
            let profile = (|| unsafe {
                webview
                    .controller()
                    .CoreWebView2()?
                    .cast::<ICoreWebView2_13>()?
                    .Profile()?
                    .cast::<ICoreWebView2Profile2>()
            })()
            .map_err(|err: windows_core::Error| format!("no ICoreWebView2Profile2: {err}"));
            // The call returns once the clear is started; this reports a clear
            // that WebView2 then failed to finish. Nothing is retried from
            // here: a full clear at this point would land on a page that has
            // already reloaded.
            let completed = |what: &'static str| {
                let app = app.clone();
                let label = label.clone();
                ClearBrowsingDataCompletedHandler::create(Box::new(move |result: windows_core::Result<()>| {
                    if let Err(err) = result {
                        log_clear(&app, &format!("web clear in {label}: the {what} did not complete: {err}"));
                    }
                    Ok(())
                }))
            };
            let outcome = clear_caches_or_fall_back(
                |kinds| {
                    let profile = profile.as_ref().map_err(String::clone)?;
                    unsafe {
                        profile.ClearBrowsingData(COREWEBVIEW2_BROWSING_DATA_KINDS(kinds), &completed("caches-only clear"))
                    }
                    .map_err(|err| err.to_string())
                },
                || {
                    let profile = profile.as_ref().map_err(String::clone)?;
                    unsafe { profile.ClearBrowsingDataAll(&completed("full clear")) }.map_err(|err| err.to_string())
                },
            );
            log_clear(&app, &outcome.log_line(&label));
        }
    });
    if let Err(err) = dispatched {
        log_clear(&app, &format!("web clear in {label}: NOTHING cleared -- the clear could not be dispatched: {err}"));
    }
}

/// wry has a selective clear for WebView2 only, and Windows is the only
/// supported platform (README "Icon"): elsewhere the full clear, said in the log.
#[cfg(not(windows))]
fn clear_web_caches(window: &WebviewWindow) {
    let outcome = clear_caches_or_fall_back(
        |_| Err("a caches-only clear exists for WebView2 only".to_owned()),
        || window.clear_all_browsing_data().map_err(|err| err.to_string()),
    );
    log_clear(window.app_handle(), &outcome.log_line(window.label()));
}

/// What `clear_and_navigate` removes before it navigates.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
enum ClearScope {
    /// The caches only (`clear_web_caches`): stale recovery, Hard reload.
    WebCaches,
    /// The whole profile, stored preferences included: the failure page's link.
    Everything,
}

fn clear_and_navigate(window: &WebviewWindow, url: &Url, scope: ClearScope) {
    match scope {
        ClearScope::WebCaches => clear_web_caches(window),
        ClearScope::Everything => {
            let label = window.label();
            match window.clear_all_browsing_data() {
                Ok(()) => log_clear(
                    window.app_handle(),
                    &format!("web clear in {label}: FULL clear asked for on the failure page; stored preferences reset"),
                ),
                Err(err) => log_clear(
                    window.app_handle(),
                    &format!("web clear in {label}: NOTHING cleared -- clear_all_browsing_data failed: {err}"),
                ),
            }
        }
    }
    if let Err(err) = window.navigate(url.clone()) {
        eprintln!("[kaarne-shell] navigate failed: {err}");
    }
}

/// The failure page's markup. Its second link is the one full clear the shell
/// still offers, so the link says what it resets.
fn shell_failure_html(server_url: &Url) -> String {
    let origin = server_url.origin().ascii_serialization();
    format!(
        "<!doctype html><html><body style=\"font-family:system-ui,sans-serif;padding:2rem;color:#111\">\
         <h1>kaarne couldn't load</h1>\
         <p>kaarne couldn't load from {server_url}.</p>\
         <p><a href=\"{origin}/__kaarne-shell/reload\">Reload</a> &middot; \
         <a href=\"{origin}/__kaarne-shell/hard-reload\">Clear all data and reload (also resets saved preferences)</a></p>\
         </body></html>"
    )
}

/// This is Layer C's own minimal/inline failure page for the stale-detector
/// loop specifically — distinct from Layer E's (further
/// below) built-in "server unreachable" guard page for a different
/// scenario (connection failure at launch, before any document exists to
/// inject into). This one is injected via `eval` into whatever document is
/// currently loaded (never a real navigation, so it can't itself trigger
/// the guard script or on_navigation again). Its two links route back
/// through on_navigation ("reload" -> WebviewWindow::reload, "hard-reload"
/// -> clear_all_browsing_data + navigate, the full clear).
fn show_shell_failure_page(window: &WebviewWindow, server_url: &Url) {
    let html = shell_failure_html(server_url);
    // JSON-string-escape via serde_json rather than hand-rolled quoting —
    // reuses the dependency already in this crate instead of adding a new
    // escaping bug.
    let Ok(html_literal) = serde_json::to_string(&html) else {
        return;
    };
    let js = format!("document.open(); document.write({html_literal}); document.close();");
    if let Err(err) = window.eval(&js) {
        eprintln!("[kaarne-shell] failed to render the shell failure page: {err}");
    }
}

// ---------------------------------------------------------------------------
// Layer E — launch guard: server unreachable.
//
// Layer B's probe above already tells Unreachable (never connected) apart
// from Other (connected, answered oddly) — only Unreachable is this
// layer's concern: point the main window at a tiny built-in page from the
// very first navigation, instead of ever letting WebView2 attempt (and
// visibly fail with its own grey error page) the real external URL.
//
// `data:` URLs are not an option, as the vendored sources show (read
// directly, not assumed):
//   - wry-0.55.1/src/lib.rs: `WebViewBuilder::with_url`'s own doc comment
//     says plainly "Data URLs are not supported, use `html` option
//     instead."
//   - tauri-2.11.5/src/manager/webview.rs: independently, a `WebviewUrl::
//     External` whose scheme is `data` is rejected with
//     `Error::InvalidWebviewUrl` unless the `webview-data-url` Cargo
//     feature is on — which it isn't here, and turning it on pulls in a
//     new transitive `data-url` crate, which this shell avoids adding.
//
// A registered custom protocol has neither problem: `register_uri_scheme_
// protocol` is stock tauri (it's how this exact crate serves its own
// default `tauri://` scheme), needs no new dependency, and per wry's own
// `custom_protocol_workaround.rs` — WebView2 has no native support for
// arbitrary schemes as a TOP-LEVEL navigation on Windows, so wry rewrites
// a URL of the shape `{scheme}://localhost/<path>` to `{http|https}://
// {scheme}.localhost/<path>` before calling WebView2's own Navigate(), and
// reverts it again before this file's own protocol handler ever sees the
// request — so the handler always sees plain `kaarne-shell://localhost/
// unreachable` regardless of platform. Hence `launch_guard_url()`'s host
// must literally be `localhost`; the page name goes in the path.
// ---------------------------------------------------------------------------

const LAUNCH_GUARD_URI_SCHEME: &str = "kaarne-shell";

fn launch_guard_url() -> Url {
    Url::parse("kaarne-shell://localhost/unreachable").expect("hard-coded launch-guard URL is always valid")
}

/// The registered `kaarne-shell://` protocol's one and only page.
/// `server_url_display` is resolved once in `main()`, before the `Builder`
/// chain — `register_uri_scheme_protocol` is a `Builder` method wired
/// before `.setup()` ever runs, so it cannot see anything `.setup()`
/// computes later. `resolve_server_url()` is a pure env-var/file read with
/// no side effects, so resolving it again here for display text is
/// simpler than threading shared state through the builder for one
/// string; `.setup()` still does its own authoritative resolve+parse for
/// the actual probe/navigation logic, unchanged.
///
/// The Retry form's `action` is an ABSOLUTE url against the real server's
/// origin (`{origin}/__kaarne-shell/retry`), not a path relative to this
/// page — this page's own origin is the `kaarne-shell://` one, so a
/// relative action would never reach `on_navigation`'s existing
/// `/__kaarne-shell/*` interception at all.
fn launch_guard_response(server_url_display: &str) -> http::Response<Vec<u8>> {
    let retry_origin = server_url_display
        .parse::<Url>()
        .map(|url| url.origin().ascii_serialization())
        .unwrap_or_else(|_| server_url_display.to_owned());
    let html = format!(
        "<!doctype html><html><body style=\"font-family:system-ui,sans-serif;padding:2rem;color:#111\">\
         <h1>kaarne isn't reachable</h1>\
         <p>kaarne server at {server_url_display} isn't reachable.</p>\
         <p><form method=\"GET\" action=\"{retry_origin}/__kaarne-shell/retry\" style=\"display:inline\">\
         <button type=\"submit\">Retry</button></form></p>\
         <p>Server address comes from KAARNE_URL / kaarne-desktop.json.</p>\
         </body></html>"
    );
    http::Response::builder()
        .header(http::header::CONTENT_TYPE, "text/html; charset=utf-8")
        .body(html.into_bytes())
        .unwrap_or_else(|_| http::Response::new(Vec::new()))
}

/// The top-level navigation policy.
///
/// Both windows are built with `.disable_drag_drop_handler()` so WebView2's own
/// IDropTarget stays in place and the page's HTML5 dragover/drop events fire
/// (the Release Builder's plan-to-stage drag). The cost: with tauri's handler
/// gone, a file (or link) dropped on a part of the page that is not a drop
/// target is handled by WebView2 itself, which NAVIGATES the window to it
/// (`file:///...`), replacing the app. This gate closes that: only the
/// daemon's own origin, the shell's own launch-guard page and `about:blank`
/// may be navigated to; everything else (file:, another origin, data:, ...) is
/// denied. External links keep working through `on_new_window`, which has its
/// own, stricter allow-list (new_window.rs) and is not affected.
///
/// The launch-guard page is `kaarne-shell://localhost/...`, which wry rewrites
/// to `http(s)://kaarne-shell.localhost/...` on Windows; both spellings pass.
///
/// `blob:` is allowed only when it is the daemon's own: the page's programmatic
/// downloads (`a.href = URL.createObjectURL(blob); a.download = ...; a.click()`
/// — message attachments, the remote-access WireGuard config) may raise a
/// NavigationStarting for `blob:<daemon origin>/<id>`. The URL's path is the
/// origin it was minted in, so it is parsed as a Url and must match the
/// daemon origin; `blob:null` and any foreign-origin blob stay denied.
fn navigation_allowed(url: &Url, server_url: &Url) -> bool {
    let same_origin = |u: &Url| {
        u.scheme() == server_url.scheme()
            && u.host_str() == server_url.host_str()
            && u.port_or_known_default() == server_url.port_or_known_default()
    };
    if same_origin(url) {
        return true;
    }
    match url.scheme() {
        "blob" => Url::parse(url.path()).map_or(false, |inner| same_origin(&inner)),
        s if s == LAUNCH_GUARD_URI_SCHEME => true,
        "http" | "https" => url.host_str() == Some("kaarne-shell.localhost"),
        "about" => url.as_str() == "about:blank",
        _ => false,
    }
}

/// Shared between the main window and every orchestrator popup
/// (`on_new_window` below) — the window-handle capture the layered design
/// needs: `on_navigation`'s closure runs after `.build()` returns, so
/// resolving the handle by (app handle, label) at call time is simpler here
/// than threading an `Arc<Mutex<Option<WebviewWindow>>>` through the
/// builder. `recovered` is this ONE window's once-per-launch counter — a
/// popup's guard is independent of the main window's and of every other
/// popup's, same as its own sessionStorage would be.
fn make_on_navigation_handler(
    app_handle: tauri::AppHandle,
    label: String,
    server_url: Url,
    recovered: Arc<AtomicBool>,
) -> impl Fn(&Url) -> bool + Send + 'static {
    move |url: &Url| {
        if !navigation_allowed(url, &server_url) {
            return false;
        }
        let Some(action) = shell_guard_action(url.path()) else {
            return true;
        };
        let Some(window) = app_handle.get_webview_window(&label) else {
            return false;
        };
        match action {
            "stale" => {
                if recovered.swap(true, Ordering::SeqCst) {
                    show_shell_failure_page(&window, &server_url);
                } else {
                    clear_and_navigate(&window, &server_url, ClearScope::WebCaches);
                }
            }
            // Only the failure page links here (web/ never does): the one
            // full clear left, and its link text says so.
            "hard-reload" => clear_and_navigate(&window, &server_url, ClearScope::Everything),
            "reload" => {
                let _ = window.reload();
            }
            // Layer E — the launch-guard page's Retry
            // button lands here (its form action always points at this
            // path against the real server origin, whatever page is
            // currently showing). Re-run the SAME probe Layer B uses at
            // startup: still unreachable re-shows the guard page, anything
            // else (a real answer, or even a 404 — Layer B/C's problem,
            // not this one's) means the connection itself is fine, so
            // navigate to the real server.
            "retry" => {
                if matches!(fetch_version(&server_url), Err(ProbeError::Unreachable)) {
                    let _ = window.navigate(launch_guard_url());
                } else {
                    let _ = window.navigate(server_url.clone());
                }
            }
            // The down banner's Restart / Open
            // log buttons (daemon_tray::banner_html), in any window.
            #[cfg(windows)]
            other if daemon_tray::BannerAction::from_path(other).is_some() => {
                if let Some(banner_action) = daemon_tray::BannerAction::from_path(other) {
                    daemon_watch::native::banner_action(banner_action);
                }
            }
            // The viewer's "Open in browser" on a local
            // HTML file. The shell checks it itself (new_window.rs, the
            // open_html_* rule) and hands only an admitted file to the browser.
            new_window::OPEN_HTML_ACTION => open_local_html(&window, url, &server_url),
            // The page's Alt / F10 / click reports for a hidden
            // menu bar (MENU_BAR_KEY_JS) -- see menu_bar.rs.
            other => {
                if let Some(bar_action) = menu_bar::parse_bridge_action(other) {
                    apply_bar_action(&app_handle, &window, bar_action);
                }
            }
        }
        // Never let a shell-guard pseudo-path reach kaarned.
        false
    }
}

// ---------------------------------------------------------------------------
// Layer D — app menu with
// accelerators.
//
// One 'View' submenu, applied to BOTH the main window and every
// orchestrator popup (`on_new_window` below) via the SAME Menu<Wry> handle
// — muda supports attaching one logical menu to multiple native windows at
// once (confirmed against the vendored muda-0.19.3 sources:
// platform_impl::windows::MenuChild::init_for_hwnd keys a `hwnds` map by
// hwnd rather than holding a single slot, and calls SetMenu/
// SetWindowSubclass per-hwnd with the same HMENU each time), so this is one
// MenuBuilder call shared via `.clone()` (cheap — Menu<R> is an Arc
// wrapper, per tauri-2.11.5's own gen_wrappers! macro), not one build per
// window.
//
// Reload and Hard reload dispatch to the EXACT SAME Rust functions Layer C
// already wired onto /__kaarne-shell/reload and
// /__kaarne-shell/hard-reload above: WebviewWindow::reload() and this
// file's own clear_and_navigate(). Nothing here reimplements that logic —
// on_menu_event just calls it, the same way on_navigation does. The two
// differ in scope only: the menu's Hard reload clears the
// caches (ClearScope::WebCaches), the failure page's link everything.
//
// Tauri's menu-event API is global, not per-window: confirmed against
// AppHandle::on_menu_event's own doc comment in the vendored source
// (tauri-2.11.5/src/app.rs) — "this handler is called for any menu event,
// whether it is coming from this window, another window or from the tray
// icon menu". There is no per-event "which window fired this" field, so
// `resolve_menu_target` below picks whichever managed window currently
// reports OS focus via the stable `WebviewWindow::is_focused()` — NOT
// `AppHandle::get_focused_window()`, which does the same lookup internally
// but sits behind the "unstable" cargo feature this crate deliberately
// doesn't enable — falling back to "main" if nothing reports focused
// rather than silently doing nothing.
// ---------------------------------------------------------------------------

/// Env var escape hatch: a release build normally has no DevTools item at
/// all, but a user troubleshooting a production shell can set this to
/// get it back without a debug build. `WebviewWindow::open_devtools()`
/// itself only exists at all under tauri's own `#[cfg(any(debug_assertions,
/// feature = "devtools"))]` (confirmed against the vendored
/// tauri-2.11.5/src/webview/webview_window.rs source directly) — Cargo.toml
/// enables the `devtools` feature unconditionally so that method compiles
/// in every build, not just debug ones, leaving this runtime check as the
/// only gate on whether the menu item/action actually appears.
const DEVTOOLS_ENV_VAR: &str = "DESKTOP_DEVTOOLS"; // restart::brand_env name

fn devtools_enabled() -> bool {
    cfg!(debug_assertions) || restart::brand_env(DEVTOOLS_ENV_VAR).is_some()
}

/// Builds the one 'View' submenu shared by every window this shell creates.
/// Reload gets two accelerator-bound entries (Ctrl+R and F5) since a single
/// muda MenuItem can only carry one accelerator each; both share behavior
/// (not a literal shared id — muda ids must be unique per menu — but the
/// on_menu_event dispatch below treats them identically).
fn build_view_menu(app: &tauri::AppHandle) -> tauri::Result<Menu<tauri::Wry>> {
    // The View submenu is attached to the menu while still EMPTY and
    // its items are appended afterwards. muda registers an item's accelerator in the
    // menu's accelerator table only when the item is added to a submenu that is
    // already attached (muda windows/mod.rs, MenuChild::add_menu_item copies the
    // root menus' tables to the child); a submenu filled first and attached second
    // shows "Ctrl+R" in the item text but binds no key, so none of this menu's
    // accelerators ever fired. menu_bar.rs's accelerator test pins the order.
    let view = Submenu::new(app, "View", true)?;
    let menu = MenuBuilder::new(app).item(&view);
    // The daemon restart (native only -- see restart.rs).
    #[cfg(windows)]
    let menu = menu.item(
        &SubmenuBuilder::new(app, "Server")
            .item(&MenuItem::with_id(app, restart::MENU_ID, restart::MENU_LABEL, true, None::<&str>)?)
            // The daemon-down alert is on by default; this
            // mutes the ALERT only -- detection and its log line stay.
            .item(&CheckMenuItem::with_id(
                app,
                MUTE_ALERT_MENU_ID,
                "Mute the daemon-down alert",
                true,
                daemon_watch::is_muted(desktop_settings_path(app).as_deref()),
                None::<&str>,
            )?)
            .build()?,
    );
    let menu = menu.build()?;
    view.append(&MenuItem::with_id(app, "reload", "Reload", true, Some("CmdOrCtrl+R"))?)?;
    view.append(&MenuItem::with_id(app, "reload-f5", "Reload (F5)", true, Some("F5"))?)?;
    view.append(&MenuItem::with_id(
        app,
        "hard-reload",
        "Hard reload (clear cache)",
        true,
        Some("CmdOrCtrl+Shift+R"),
    )?)?;
    // Hides the bar in every window; Alt / F10 shows it again until
    // the next action (menu_bar.rs, MENU_BAR_KEY_JS).
    view.append(&CheckMenuItem::with_id(app, menu_bar::MENU_ID, "Hide menu bar", true, bar_hidden(app), None::<&str>)?)?;
    if devtools_enabled() {
        view.append(&MenuItem::with_id(app, "devtools", "Toggle DevTools", true, Some("F12"))?)?;
    }
    Ok(menu)
}

/// Where the desktop's own settings file lives (the mute flag).
fn desktop_settings_path(app: &tauri::AppHandle) -> Option<PathBuf> {
    daemon_watch::resolve_path(daemon_watch::SETTINGS_ENV, app.path().app_data_dir().ok(), daemon_watch::SETTINGS_FILE_NAME)
}

/// ...and its own log.
fn desktop_log_path(app: &tauri::AppHandle) -> Option<PathBuf> {
    daemon_watch::resolve_path(daemon_watch::LOG_ENV, app.path().app_data_dir().ok(), daemon_watch::LOG_FILE_NAME)
}

const MUTE_ALERT_MENU_ID: &str = "mute-daemon-alert";

/// The persisted "Hide menu bar" flag (menu_bar.rs).
fn bar_hidden(app: &tauri::AppHandle) -> bool {
    desktop_settings_path(app).as_deref().is_some_and(menu_bar::file_hidden)
}

/// A line in the desktop's own log (the same file the daemon watcher writes).
fn log_shell(app: &tauri::AppHandle, text: &str) {
    if let Some(path) = desktop_log_path(app) {
        daemon_watch::append_log(&path, &iso_now(), &format!("shell: {text}"));
    }
}

fn set_bar_visible(window: &WebviewWindow, visible: bool) {
    let result = if visible { window.show_menu() } else { window.hide_menu() };
    if let Err(err) = result {
        eprintln!("[kaarne-shell] menu bar visibility change failed: {err}");
    }
}

/// A window just built with the shared menu starts with the bar hidden when
/// the saved flag says so (main window and every popup).
fn apply_saved_bar_state(app: &tauri::AppHandle, window: &WebviewWindow) {
    if bar_hidden(app) {
        set_bar_visible(window, false);
    }
}

/// Alt / F10 (peek) and the next click / key (unpeek) from the page. Both are
/// no-ops while the bar is not hidden, so a stray report can never hide a bar
/// the user wants shown.
fn apply_bar_action(app: &tauri::AppHandle, window: &WebviewWindow, action: menu_bar::BarAction) {
    if !bar_hidden(app) {
        return;
    }
    match action {
        menu_bar::BarAction::Peek => {
            log_shell(app, &format!("menu bar peek in {}", window.label()));
            set_bar_visible(window, true);
        }
        menu_bar::BarAction::Unpeek => set_bar_visible(window, false),
    }
}

/// The page reports Alt (pressed and released alone,
/// as in browsers) and F10 to the shell, and a later click or key to hide the
/// bar again. The webview owns the keyboard focus, so the shell window never
/// sees Alt itself; and the remote page has no IPC (capabilities/default.json
/// grants none), so the report is a top-level navigation to a shell
/// pseudo-path that on_navigation cancels -- the same bridge the failure page
/// links use. Injected as its own script (not part of SHELL_GUARD_JS).
const MENU_BAR_KEY_JS: &str = r#"(function () {
  if (window.top !== window) {
    return;
  }
  var altAlone = false;
  var peeked = false;
  function report(action) {
    location.assign(location.origin + '/__kaarne-shell/menu-bar/' + action);
  }
  function peek() {
    peeked = true;
    report('peek');
  }
  function unpeek() {
    if (peeked) {
      peeked = false;
      report('unpeek');
    }
  }
  document.addEventListener('keydown', function (e) {
    if (e.key === 'Alt') {
      altAlone = !e.repeat || altAlone;
      return;
    }
    altAlone = false;
    if (e.key === 'F10' && !e.ctrlKey && !e.shiftKey && !e.altKey) {
      e.preventDefault();
      peek();
      return;
    }
    unpeek();
  }, true);
  document.addEventListener('keyup', function (e) {
    if (e.key === 'Alt' && altAlone) {
      altAlone = false;
      peek();
    }
  }, true);
  document.addEventListener('mousedown', function () {
    altAlone = false;
    unpeek();
  }, true);
})();"#;

/// See the Layer D comment block above for why the target window is
/// resolved from OS focus rather than read off the menu event itself.
fn resolve_menu_target(app_handle: &tauri::AppHandle) -> Option<WebviewWindow> {
    app_handle
        .webview_windows()
        .into_iter()
        .find(|(_, window)| window.is_focused().unwrap_or(false))
        .map(|(_, window)| window)
        .or_else(|| app_handle.get_webview_window("main"))
}

fn make_on_menu_event_handler(server_url: Url) -> impl Fn(&tauri::AppHandle, MenuEvent) + Send + Sync + 'static {
    move |app_handle, event| {
        let Some(window) = resolve_menu_target(app_handle) else {
            return;
        };
        match event.id().as_ref() {
            "reload" | "reload-f5" => {
                let _ = window.reload();
            }
            "hard-reload" => clear_and_navigate(&window, &server_url, ClearScope::WebCaches),
            "devtools" if devtools_enabled() => window.open_devtools(),
            #[cfg(windows)]
            restart::MENU_ID => restart::start(app_handle.clone(), server_url.clone()),
            menu_bar::MENU_ID => {
                if let Some(path) = desktop_settings_path(app_handle) {
                    // The check mark flips by itself on click; persist the same flip
                    // and apply it to every window (the one menu is shared).
                    let hide = !menu_bar::file_hidden(&path);
                    if let Err(err) = menu_bar::write_hidden(&path, hide) {
                        eprintln!("[kaarne-shell] cannot save {}: {err}", path.display());
                    }
                    for (_, each) in app_handle.webview_windows() {
                        set_bar_visible(&each, !hide);
                    }
                    log_shell(app_handle, &format!("menu bar hidden={hide}"));
                }
                return;
            }
            MUTE_ALERT_MENU_ID => {
                if let Some(path) = desktop_settings_path(app_handle) {
                    // The check mark flips by itself on click; persist the same flip.
                    if let Err(err) = daemon_watch::write_muted(&path, !daemon_watch::file_muted(&path)) {
                        eprintln!("[kaarne-shell] cannot save {}: {err}", path.display());
                    }
                }
            }
            _ => {}
        }
        // A peeked bar (Alt / F10) goes away again after the action it was shown
        // for; an accelerator fires through here too, with the bar already hidden.
        log_shell(app_handle, &format!("menu event {} (bar hidden={})", event.id().as_ref(), bar_hidden(app_handle)));
        if bar_hidden(app_handle) {
            set_bar_visible(&window, false);
        }
    }
}

// Only geometry — size, position, and whether the window was maximized.
// Deliberately NOT fullscreen/visibility/decorations state, and the
// remote page gets no window-state permission at all (the plugin runs
// entirely Rust-side here; see capabilities/default.json).
const WINDOW_STATE_FLAGS: StateFlags = StateFlags::SIZE
    .union(StateFlags::POSITION)
    .union(StateFlags::MAXIMIZED);

// In tao 0.35.3 the
// window-creation code (platform_impl::windows::window::init,
// resolving which monitor a requested position falls on) adds a small
// frame-thickness offset to the DPI-scaled physical position using CHECKED
// i32 addition — panics on overflow in debug builds, silently wraps in
// release, whenever the scaled physical value gets near i32::MAX (~2.1
// billion). `features` below is built from a browser's window.open()
// features string (orchestratorSession.js's standalonePopupFeatures(),
// itself now clamped for the same reason), but Kaarne doesn't control that
// string's contents long-term and shouldn't have to trust it — a session
// popup should never be able to crash the whole app no matter what a
// future bug, a manual localStorage edit, or an unusual monitor
// arrangement puts in it. Clamped again here, independently of the JS
// side, as the last line of defense before tao ever sees a position/size.
// Bounds are the same as the JS clamp: generous enough for any real
// monitor arrangement, orders of magnitude below where the physical-pixel
// cast could approach overflow even at high DPI scale factors.
const MIN_POPUP_COORD: f64 = -20000.0;
const MAX_POPUP_COORD: f64 = 20000.0;
const MIN_POPUP_SIZE: f64 = 200.0;
const MAX_POPUP_SIZE: f64 = 8000.0;

// The ONLY web/desktop fork this shell
// has: orchestratorSession.js's "Open in kaarne window" button calls the
// browser's own window.open(url, `kaarne-orchestrator-${sessionId}`, ...)
// with url = `${location.origin}${location.pathname}#/orchestrator/<id>/
// standalone` (same origin, always). A plain browser tab honors that
// natively; a Tauri webview does not unless something on the Rust side
// intercepts the new-window request (silently a no-op
// without this). The pinned tauri 2.11.5 /
// wry 0.55.1 expose exactly this via WebviewWindowBuilder::on_new_window,
// which reaches WebView2's real NewWindowRequested underneath (verified
// against the vendored crate sources directly, not assumed) — so this is
// zero web/ changes.
//
// Only the standalone popup route is allow-listed; everything else is
// denied. Safe today (not just cautious): window.open() has exactly ONE
// call site in the entire web/ codebase (orchestratorSession.js), so
// there is no other legitimate target this could ever deny that the app
// actually relies on.
//
// The allow-list is wider than the pop-out route alone: the classifier lives in
// new_window.rs (pop-out route unchanged; any other own-origin `#/` route
// opens a second shell window carrying the opener's ?scope=; everything else
// still Deny), and `handle_new_window` below is the one handler every window
// this shell creates is wired with.
//
// An http(s) link to another origin is
// not a silent no-op: it is still denied as a window, and
// `open_in_os_browser` hands it to the OS default browser.

/// What every window's on_new_window handler needs to build another window.
#[derive(Clone)]
struct NewWindowCtx {
    app: tauri::AppHandle,
    server_url: Url,
    /// The main window's "kaarne — host:port" title; a route window is a full
    /// second shell window, so it says the same.
    title: String,
    menu: Menu<Wry>,
}

fn new_window_handler(
    ctx: NewWindowCtx,
    opener_label: String,
) -> impl Fn(Url, NewWindowFeatures) -> NewWindowResponse<Wry> + Send + 'static {
    // One list per window: a re-issue always comes back to the handler of
    // the window it was issued in (see new_window::Reissues).
    let reissues = Mutex::new(new_window::Reissues::new());
    move |target, features| handle_new_window(&ctx, &opener_label, &reissues, target, features)
}

/// Opens an
/// external link in the OS default browser. `url` is always http(s) and never
/// the server's own origin (new_window::classify is the only caller's gate).
/// Rust-side only: no plugin, no command, nothing a capability could grant.
/// On Windows this is one in-process ShellExecuteExW of the serialized URL
/// (Cargo.toml: `shellexecute-on-windows`), called here on the UI thread —
/// the STA thread with a message loop that API asks for. Only the origin is
/// logged on failure: a link's path and query can carry secrets.
fn open_in_os_browser(url: &Url) {
    if let Err(err) = open::that_detached(url.as_str()) {
        eprintln!(
            "[kaarne-shell] opening a link to {} in the OS browser failed: {err}",
            url.origin().ascii_serialization()
        );
    }
}

/// The
/// page asked (by navigating to new_window::OPEN_HTML_PATH, cancelled by
/// on_navigation) to open one local HTML file in the OS default browser. The
/// request is parsed here; the rest (a file-system look and an HTTP request to
/// the daemon) runs on its own thread so the UI thread never waits. The
/// window gets the answer as the event OPEN_HTML_EVENT {ok, reason}.
/// Logged: the refusal class only -- never the path or the token.
fn open_local_html(window: &WebviewWindow, url: &Url, server_url: &Url) {
    let request = match new_window::parse_open_html_request(url, server_url) {
        Ok(request) => request,
        Err(refusal) => return answer_open_html(window, Err(refusal)),
    };
    let (window, server_url) = (window.clone(), server_url.clone());
    std::thread::spawn(move || {
        let outcome = new_window::admit_open_html(&request, &server_url, new_window::ask_content_route)
            .and_then(|(canonical, file_url)| {
                // Step 6: the file is looked at once more right before the launch.
                if new_window::open_html_file(&request.path).as_ref() != Ok(&canonical) {
                    return Err(new_window::OpenHtmlRefusal::NotCanonical);
                }
                launch_in_default_browser(&file_url)
            });
        answer_open_html(&window, outcome);
    });
}

fn answer_open_html(window: &WebviewWindow, outcome: Result<(), new_window::OpenHtmlRefusal>) {
    if let Err(refusal) = outcome {
        eprintln!("{}", open_html_refusal_log_line(refusal));
    }
    let _ = window.eval(open_html_answer_js(outcome));
}

/// The one line the open-html path logs: the refusal class (a field-less
/// enum's name) and nothing from the request. Pinned by
/// tests::open_html_log_line_and_answer_carry_no_request_data.
fn open_html_refusal_log_line(refusal: new_window::OpenHtmlRefusal) -> String {
    format!("[kaarne-shell] open-html refused: {refusal:?}")
}

/// The window event web/ui/viewer.js listens for when it found the shell's mark.
const OPEN_HTML_EVENT: &str = "kaarne-shell-open-html";

/// The answer as a script: a fixed event name and a JSON detail made of a
/// bool and one of OpenHtmlRefusal::reason's fixed sentences. The event is
/// dispatched once.
fn open_html_answer_js(outcome: Result<(), new_window::OpenHtmlRefusal>) -> String {
    let detail = match outcome {
        Ok(()) => json!({ "ok": true }),
        Err(refusal) => json!({ "ok": false, "reason": refusal.reason() }),
    };
    format!(
        "window.dispatchEvent(new CustomEvent('{OPEN_HTML_EVENT}',{{detail:{detail}}}));"
    )
}

/// The OS default BROWSER, not the .html file association: the executable
/// registered for the http protocol (AssocQueryStringW, ASSOCF_IS_PROTOCOL,
/// ASSOCSTR_EXECUTABLE), which must be an existing absolute .exe. It gets one
/// argument, the file URL (one token: open_html_file_url), as a direct
/// CreateProcess (std::process::Command), no shell, no cmd.exe line.
#[cfg(windows)]
fn default_browser_exe() -> Option<PathBuf> {
    use windows_sys::Win32::UI::Shell::{AssocQueryStringW, ASSOCF_IS_PROTOCOL, ASSOCSTR_EXECUTABLE};
    let wide = |s: &str| s.encode_utf16().chain(std::iter::once(0)).collect::<Vec<u16>>();
    let (assoc, verb) = (wide("http"), wide("open"));
    let mut buf = vec![0u16; 1024];
    let mut len = buf.len() as u32;
    // SAFETY: both inputs are NUL-terminated UTF-16; `buf` holds `len` u16s and
    // the call writes at most that many (it reports E_POINTER otherwise).
    let hr = unsafe { AssocQueryStringW(ASSOCF_IS_PROTOCOL, ASSOCSTR_EXECUTABLE, assoc.as_ptr(), verb.as_ptr(), buf.as_mut_ptr(), &mut len) };
    if hr != 0 || len == 0 {
        return None;
    }
    let end = buf.iter().position(|&c| c == 0).unwrap_or(buf.len());
    let exe = PathBuf::from(String::from_utf16(&buf[..end]).ok()?);
    let is_exe = exe.extension().is_some_and(|e| e.eq_ignore_ascii_case("exe"));
    (exe.is_absolute() && is_exe && exe.is_file()).then_some(exe)
}

#[cfg(not(windows))]
fn default_browser_exe() -> Option<PathBuf> {
    None
}

fn launch_in_default_browser(file_url: &Url) -> Result<(), new_window::OpenHtmlRefusal> {
    let exe = default_browser_exe().ok_or(new_window::OpenHtmlRefusal::NoBrowser)?;
    std::process::Command::new(exe)
        .arg(file_url.as_str())
        .spawn()
        .map(drop)
        .map_err(|_| new_window::OpenHtmlRefusal::NoBrowser)
}

/// Runs on the UI thread (wry dispatches the handler after WebView2's
/// callback returns, wry-0.55.1 webview2/mod.rs), so the opener's
/// `url()` getter below is answered inline by tauri-runtime-wry's
/// send_user_message, not through a channel.
fn handle_new_window(
    ctx: &NewWindowCtx,
    opener_label: &str,
    reissues: &Mutex<new_window::Reissues>,
    target: Url,
    features: NewWindowFeatures,
) -> NewWindowResponse<Wry> {
    let opener = ctx.app.get_webview_window(opener_label);
    let opener_url = opener.as_ref().and_then(|w| w.url().ok());
    let (label, url, title, size, min_size) =
        match new_window::classify(&target, &ctx.server_url, opener_url.as_ref()) {
            new_window::NewWindowTarget::SessionPopout { session_id } => (
                format!("{}{session_id}", new_window::SESSION_POPOUT_PREFIX),
                target,
                "kaarne".to_owned(),
                (520.0, 900.0),
                (360.0, 480.0),
            ),
            new_window::NewWindowTarget::Route { url, label } => {
                (label, url, ctx.title.clone(), (1280.0, 840.0), (640.0, 480.0))
            }
            // An external http(s) link leaves the shell — the
            // OS browser gets it, the webview still gets no window.
            new_window::NewWindowTarget::OpenExternally { url } => {
                open_in_os_browser(&url);
                return NewWindowResponse::Deny;
            }
            new_window::NewWindowTarget::Deny => return NewWindowResponse::Deny,
        };
    // Same named-target semantics window.open() already gives a browser tab:
    // a second request for the SAME session (or the same route + scope)
    // refocuses the existing window instead of spawning a duplicate.
    if let Some(existing) = ctx.app.get_webview_window(&label) {
        let _ = existing.set_focus();
        return NewWindowResponse::Deny;
    }
    // A route window is created only from its own re-issue (new_window::
    // Reissues explains why): the gesture's request is denied and replayed in
    // the opener as a script window.open() of the scope-stamped URL, which
    // keeps the token (sessionStorage clone) and whose request URI — the one
    // WebView2 actually loads — already carries the scope.
    if label.starts_with(new_window::ROUTE_WINDOW_PREFIX) {
        let now = Instant::now();
        let replayed = reissues.lock().map(|mut r| r.take(url.as_str(), now)).unwrap_or(true);
        if !replayed {
            let (Some(opener), Ok(url_literal)) = (opener, serde_json::to_string(url.as_str())) else {
                return NewWindowResponse::Deny;
            };
            if let Ok(mut r) = reissues.lock() {
                r.mark(url.as_str(), now);
            }
            if let Err(err) = opener.eval(format!("window.open({url_literal})")) {
                eprintln!("[kaarne-shell] re-issuing a new-window request failed: {err}");
            }
            return NewWindowResponse::Deny;
        }
    }
    // Read position/size BEFORE `.window_features(features)` consumes
    // `features` by value (needed there for the Windows/macOS opener
    // environment plumbing) — `.position()`/`.size()` are cheap `&self`
    // getters returning plain Copy structs, so this doesn't fight that
    // move. Re-applying clamped values via the builder's own
    // `.position()`/`.inner_size()` afterward simply overwrites
    // whatever `.window_features()` set, same as calling it twice.
    let clamped_position = features.position().map(|p| {
        (
            p.x.clamp(MIN_POPUP_COORD, MAX_POPUP_COORD),
            p.y.clamp(MIN_POPUP_COORD, MAX_POPUP_COORD),
        )
    });
    let clamped_size = features.size().map(|s| {
        (
            s.width.clamp(MIN_POPUP_SIZE, MAX_POPUP_SIZE),
            s.height.clamp(MIN_POPUP_SIZE, MAX_POPUP_SIZE),
        )
    });
    // Layer C (absorbs): every window gets its own
    // guard script and its own once-per-launch `recovered` counter,
    // independent of "main" and of every other window — same isolation
    // sessionStorage already gives the JS side per window.
    let recovered = Arc::new(AtomicBool::new(false));
    let mut builder = WebviewWindowBuilder::new(&ctx.app, label.as_str(), WebviewUrl::External(url))
        .title(title)
        .inner_size(size.0, size.1)
        .min_inner_size(min_size.0, min_size.1)
        // Layer D: cloned per call,
        // not moved — `.menu()` takes its argument by value.
        .menu(ctx.menu.clone())
        .initialization_script(shell_guard_js())
        .initialization_script(MENU_BAR_KEY_JS)
        // Keep WebView2's own drop target so HTML5 drag/drop
        // reaches the page (see navigation_allowed for the file-drop guard).
        .disable_drag_drop_handler()
        .on_navigation(make_on_navigation_handler(
            ctx.app.clone(),
            label.clone(),
            ctx.server_url.clone(),
            recovered,
        ))
        // A link opened from this window is classified the same way.
        .on_new_window(new_window_handler(ctx.clone(), label.clone()))
        .window_features(features);
    if let Some((x, y)) = clamped_position {
        builder = builder.position(x, y);
    }
    if let Some((w, h)) = clamped_size {
        builder = builder.inner_size(w, h);
    }
    match builder.build() {
        Ok(window) => {
            // The ONLY restore path for this window — the
            // plugin's own automatic on-create restore is excluded for every
            // new-window label prefix (new_window::is_new_window_label, the
            // plugin filter in main()); that redundant automatic path was the
            // confirmed deadlock trigger, not this call.
            let _ = window.restore_state(WINDOW_STATE_FLAGS);
            apply_saved_bar_state(&ctx.app, &window);
            NewWindowResponse::Create { window }
        }
        Err(_) => NewWindowResponse::Deny,
    }
}

fn main() {
    // Layer E — see the block comment above
    // `launch_guard_response` for why this is resolved here rather than
    // inside `.setup()` below: `register_uri_scheme_protocol` only exists
    // on the `Builder`, before `.setup()` ever runs.
    let launch_guard_server_url = resolve_server_url();

    tauri::Builder::default()
        // Every page that finishes loading while the daemon is
        // down gets the down banner, so a window opened AFTER the death has one too.
        // Runs for every webview (the window-level hooks below run after it).
        .on_page_load(|webview, payload| {
            #[cfg(windows)]
            if payload.event() == tauri::webview::PageLoadEvent::Finished {
                daemon_watch::native::page_loaded(webview);
            }
            #[cfg(not(windows))]
            let _ = (webview, payload);
        })
        .register_uri_scheme_protocol(LAUNCH_GUARD_URI_SCHEME, move |_ctx, _request| {
            launch_guard_response(&launch_guard_server_url)
        })
        .plugin(
            tauri_plugin_window_state::Builder::default()
                .with_state_flags(WINDOW_STATE_FLAGS)
                // Confirmed via an attached-debugger stack
                // trace, then independently re-confirmed against the
                // vendored tauri-2.11.5 and tauri-plugin-window-state-2.4.1
                // sources: WindowManager::attach_window (manager/window.rs)
                // holds Mutex<PluginStore> for the ENTIRE plugin dispatch
                // while calling this plugin's own on_window_ready hook,
                // which calls restore_state() -> a synchronous Win32
                // SetWindowPos. That synchronously re-enters tao/tauri's
                // event dispatch on the same thread (WM_WINDOWPOSCHANGING
                // -> on_event_loop_event -> the SAME Mutex<PluginStore>,
                // app.rs), which self-deadlocks (std::sync::Mutex isn't
                // reentrant). Popup windows built via on_new_window below
                // hit this reliably; excluding them here removes the
                // plugin's redundant automatic restore entirely for that
                // label pattern — main.rs's own explicit
                // `popup.restore_state(...)` call right after `.build()`
                // (below) is still the one place that restores the
                // popup's remembered geometry.
                //
                // Trade-off, accepted deliberately: excluding a window
                // here also skips this plugin's own Moved/Resized/
                // CloseRequested listeners for it, so the shared window-
                // state cache no longer gets incrementally warmed while
                // the popup is open. That's fine for final-position
                // persistence (save_window_state at RunEvent::Exit reads
                // the window's LIVE position/size directly, not the
                // cache), but a popup that's maximized-then-unmaximized-
                // then-closed, or closed-and-reopened within the same app
                // run, may not perfectly recall a mid-session reposition.
                // Worth a permanent freeze, and "main" (also built via
                // WebviewWindowBuilder, not declared in tauri.conf.json —
                // see `"windows": []` there) is theoretically exposed to
                // the identical race; it just hasn't been reported. Left
                // untouched here since only the popup is a confirmed
                // case — flagged as a follow-up, not
                // silently fixed here too.
                .with_filter(|label| !new_window::is_new_window_label(label))
                .build(),
        )
        // A peeked menu bar goes away when its window loses focus.
        .on_window_event(|window, event| {
            if matches!(event, tauri::WindowEvent::Focused(false)) {
                if let Some(webview_window) = window.app_handle().get_webview_window(window.label()) {
                    apply_bar_action(window.app_handle(), &webview_window, menu_bar::BarAction::Unpeek);
                }
            }
        })
        .setup(|app| {
            let url: Url = resolve_server_url().parse()?;
            // The window title names WHICH server
            // this shell is glass for — two shells against two servers
            // must be tellable apart from the taskbar alone. Set here in
            // Rust because the remote page cannot retitle the window (zero
            // capability grants, deliberately).
            let title = match (url.host_str(), url.port()) {
                (Some(host), Some(port)) => format!("kaarne — {host}:{port} · {}", build_sha_short()),
                (Some(host), None) => format!("kaarne — {host} · {}", build_sha_short()),
                _ => format!("kaarne · {}", build_sha_short()),
            };
            let server_url = url.clone();
            let app_ = app.handle().clone();

            // Layer D — build the
            // shared 'View' menu and register its dispatch handler now,
            // before `app_` gets moved into the `on_new_window` closure
            // below. `popup_view_menu` is the clone that closure captures;
            // `view_menu` itself is applied to the main window further
            // down.
            let view_menu = build_view_menu(&app_)?;
            let popup_view_menu = view_menu.clone();
            app_.on_menu_event(make_on_menu_event_handler(server_url.clone()));

            // Layer B — probe before the window is shown.
            // `state_path` goes through app.path().app_data_dir() — the
            // Manager-provided resolution, not a hand-rolled dirs::
            // lookup — so it always lands in the exact same directory
            // tauri-plugin-window-state already writes its own file to,
            // even if the bundle identifier in tauri.conf.json ever
            // changes.
            let state_path = app.path().app_data_dir().ok().map(|dir| dir.join(STATE_FILE_NAME));
            let origin_key = url.origin().ascii_serialization();
            let existing_entry = state_path.as_deref().map(load_state).and_then(|state| {
                state.get("servers").and_then(|servers| servers.get(&origin_key)).cloned()
            });
            let probe_started = Instant::now();
            let probe_result = fetch_version(&url);
            let probe_elapsed = probe_started.elapsed();
            if cfg!(debug_assertions) {
                eprintln!("[kaarne-shell] GET {origin_key}/api/version took {probe_elapsed:?}");
            }
            // Layer E — checked by reference so
            // `probe_result` is still whole for `decide_launch` below;
            // `ProbeError::Unreachable` carries no data, so match ergonomics
            // let this borrow rather than move.
            let unreachable = matches!(&probe_result, Err(ProbeError::Unreachable));
            let decision = decide_launch(existing_entry.as_ref(), probe_result);
            let new_entry_to_persist = match &decision {
                LaunchDecision::ClearAndPersist(entry) => Some(entry.clone()),
                LaunchDecision::Normal => None,
            };
            // Built `.visible(false)` below and only shown once the
            // reload that follows the clear actually finishes loading
            // (on_page_load Finished) — a load that never finishes never
            // shows a stale-profile window, and leaves nothing persisted
            // so the next launch's probe retries the clear.
            let start_hidden = new_entry_to_persist.is_some();

            let main_recovered = Arc::new(AtomicBool::new(false));
            // Layer E — an unreachable server never gets
            // pointed at the real external URL at all: the built-in guard
            // page is the FIRST thing this window ever navigates to, so
            // WebView2's own grey connection-error page never has a chance
            // to render.
            let initial_webview_url = if unreachable {
                WebviewUrl::CustomProtocol(launch_guard_url())
            } else {
                WebviewUrl::External(url.clone())
            };
            let mut window_builder = WebviewWindowBuilder::new(app, "main", initial_webview_url)
                .title(title.clone())
                .inner_size(1280.0, 840.0)
                .min_inner_size(640.0, 480.0)
                // Layer D — the
                // same shared menu is applied to every orchestrator popup
                // below.
                .menu(view_menu)
                // Layer C — same script + handler pair is
                // wired onto every orchestrator popup in on_new_window
                // below, absorbing.
                .initialization_script(shell_guard_js())
                .initialization_script(MENU_BAR_KEY_JS)
                // Same as the popup builder above.
                .disable_drag_drop_handler()
                .on_navigation(make_on_navigation_handler(
                    app_.clone(),
                    "main".to_owned(),
                    server_url.clone(),
                    main_recovered,
                ))
                .on_new_window(new_window_handler(
                    NewWindowCtx {
                        app: app_.clone(),
                        server_url: server_url.clone(),
                        title: title.clone(),
                        menu: popup_view_menu,
                    },
                    "main".to_owned(),
                ));

            if start_hidden {
                window_builder = window_builder.visible(false);
            }

            if let Some(entry) = new_entry_to_persist {
                let state_path_for_load = state_path.clone();
                let origin_key_for_load = origin_key.clone();
                let persisted_once = Arc::new(AtomicBool::new(false));
                // Persisting here (not right after the clear below) means a
                // window that never finishes loading never overwrites the
                // previous record — the next launch's probe mismatches
                // again and retries the clear, same "failed load retries"
                // contract the task spec calls for.
                window_builder = window_builder.on_page_load(move |window, payload| {
                    if payload.event() != tauri::webview::PageLoadEvent::Finished {
                        return;
                    }
                    if !persisted_once.swap(true, Ordering::SeqCst) {
                        persist_server_state(state_path_for_load.as_deref(), &origin_key_for_load, &entry);
                    }
                    let _ = window.show();
                });
            }

            let window = window_builder.build()?;
            apply_saved_bar_state(&app_, &window);

            if start_hidden {
                // The sequence is clear THEN navigate, so the reload
                // that follows is guaranteed fresh rather than whatever
                // `.build()`'s own initial navigation had already started
                // pulling from the profile this is about to clear.
                // The caches only, so stored preferences survive
                // an update of the web files.
                clear_web_caches(&window);
                if let Err(err) = window.navigate(url.clone()) {
                    eprintln!("[kaarne-shell] navigate failed: {err}");
                }
            }
            // This window is also built manually in setup() (not declared
            // in tauri.conf.json), and the plugin's automatic on-create
            // restore does cover it: the automatic hook fires for any
            // WebviewWindowBuilder-built window, declared or not, and IS
            // what deadlocked the popup above. "main" is not excluded from
            // the plugin like the popup is — it hasn't been reported to
            // deadlock in practice and is left as-is, but it shares the same
            // theoretical exposure and is a candidate follow-up. This
            // explicit call is therefore a known-redundant (but harmless)
            // duplicate of the plugin's own automatic restore for "main" —
            // kept as-is, not removed, to avoid changing behavior.
            window.restore_state(WINDOW_STATE_FLAGS)?;
            // Watch the daemon this window shows; alert and
            // offer a start-only restart when it dies. Nothing restarts by itself.
            #[cfg(windows)]
            daemon_watch::native::spawn(
                app.handle().clone(),
                server_url.clone(),
                desktop_log_path(app.handle()),
                desktop_settings_path(app.handle()),
            );
            Ok(())
        })
        .run(tauri::generate_context!())
        .expect("failed to start the kaarne desktop shell");
}

#[cfg(test)]
mod tests {
    use super::*;

    fn probe_ok(version: &str, web: Option<&str>) -> Result<VersionResponse, ProbeError> {
        Ok(VersionResponse { version: version.to_owned(), web_fingerprint: web.map(str::to_owned) })
    }

    fn is_normal(decision: &LaunchDecision) -> bool {
        matches!(decision, LaunchDecision::Normal)
    }

    /// /api/version with only the new "version" key is read.
    #[test]
    fn the_version_probe_reads_the_new_key_alone() {
        let parsed = parse_version_body(r#"{"version":"1.2.3","web":{"fingerprint":"fp"}}"#);
        let response = parsed.ok().expect("the new key alone is a version");
        assert_eq!(response.version, "1.2.3");
        assert_eq!(response.web_fingerprint.as_deref(), Some("fp"));
    }

    /// The "version" key is the only one read: a body without it (or with a non-string value, or a body that is
    /// not JSON) is ProbeError::Other.
    #[test]
    fn the_version_probe_without_the_version_key_is_other() {
        assert!(matches!(parse_version_body(r#"{"web":{"fingerprint":"fp"}}"#), Err(ProbeError::Other)));
        assert!(matches!(parse_version_body(r#"{"version":7}"#), Err(ProbeError::Other)));
        assert!(matches!(parse_version_body("not json"), Err(ProbeError::Other)));
    }

    /// A persisted record matches by its "version" key and fingerprint; a change in either clears the profile and
    /// persists the new record under "version".
    #[test]
    fn a_persisted_record_matches_by_the_version_key() {
        let entry = json!({ "version": "1.2.3", "web": "fp" });
        assert!(is_normal(&decide_launch(Some(&entry), probe_ok("1.2.3", Some("fp")))));
        match decide_launch(Some(&entry), probe_ok("1.2.4", Some("fp"))) {
            LaunchDecision::ClearAndPersist(record) => {
                assert_eq!(record, json!({ "version": "1.2.4", "web": "fp" }));
            }
            LaunchDecision::Normal => panic!("a changed version must clear the profile"),
        }
        assert!(!is_normal(&decide_launch(Some(&entry), probe_ok("1.2.3", Some("other")))));
    }

    /// A record without a "version" key never matches a probe that answered one.
    #[test]
    fn a_persisted_record_without_the_version_key_does_not_match() {
        let entry = json!({ "web": "fp" });
        assert!(!is_normal(&decide_launch(Some(&entry), probe_ok("1.2.3", Some("fp")))));
    }

    /// The record the launcher writes carries the "version" key and the fingerprint, nothing else.
    #[test]
    fn the_record_the_launcher_writes_carries_the_version_key() {
        match decide_launch(None, probe_ok("1.2.3", None)) {
            LaunchDecision::ClearAndPersist(record) => {
                assert_eq!(record, json!({ "version": "1.2.3", "web": Value::Null }));
            }
            LaunchDecision::Normal => panic!("no record yet must persist one"),
        }
    }

    /// The installed-app config file is `kaarne-desktop.json` next to the executable and nothing else.
    #[test]
    fn the_config_file_is_kaarne_desktop_json() {
        let dir = std::env::temp_dir().join(format!("kaarne-desktop-test-config-{}", std::process::id()));
        let _ = fs::remove_dir_all(&dir);
        fs::create_dir_all(&dir).unwrap();
        assert_eq!(config_path_in(&dir), None, "no file");
        fs::write(dir.join("other-desktop.json"), r#"{"serverUrl":"http://old.lan:8779"}"#).unwrap();
        assert_eq!(config_path_in(&dir), None, "another name is not a config file");
        fs::write(dir.join("kaarne-desktop.json"), r#"{"serverUrl":"http://nas.lan:8779"}"#).unwrap();
        assert_eq!(config_path_in(&dir), Some(dir.join("kaarne-desktop.json")));
        let _ = fs::remove_dir_all(&dir);
    }

    /// The launcher's build stamp is read from KAARNE_BUILD_SHA only. build.rs cannot be run from a test, so
    /// its text is pinned: one read of the new name, the same name in rerun-if-env-changed, no other spelling.
    #[test]
    fn build_rs_reads_the_build_sha_from_kaarne_build_sha_only() {
        let build = include_str!("../build.rs").replace("\r\n", "\n");
        assert_eq!(build.matches("std::env::var(\"KAARNE_BUILD_SHA\")").count(), 1, "one read of the new name");
        assert_eq!(build.matches("cargo:rerun-if-env-changed=KAARNE_BUILD_SHA").count(), 1);
        assert_eq!(build.matches("cargo:rustc-env=KAARNE_BUILD_SHA=").count(), 1);
        assert_eq!(build.matches("_BUILD_SHA").count(), build.matches("KAARNE_BUILD_SHA").count(), "no other spelling in build.rs");
        assert!(!build.contains(".or_else("), "no fallback to a second variable");
    }

    // Layer E — this crate has no other tests (it's a thin
    // Tauri shell whose real behavior is normally verified by launching a
    // real WebView2 process, out of scope for an unattended run); this one is
    // cheap, has no window/process
    // dependency, and pins down the two things the whole design leans on:
    // the guard URL's exact shape (host must be literally `localhost` —
    // see the Layer E block comment above `LAUNCH_GUARD_URI_SCHEME` for
    // why) and that the rendered page actually carries the real server
    // address and a same-origin-correct Retry target.
    #[test]
    fn launch_guard_url_has_the_shape_the_windows_workaround_requires() {
        let url = launch_guard_url();
        assert_eq!(url.scheme(), LAUNCH_GUARD_URI_SCHEME);
        assert_eq!(url.host_str(), Some("localhost"));
        assert_eq!(url.path(), "/unreachable");
    }

    #[test]
    fn launch_guard_response_shows_the_server_url_and_an_absolute_retry_target() {
        let response = launch_guard_response("http://127.0.0.1:8779");
        assert_eq!(
            response.headers().get(http::header::CONTENT_TYPE).map(|v| v.to_str().unwrap()),
            Some("text/html; charset=utf-8")
        );
        let body = String::from_utf8(response.body().clone()).expect("html body is valid utf-8");
        assert!(body.contains("http://127.0.0.1:8779"));
        assert!(body.contains("action=\"http://127.0.0.1:8779/__kaarne-shell/retry\""));
    }

    // Pins the navigation policy that replaces tauri's
    // file-drop handling (see navigation_allowed).
    fn nav(url: &str) -> bool {
        navigation_allowed(&Url::parse(url).unwrap(), &Url::parse("http://127.0.0.1:8779").unwrap())
    }

    #[test]
    fn navigation_allows_the_daemon_origin_and_the_shells_own_pages() {
        assert!(nav("http://127.0.0.1:8779/"));
        assert!(nav("http://127.0.0.1:8779/index.html#/release"));
        assert!(nav("http://127.0.0.1:8779/__kaarne-shell/retry"));
        assert!(nav("kaarne-shell://localhost/unreachable"));
        assert!(nav("http://kaarne-shell.localhost/unreachable"));
        assert!(nav("https://kaarne-shell.localhost/unreachable"));
        assert!(nav("about:blank"));
    }

    // The down banner's buttons are same-origin
    // shell paths the handler takes (and never lets reach the dead server).
    #[test]
    fn the_down_banner_buttons_are_shell_paths_the_navigation_handler_takes() {
        let server = Url::parse("http://127.0.0.1:8779").unwrap();
        let html = daemon_tray::banner_html(
            &daemon_watch::Facts { pid: Some(1), exit_code: Some(7), last_heartbeat: None, detected_at: "t".into(), reason: "r".into() },
            8779,
            daemon_watch::Restartable::Yes,
            &server.origin().ascii_serialization(),
        );
        for action in [daemon_tray::BannerAction::Restart, daemon_tray::BannerAction::OpenLog] {
            let href = format!("http://127.0.0.1:8779{SHELL_GUARD_PATH_PREFIX}{}", action.path());
            assert!(html.contains(&format!("href=\"{href}\"")), "{html}");
            let url = Url::parse(&href).unwrap();
            assert!(navigation_allowed(&url, &server));
            let tail = shell_guard_action(url.path()).unwrap();
            assert_eq!(daemon_tray::BannerAction::from_path(tail), Some(action));
            assert!(menu_bar::parse_bridge_action(tail).is_none(), "no clash with the menu-bar bridge paths");
        }
        let code = include_str!("main.rs");
        assert!(code.contains("other if daemon_tray::BannerAction::from_path(other).is_some() => {"), "the handler routes them");
    }

    #[test]
    fn navigation_allows_a_blob_minted_by_the_daemon_origin() {
        assert!(nav("blob:http://127.0.0.1:8779/6b1f0c1e-3a52-4b8e-9c1d-2f7a8e5d4c31"));
    }

    #[test]
    fn navigation_denies_null_and_foreign_origin_blobs() {
        assert!(!nav("blob:null"));
        assert!(!nav("blob:null/6b1f0c1e-3a52-4b8e-9c1d-2f7a8e5d4c31"));
        assert!(!nav("blob:https://example.com/6b1f0c1e-3a52-4b8e-9c1d-2f7a8e5d4c31"));
        assert!(!nav("blob:http://127.0.0.1:9999/6b1f0c1e-3a52-4b8e-9c1d-2f7a8e5d4c31"));
        assert!(!nav("blob:https://127.0.0.1:8779/6b1f0c1e-3a52-4b8e-9c1d-2f7a8e5d4c31"));
        assert!(!nav("blob:file:///C:/x/6b1f0c1e"));
        assert!(!nav("blob:"));
    }

    #[test]
    fn navigation_denies_a_dropped_file_and_foreign_targets() {
        assert!(!nav("file:///C:/Users/x/plan.txt"));
        assert!(!nav("file://server/share/a.html"));
        assert!(!nav("https://example.com/"));
        assert!(!nav("http://127.0.0.1:9999/"));
        assert!(!nav("https://127.0.0.1:8779/"));
        assert!(!nav("data:text/html,hi"));
        assert!(!nav("about:srcdoc"));
        assert!(!nav("javascript:alert(1)"));
    }

    // The kinds mask, the fallback decision, the one
    // full clear's wording, the call sites and the guard's latch. None needs a
    // window: the WebView2 calls themselves are covered by a hand run.

    /// Every COREWEBVIEW2_BROWSING_DATA_KINDS value that is not a cache kind.
    const NOT_CACHE_KINDS: [(&str, i32); 13] = [
        ("FILE_SYSTEMS", 1),
        ("INDEXED_DB", 2),
        ("LOCAL_STORAGE", 4),
        ("WEB_SQL", 8),
        ("ALL_DOM_STORAGE", 32),
        ("COOKIES", 64),
        ("ALL_SITE", 128),
        ("DOWNLOAD_HISTORY", 512),
        ("GENERAL_AUTOFILL", 1024),
        ("PASSWORD_AUTOSAVE", 2048),
        ("BROWSING_HISTORY", 4096),
        ("SETTINGS", 8192),
        ("ALL_PROFILE", 16384),
    ];

    #[test]
    fn web_cache_kinds_hold_the_three_cache_kinds_and_no_storage_kind() {
        assert_eq!(WEB_CACHE_KINDS, 0x8110, "disk cache 256 | cache storage 16 | service workers 32768");
        assert_eq!(WEB_CACHE_KINDS, 256 | 16 | 32768);
        for (name, bit) in NOT_CACHE_KINDS {
            assert_eq!(WEB_CACHE_KINDS & bit, 0, "{name} must not be in the cache clear");
        }
    }

    #[cfg(windows)]
    #[test]
    fn web_cache_kinds_are_the_webview2_constants() {
        use webview2_com::Microsoft::Web::WebView2::Win32 as wv2;
        assert_eq!(
            WEB_CACHE_KINDS,
            (wv2::COREWEBVIEW2_BROWSING_DATA_KINDS_DISK_CACHE
                | wv2::COREWEBVIEW2_BROWSING_DATA_KINDS_CACHE_STORAGE
                | wv2::COREWEBVIEW2_BROWSING_DATA_KINDS_SERVICE_WORKERS)
                .0
        );
        let named = [
            wv2::COREWEBVIEW2_BROWSING_DATA_KINDS_FILE_SYSTEMS,
            wv2::COREWEBVIEW2_BROWSING_DATA_KINDS_INDEXED_DB,
            wv2::COREWEBVIEW2_BROWSING_DATA_KINDS_LOCAL_STORAGE,
            wv2::COREWEBVIEW2_BROWSING_DATA_KINDS_WEB_SQL,
            wv2::COREWEBVIEW2_BROWSING_DATA_KINDS_ALL_DOM_STORAGE,
            wv2::COREWEBVIEW2_BROWSING_DATA_KINDS_COOKIES,
            wv2::COREWEBVIEW2_BROWSING_DATA_KINDS_ALL_SITE,
            wv2::COREWEBVIEW2_BROWSING_DATA_KINDS_DOWNLOAD_HISTORY,
            wv2::COREWEBVIEW2_BROWSING_DATA_KINDS_GENERAL_AUTOFILL,
            wv2::COREWEBVIEW2_BROWSING_DATA_KINDS_PASSWORD_AUTOSAVE,
            wv2::COREWEBVIEW2_BROWSING_DATA_KINDS_BROWSING_HISTORY,
            wv2::COREWEBVIEW2_BROWSING_DATA_KINDS_SETTINGS,
            wv2::COREWEBVIEW2_BROWSING_DATA_KINDS_ALL_PROFILE,
        ];
        for ((name, bit), kind) in NOT_CACHE_KINDS.into_iter().zip(named) {
            assert_eq!(bit, kind.0, "{name}: the table above and webview2-com disagree");
            assert_eq!(WEB_CACHE_KINDS & kind.0, 0, "{name} must not be in the cache clear");
        }
    }

    #[test]
    fn an_accepted_cache_clear_asks_for_the_cache_kinds_and_never_runs_the_full_clear() {
        let mut asked = None;
        let mut full_runs = 0;
        let outcome = clear_caches_or_fall_back(
            |kinds| {
                asked = Some(kinds);
                Ok(())
            },
            || {
                full_runs += 1;
                Ok(())
            },
        );
        assert_eq!(outcome, CacheClear::CachesOnly);
        assert_eq!(asked, Some(WEB_CACHE_KINDS));
        assert_eq!(full_runs, 0, "stored preferences must survive: no full clear");
    }

    #[test]
    fn a_refused_cache_clear_falls_back_to_the_full_clear_once() {
        let mut full_runs = 0;
        let outcome = clear_caches_or_fall_back(
            |_| Err("E_INVALIDARG".to_owned()),
            || {
                full_runs += 1;
                Ok(())
            },
        );
        assert_eq!(outcome, CacheClear::FullFallback { why: "E_INVALIDARG".to_owned() });
        assert_eq!(full_runs, 1);
    }

    #[test]
    fn two_refused_clears_are_reported_as_nothing_cleared() {
        let outcome = clear_caches_or_fall_back(|_| Err("no profile".to_owned()), || Err("still no profile".to_owned()));
        assert_eq!(
            outcome,
            CacheClear::Failed { selective: "no profile".to_owned(), full: "still no profile".to_owned() }
        );
    }

    #[test]
    fn the_clear_log_line_says_which_clear_ran() {
        let kept = CacheClear::CachesOnly.log_line("main");
        assert!(kept.contains("caches only") && kept.contains("kinds=0x8110") && kept.contains("stored preferences kept"), "{kept}");
        assert!(!kept.contains("FULL"), "{kept}");
        let fallback = CacheClear::FullFallback { why: "E_INVALIDARG".to_owned() }.log_line("main");
        assert!(fallback.contains("FULL clear") && fallback.contains("stored preferences reset"), "{fallback}");
        assert!(fallback.contains("E_INVALIDARG"), "{fallback}");
        let failed = CacheClear::Failed { selective: "a".to_owned(), full: "b".to_owned() }.log_line("popup-1");
        assert!(failed.contains("NOTHING cleared") && failed.contains("popup-1"), "{failed}");
    }

    #[test]
    fn the_failure_page_link_says_its_full_clear_resets_saved_preferences() {
        let html = shell_failure_html(&Url::parse("http://127.0.0.1:8779").unwrap());
        assert!(html.contains("href=\"http://127.0.0.1:8779/__kaarne-shell/reload\">Reload</a>"), "{html}");
        assert!(
            html.contains(
                "href=\"http://127.0.0.1:8779/__kaarne-shell/hard-reload\">Clear all data and reload (also resets saved preferences)</a>"
            ),
            "{html}"
        );
    }

    /// The shell's code without its tests and comment lines.
    fn shell_code() -> String {
        let source = include_str!("main.rs");
        let code = source.split("#[cfg(test)]").next().unwrap();
        code.lines().filter(|line| !line.trim_start().starts_with("//")).collect::<Vec<_>>().join("\n")
    }

    #[test]
    fn only_the_failure_page_link_still_clears_everything() {
        let code = shell_code();
        // The launch clear, the stale recovery and the menu's Hard reload.
        assert_eq!(code.matches("clear_web_caches(&window);").count(), 1, "the version-aware launch");
        assert_eq!(code.matches("&server_url, ClearScope::WebCaches)").count(), 2, "stale recovery + Hard reload");
        assert!(code.contains("clear_and_navigate(&window, &server_url, ClearScope::WebCaches);\n                }\n            }"));
        assert!(code.contains("\"hard-reload\" => clear_and_navigate(&window, &server_url, ClearScope::WebCaches),\n            \"devtools\""));
        // The one full clear: the failure page's link, in on_navigation.
        assert_eq!(code.matches("&server_url, ClearScope::Everything)").count(), 1);
        assert!(code.contains("\"hard-reload\" => clear_and_navigate(&window, &server_url, ClearScope::Everything),\n            \"reload\""));
        // clear_all_browsing_data() itself: that arm, and the stand-in for a
        // platform without WebView2.
        assert_eq!(code.matches(".clear_all_browsing_data()").count(), 2);
    }

    #[test]
    fn the_stale_guard_reports_once_per_document_and_keeps_no_flag_in_storage() {
        assert!(!SHELL_GUARD_JS.contains("sessionStorage") && !SHELL_GUARD_JS.contains("localStorage"));
        assert!(SHELL_GUARD_JS.contains("var reported = false;"));
        assert!(SHELL_GUARD_JS.contains("if (reported) {\n      return;\n    }\n    reported = true;"));
        assert_eq!(SHELL_GUARD_JS.matches("/__kaarne-shell/stale").count(), 1);
    }

    // The shell's wire names: the pseudo-path prefix, the open-html event and path, the launch-guard
    // scheme. Every page and script the shell writes for itself uses this prefix, because the same
    // process reads it.
    #[test]
    fn the_shell_wire_names_are_exactly_these() {
        assert_eq!(SHELL_GUARD_PATH_PREFIX, "/__kaarne-shell/");
        assert_eq!(OPEN_HTML_EVENT, "kaarne-shell-open-html");
        assert_eq!(LAUNCH_GUARD_URI_SCHEME, "kaarne-shell");
        assert_eq!(launch_guard_url().as_str(), "kaarne-shell://localhost/unreachable");
        assert_eq!(new_window::OPEN_HTML_PATH, format!("{SHELL_GUARD_PATH_PREFIX}{}", new_window::OPEN_HTML_ACTION));
    }

    #[test]
    fn the_shells_own_pages_and_scripts_write_the_shell_prefix() {
        let server = Url::parse("http://127.0.0.1:8779").unwrap();
        let launch_guard = String::from_utf8(launch_guard_response("http://127.0.0.1:8779").body().clone()).unwrap();
        let banner = daemon_tray::banner_html(
            &daemon_watch::Facts { pid: Some(1), exit_code: Some(7), last_heartbeat: None, detected_at: "t".into(), reason: "r".into() },
            8779,
            daemon_watch::Restartable::Yes,
            &server.origin().ascii_serialization(),
        );
        let written = [
            ("SHELL_GUARD_JS", SHELL_GUARD_JS.to_owned()),
            ("MENU_BAR_KEY_JS", MENU_BAR_KEY_JS.to_owned()),
            ("the failure page", shell_failure_html(&server)),
            ("the launch guard page", launch_guard),
            ("the down banner", banner),
        ];
        for (what, text) in written {
            assert!(text.contains(SHELL_GUARD_PATH_PREFIX), "{what}: {text}");
        }
        assert!(MENU_BAR_KEY_JS.contains("location.assign(location.origin + '/__kaarne-shell/menu-bar/' + action);"));
    }

    /// The text of `code` from `from` (which must occur once) up to the first `to` after it.
    fn region_of<'a>(code: &'a str, from: &str, to: &str) -> &'a str {
        assert_eq!(code.matches(from).count(), 1, "{from}");
        let start = code.find(from).unwrap();
        let len = code[start..].find(to).unwrap_or_else(|| panic!("{to}"));
        &code[start..start + len]
    }

    // Every action on_navigation dispatches is read under the shell prefix by the one reader, and is
    // then cancelled; a path that only looks like the prefix is not the shell's (it goes on to the
    // daemon, as before).
    #[test]
    fn every_shell_action_is_read_under_the_shell_prefix() {
        let server = Url::parse("http://127.0.0.1:8779").unwrap();
        let mut actions = vec!["stale", "hard-reload", "reload", "retry", new_window::OPEN_HTML_ACTION, "menu-bar/peek", "menu-bar/unpeek"];
        actions.extend([daemon_tray::BannerAction::Restart, daemon_tray::BannerAction::OpenLog].map(|a| a.path()));
        for action in &actions {
            let url = Url::parse(&format!("http://127.0.0.1:8779{SHELL_GUARD_PATH_PREFIX}{action}")).unwrap();
            assert!(navigation_allowed(&url, &server), "{url}");
            assert_eq!(shell_guard_action(url.path()), Some(*action), "{url}");
        }
        // Each of them is an arm of on_navigation's match, or a parser that arm calls.
        let code = shell_code();
        let handler = region_of(&code, "fn make_on_navigation_handler(", "\n}\n");
        for arm in [
            "\"stale\" => {",
            "\"hard-reload\" => clear_and_navigate(&window, &server_url, ClearScope::Everything),",
            "\"reload\" => {",
            "\"retry\" => {",
            "other if daemon_tray::BannerAction::from_path(other).is_some() => {",
            "new_window::OPEN_HTML_ACTION => open_local_html(&window, url, &server_url),",
            "if let Some(bar_action) = menu_bar::parse_bridge_action(other) {",
        ] {
            assert_eq!(handler.matches(arm).count(), 1, "{arm}");
        }
        assert!(menu_bar::parse_bridge_action("menu-bar/peek").is_some() && menu_bar::parse_bridge_action("menu-bar/unpeek").is_some());
        // An action the reader returns is cancelled: the handler's one `return true` is the reader's
        // else arm, and its last word is `false`.
        assert_eq!(handler.matches("return true;").count(), 1, "{handler}");
        assert!(handler.contains("let Some(action) = shell_guard_action(url.path()) else {\n            return true;\n        };"));
        assert!(handler.ends_with("        }\n        false\n    }"), "{handler}");
        // Near misses are not the shell's.
        let bare = SHELL_GUARD_PATH_PREFIX.trim_end_matches('/');
        for path in [
            "/".to_owned(),
            "/index.html".to_owned(),
            "/api/version".to_owned(),
            bare.to_owned(),
            format!("{bare}x/stale"),
            format!("/x{SHELL_GUARD_PATH_PREFIX}stale"),
            SHELL_GUARD_PATH_PREFIX.to_ascii_uppercase() + "stale",
            SHELL_GUARD_PATH_PREFIX.trim_start_matches('/').to_owned() + "stale",
        ] {
            assert_eq!(shell_guard_action(&path), None, "{path}");
        }
        // The prefix is stripped once: a doubled prefix leaves the second one.
        let nested = format!("{SHELL_GUARD_PATH_PREFIX}{}", &SHELL_GUARD_PATH_PREFIX[1..]);
        assert_eq!(shell_guard_action(&format!("{nested}stale")), Some(&format!("{}stale", &SHELL_GUARD_PATH_PREFIX[1..])[..]));
    }

    /// Every shell source file (desktop/src-tauri/src/*.rs, read at test time so a new file is
    /// covered too), without its tests and comment lines: (file name, code).
    fn shell_sources() -> Vec<(String, String)> {
        let dir = std::path::Path::new(env!("CARGO_MANIFEST_DIR")).join("src");
        let mut sources = Vec::new();
        for entry in fs::read_dir(&dir).expect("the shell's src folder") {
            let path = entry.expect("a src entry").path();
            if path.extension().and_then(|e| e.to_str()) != Some("rs") {
                continue;
            }
            let source = fs::read_to_string(&path).expect("a readable source file");
            let code = source.split("#[cfg(test)]").next().unwrap();
            let code = code.lines().filter(|line| !line.trim_start().starts_with("//")).collect::<Vec<_>>().join("\n");
            sources.push((path.file_name().unwrap().to_string_lossy().into_owned(), code));
        }
        assert!(sources.iter().any(|(name, _)| name == "main.rs"), "read the shell's own sources");
        sources
    }

    // On Windows Tauri adds every initialization script to every frame
    // (tauri 2.11.5 webview_window.rs: "Windows: scripts are always added to subframes"), so the
    // stale guard ran inside the Interactive frame of the content viewer and, after 4 s or on a
    // failed <script>, sent that frame to kaarned's /__kaarne-shell/stale (an empty 404). Rule: every
    // initialization script is a run of IIFEs, and each IIFE's first statement returns in a
    // subframe. A new script must be added to `known` below, and so to this check.
    const TOP_DOCUMENT_ONLY: &str = "(function () {\n  if (window.top !== window) {\n    return;\n  }\n";

    #[test]
    fn every_initialization_script_returns_at_once_in_a_subframe() {
        let mut registered = Vec::new();
        for (name, code) in shell_sources() {
            for piece in code.split("initialization_script").skip(1) {
                let call = piece.lines().next().unwrap().trim();
                registered.push(format!("{name}: initialization_script{call}"));
            }
        }
        registered.sort();
        assert_eq!(
            registered,
            [
                "main.rs: initialization_script(MENU_BAR_KEY_JS)",
                "main.rs: initialization_script(MENU_BAR_KEY_JS)",
                "main.rs: initialization_script(shell_guard_js())",
                "main.rs: initialization_script(shell_guard_js())",
            ],
            "the main window and the popups, two scripts each"
        );
        let known = [("shell_guard_js()", shell_guard_js()), ("MENU_BAR_KEY_JS", MENU_BAR_KEY_JS.to_owned())];
        for (what, script) in known {
            let mut rest = script.as_str();
            let mut blocks = 0;
            while !rest.is_empty() {
                assert!(rest.starts_with(TOP_DOCUMENT_ONLY), "{what}: block {blocks} does not start with the subframe return:\n{rest}");
                let end = rest.find("\n})();").unwrap_or_else(|| panic!("{what}: block {blocks} is not an IIFE")) + "\n})();".len();
                rest = &rest[end..];
                blocks += 1;
            }
            assert!(blocks >= 1, "{what}");
        }
        // The guard's own work, and the marks the viewer reads, sit behind that return: both marks
        // are in the first block, after it.
        let js = shell_guard_js();
        let first_block = &js[..js.find("\n})();").unwrap()];
        let after_return = first_block.strip_prefix(TOP_DOCUMENT_ONLY).unwrap();
        assert_eq!(
            format!("{after_return}\n"),
            format!("  window.__kaarneShellBuild='{BUILD_SHA}';\n  window.__kaarneShellOpenHtml=1;\n"),
            "{js}"
        );
        assert!(SHELL_GUARD_JS.starts_with(TOP_DOCUMENT_ONLY));
    }

    // A pin, not a behaviour change: a frame of the dashboard (the content
    // viewer's Interactive frame) reaches the shell by nothing. wry puts window.ipc /
    // chrome.webview into every frame, but the shell registers no frame-level handler and no IPC
    // command, and a shell action is read only from a MAIN-frame navigation (on_navigation =
    // NavigationStarting of the top document); a frame's /__kaarne-shell/* goes to kaarned, which
    // has no such route (tests/content_routes_test.cpp pins that side). Adding any of the names
    // below opens the frame onto the shell's actions (hard-reload, restart, open-html): it needs a
    // plan, not a quiet edit.
    #[test]
    fn no_frame_reaches_the_shell_except_by_a_main_frame_navigation() {
        let needles = [
            "FrameCreated", "CoreWebView2Frame", "WebMessageReceived", "PostWebMessage", "add_WebMessage",
            "ipc_handler", "invoke_handler", "generate_handler", "tauri::command", "on_web_message",
            "for_all_frames", "AddScriptToExecuteOnDocumentCreated", "register_asynchronous_uri_scheme_protocol",
        ];
        let mut prefix_reads = 0;
        let mut reader_uses = 0;
        let mut navigation_hooks = 0;
        for (name, code) in shell_sources() {
            for needle in needles {
                assert_eq!(code.matches(needle).count(), 0, "{name}: {needle}");
            }
            prefix_reads += code.matches("strip_prefix(SHELL_GUARD_PATH_PREFIX)").count();
            reader_uses += code.matches("shell_guard_action(").count();
            navigation_hooks += code.matches(".on_navigation(make_on_navigation_handler(").count();
            if name != "main.rs" {
                assert_eq!(code.matches("SHELL_GUARD_PATH_PREFIX").count(), 0, "{name}");
            }
        }
        // Restated on purpose: ONE reader function knows the prefix, and it is called at one site, in
        // make_on_navigation_handler.
        assert_eq!(prefix_reads, 1, "the prefix is stripped in shell_guard_action only");
        assert_eq!(reader_uses, 2, "shell_guard_action: its definition and the one read");
        assert_eq!(navigation_hooks, 2, "the main window and the popups");
        let main = shell_sources().into_iter().find(|(name, _)| name == "main.rs").unwrap().1;
        assert_eq!(
            region_of(&main, "fn shell_guard_action(", "\n}\n"),
            "fn shell_guard_action(path: &str) -> Option<&str> {\n    path.strip_prefix(SHELL_GUARD_PATH_PREFIX)"
        );
        let handler = region_of(&main, "fn make_on_navigation_handler(", "\n}\n");
        assert_eq!(handler.matches("shell_guard_action(url.path())").count(), 1, "the one read site");
        assert_eq!(main.matches("SHELL_GUARD_PATH_PREFIX").count(), 2, "the prefix: its definition and the one read");
        assert_eq!(main.matches("register_uri_scheme_protocol(").count(), 1, "the launch guard page only");
        assert!(main.contains("register_uri_scheme_protocol(LAUNCH_GUARD_URI_SCHEME, move |_ctx, _request| {\n            launch_guard_response(&launch_guard_server_url)\n        })"));
    }

    #[test]
    fn launch_guard_response_falls_back_to_raw_text_for_an_unparseable_server_url() {
        // Defensive path only — resolve_server_url()'s own callers already
        // require it to parse as a Url before anything reaches this far in
        // practice, but the fallback (display the raw string as-is rather
        // than panic) must not itself break rendering.
        let response = launch_guard_response("not a url");
        let body = String::from_utf8(response.body().clone()).expect("html body is valid utf-8");
        assert!(body.contains("not a url"));
    }

    // The mark the page reads (web/ui/viewer.js shellCanOpenHtml),
    // on every window, before the guard; the answer is a fixed event with fixed text.
    // One mark (web/ui/viewer.js SHELL_NAMES) and one event, each once.
    #[test]
    fn open_html_mark_and_answer_are_what_the_viewer_reads() {
        let js = shell_guard_js();
        assert_eq!(js.matches("window.__kaarneShellOpenHtml=1;").count(), 1);
        assert_eq!(js.matches("ShellOpenHtml=1;").count(), 1, "the one mark, nothing else");
        assert_eq!(js.matches("ShellBuild=").count(), 1, "the one build mark");
        assert!(js.ends_with(SHELL_GUARD_JS));
        let ok = |event: &str| format!("window.dispatchEvent(new CustomEvent('{event}',{{detail:{{\"ok\":true}}}}));");
        assert_eq!(open_html_answer_js(Ok(())), ok("kaarne-shell-open-html"));
        let refused = |event: &str| {
            format!("window.dispatchEvent(new CustomEvent('{event}',{{detail:{{\"ok\":false,\"reason\":\"not an .html or .htm file\"}}}}));")
        };
        assert_eq!(
            open_html_answer_js(Err(new_window::OpenHtmlRefusal::NotHtml)),
            refused("kaarne-shell-open-html")
        );
        for outcome in [Ok(()), Err(new_window::OpenHtmlRefusal::NotServed)] {
            let answer = open_html_answer_js(outcome);
            assert_eq!(answer.matches("window.dispatchEvent(").count(), 1, "{answer}");
            assert_eq!(answer.matches(&format!("new CustomEvent('{OPEN_HTML_EVENT}',")).count(), 1, "{answer}");
        }
        // The bridge sits behind the unchanged navigation gate: the pseudo-path is the
        // daemon's own origin; a file: URL stays refused there.
        let server = Url::parse("http://127.0.0.1:8779").unwrap();
        let url = Url::parse(&format!("http://127.0.0.1:8779{}?path=D%3A%2Fa.html&token=t", new_window::OPEN_HTML_PATH)).unwrap();
        assert!(navigation_allowed(&url, &server), "{url}");
        assert_eq!(shell_guard_action(url.path()), Some(new_window::OPEN_HTML_ACTION), "{url}");
        assert!(!navigation_allowed(&Url::parse("file:///D:/a.html").unwrap(), &server));
        // on_navigation routes exactly this action, and the launch is the browser executable
        // with one argument -- never open::that on a file.
        let source = open_html_source(include_str!("main.rs"));
        let code = source.split("#[cfg(test)]").next().unwrap();
        assert!(code.contains("new_window::OPEN_HTML_ACTION => open_local_html(&window, url, &server_url),"));
        let launch = "std::process::Command::new(exe)\n        .arg(file_url.as_str())\n        .spawn()";
        assert!(code.contains(launch));
        // The same pin on both checkouts: LF and CRLF read the same through open_html_source.
        let crlf = code.replace('\n', "\r\n");
        assert!(!crlf.contains(launch), "the raw CRLF text does not match a multi-line literal");
        assert!(open_html_source(&crlf).contains(launch));
        assert_eq!(code.matches("open::that").count(), 1, "the one open::that_detached stays the http(s) link-out");
    }

    // The http handler lookup (nothing is launched). A machine with no
    // default browser answers None, and the request is then refused (NoBrowser).
    #[test]
    fn open_html_default_browser_is_an_existing_absolute_exe_or_none() {
        match default_browser_exe() {
            Some(exe) => {
                assert!(exe.is_absolute() && exe.is_file(), "{}", exe.display());
                assert!(exe.extension().is_some_and(|e| e.eq_ignore_ascii_case("exe")), "{}", exe.display());
                eprintln!("open_html: default browser here is {}", exe.display());
            }
            None => eprintln!("open_html: no default browser registered here"),
        }
    }

    /// Source text as the open-html pins read it: LF only. include_str! returns the file as it is
    /// checked out, and a core.autocrlf=true checkout holds CRLF (git ls-files --eol: i/lf w/crlf).
    /// A string literal in this file is LF on every checkout, because rustc normalises it.
    fn open_html_source(raw: &str) -> String {
        raw.replace("\r\n", "\n")
    }

    // Nothing the open-html path logs, panics with or answers the
    // page carries request data (no path, no token, no query).
    #[test]
    fn open_html_log_line_and_answer_carry_no_request_data() {
        use new_window::OpenHtmlRefusal::{self, *};
        const MARK: &str = "Mk7SecretDir";
        const TOKEN: &str = "tok-Mk7SecretToken";
        const PREFIX: &str = "[kaarne-shell] open-html refused: ";

        // 1. Every class. The match has no wildcard: a new variant, or one that gains a field (a path,
        //    a URL, an io::Error), does not compile until this test says what its line is. The line is
        //    exactly PREFIX + the variant's bare name; the page gets only the fixed reason sentence.
        let all = [
            NotTheRequest, NoCredential, ServerNotLocal, Encoded, NotAbsoluteDrivePath, NetworkPath, DotSegment,
            BadCharacter, TrailingDotOrSpace, DeviceName, NotHtml, Missing, NotARegularFile, NotCanonical, NotServed,
            ContentRouteUnreachable, NoBrowser,
        ];
        for r in all {
            match r {
                NotTheRequest | NoCredential | ServerNotLocal | Encoded | NotAbsoluteDrivePath | NetworkPath
                | DotSegment | BadCharacter | TrailingDotOrSpace | DeviceName | NotHtml | Missing | NotARegularFile
                | NotCanonical | NotServed | ContentRouteUnreachable | NoBrowser => {}
            }
            let line = open_html_refusal_log_line(r);
            let name = line.strip_prefix(PREFIX).unwrap_or_else(|| panic!("{line}"));
            assert!(!name.is_empty() && name.chars().all(|c| c.is_ascii_alphanumeric()), "{line}");
            assert_eq!(name, format!("{r:?}"));
            let detail = json!({ "ok": false, "reason": r.reason() });
            assert_eq!(
                open_html_answer_js(Err(r)),
                format!(
                    "window.dispatchEvent(new CustomEvent('{OPEN_HTML_EVENT}',{{detail:{detail}}}));"
                )
            );
        }

        // 2. Behaviour: requests whose path and token carry markers run through the shell's real rule.
        //    The real ask_content_route is used against a 404 stand-in and a closed port, whose ureq
        //    errors hold the request URL. Neither the log line nor the answer may carry a marker.
        let scratch = std::env::temp_dir().join(format!("kaarne-t4d-{MARK}-{}", std::process::id()));
        std::fs::create_dir_all(scratch.join("dir.html")).unwrap();
        std::fs::write(scratch.join("page.html"), "<p>x</p>").unwrap();
        let canonical = std::fs::canonicalize(&scratch).unwrap();
        let dir = canonical.to_str().unwrap().trim_start_matches(r"\\?\").replace('\\', "/");
        let page = format!("{dir}/page.html");
        let local = Url::parse("http://127.0.0.1:8779").unwrap();
        let remote = Url::parse("http://192.168.1.5:8779").unwrap();
        let closed = {
            let free = std::net::TcpListener::bind("127.0.0.1:0").unwrap();
            Url::parse(&format!("http://127.0.0.1:{}", free.local_addr().unwrap().port())).unwrap()
        };
        let not_found = {
            use std::io::{Read, Write};
            let listener = std::net::TcpListener::bind("127.0.0.1:0").unwrap();
            let url = Url::parse(&format!("http://127.0.0.1:{}", listener.local_addr().unwrap().port())).unwrap();
            std::thread::spawn(move || {
                if let Ok((mut conn, _)) = listener.accept() {
                    let (mut head, mut chunk) = (Vec::new(), [0u8; 1024]);
                    while !head.windows(4).any(|w| w == b"\r\n\r\n") {
                        match conn.read(&mut chunk) {
                            Ok(0) | Err(_) => break,
                            Ok(n) => head.extend_from_slice(&chunk[..n]),
                        }
                    }
                    let _ = conn.write_all(b"HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
                }
            });
            url
        };
        let request = |server: &Url, path: &str, token: &str| {
            let mut url = server.join(new_window::OPEN_HTML_PATH).unwrap();
            url.query_pairs_mut().append_pair("path", path).append_pair("token", token);
            url
        };
        let mut extra_key = request(&local, &page, TOKEN);
        extra_key.query_pairs_mut().append_pair(MARK, TOKEN);
        let m = |p: &str| p.replace("{M}", MARK);
        let cases: Vec<(Url, &Url, OpenHtmlRefusal)> = vec![
            (extra_key, &local, NotTheRequest),
            (request(&local, &page, &format!("{TOKEN} {MARK}")), &local, NoCredential),
            (request(&remote, &page, TOKEN), &remote, ServerNotLocal),
            (request(&local, &m("D:/{M}/a%2ehtml"), TOKEN), &local, Encoded),
            (request(&local, &m("{M}/a.html"), TOKEN), &local, NotAbsoluteDrivePath),
            (request(&local, &m("//{M}/share/a.html"), TOKEN), &local, NetworkPath),
            (request(&local, &m("D:/{M}/../a.html"), TOKEN), &local, DotSegment),
            (request(&local, &m("D:/{M}/a.html::$DATA"), TOKEN), &local, BadCharacter),
            (request(&local, &m("D:/{M}/a.html."), TOKEN), &local, TrailingDotOrSpace),
            (request(&local, &m("D:/{M}/NUL.html"), TOKEN), &local, DeviceName),
            (request(&local, &m("D:/{M}/a.html.exe"), TOKEN), &local, NotHtml),
            (request(&local, &format!("{dir}/missing.html"), TOKEN), &local, Missing),
            (request(&local, &format!("{dir}/dir.html"), TOKEN), &local, NotARegularFile),
            (request(&not_found, &page, TOKEN), &not_found, NotServed),
            (request(&closed, &page, TOKEN), &closed, ContentRouteUnreachable),
        ];
        for (url, server, want) in &cases {
            let outcome = new_window::parse_open_html_request(url, server)
                .and_then(|req| new_window::admit_open_html(&req, server, new_window::ask_content_route))
                .map(drop);
            assert_eq!(outcome, Err(*want), "{want:?}");
            let line = open_html_refusal_log_line(outcome.unwrap_err());
            let answer = open_html_answer_js(outcome);
            for needle in [MARK, TOKEN, "Mk7", dir.as_str(), "page.html", "path=", "token="] {
                assert!(!line.contains(needle) && !answer.contains(needle), "{want:?} leaks {needle:?}: {line} / {answer}");
            }
        }
        assert_eq!(cases.len(), all.len() - 2, "every class but NotCanonical and NoBrowser is driven above");
        let _ = std::fs::remove_dir_all(&scratch);

        // 3. Nothing else on the open-html path reaches a log, a file, a console or the page. This is a
        //    source pin on the code text, with comments and string/char literals removed. It reads through
        //    open_html_source, so it holds on CRLF and LF checkouts. Shell side:
        //    open_local_html .. launch_in_default_browser. Rule side: new_window.rs from OPEN_HTML_PATH to
        //    its tests. It pins the ALLOWED calls: every call name (`f(`, `a::f(`, `.m(`, `m!(`) in each
        //    region must be on the list below, and the two that send text out, eprintln! and .eval, must
        //    appear once each with their exact argument. A logged URL, path, token or OpenHtmlRequest (its
        //    Debug holds the token) needs a new call or a second use of one of those, and that turns this red.
        //    Examples: log_shell (writes the shell's log FILE), writeln!, File::create, eprintln!("{url}").
        let region = |src: &str, from: &str, to: &str| -> String {
            let code = src.split("#[cfg(test)]").next().unwrap();
            assert_eq!(code.matches(from).count(), 1, "{from}");
            let start = code.find(from).unwrap();
            let len = if to.is_empty() { code.len() - start } else { code[start..].find(to).unwrap_or_else(|| panic!("{to}")) };
            code[start..start + len].to_owned()
        };
        let shell = region(&open_html_source(include_str!("main.rs")), "fn open_local_html(", "/// Runs on the UI thread");
        let rule = region(&open_html_source(include_str!("new_window.rs")), "pub const OPEN_HTML_PATH", "");
        assert!(shell.contains("fn launch_in_default_browser(") && rule.contains("pub fn admit_open_html("));
        let (shell_code, rule_code) = (open_html_code_only(&shell), open_html_code_only(&rule));
        assert!(
            !shell_code.contains("open-html refused") && shell_code.contains("fn open_html_refusal_log_line("),
            "literals and comments are gone, code stays"
        );
        // The two calls that send text out, each once, each with its exact argument.
        assert_eq!(shell.matches("eprintln!(\"{}\", open_html_refusal_log_line(refusal));").count(), 1);
        assert_eq!(shell.matches("window.eval(open_html_answer_js(outcome))").count(), 1);
        assert!(rule.contains(".expect(\"an absolute path joins any http(s) base\")"), "a fixed message; the join of a constant path");
        // Names that write a log, a file or a console, in any spelling: none, except the two above.
        let needles = [
            "log_shell", "log_clear", "print!", "println!", "write!", "writeln!", "stderr", "stdout", "File::", "OpenOptions",
            "fs::write", "dbg!", "log::", "tracing::", "panic!", "unreachable!", "todo!", "unimplemented!", "assert",
            ".unwrap()", ".expect(", ".eval(",
        ];
        for needle in needles {
            let shell_allowed = usize::from(needle == "println!" || needle == ".eval(");
            assert_eq!(shell_code.matches(needle).count(), shell_allowed, "main.rs open-html path: {needle}");
            let rule_allowed = usize::from(needle == ".expect(");
            assert_eq!(rule_code.matches(needle).count(), rule_allowed, "new_window.rs open-html rule: {needle}");
        }
        // The allowed calls with their counts. Adding a call to the open-html path, or a second use of
        // one, means adding it here, on purpose. The ones that carry text out of the shell:
        //   shell: eprintln! (the one fixed line above), .eval (the fixed answer above),
        //          format! x2 (that line and that answer), .spawn (the browser, one argument: the
        //          checked file URL; the purpose of the path).
        //   rule:  .set + .call + format! (the Authorization header of the shell's own request to its own
        //          daemon's /api/content/file: the token goes only to the daemon it came from),
        //          .expect (a fixed message).
        // None writes a log, a file or a console.
        let shell_allowed: std::collections::BTreeMap<String, usize> = [
            (".and_then", 1), (".arg", 1), (".as_mut_ptr", 1), (".as_ptr", 2), (".as_ref", 1), (".as_str", 1),
            (".chain", 1), (".clone", 2), (".collect", 1), (".encode_utf16", 1), (".eq_ignore_ascii_case", 1),
            (".eval", 1), (".extension", 1), (".is_absolute", 1), (".is_file", 1), (".is_some_and", 1), (".iter", 1),
            (".len", 2), (".map", 1), (".map_err", 1), (".ok", 1), (".ok_or", 1), (".position", 1), (".reason", 1),
            (".spawn", 1), (".then_some", 1), (".unwrap_or", 1), ("AssocQueryStringW", 1), ("Err", 5), ("Ok", 3),
            ("PathBuf::from", 1), ("String::from_utf16", 1), ("answer_open_html", 3), ("cfg", 2),
            ("default_browser_exe", 3), ("eprintln!", 1), ("format!", 2), ("json!", 2),
            ("launch_in_default_browser", 2), ("new_window::admit_open_html", 1), ("new_window::open_html_file", 1),
            ("new_window::parse_open_html_request", 1), ("not", 1), ("open_html_answer_js", 2),
            ("open_html_refusal_log_line", 2), ("open_local_html", 1), ("std::iter::once", 1),
            ("std::process::Command::new", 1), ("std::thread::spawn", 1), ("vec!", 1), ("wide", 2),
        ]
        .into_iter()
        .map(|(name, n)| (name.to_owned(), n))
        .collect();
        let rule_allowed: std::collections::BTreeMap<String, usize> = [
            (".all", 1), (".and_then", 1), (".any", 3), (".append_pair", 2), (".as_bytes", 2), (".as_ref", 1),
            (".as_str", 5), (".build", 1), (".by_ref", 1), (".bytes", 1), (".call", 1), (".chars", 5), (".clear", 1),
            (".collect", 3), (".copied", 1), (".ends_with", 2), (".eq_ignore_ascii_case", 3), (".expect", 1),
            (".file_type", 1), (".get", 1), (".host", 1), (".host_str", 1), (".into_owned", 1),
            (".is_ascii_alphabetic", 2), (".is_ascii_graphic", 1), (".is_control", 2), (".is_empty", 3),
            (".is_file", 1), (".is_loopback", 1), (".is_none", 1), (".is_ok_and", 1), (".is_some", 1),
            (".is_some_and", 1), (".is_symlink", 1), (".join", 1), (".last", 1), (".len", 3), (".map_err", 3),
            (".next", 3), (".ok_or", 4), (".parse", 1), (".path", 1), (".query_pairs", 1), (".query_pairs_mut", 1),
            (".redirects", 1), (".replace", 2), (".rsplit_once", 1), (".scheme", 1), (".set", 1),
            (".set_fragment", 1), (".split", 2), (".starts_with", 4), (".status", 1), (".strip_prefix", 2),
            (".strip_suffix", 1), (".take", 1), (".then", 1), (".then_some", 1), (".timeout", 1),
            (".to_ascii_uppercase", 1), (".to_lowercase", 2), (".to_owned", 1), (".to_str", 1),
            (".trim_end_matches", 1), (".unwrap_or", 4), (".unwrap_or_default", 1), ("Err", 20), ("FnOnce", 1),
            ("Ok", 7), ("Some", 3), ("Url::from_file_path", 1), ("admit_open_html", 1), ("ask", 1),
            ("ask_content_route", 1), ("char::from", 1), ("content_route_url", 2), ("derive", 2), ("format!", 1),
            ("is_device_name", 2), ("matches!", 4), ("open_html_file", 2), ("open_html_file_url", 2),
            ("open_html_path_syntax", 3), ("parse_open_html_request", 1), ("reason", 1), ("same_origin", 1),
            ("sep", 3), ("server_is_local", 2), ("std::fs::canonicalize", 1), ("std::fs::symlink_metadata", 1),
            ("std::path::PathBuf::from", 1), ("std::time::Duration::from_secs", 1), ("strip_verbatim", 2),
            ("ureq::AgentBuilder::new", 1), ("ureq::Error::Status", 1), ("ureq::Error::Transport", 1),
        ]
        .into_iter()
        .map(|(name, n)| (name.to_owned(), n))
        .collect();
        assert_eq!(open_html_calls(&shell_code), shell_allowed, "main.rs open-html path: a call that is not on the allowed list");
        assert_eq!(open_html_calls(&rule_code), rule_allowed, "new_window.rs open-html rule: a call that is not on the allowed list");
    }

    /// The code text of a region: line comments (`//`, `///`), block comments and string / char literal
    /// contents removed (a literal becomes `""` / `' '`); lifetimes are kept.
    fn open_html_code_only(src: &str) -> String {
        let c: Vec<char> = src.chars().collect();
        let (mut out, mut i) = (String::new(), 0);
        let ident = |ch: char| ch.is_ascii_alphanumeric() || ch == '_';
        while i < c.len() {
            let prev_ident = i > 0 && ident(c[i - 1]);
            if c[i] == '/' && c.get(i + 1) == Some(&'/') {
                while i < c.len() && c[i] != '\n' {
                    i += 1;
                }
            } else if c[i] == '/' && c.get(i + 1) == Some(&'*') {
                i += 2;
                while i + 1 < c.len() && !(c[i] == '*' && c[i + 1] == '/') {
                    i += 1;
                }
                i += 2;
            } else if c[i] == 'r' && !prev_ident && matches!(c.get(i + 1), Some('"') | Some('#')) {
                let mut j = i + 1;
                while c.get(j) == Some(&'#') {
                    j += 1;
                }
                if c.get(j) != Some(&'"') {
                    out.push(c[i]);
                    i += 1;
                    continue;
                }
                let hashes = j - i - 1;
                j += 1;
                while j < c.len() && !(c[j] == '"' && (0..hashes).all(|k| c.get(j + 1 + k) == Some(&'#'))) {
                    j += 1;
                }
                out.push_str("\"\"");
                i = j + 1 + hashes;
            } else if c[i] == '"' {
                i += 1;
                while i < c.len() && c[i] != '"' {
                    i += if c[i] == '\\' { 2 } else { 1 };
                }
                out.push_str("\"\"");
                i += 1;
            } else if c[i] == '\'' && c.get(i + 1) == Some(&'\\') {
                i += 2;
                while i < c.len() && c[i] != '\'' {
                    i += 1;
                }
                out.push_str("' '");
                i += 1;
            } else if c[i] == '\'' && c.get(i + 2) == Some(&'\'') {
                out.push_str("' '");
                i += 3;
            } else {
                out.push(c[i]);
                i += 1;
            }
        }
        out
    }

    /// Every call in code text, by name, with its count: `f(` -> "f", `a::b(` -> "a::b", `.m(` -> ".m",
    /// `m!(` / `m![` / `m!{` -> "m!", `f::<T>(` -> "f".
    fn open_html_calls(code: &str) -> std::collections::BTreeMap<String, usize> {
        let c: Vec<char> = code.chars().collect();
        let word = |ch: char| ch.is_ascii_alphanumeric() || ch == '_' || ch == ':';
        let mut calls = std::collections::BTreeMap::new();
        let mut i = 0;
        while i < c.len() {
            if !(c[i].is_ascii_alphabetic() || c[i] == '_') || (i > 0 && word(c[i - 1])) {
                i += 1;
                continue;
            }
            let start = i;
            while i < c.len() && word(c[i]) {
                i += 1;
            }
            let token: String = c[start..i].iter().collect();
            let name = match c.get(i) {
                Some('(') => Some(token.clone()),
                Some('!') if matches!(c.get(i + 1), Some('(') | Some('[') | Some('{')) => Some(format!("{token}!")),
                Some('<') if token.ends_with("::") => Some(token.trim_end_matches("::").to_owned()),
                _ => None,
            };
            if let Some(name) = name {
                let dotted = start > 0 && c[start - 1] == '.';
                *calls.entry(if dotted { format!(".{name}") } else { name }).or_insert(0) += 1;
            }
        }
        calls
    }
}
