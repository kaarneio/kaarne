// SPDX-License-Identifier: AGPL-3.0-or-later
// Which new-window requests the shell honors, and with which
// window label. Pure URL logic, no tauri window types, so it is unit-tested
// below without a WebView2 process.
//
// WebView2 raises NewWindowRequested for window.open(), target=_blank links,
// Shift+click and the native context menu's "Open link in new window"; all of
// them arrive at main.rs's on_new_window with the fully resolved URL.
//
// Allow-list, most specific first:
//   1. the session pop-out (`#/orchestrator/<id>/standalone`, same origin) —
//      unchanged;
//   2. any other own-origin SPA route: same scheme/host/port as the server
//      URL, the SPA document's own path ("/" or "/index.html"), and a `#/`
//      fragment — opened as a second shell window;
//   3. an http(s) URL of ANOTHER origin (a link-out)
//      — never a window: main.rs hands it to the OS default browser from the
//      Rust side and still answers Deny to the webview;
//   4. everything else (other paths on the server such as /api/* or the
//      shell's own /__kaarne-shell/* pseudo-paths, own-origin URLs without a
//      #/ route, and every non-http(s) scheme: file:, javascript:, data:,
//      blob:, about:, custom protocols) — denied.

use tauri::Url;

/// Host of the shell's own launch-guard page on Windows (wry serves the
/// `kaarne-shell://localhost/` scheme as `http(s)://kaarne-shell.localhost/`,
/// see main.rs navigation_allowed). It is the shell's, not an external site.
const SHELL_PSEUDO_HOST: &str = "kaarne-shell.localhost";

/// Label prefix of the session pop-out.
pub const SESSION_POPOUT_PREFIX: &str = "kaarne-orchestrator-";
/// Label prefix of a second shell window opened on an own-origin route.
pub const ROUTE_WINDOW_PREFIX: &str = "kaarne-win-";

#[derive(Debug, PartialEq, Eq)]
pub enum NewWindowTarget {
    /// `#/orchestrator/<id>/standalone` — the transcript pop-out.
    SessionPopout { session_id: String },
    /// Any other own-origin `#/` route. `url` is the URL to open, already
    /// carrying a `?scope=` (the link's own, else the opener's when known).
    Route { url: Url, label: String },
    /// An http(s) URL whose origin is not the server's: no window is created;
    /// the shell opens `url` (the request's own, untouched) in the OS default
    /// browser and denies the request.
    OpenExternally { url: Url },
    Deny,
}

/// True for every label this shell gives a window it creates on a
/// new-window request. The window-state plugin must skip all of them
/// (its automatic on-create restore self-deadlocks for windows built
/// from on_new_window); main.rs restores their geometry explicitly instead.
pub fn is_new_window_label(label: &str) -> bool {
    label.starts_with(SESSION_POPOUT_PREFIX) || label.starts_with(ROUTE_WINDOW_PREFIX)
}

fn same_origin(target: &Url, server_url: &Url) -> bool {
    target.scheme() == server_url.scheme()
        && target.host_str() == server_url.host_str()
        && target.port_or_known_default() == server_url.port_or_known_default()
}

/// The session id of a pop-out request, or None.
pub fn extract_standalone_session_id(target: &Url, server_url: &Url) -> Option<String> {
    if !same_origin(target, server_url) {
        return None;
    }
    let fragment = target.fragment()?;
    let rest = fragment.strip_prefix("/orchestrator/")?;
    let id = rest.strip_suffix("/standalone")?;
    if id.is_empty() {
        return None;
    }
    Some(id.to_owned())
}

/// Classifies a new-window request. `opener_url` is the requesting window's
/// current address (its `?scope=` is copied onto a route that names none, so
/// the second window starts in the opener's workspace).
pub fn classify(target: &Url, server_url: &Url, opener_url: Option<&Url>) -> NewWindowTarget {
    if let Some(session_id) = extract_standalone_session_id(target, server_url) {
        return NewWindowTarget::SessionPopout { session_id };
    }
    if !same_origin(target, server_url) {
        // Only the two web schemes leave the shell. The serialized Url (what
        // main.rs passes on) then always starts with `http://` / `https://`,
        // so the OS can only resolve it to the browser, never to a file or
        // another protocol handler.
        let web_scheme = matches!(target.scheme(), "http" | "https");
        if web_scheme && target.host_str() != Some(SHELL_PSEUDO_HOST) {
            return NewWindowTarget::OpenExternally { url: target.clone() };
        }
        return NewWindowTarget::Deny;
    }
    if !matches!(target.path(), "/" | "/index.html") {
        return NewWindowTarget::Deny;
    }
    let Some(fragment) = target.fragment().filter(|f| f.starts_with('/')) else {
        return NewWindowTarget::Deny;
    };
    let mut url = target.clone();
    if scope_param(fragment).is_none() {
        if let Some(scope) = opener_url.and_then(|u| u.fragment()).and_then(valid_scope_in_fragment) {
            let sep = if fragment.contains('?') { '&' } else { '?' };
            url.set_fragment(Some(&format!("{fragment}{sep}scope={scope}")));
        }
    }
    let label = route_label(url.fragment().unwrap_or_default());
    NewWindowTarget::Route { url, label }
}

/// The raw `scope=` value of a `#/route?…` fragment, or None. Mirrors
/// web/ui/scope.js scopeFromHash: only the part after the first '?' is read.
fn scope_param(fragment: &str) -> Option<&str> {
    let (_, query) = fragment.split_once('?')?;
    query
        .split('&')
        .find_map(|pair| pair.strip_prefix("scope=").or_else(|| (pair == "scope").then_some("")))
}

/// The opener's scope, only when it parses under web/ui/scope.js's grammar
/// ('all' | ws | ws/repo, each part [a-z0-9][a-z0-9-]*, ws != 'all') — the
/// shell never copies anything it could not have written itself.
fn valid_scope_in_fragment(fragment: &str) -> Option<&str> {
    let value = scope_param(fragment)?;
    let is_part = |p: &str| {
        let mut chars = p.chars();
        matches!(chars.next(), Some(c) if c.is_ascii_lowercase() || c.is_ascii_digit())
            && chars.all(|c| c.is_ascii_lowercase() || c.is_ascii_digit() || c == '-')
    };
    let ok = match value.split('/').collect::<Vec<_>>().as_slice() {
        ["all"] => true,
        [ws] => is_part(ws),
        [ws, repo] => *ws != "all" && is_part(ws) && is_part(repo),
        _ => false,
    };
    ok.then_some(value)
}

/// `kaarne-win-<16 hex>`: FNV-1a 64 of the final fragment (route + scope), so
/// the same link opened twice refocuses one window — the same dedupe the
/// pop-out's per-session label gives — and the label stays inside tauri's
/// label alphabet whatever the route contains.
pub fn route_label(fragment: &str) -> String {
    let hash = fragment
        .bytes()
        .fold(0xcbf2_9ce4_8422_2325_u64, |h, b| (h ^ u64::from(b)).wrapping_mul(0x0000_0100_0000_01b3));
    format!("{ROUTE_WINDOW_PREFIX}{hash:016x}")
}

/// A route request is honored in two steps, because two things rule out
/// creating the window straight from the gesture's request:
///   - WebView2's SetNewWindow navigates the new webview to the REQUEST's URI,
///     not the URL the window was built with, so a `?scope=` stamped by the
///     shell is dropped;
///   - Shift+click / "Open link in new window" / `target=_blank` are noopener
///     requests: Chromium does not clone sessionStorage into them, so the new
///     window has no token and lands on #/connect. A script `window.open()`
///     keeps its opener and its sessionStorage clone (the pop-out relies on
///     exactly that).
///
/// So the first request is denied and re-issued in the opener as
/// `window.open(<url with scope>)`; this per-window list recognizes the
/// re-issued request when it comes back, and only that one is created.
pub struct Reissues {
    pending: Vec<(String, std::time::Instant)>,
}

/// A re-issue that has not come back within this long is forgotten.
pub const REISSUE_TTL: std::time::Duration = std::time::Duration::from_secs(10);

impl Reissues {
    pub fn new() -> Self {
        Self { pending: Vec::new() }
    }

    pub fn mark(&mut self, url: &str, now: std::time::Instant) {
        self.pending.retain(|(_, at)| now.duration_since(*at) < REISSUE_TTL);
        self.pending.push((url.to_owned(), now));
    }

    /// True when `url` is the re-issue of an earlier request (consumed). Loop
    /// breaker: any live pending entry also counts, so a URL the engine
    /// re-encoded on the way back still gets one window instead of being
    /// re-issued again and again.
    pub fn take(&mut self, url: &str, now: std::time::Instant) -> bool {
        self.pending.retain(|(_, at)| now.duration_since(*at) < REISSUE_TTL);
        let exact = self.pending.iter().position(|(u, _)| u == url);
        let hit = exact.or_else(|| (!self.pending.is_empty()).then_some(0));
        hit.map(|i| self.pending.remove(i)).is_some()
    }
}

// ---------------------------------------------------------------------------
// The viewer's "Open in browser" on a local HTML file.
//
// classify() above and main.rs navigation_allowed() keep refusing every
// file: target, unchanged. This is a separate, narrower door: the page asks
// by a same-origin navigation to OPEN_HTML_PATH (the pseudo-path bridge the
// shell's own scripts already use; main.rs on_navigation cancels it, so it
// never reaches kaarned), and the SHELL decides. Checks, in this order; the
// first failing one refuses and nothing is launched:
//   1. the request (parse_open_html_request): the server's own origin,
//      exactly OPEN_HTML_PATH, exactly the query keys `path` and `token`,
//      each once, and a plain bearer token;
//   2. the shell's server is on this machine (server_is_local): a path the
//      daemon serves names a file on ITS disk, which is this disk only then;
//   3. the path text (open_html_path_syntax): no '%' and no control
//      character left after the one decoding of the query (`%2e`, `%5c`
//      tricks); not a UNC / device form (`\\server`, `//host`, `\\?\`,
//      `\\.\`); an absolute drive path `X:\...` or `X:/...`; no `.`, `..` or
//      empty segment; none of < > : " | ? * after the drive (':' would be an
//      alternate data stream); no segment ending in '.' or ' ' (Windows drops
//      those, so `a.html.` is `a.html`); no DOS device name; the LAST
//      extension of the last segment is html or htm (ASCII, any case);
//   4. the file (open_html_file): it exists, is a regular file and not a
//      link, and the path resolves to itself (canonicalize == the path, case
//      and separators aside) -- a junction or link anywhere on the way, an
//      8.3 short name, a subst drive resolve elsewhere, a mapped drive to a
//      share: all refused; the canonical path is what is launched;
//   5. the content route (ask_content_route): the shell itself GETs
//      `<its own server URL>/api/content/file?path=<path>&maxBytes=1` with the
//      page's bearer token (the user's identity; the daemon's answer is the
//      decision, never a flag from the page) and admits only a 200 -- the
//      route's own allow-list for this user; a refusal there (404 for
//      unknown, denied or outside every root, 415, 413, 401) is a refusal
//      here; redirects are not followed;
//   6. main.rs open_local_html runs step 4 again right before the launch and
//      requires the same answer (narrows the check-to-launch window).
// The launch hands `file:///...` (built from the canonical path; one token
// without quote, space or control character) to the default BROWSER's own
// executable (the http protocol handler), never to "whatever opens .html".
// ---------------------------------------------------------------------------

/// The pseudo-path the page navigates to (web/ui/viewer.js SHELL_NAMES.path).
pub const OPEN_HTML_PATH: &str = "/__kaarne-shell/open-html";
/// The same, as the action under main.rs's SHELL_GUARD_PATH_PREFIX.
pub const OPEN_HTML_ACTION: &str = "open-html";

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum OpenHtmlRefusal {
    /// Not the server's origin, not exactly OPEN_HTML_PATH, or a query that is
    /// not exactly `path` + `token` once each.
    NotTheRequest,
    /// The token is missing or is not one plain bearer token.
    NoCredential,
    /// The shell's server is not on this machine.
    ServerNotLocal,
    /// A '%' or a control character after the one decoding.
    Encoded,
    /// Relative, drive-relative (`C:a.html`), rooted without a drive, or a URL.
    NotAbsoluteDrivePath,
    /// UNC, `//host`, `\\?\`, `\\.\`, or a drive that resolves to a share.
    NetworkPath,
    /// A `.`, `..` or empty segment.
    DotSegment,
    /// One of < > : " | ? * after the drive.
    BadCharacter,
    /// A segment ending in '.' or ' '.
    TrailingDotOrSpace,
    /// CON, NUL, COM1, ... as a segment's name.
    DeviceName,
    /// The last extension is not html / htm.
    NotHtml,
    /// No such file.
    Missing,
    /// A directory, a link, or anything else that is not a regular file.
    NotARegularFile,
    /// The path resolves to another path (a junction, link, short name, subst drive).
    NotCanonical,
    /// /api/content/file did not answer 200 for this user.
    NotServed,
    /// /api/content/file could not be asked.
    ContentRouteUnreachable,
    /// No default browser executable could be found.
    NoBrowser,
}

impl OpenHtmlRefusal {
    /// One fixed sentence per class; the page shows it. Never the path or the token.
    pub fn reason(self) -> &'static str {
        match self {
            Self::NotTheRequest => "the request was not one the desktop app takes",
            Self::NoCredential => "the request carried no sign-in",
            Self::ServerNotLocal => "the Kaarne server is not on this computer",
            Self::Encoded => "the path carries an encoded or control character",
            Self::NotAbsoluteDrivePath => "not an absolute path on a local drive",
            Self::NetworkPath => "a network path",
            Self::DotSegment => "the path has a '.', '..' or empty segment",
            Self::BadCharacter => "the path has a character Windows does not allow in a name",
            Self::TrailingDotOrSpace => "a name in the path ends in a dot or a space",
            Self::DeviceName => "the path names a device",
            Self::NotHtml => "not an .html or .htm file",
            Self::Missing => "the file does not exist",
            Self::NotARegularFile => "not a regular file",
            Self::NotCanonical => "the path leads somewhere else (a link, junction or short name)",
            Self::NotServed => "Kaarne does not serve this file to you",
            Self::ContentRouteUnreachable => "the Kaarne server did not answer",
            Self::NoBrowser => "no default browser was found",
        }
    }
}

#[derive(Debug, PartialEq, Eq)]
pub struct OpenHtmlRequest {
    pub path: String,
    pub token: String,
}

/// Step 1: the request itself. `url` is the navigation's target as on_navigation got it.
pub fn parse_open_html_request(url: &Url, server_url: &Url) -> Result<OpenHtmlRequest, OpenHtmlRefusal> {
    let url_path = url.path();
    if !same_origin(url, server_url) || url_path != OPEN_HTML_PATH {
        return Err(OpenHtmlRefusal::NotTheRequest);
    }
    let (mut path, mut token) = (None, None);
    for (key, value) in url.query_pairs() {
        let slot = match key.as_ref() {
            "path" => &mut path,
            "token" => &mut token,
            _ => return Err(OpenHtmlRefusal::NotTheRequest),
        };
        if slot.replace(value.into_owned()).is_some() {
            return Err(OpenHtmlRefusal::NotTheRequest);
        }
    }
    let path = path.ok_or(OpenHtmlRefusal::NotTheRequest)?;
    let token = token.unwrap_or_default();
    // A bearer token as the daemon mints it: printable ASCII, no space; bounded.
    if token.is_empty() || token.len() > 4096 || !token.bytes().all(|b| b.is_ascii_graphic()) {
        return Err(OpenHtmlRefusal::NoCredential);
    }
    Ok(OpenHtmlRequest { path, token })
}

/// Step 2: the server's paths are this disk's only when the server is on this machine.
pub fn server_is_local(server_url: &Url) -> bool {
    server_url.scheme() == "http"
        && server_url.host_str().is_some_and(|host| {
            let bare = host.strip_prefix('[').and_then(|h| h.strip_suffix(']')).unwrap_or(host);
            host.eq_ignore_ascii_case("localhost")
                || bare.parse::<std::net::IpAddr>().is_ok_and(|ip| ip.is_loopback())
        })
}

fn is_device_name(segment: &str) -> bool {
    let stem = segment.split('.').next().unwrap_or("").trim_end_matches(' ').to_ascii_uppercase();
    if matches!(stem.as_str(), "CON" | "PRN" | "AUX" | "NUL" | "CONIN$" | "CONOUT$") {
        return true;
    }
    let mut chars = stem.chars();
    let head: String = chars.by_ref().take(3).collect();
    let tail: String = chars.collect();
    matches!(head.as_str(), "COM" | "LPT")
        && matches!(tail.as_str(), "0" | "1" | "2" | "3" | "4" | "5" | "6" | "7" | "8" | "9" | "\u{b9}" | "\u{b2}" | "\u{b3}")
}

/// Step 3: the path text alone (no file system access).
pub fn open_html_path_syntax(path: &str) -> Result<(), OpenHtmlRefusal> {
    if path.chars().any(|c| c == '%' || c.is_control()) {
        return Err(OpenHtmlRefusal::Encoded);
    }
    let sep = |c: char| c == '\\' || c == '/';
    let mut chars = path.chars();
    if let (Some(a), Some(b)) = (chars.next(), chars.next()) {
        if sep(a) && sep(b) {
            return Err(OpenHtmlRefusal::NetworkPath);
        }
    }
    let bytes = path.as_bytes();
    let drive = bytes.len() >= 3 && bytes[0].is_ascii_alphabetic() && bytes[1] == b':' && sep(char::from(bytes[2]));
    if !drive {
        return Err(OpenHtmlRefusal::NotAbsoluteDrivePath);
    }
    let segments: Vec<&str> = path[3..].split(sep).collect();
    for segment in &segments {
        if segment.is_empty() || *segment == "." || *segment == ".." {
            return Err(OpenHtmlRefusal::DotSegment);
        }
        if segment.chars().any(|c| matches!(c, '<' | '>' | ':' | '"' | '|' | '?' | '*')) {
            return Err(OpenHtmlRefusal::BadCharacter);
        }
        if segment.ends_with('.') || segment.ends_with(' ') {
            return Err(OpenHtmlRefusal::TrailingDotOrSpace);
        }
        if is_device_name(segment) {
            return Err(OpenHtmlRefusal::DeviceName);
        }
    }
    let name = segments.last().copied().unwrap_or("");
    match name.rsplit_once('.') {
        Some((stem, ext)) if !stem.is_empty() && (ext.eq_ignore_ascii_case("html") || ext.eq_ignore_ascii_case("htm")) => Ok(()),
        _ => Err(OpenHtmlRefusal::NotHtml),
    }
}

/// `\\?\C:\x` -> `C:\x`; `\\?\UNC\...` and anything else that is not a drive path -> None.
fn strip_verbatim(canonical: &str) -> Option<String> {
    let rest = canonical.strip_prefix(r"\\?\").unwrap_or(canonical);
    let b = rest.as_bytes();
    (b.len() >= 3 && b[0].is_ascii_alphabetic() && b[1] == b':' && b[2] == b'\\').then(|| rest.to_owned())
}

/// Step 4: the file. Returns the path to launch: the canonical one, which is
/// `path` itself but for case and separators.
pub fn open_html_file(path: &str) -> Result<std::path::PathBuf, OpenHtmlRefusal> {
    let meta = std::fs::symlink_metadata(path).map_err(|_| OpenHtmlRefusal::Missing)?;
    if meta.file_type().is_symlink() || !meta.is_file() {
        return Err(OpenHtmlRefusal::NotARegularFile);
    }
    let canonical = std::fs::canonicalize(path).map_err(|_| OpenHtmlRefusal::Missing)?;
    let canonical = canonical.to_str().ok_or(OpenHtmlRefusal::NotCanonical)?;
    if canonical.starts_with(r"\\?\UNC\") || (canonical.starts_with(r"\\") && !canonical.starts_with(r"\\?\")) {
        return Err(OpenHtmlRefusal::NetworkPath);
    }
    let stripped = strip_verbatim(canonical).ok_or(OpenHtmlRefusal::NotCanonical)?;
    if stripped.to_lowercase() != path.replace('/', "\\").to_lowercase() {
        return Err(OpenHtmlRefusal::NotCanonical);
    }
    // The resolved name passes the same text rules (it differs in case at most).
    open_html_path_syntax(&stripped)?;
    Ok(std::path::PathBuf::from(stripped))
}

/// The content-route request the shell makes itself, against its OWN server URL.
pub fn content_route_url(server_url: &Url, path: &str) -> Url {
    let mut url = server_url.join("/api/content/file").expect("an absolute path joins any http(s) base");
    url.query_pairs_mut().clear().append_pair("path", path).append_pair("maxBytes", "1");
    url.set_fragment(None);
    url
}

/// Step 5: asks /api/content/file, as the user whose token this is, whether it
/// serves `path`. Only a 200 admits; a redirect is not followed.
pub fn ask_content_route(server_url: &Url, path: &str, token: &str) -> Result<(), OpenHtmlRefusal> {
    let agent = ureq::AgentBuilder::new()
        .redirects(0)
        .timeout(std::time::Duration::from_secs(5))
        .build();
    let url = content_route_url(server_url, path);
    match agent.get(url.as_str()).set("Authorization", &format!("Bearer {token}")).call() {
        Ok(response) if response.status() == 200 => Ok(()),
        Ok(_) | Err(ureq::Error::Status(..)) => Err(OpenHtmlRefusal::NotServed),
        Err(ureq::Error::Transport(_)) => Err(OpenHtmlRefusal::ContentRouteUnreachable),
    }
}

/// What is handed to the browser: `file:///C:/...`, percent-encoded by the URL
/// parser, so it is one argument without quote, space or control character.
pub fn open_html_file_url(canonical: &std::path::Path) -> Result<Url, OpenHtmlRefusal> {
    let url = Url::from_file_path(canonical).map_err(|_| OpenHtmlRefusal::NotAbsoluteDrivePath)?;
    let s = url.as_str();
    let plain = s.starts_with("file:///") && url.host().is_none() && !s.chars().any(|c| c == '"' || c == ' ' || c.is_control());
    plain.then_some(url).ok_or(OpenHtmlRefusal::NotAbsoluteDrivePath)
}

/// Steps 2-5 for a parsed request: the canonical path and its file URL when admitted.
/// `ask` is ask_content_route (a unit test passes a stand-in for the daemon's answer).
pub fn admit_open_html(
    request: &OpenHtmlRequest,
    server_url: &Url,
    ask: impl FnOnce(&Url, &str, &str) -> Result<(), OpenHtmlRefusal>,
) -> Result<(std::path::PathBuf, Url), OpenHtmlRefusal> {
    if !server_is_local(server_url) {
        return Err(OpenHtmlRefusal::ServerNotLocal);
    }
    open_html_path_syntax(&request.path)?;
    let canonical = open_html_file(&request.path)?;
    ask(server_url, &request.path, &request.token)?;
    let url = open_html_file_url(&canonical)?;
    Ok((canonical, url))
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn a_reissued_route_is_recognized_once() {
        let t0 = std::time::Instant::now();
        let mut r = Reissues::new();
        assert!(!r.take("http://h/#/wiki?scope=a", t0)); // a fresh gesture: re-issue it
        r.mark("http://h/#/wiki?scope=a", t0);
        assert!(r.take("http://h/#/wiki?scope=a", t0 + std::time::Duration::from_millis(50)));
        assert!(!r.take("http://h/#/wiki?scope=a", t0 + std::time::Duration::from_millis(60))); // consumed
        // Loop breaker: a pending re-issue that comes back spelled differently is still consumed once.
        r.mark("http://h/#/wiki?path=a%20b&scope=a", t0);
        assert!(r.take("http://h/#/wiki?path=a b&scope=a", t0));
        assert!(!r.take("http://h/#/wiki?path=a b&scope=a", t0));
        // Expired entries do not count.
        r.mark("http://h/#/x", t0);
        assert!(!r.take("http://h/#/x", t0 + REISSUE_TTL));
    }

    fn server() -> Url {
        Url::parse("http://127.0.0.1:8779").unwrap()
    }
    fn u(s: &str) -> Url {
        Url::parse(s).unwrap()
    }

    #[test]
    fn popout_route_is_unchanged() {
        let t = u("http://127.0.0.1:8779/#/orchestrator/abc123/standalone");
        assert_eq!(
            classify(&t, &server(), Some(&u("http://127.0.0.1:8779/#/board?scope=kaarne"))),
            NewWindowTarget::SessionPopout { session_id: "abc123".into() }
        );
        assert_eq!(extract_standalone_session_id(&t, &server()).as_deref(), Some("abc123"));
        // An empty id is not a pop-out; it falls through to an ordinary route.
        let empty = u("http://127.0.0.1:8779/#/orchestrator//standalone");
        assert!(matches!(classify(&empty, &server(), None), NewWindowTarget::Route { .. }));
    }

    #[test]
    fn own_origin_hash_route_opens_a_window_with_the_openers_scope() {
        let t = u("http://127.0.0.1:8779/#/wiki?repo=3&path=docs/a.md");
        let opener = u("http://127.0.0.1:8779/#/plans?scope=kaarne/web");
        let NewWindowTarget::Route { url, label } = classify(&t, &server(), Some(&opener)) else {
            panic!("expected Route");
        };
        assert_eq!(url.as_str(), "http://127.0.0.1:8779/#/wiki?repo=3&path=docs/a.md&scope=kaarne/web");
        assert!(label.starts_with(ROUTE_WINDOW_PREFIX));
        // No query yet: the scope starts one.
        let NewWindowTarget::Route { url, .. } = classify(&u("http://127.0.0.1:8779/#/overview"), &server(), Some(&opener))
        else {
            panic!("expected Route");
        };
        assert_eq!(url.fragment(), Some("/overview?scope=kaarne/web"));
        // /index.html is the same SPA document.
        assert!(matches!(
            classify(&u("http://127.0.0.1:8779/index.html#/board"), &server(), None),
            NewWindowTarget::Route { .. }
        ));
    }

    #[test]
    fn a_link_that_names_its_scope_keeps_it() {
        let t = u("http://127.0.0.1:8779/#/wiki?scope=other&path=x");
        let opener = u("http://127.0.0.1:8779/#/plans?scope=kaarne");
        let NewWindowTarget::Route { url, .. } = classify(&t, &server(), Some(&opener)) else {
            panic!("expected Route");
        };
        assert_eq!(url.fragment(), Some("/wiki?scope=other&path=x"));
    }

    #[test]
    fn opener_without_a_valid_scope_adds_none() {
        let t = u("http://127.0.0.1:8779/#/wiki?path=x");
        for opener in [
            None,
            Some(u("http://127.0.0.1:8779/#/plans")),
            Some(u("http://127.0.0.1:8779/#/plans?scope=Bad%20Scope")),
            Some(u("http://127.0.0.1:8779/#/plans?scope=all/repo")),
            Some(u("http://127.0.0.1:8779/#/plans?scope=a/b/c")),
            Some(u("http://127.0.0.1:8779/#/plans?scope=")),
        ] {
            let NewWindowTarget::Route { url, .. } = classify(&t, &server(), opener.as_ref()) else {
                panic!("expected Route");
            };
            assert_eq!(url.fragment(), Some("/wiki?path=x"), "opener {opener:?}");
        }
        let NewWindowTarget::Route { url, .. } =
            classify(&t, &server(), Some(&u("http://127.0.0.1:8779/#/plans?x=1&scope=all")))
        else {
            panic!("expected Route");
        };
        assert_eq!(url.fragment(), Some("/wiki?path=x&scope=all"));
    }

    // An http(s) URL of another origin is handed to the OS
    // browser — with the request's own URL, never the opener's scope.
    #[test]
    fn an_http_url_of_another_origin_opens_externally() {
        let opener = u("http://127.0.0.1:8779/#/plans?scope=kaarne/web");
        for t in [
            "https://example.org",
            "https://example.org/a/b?q=1&r=2#frag",
            "http://example.org:8080/x",
            "HTTPS://EXAMPLE.org/Path",            // the parser lower-cases scheme and host
            "https://user:pw@example.org/",        // as a browser tab would
            "https://example.com/#/wiki",          // other origin, even with a #/ route
            "http://127.0.0.1:8780/#/wiki",        // other port
            "https://127.0.0.1:8779/#/wiki",       // other scheme
            "http://localhost:8779/#/wiki",        // other host spelling
            "https://example.org/api/x",           // /api is only special on the server
        ] {
            for opener in [None, Some(&opener)] {
                assert_eq!(
                    classify(&u(t), &server(), opener),
                    NewWindowTarget::OpenExternally { url: u(t) },
                    "{t}"
                );
            }
        }
        // An https server: the http spelling of the same host is another origin.
        let https_server = u("https://kaarne.example:8443");
        assert!(matches!(
            classify(&u("http://kaarne.example:8443/#/wiki"), &https_server, None),
            NewWindowTarget::OpenExternally { .. }
        ));
        assert!(matches!(
            classify(&u("https://kaarne.example:8443/#/wiki"), &https_server, None),
            NewWindowTarget::Route { .. }
        ));
    }

    // What main.rs gives the OS is `url.as_str()`: one token that starts with
    // the web scheme and has no quote, space or control character, whatever
    // the link contained.
    #[test]
    fn the_url_handed_to_the_os_is_one_plain_http_token() {
        let t = u("https://example.org/a b\"c/%USERPROFILE%?x=\"y z\"&w=<v>#\"q r\"\t");
        let NewWindowTarget::OpenExternally { url } = classify(&t, &server(), None) else {
            panic!("expected OpenExternally");
        };
        let s = url.as_str();
        assert!(s.starts_with("https://example.org/"), "{s}");
        assert!(!s.chars().any(|c| c == '"' || c == ' ' || c.is_control()), "{s}");
    }

    #[test]
    fn everything_else_is_denied() {
        for t in [
            // Own origin, but not an SPA route: never a window, never the OS browser.
            "http://127.0.0.1:8779/api/me#/wiki",          // a server path, not the SPA
            "http://127.0.0.1:8779/api/x",
            "http://127.0.0.1:8779/__kaarne-shell/stale#/x", // the shell's own pseudo-path
            "http://127.0.0.1:8779/__kaarne-shell/retry",
            "http://127.0.0.1:8779/",                      // no route
            "http://127.0.0.1:8779/#overview",             // not a #/ route
            "http://127.0.0.1:8779/m.html#/overview",      // another document
            "http://user@127.0.0.1:8779/api/x",            // userinfo does not change the origin
            // Not http(s): nothing the shell hands to the OS.
            "file:///x",
            "file:///C:/Windows/System32/calc.exe",
            "file://example.org/share/x.html",
            "javascript:alert(1)",
            "data:text/html,<p>x</p>",
            "about:blank",
            "blob:http://127.0.0.1:8779/0b1c2d3e",
            "blob:https://example.org/0b1c2d3e",
            "mailto:someone@example.org",
            "ftp://example.org/x",
            "ws://example.org/x",
            "view-source:https://example.org/",
            "ms-settings:display",
            "kaarne-shell://localhost/index.html",
            // The launch guard's own pseudo-origin (wry's Windows spelling).
            "http://kaarne-shell.localhost/index.html",
            "https://kaarne-shell.localhost/",
        ] {
            assert_eq!(classify(&u(t), &server(), None), NewWindowTarget::Deny, "{t}");
        }
    }

    // The hand-off is a direct ShellExecuteExW on Windows (open's
    // `shellexecute-on-windows`), never a cmd.exe line (`insecure`), and no
    // plugin is registered for it (a plugin's commands are webview surface).
    #[test]
    fn cargo_pins_the_rust_side_opener() {
        let cargo = include_str!("../Cargo.toml");
        let dep = |name: &str| cargo.lines().find(|l| l.trim_start().starts_with(&format!("{name} =")));
        let open_line = dep("open").expect("an `open` dependency line");
        assert!(open_line.contains("\"shellexecute-on-windows\""), "{open_line}");
        assert!(!open_line.contains("insecure"), "{open_line}");
        assert!(dep("tauri-plugin-opener").is_none() && dep("tauri-plugin-shell").is_none());
    }

    #[test]
    fn same_route_and_scope_share_one_label() {
        let opener = u("http://127.0.0.1:8779/#/plans?scope=kaarne");
        let label_of = |t: &str, o: &Url| match classify(&u(t), &server(), Some(o)) {
            NewWindowTarget::Route { label, .. } => label,
            other => panic!("expected Route, got {other:?}"),
        };
        let a = label_of("http://127.0.0.1:8779/#/wiki?path=x", &opener);
        assert_eq!(a, label_of("http://127.0.0.1:8779/#/wiki?path=x&scope=kaarne", &opener));
        assert_ne!(a, label_of("http://127.0.0.1:8779/#/wiki?path=y", &opener));
        assert_ne!(a, label_of("http://127.0.0.1:8779/#/wiki?path=x", &u("http://127.0.0.1:8779/#/?scope=other")));
        assert_eq!(a.len(), ROUTE_WINDOW_PREFIX.len() + 16);
        assert!(a.chars().all(|c| c.is_ascii_alphanumeric() || c == '-'));
        assert_eq!(route_label(""), "kaarne-win-cbf29ce484222325"); // FNV-1a offset basis: stable across runs
    }

    #[test]
    fn window_state_filter_covers_every_new_window_label() {
        assert!(is_new_window_label("kaarne-orchestrator-abc"));
        assert!(is_new_window_label(&route_label("/wiki")));
        assert!(!is_new_window_label("main"));
    }

    // ---- The open-html rule. classify()'s
    // file: refusals above are untouched; this is the one narrower door. ----

    fn open_html_url(query: &str) -> Url {
        u(&format!("http://127.0.0.1:8779{OPEN_HTML_PATH}?{query}"))
    }

    #[test]
    fn open_html_request_is_exactly_the_shell_pseudo_path_with_path_and_token() {
        assert_eq!(OPEN_HTML_PATH, format!("/__kaarne-shell/{OPEN_HTML_ACTION}"));
        {
            let path = OPEN_HTML_PATH;
            let at = |query: &str| u(&format!("http://127.0.0.1:8779{path}?{query}"));
            let ok = parse_open_html_request(&at("path=C%3A%2Fwork%2Fproj%2FVault%2FSITE%20a.html&token=abc.DEF-123_~"), &server());
            assert_eq!(ok, Ok(OpenHtmlRequest { path: "C:/work/proj/Vault/SITE a.html".into(), token: "abc.DEF-123_~".into() }), "{path}");
            let upper = path.replace(OPEN_HTML_ACTION, &OPEN_HTML_ACTION.to_ascii_uppercase());
            for (t, want) in [
                ("https://example.org{P}?path=D%3A%2Fa.html&token=t", OpenHtmlRefusal::NotTheRequest),
                ("http://127.0.0.1:8780{P}?path=D%3A%2Fa.html&token=t", OpenHtmlRefusal::NotTheRequest),
                ("http://{H}{P}?path=D%3A%2Fa.html&token=t", OpenHtmlRefusal::NotTheRequest),
                ("http://127.0.0.1:8779{P}/x?path=D%3A%2Fa.html&token=t", OpenHtmlRefusal::NotTheRequest),
                ("http://127.0.0.1:8779{P}/?path=D%3A%2Fa.html&token=t", OpenHtmlRefusal::NotTheRequest),
                ("http://127.0.0.1:8779{P}x?path=D%3A%2Fa.html&token=t", OpenHtmlRefusal::NotTheRequest),
                ("http://127.0.0.1:8779/x{P}?path=D%3A%2Fa.html&token=t", OpenHtmlRefusal::NotTheRequest),
                ("http://127.0.0.1:8779{U}?path=D%3A%2Fa.html&token=t", OpenHtmlRefusal::NotTheRequest),
                ("http://127.0.0.1:8779/api/content/file?path=D%3A%2Fa.html&token=t", OpenHtmlRefusal::NotTheRequest),
                ("http://127.0.0.1:8779{P}?path=D%3A%2Fa.html&token=t&x=1", OpenHtmlRefusal::NotTheRequest),
                ("http://127.0.0.1:8779{P}?path=D%3A%2Fa.html&path=D%3A%2Fb.html&token=t", OpenHtmlRefusal::NotTheRequest),
                ("http://127.0.0.1:8779{P}?token=t", OpenHtmlRefusal::NotTheRequest),
                ("http://127.0.0.1:8779{P}?path=D%3A%2Fa.html", OpenHtmlRefusal::NoCredential),
                ("http://127.0.0.1:8779{P}?path=D%3A%2Fa.html&token=", OpenHtmlRefusal::NoCredential),
                ("http://127.0.0.1:8779{P}?path=D%3A%2Fa.html&token=a%20b", OpenHtmlRefusal::NoCredential),
                ("http://127.0.0.1:8779{P}?path=D%3A%2Fa.html&token=a%0D%0AX-Evil%3A1", OpenHtmlRefusal::NoCredential),
                ("http://127.0.0.1:8779{P}?path=D%3A%2Fa.html&token=%C3%A9", OpenHtmlRefusal::NoCredential),
            ] {
                let t = t.replace("{P}", path).replace("{U}", &upper).replace("{H}", SHELL_PSEUDO_HOST);
                assert_eq!(parse_open_html_request(&u(&t), &server()), Err(want), "{t}");
            }
            // classify() is not the door: the same URL as a new-window request stays denied/own-origin non-route.
            assert_eq!(classify(&at("path=D%3A%2Fa.html&token=t"), &server(), None), NewWindowTarget::Deny, "{path}");
        }
        assert_eq!(
            classify(&open_html_url("path=D%3A%2Fa.html&token=t"), &server(), None),
            NewWindowTarget::Deny
        );
    }

    #[test]
    fn open_html_needs_the_server_on_this_machine() {
        for s in ["http://127.0.0.1:8779", "http://127.0.0.2:1", "http://localhost:8779", "http://LOCALHOST:1", "http://[::1]:8779"] {
            assert!(server_is_local(&u(s)), "{s}");
        }
        for s in ["http://192.168.1.5:8779", "http://example.org", "https://127.0.0.1:8779", "http://10.0.0.1:8779", "http://[::2]:1"] {
            assert!(!server_is_local(&u(s)), "{s}");
        }
        let request = OpenHtmlRequest { path: "D:/a/x.html".into(), token: "t".into() };
        let asked = std::cell::Cell::new(false);
        let out = admit_open_html(&request, &u("http://192.168.1.5:8779"), |_, _, _| {
            asked.set(true);
            Ok(())
        });
        assert_eq!(out, Err(OpenHtmlRefusal::ServerNotLocal));
        assert!(!asked.get(), "a remote server is never asked");
    }

    #[test]
    fn open_html_syntax_admits_an_absolute_drive_path_whose_last_extension_is_html_or_htm() {
        for p in [
            "C:/work/proj/Vault/Plans/Active/SITE-MOCKUPS - mockups/SITE-rail-next-pinned-all.html",
            r"C:\a\b.htm",
            "c:/A.HTML",
            "D:/x/a.b.Html",
            "D:/x y/[1] (copy) #2 & co.html",
            "D:\\mixed/sep\\a.html",
            "D:/a/COM10.html",
            "D:/a/console.html",
        ] {
            assert_eq!(open_html_path_syntax(p), Ok(()), "{p}");
        }
    }

    #[test]
    fn open_html_syntax_refuses_every_class() {
        use OpenHtmlRefusal::*;
        for (p, want) in [
            // another extension, or html not LAST
            ("D:/a/x.exe", NotHtml),
            ("D:/a/x.lnk", NotHtml),
            ("D:/a/x.hta", NotHtml),
            ("D:/a/x.bat", NotHtml),
            ("D:/a/x.html.exe", NotHtml),
            ("D:/a/x.htm.lnk", NotHtml),
            ("D:/a/xhtml", NotHtml),
            ("D:/a/.html", NotHtml),
            ("D:/a/x.html5", NotHtml),
            ("D:/a/x.shtml", NotHtml),
            ("D:/a/x.ht\u{200b}ml", NotHtml),
            ("D:/a/x\u{ff0e}html", NotHtml),
            // trailing dot / space (Windows drops them, so the name would change)
            ("D:/a/a.html.", TrailingDotOrSpace),
            ("D:/a/a.html ", TrailingDotOrSpace),
            ("D:/a/a.html. . ", TrailingDotOrSpace),
            ("D:/dir./a.html", TrailingDotOrSpace),
            ("D:/dir /a.html", TrailingDotOrSpace),
            // encodings and control characters left after the one decoding
            ("D:/a/a%2ehtml", Encoded),
            ("D:/a/a.ht%6dl", Encoded),
            ("D:%5ca.html", Encoded),
            ("D:/a/a.html%00", Encoded),
            ("D:/a/a.html%2520", Encoded),
            ("D:/a/a.html\u{0}.exe", Encoded),
            ("D:/a/a\n.html", Encoded),
            ("D:/a/a\u{7f}.html", Encoded),
            // UNC, network and device forms
            (r"\\server\share\a.html", NetworkPath),
            ("//host/share/a.html", NetworkPath),
            (r"\\?\C:\a.html", NetworkPath),
            (r"\\.\C:\a.html", NetworkPath),
            (r"\\?\UNC\server\share\a.html", NetworkPath),
            (r"/\host\a.html", NetworkPath),
            // relative, drive-relative, rooted without a drive, a URL
            ("a.html", NotAbsoluteDrivePath),
            ("./a.html", NotAbsoluteDrivePath),
            ("../a.html", NotAbsoluteDrivePath),
            ("dir/a.html", NotAbsoluteDrivePath),
            ("C:a.html", NotAbsoluteDrivePath),
            ("/a.html", NotAbsoluteDrivePath),
            (r"\a.html", NotAbsoluteDrivePath),
            ("/D:/a.html", NotAbsoluteDrivePath),
            ("file:///C:/a.html", NotAbsoluteDrivePath),
            ("http://example.org/a.html", NotAbsoluteDrivePath),
            ("javascript:alert(1)//.html", NotAbsoluteDrivePath),
            ("", NotAbsoluteDrivePath),
            ("1:/a.html", NotAbsoluteDrivePath),
            // dot and empty segments
            ("D:/a/../b.html", DotSegment),
            ("D:/a/./b.html", DotSegment),
            ("D:/a//b.html", DotSegment),
            ("D:/..", DotSegment),
            ("D:/a/b.html/", DotSegment),
            // characters Windows does not allow in a name (':' = an alternate data stream)
            ("D:/a/a.html::$DATA", BadCharacter),
            ("D:/a/a.exe:x.html", BadCharacter),
            ("D:/a/<x>.html", BadCharacter),
            ("D:/a/b?.html", BadCharacter),
            ("D:/a/*.html", BadCharacter),
            ("D:/a/\"x\".html", BadCharacter),
            ("D:/a/x|y.html", BadCharacter),
            // devices
            ("D:/a/NUL.html", DeviceName),
            ("D:/CON/a.html", DeviceName),
            ("D:/a/com1.html", DeviceName),
            ("D:/a/LPT9.htm", DeviceName),
            ("D:/a/COM\u{b9}.html", DeviceName),
            ("D:/a/aux .html", DeviceName),
        ] {
            assert_eq!(open_html_path_syntax(p), Err(want), "{p:?}");
        }
    }

    /// A scratch folder of this test's own, its canonical (`\\?\`-less) spelling.
    fn open_html_scratch(tag: &str) -> std::path::PathBuf {
        let nanos = std::time::SystemTime::now().duration_since(std::time::UNIX_EPOCH).unwrap().as_nanos();
        let dir = std::env::temp_dir().join(format!("kaarne-t4d-{tag}-{}-{nanos}", std::process::id()));
        std::fs::create_dir_all(&dir).unwrap();
        let canonical = std::fs::canonicalize(&dir).unwrap();
        std::path::PathBuf::from(strip_verbatim(canonical.to_str().unwrap()).expect("a drive path"))
    }

    #[test]
    fn open_html_file_admits_an_existing_regular_file_and_refuses_the_rest() {
        let base = open_html_scratch("file");
        let s = |p: &std::path::Path| p.to_str().unwrap().to_owned();
        let file = base.join("SITE rail next.html");
        std::fs::write(&file, "<link rel=stylesheet href=site-mock.css><p>x</p>").unwrap();
        // the path, its forward-slash spelling, another case: the same file, launched by its real name
        assert_eq!(open_html_file(&s(&file)), Ok(file.clone()));
        assert_eq!(open_html_file(&s(&file).replace('\\', "/")), Ok(file.clone()));
        let other_case = s(&file).replace("SITE rail next.html", "site RAIL NEXT.HTML");
        assert_eq!(open_html_file(&other_case), Ok(file.clone()), "the launched name is the one on disk");
        // missing
        assert_eq!(open_html_file(&s(&base.join("nope.html"))), Err(OpenHtmlRefusal::Missing));
        assert_eq!(open_html_file(&s(&base.join("no-dir").join("a.html"))), Err(OpenHtmlRefusal::Missing));
        // a directory, even named a.html
        let dir = base.join("a.html");
        std::fs::create_dir(&dir).unwrap();
        assert_eq!(open_html_file(&s(&dir)), Err(OpenHtmlRefusal::NotARegularFile));
        // a file link (needs Developer Mode or the right; skipped -- and said -- when it cannot be made)
        let link = base.join("link.html");
        match std::os::windows::fs::symlink_file(&file, &link) {
            Ok(()) => assert_eq!(open_html_file(&s(&link)), Err(OpenHtmlRefusal::NotARegularFile)),
            Err(err) => eprintln!("open_html: symlink case not run here ({err})"),
        }
        // a junction on the way: the path resolves elsewhere
        let real = base.join("real");
        std::fs::create_dir(&real).unwrap();
        std::fs::write(real.join("b.html"), "<p>b</p>").unwrap();
        let junction = base.join("jn");
        let made = std::process::Command::new("cmd")
            .args(["/C", "mklink", "/J"])
            .arg(&junction)
            .arg(&real)
            .output()
            .map(|o| o.status.success())
            .unwrap_or(false);
        if made {
            assert_eq!(open_html_file(&s(&junction.join("b.html"))), Err(OpenHtmlRefusal::NotCanonical));
            assert_eq!(open_html_file(&s(&real.join("b.html"))), Ok(real.join("b.html")));
        } else {
            eprintln!("open_html: junction case not run here (mklink /J failed)");
        }
        // the full rule: an existing .exe never reaches the file system check or the daemon
        let exe = base.join("x.html.exe");
        std::fs::write(&exe, "MZ").unwrap();
        let asked = std::cell::Cell::new(0);
        let request = |p: &std::path::Path| OpenHtmlRequest { path: s(p), token: "tok".into() };
        let ask = |_: &Url, _: &str, _: &str| {
            asked.set(asked.get() + 1);
            Ok(())
        };
        assert_eq!(admit_open_html(&request(&exe), &server(), ask), Err(OpenHtmlRefusal::NotHtml));
        assert_eq!(admit_open_html(&request(&dir), &server(), ask), Err(OpenHtmlRefusal::NotARegularFile));
        assert_eq!(admit_open_html(&request(&base.join("nope.html")), &server(), ask), Err(OpenHtmlRefusal::Missing));
        assert_eq!(asked.get(), 0, "the daemon is asked only about an existing regular .html file");
        let _ = std::fs::remove_dir(&junction);
        let _ = std::fs::remove_dir_all(&base);
    }

    // An 8.3 short name of an existing .html file names the same file by another path, and
    // canonicalize answers the long one, so the request is refused (NotCanonical) and the daemon is
    // never asked. This needs 8.3 names on the temp volume (fsutil 8dot3name). Where the volume
    // makes none, the case is skipped and says so. A subst drive is not tried: making one creates a
    // drive letter for the whole logon session, which is machine-global state.
    #[test]
    fn open_html_refuses_an_8_3_short_name_of_an_existing_file() {
        use std::os::windows::process::CommandExt;
        let base = open_html_scratch("short-name-case");
        let file = base.join("SITE rail next pinned.html");
        std::fs::write(&file, "<p>x</p>").unwrap();
        let long = file.to_str().unwrap().to_owned();
        let short = std::process::Command::new("cmd")
            .raw_arg(format!("/D /C for %I in (\"{long}\") do @echo %~sI"))
            .output()
            .ok()
            .filter(|o| o.status.success())
            .map(|o| String::from_utf8_lossy(&o.stdout).trim().to_owned())
            .unwrap_or_default();
        if short.is_empty() || short.eq_ignore_ascii_case(&long) || !std::path::Path::new(&short).is_file() {
            eprintln!("open_html: 8.3 short-name case not run here (no short name for {long}: {short:?})");
        } else {
            assert_eq!(open_html_file(&short), Err(OpenHtmlRefusal::NotCanonical), "{short}");
            assert_eq!(open_html_file(&short.replace('\\', "/")), Err(OpenHtmlRefusal::NotCanonical), "{short}");
            let asked = std::cell::Cell::new(false);
            let request = OpenHtmlRequest { path: short.clone(), token: "tok".into() };
            let out = admit_open_html(&request, &server(), |_, _, _| {
                asked.set(true);
                Ok(())
            });
            assert!(out.is_err(), "{short}: {out:?}");
            assert!(!asked.get(), "a short name is refused before the daemon is asked");
            assert_eq!(open_html_file(&long), Ok(file.clone()), "the long name is admitted");
        }
        let _ = std::fs::remove_dir_all(&base);
    }

    #[test]
    fn open_html_admits_only_what_the_content_route_serves_and_launches_the_checked_file() {
        let base = open_html_scratch("admit");
        let file = base.join("SITE a #1 & b.html");
        std::fs::write(&file, "<p>x</p>").unwrap();
        let request = OpenHtmlRequest { path: file.to_str().unwrap().replace('\\', "/"), token: "tok-1".into() };
        let seen = std::cell::RefCell::new(Vec::new());
        // the daemon refuses (404 / 415 / ...): refused, nothing launched
        let out = admit_open_html(&request, &server(), |srv, p, t| {
            seen.borrow_mut().push((srv.as_str().to_owned(), p.to_owned(), t.to_owned()));
            Err(OpenHtmlRefusal::NotServed)
        });
        assert_eq!(out, Err(OpenHtmlRefusal::NotServed));
        // the shell asks its OWN server, with the page's exact path and token
        assert_eq!(seen.borrow()[0], ("http://127.0.0.1:8779/".to_owned(), request.path.clone(), "tok-1".to_owned()));
        // the daemon serves it: the canonical path, as one plain file URL
        let (canonical, url) = admit_open_html(&request, &server(), |_, _, _| Ok(())).unwrap();
        assert_eq!(canonical, file);
        let s = url.as_str();
        assert!(s.starts_with("file:///"), "{s}");
        assert!(s.ends_with("/SITE%20a%20%231%20&%20b.html"), "{s}");
        assert!(!s.chars().any(|c| c == '"' || c == ' ' || c.is_control()), "{s}");
        assert_eq!(url.to_file_path().unwrap(), file, "the URL names exactly the checked file");
        let _ = std::fs::remove_dir_all(&base);
    }

    /// A stand-in daemon: answers each connection with the next status, records each request head.
    fn content_route_stand_in(statuses: Vec<u16>) -> (Url, std::thread::JoinHandle<Vec<String>>) {
        use std::io::{Read, Write};
        let listener = std::net::TcpListener::bind("127.0.0.1:0").unwrap();
        let port = listener.local_addr().unwrap().port();
        let handle = std::thread::spawn(move || {
            let mut heads = Vec::new();
            for status in statuses {
                let (mut conn, _) = listener.accept().unwrap();
                let mut buf = Vec::new();
                let mut chunk = [0u8; 1024];
                while !buf.windows(4).any(|w| w == b"\r\n\r\n") {
                    let n = conn.read(&mut chunk).unwrap();
                    if n == 0 {
                        break;
                    }
                    buf.extend_from_slice(&chunk[..n]);
                }
                heads.push(String::from_utf8_lossy(&buf).into_owned());
                let body = if status == 200 { "{\"text\":\"<\"}" } else { "{}" };
                let extra = if status == 302 { "Location: http://127.0.0.1:1/api/content/file\r\n" } else { "" };
                let _ = write!(conn, "HTTP/1.1 {status} X\r\n{extra}Content-Type: application/json\r\nContent-Length: {}\r\nConnection: close\r\n\r\n{body}", body.len());
            }
            heads
        });
        (u(&format!("http://127.0.0.1:{port}")), handle)
    }

    #[test]
    fn open_html_content_route_check_is_the_shells_own_request_and_only_a_200_admits() {
        let (srv, handle) = content_route_stand_in(vec![200, 404, 415, 413, 401, 403, 302, 500]);
        let path = "C:/work/proj/Vault/Plans/Active/SITE-MOCKUPS - mockups/SITE-rail-next-pinned-all.html";
        assert_eq!(ask_content_route(&srv, path, "tok-xyz"), Ok(()));
        for status in [404, 415, 413, 401, 403, 302, 500] {
            assert_eq!(ask_content_route(&srv, path, "tok-xyz"), Err(OpenHtmlRefusal::NotServed), "{status}");
        }
        let heads = handle.join().unwrap();
        assert_eq!(heads.len(), 8, "one request each, the redirect not followed");
        for head in &heads {
            let first = head.lines().next().unwrap();
            assert_eq!(
                first,
                "GET /api/content/file?path=C%3A%2Fwork%2Fproj%2FVault%2FPlans%2FActive%2FSITE-MOCKUPS+-+mockups%2FSITE-rail-next-pinned-all.html&maxBytes=1 HTTP/1.1"
            );
            assert!(head.lines().any(|l| l.eq_ignore_ascii_case("authorization: Bearer tok-xyz")), "{head}");
        }
        // nobody listening: refused
        let free = std::net::TcpListener::bind("127.0.0.1:0").unwrap();
        let port = free.local_addr().unwrap().port();
        drop(free);
        assert_eq!(
            ask_content_route(&u(&format!("http://127.0.0.1:{port}")), path, "t"),
            Err(OpenHtmlRefusal::ContentRouteUnreachable)
        );
        // the request URL is built on the shell's server URL, never on anything from the page
        assert_eq!(
            content_route_url(&u("http://127.0.0.1:8779/#/x?y"), "D:/a b.html").as_str(),
            "http://127.0.0.1:8779/api/content/file?path=D%3A%2Fa+b.html&maxBytes=1"
        );
    }

    #[test]
    fn open_html_refusal_reasons_carry_no_request_data() {
        use OpenHtmlRefusal::*;
        for r in [
            NotTheRequest, NoCredential, ServerNotLocal, Encoded, NotAbsoluteDrivePath, NetworkPath, DotSegment,
            BadCharacter, TrailingDotOrSpace, DeviceName, NotHtml, Missing, NotARegularFile, NotCanonical, NotServed,
            ContentRouteUnreachable, NoBrowser,
        ] {
            let reason = r.reason();
            assert!(!reason.is_empty() && !reason.contains('"') && !reason.contains('\\'), "{r:?}");
        }
    }
}
