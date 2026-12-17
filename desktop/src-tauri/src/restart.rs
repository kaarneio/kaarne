// SPDX-License-Identifier: AGPL-3.0-or-later
// "Restart Kaarne server…".
//
// A frozen daemon cannot serve HTTP, so the restart cannot be an /api call:
// the shell runs the daemon's own executable with `--restart --port <port>
// --json` (DaemonControl.cpp run_restart), which asks the daemon to stop,
// kills ONLY the record's creation-time-verified process if it is stuck,
// waits for the port, and starts the new daemon with the launch context the
// old one recorded.
//
// Deliberately NATIVE ONLY (Overseer ruling on the design note, owner to
// confirm): the menu item and two MessageBoxW dialogs are all Rust-side.
// There is no Tauri command and capabilities/default.json still grants the
// remote-origin page nothing — a page-callable "restart the daemon" would be
// reachable by anything the daemon serves.
//
// Which daemon: daemon-process.json in the daemon's home folder (record_path)
// (exe, pid, port, creationTime). Refused unless this window's server URL
// is on this computer AND on the record's port, and the record's exe is a
// kaarne.exe.

use serde_json::Value;
use std::ffi::OsString;
use std::path::{Path, PathBuf};
use tauri::Url;

/// The prefix of a variable (Brand.hpp kEnvPrefix). No other spelling is read.
pub const ENV_PREFIX: &str = "KAARNE_";

/// `name` is without its prefix ("HOME"): KAARNE_HOME. Set but empty counts as set, like Brand.cpp's brand_env.
pub fn brand_env(name: &str) -> Option<OsString> {
    brand_env_from(name, &|full| std::env::var_os(full))
}

fn brand_env_from(name: &str, lookup: &dyn Fn(&str) -> Option<OsString>) -> Option<OsString> {
    lookup(&format!("{ENV_PREFIX}{name}"))
}

pub const MENU_ID: &str = "restart-server";
pub const MENU_LABEL: &str = "Restart Kaarne server…";

#[derive(Debug, Clone, PartialEq)]
pub struct DaemonRecord {
    pub exe: String,
    pub pid: u64,
    pub port: u16,
}

// The daemon's home folder: KAARNE_HOME as it stands, else the default folder under the profile (Brand.hpp's folder
// name, RootsConfig.cpp's home dir). Read only: the daemon never moves or renames this folder either (HomeMigration.hpp),
// and no other folder name is looked at.
const HOME_DIR_NAME: &str = ".kaarne";

/// daemon-process.json in the daemon's home folder: KAARNE_HOME when it is not empty, else .kaarne under
/// %USERPROFILE%. Resolved on every call, never cached. None without
/// either: the daemon then takes its own current directory, which this process cannot know.
pub fn record_path() -> Option<PathBuf> {
    record_path_from(&|full| std::env::var_os(full))
}

fn record_path_from(lookup: &dyn Fn(&str) -> Option<OsString>) -> Option<PathBuf> {
    let home = match brand_env_from("HOME", lookup).filter(|value| !value.is_empty()) {
        Some(home) => PathBuf::from(home),
        None => PathBuf::from(lookup("USERPROFILE").filter(|value| !value.is_empty())?).join(HOME_DIR_NAME),
    };
    Some(home.join("daemon-process.json"))
}

pub fn parse_record(text: &str) -> Result<DaemonRecord, String> {
    let value: Value = serde_json::from_str(text).map_err(|err| format!("it is not valid JSON ({err})"))?;
    let exe = value
        .get("exe")
        .and_then(Value::as_str)
        .filter(|exe| !exe.is_empty())
        .ok_or("it names no \"exe\"")?
        .to_owned();
    let pid = value.get("pid").and_then(Value::as_u64).ok_or("it names no \"pid\"")?;
    let port = value
        .get("port")
        .and_then(Value::as_u64)
        .filter(|port| (1..=65535).contains(port))
        .ok_or("it names no valid \"port\"")? as u16;
    // The identity --restart checks before it would ever kill anything.
    value
        .get("creationTime")
        .and_then(Value::as_u64)
        .ok_or("it has no \"creationTime\" (written by a build without process identity)")?;
    Ok(DaemonRecord { exe, pid, port })
}

fn is_daemon_exe(exe: &str) -> bool {
    Path::new(exe)
        .file_name()
        .and_then(|name| name.to_str())
        .is_some_and(|name| name.eq_ignore_ascii_case("kaarne.exe"))
}

/// Ok only for a server on this computer, on the record's port, run by a
/// kaarne.exe.
pub fn check_target(server_url: &Url, record: &DaemonRecord) -> Result<(), String> {
    let host = server_url.host_str().unwrap_or("");
    if !matches!(host, "localhost" | "127.0.0.1" | "[::1]" | "::1") {
        return Err(format!(
            "This window shows {server_url}, which is not a Kaarne server on this computer. Restart that server on the machine it runs on."
        ));
    }
    if server_url.port_or_known_default() != Some(record.port) {
        return Err(format!(
            "This window shows {server_url}, but daemon-process.json names the server on port {} — refusing to restart a different server.",
            record.port
        ));
    }
    if !is_daemon_exe(&record.exe) {
        return Err(format!("daemon-process.json names \"{}\", which is not a kaarne.exe — refusing to run it.", record.exe));
    }
    Ok(())
}

pub fn confirm_text(record: &DaemonRecord) -> String {
    format!(
        "Restart the Kaarne server on port {port} (pid {pid})?\n\n\
         ALL RUNNING AGENTS WILL END: every agent session this server runs stops with it.\n\n\
         The server is asked to stop first. If it is frozen — not stopping and not making progress after 30 s — \
         that recorded process (pid {pid}, and nothing else) is terminated. Then a new server is started the way the old one was launched.",
        port = record.port,
        pid = record.pid
    )
}

pub struct Outcome {
    pub ok: bool,
    pub text: String,
}

fn last_json_object(stdout: &str) -> Option<Value> {
    stdout
        .lines()
        .filter_map(|line| serde_json::from_str::<Value>(line.trim()).ok())
        .filter(Value::is_object)
        .last()
}

fn tail(text: &str, lines: usize) -> String {
    let all: Vec<&str> = text.lines().filter(|line| !line.trim().is_empty()).collect();
    all[all.len().saturating_sub(lines)..].join("\n")
}

/// What `kaarne.exe --restart --json` said, as dialog text.
pub fn describe_outcome(exit_code: Option<i32>, stdout: &str, stderr: &str) -> Outcome {
    let Some(report) = last_json_object(stdout) else {
        let code = exit_code.map_or("none (killed?)".to_owned(), |code| code.to_string());
        return Outcome {
            ok: false,
            text: format!("kaarne --restart exited (code {code}) without a result.\n\n{}", tail(stderr, 12)),
        };
    };
    let number = |key: &str| report.get(key).and_then(Value::as_u64);
    let port = number("port").map_or("?".to_owned(), |port| port.to_string());
    let mut lines = Vec::new();
    match report.get("stopped").and_then(Value::as_str).unwrap_or("") {
        "clean" => lines.push("The previous server stopped cleanly.".to_owned()),
        "killed" => {
            let reason = match report.get("killReason").and_then(Value::as_str) {
                Some("hard-cap") => "it was still running at the time limit",
                _ => "it was not stopping and not making progress",
            };
            lines.push(format!(
                "Previous daemon did not stop, killed pid {} ({reason}).",
                number("killedPid").map_or("?".to_owned(), |pid| pid.to_string())
            ));
        }
        "none" => lines.push(format!("No server was running on port {port}.")),
        "not-stopped" => lines.push("The previous server did NOT stop and was NOT killed.".to_owned()),
        other => lines.push(format!("Unexpected result: stopped = \"{other}\".")),
    }
    if let Some(pid) = number("newPid") {
        lines.push(format!("New server: pid {pid} on port {port}."));
    }
    if report.get("launchContext").and_then(Value::as_str) == Some("inherited") {
        lines.push("Note: the old server's record carried no launch settings, so the new one was started with this window's environment.".to_owned());
    }
    if let Some(error) = report.get("error").and_then(Value::as_str) {
        lines.push(format!("Error: {error}"));
    }
    let ok = exit_code == Some(0);
    if !ok {
        lines.push(format!(
            "\nExit code {}.\n{}",
            exit_code.map_or("none".to_owned(), |code| code.to_string()),
            tail(stderr, 12)
        ));
    }
    Outcome { ok, text: lines.join("\n") }
}

#[cfg(windows)]
mod native {
    use super::*;
    use std::os::windows::process::CommandExt;
    use std::process::{Command, Stdio};
    use std::sync::atomic::{AtomicBool, Ordering};
    use tauri::Manager;
    use windows_sys::Win32::UI::WindowsAndMessaging::{
        MessageBoxW, IDOK, MB_DEFBUTTON2, MB_ICONERROR, MB_ICONINFORMATION, MB_ICONWARNING, MB_OK, MB_OKCANCEL, MB_SETFOREGROUND,
        MB_TOPMOST,
    };

    const CAPTION: &str = "Restart Kaarne server";
    const CREATE_NO_WINDOW: u32 = 0x0800_0000;
    static RUNNING: AtomicBool = AtomicBool::new(false);

    fn message_box(text: &str, style: u32) -> i32 {
        let wide = |s: &str| s.encode_utf16().chain(std::iter::once(0)).collect::<Vec<u16>>();
        let (text, caption) = (wide(text), wide(CAPTION));
        // SAFETY: both buffers are NUL-terminated and outlive the call; a
        // null owner is allowed (the box is top-most instead).
        unsafe { MessageBoxW(std::ptr::null_mut(), text.as_ptr(), caption.as_ptr(), style | MB_SETFOREGROUND | MB_TOPMOST) }
    }

    fn load_record() -> Result<DaemonRecord, String> {
        let path = record_path().ok_or("None of KAARNE_HOME and USERPROFILE is set, so there is no daemon-process.json to read.")?;
        let text = std::fs::read_to_string(&path)
            .map_err(|err| format!("Cannot read {} ({err}). Is a Kaarne server running on this computer?", path.display()))?;
        parse_record(&text).map_err(|err| format!("{} cannot be used: {err}.", path.display()))
    }

    fn restart(app: &tauri::AppHandle, server_url: &Url) {
        let record = match load_record().and_then(|record| check_target(server_url, &record).map(|()| record)) {
            Ok(record) => record,
            Err(err) => {
                message_box(&err, MB_OK | MB_ICONERROR);
                return;
            }
        };
        if message_box(&confirm_text(&record), MB_OKCANCEL | MB_ICONWARNING | MB_DEFBUTTON2) != IDOK {
            return;
        }
        let output = Command::new(&record.exe)
            .args(["--restart", "--port", &record.port.to_string(), "--json"])
            .stdin(Stdio::null())
            .creation_flags(CREATE_NO_WINDOW)
            .output();
        let outcome = match output {
            Ok(output) => describe_outcome(
                output.status.code(),
                &String::from_utf8_lossy(&output.stdout),
                &String::from_utf8_lossy(&output.stderr),
            ),
            Err(err) => Outcome { ok: false, text: format!("Could not run {}: {err}", record.exe) },
        };
        message_box(&outcome.text, MB_OK | if outcome.ok { MB_ICONINFORMATION } else { MB_ICONERROR });
        if outcome.ok {
            if let Some(window) = app.get_webview_window("main") {
                let _ = window.navigate(server_url.clone());
            }
        }
    }

    /// The menu item's action. Off the UI thread: --restart may take up to
    /// ~100 s against a frozen daemon. One at a time.
    pub fn start(app: tauri::AppHandle, server_url: Url) {
        if RUNNING.swap(true, Ordering::SeqCst) {
            message_box("A restart is already in progress.", MB_OK | MB_ICONINFORMATION);
            return;
        }
        std::thread::spawn(move || {
            restart(&app, &server_url);
            RUNNING.store(false, Ordering::SeqCst);
        });
    }
}

#[cfg(windows)]
pub use native::start;

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn a_variable_is_read_in_its_kaarne_spelling_only() {
        let with = |entries: &'static [(&'static str, &'static str)]| {
            brand_env_from("HOME", &|full| entries.iter().find(|(name, _)| *name == full).map(|(_, value)| OsString::from(value)))
        };
        assert_eq!(with(&[("KAARNE_HOME", "new")]), Some(OsString::from("new")));
        assert_eq!(with(&[("OTHER_HOME", "other")]), None, "another spelling is not read");
        assert_eq!(with(&[("OTHER_HOME", "other"), ("KAARNE_HOME", "new")]), Some(OsString::from("new")));
        assert_eq!(with(&[("OTHER_HOME", "other"), ("KAARNE_HOME", "")]), Some(OsString::from("")), "set but empty counts as set");
        assert_eq!(with(&[("HOME", "neither")]), None);
    }

    /// A folder under the temp directory that stands in for a profile; removed when the test ends.
    struct Scratch(PathBuf);

    impl Scratch {
        /// `entries` are relative paths to create: a folder when it ends in '/', else a file.
        fn new(tag: &str, entries: &[&str]) -> Scratch {
            let root = std::env::temp_dir().join(format!("kaarne-desktop-test-record-{tag}-{}", std::process::id()));
            let _ = std::fs::remove_dir_all(&root);
            std::fs::create_dir_all(&root).unwrap();
            for entry in entries {
                let path = root.join(entry);
                if entry.ends_with('/') {
                    std::fs::create_dir_all(&path).unwrap();
                } else {
                    std::fs::create_dir_all(path.parent().unwrap()).unwrap();
                    std::fs::write(&path, "x").unwrap();
                }
            }
            Scratch(root)
        }
    }

    impl Drop for Scratch {
        fn drop(&mut self) {
            let _ = std::fs::remove_dir_all(&self.0);
        }
    }

    /// record_path in an environment that holds exactly `variables`.
    fn record_path_with(variables: &[(&str, &Path)]) -> Option<PathBuf> {
        record_path_from(&|full| variables.iter().find(|(name, _)| *name == full).map(|(_, value)| value.as_os_str().to_owned()))
    }

    #[test]
    fn with_no_home_variable_the_record_is_looked_for_in_dot_kaarne_under_the_profile_and_nowhere_else() {
        let profile = Scratch::new("found", &[".kaarne/"]);
        let written = r#"{"pid":4242,"port":8779,"creationTime":134,"exe":"C:\\work\\proj\\build\\kaarne.exe"}"#;
        std::fs::write(profile.0.join(".kaarne").join("daemon-process.json"), written).unwrap();
        let path = record_path_with(&[("USERPROFILE", &profile.0)]).unwrap();
        assert_eq!(path, profile.0.join(".kaarne").join("daemon-process.json"));
        assert_eq!(parse_record(&std::fs::read_to_string(path).unwrap()), Ok(record(8779)));

        // What the profile holds does not matter: another folder is never looked at, even when it holds the only
        // database, the only state or the pointer of a move (C2b-B12; the daemon's own folder rule is its job).
        let table: &[(&str, &[&str])] = &[
            ("a fresh profile", &[]),
            ("another name is a file", &[".other"]),
            ("another folder alone, empty", &[".other/"]),
            ("another folder alone, with a record", &[".other/daemon-process.json"]),
            ("another folder alone, only the pointer", &[".other/MOVED-TO"]),
            ("another folder alone, the pointer beside data", &[".other/MOVED-TO", ".other/kaarne.db"]),
            ("a database in .kaarne and one in another folder", &[".kaarne/kaarne.db", ".other/kaarne.db"]),
            ("a database in another folder beside state in .kaarne", &[".kaarne/logs/a.log", ".other/kaarne.db"]),
            (".kaarne holds only tracked files, another folder holds state", &[".kaarne/build.json", ".other/daemon.json"]),
            (".kaarne holds only a journal, another folder holds state", &[".kaarne/MOVING-TO", ".other/daemon.json"]),
            ("another folder holds state and a record", &[".other/daemon.json", ".other/daemon-process.json"]),
        ];
        for (index, (row, entries)) in table.iter().enumerate() {
            let profile = Scratch::new(&format!("table-{index}"), entries);
            let found = record_path_with(&[("USERPROFILE", &profile.0)]);
            assert_eq!(found, Some(profile.0.join(".kaarne").join("daemon-process.json")), "{row}");
        }

        // The daemon would use its own current directory here, which this process cannot know.
        assert_eq!(record_path_with(&[]), None);
        assert_eq!(record_path_with(&[("USERPROFILE", Path::new(""))]), None);
    }

    #[test]
    fn a_home_variable_names_the_records_folder_as_it_stands_and_only_the_kaarne_spelling_counts() {
        let root = Scratch::new(
            "variable",
            &["profile/.kaarne/", "plain/.other/config.json", "moved/.other/MOVED-TO", "moved/.kaarne/", "private/scratch/MOVED-TO", "private/.kaarne/"],
        );
        let profile = root.0.join("profile");
        let at = |home: &str| root.0.join(home);
        // (what, the variable, its value, the folder the record is looked for in)
        let table = [
            ("no pointer", "KAARNE_HOME", at("plain/.other"), at("plain/.other")),
            ("a folder that does not exist", "KAARNE_HOME", at("none/home"), at("none/home")),
            ("another name", "KAARNE_HOME", at("private/scratch"), at("private/scratch")),
            // The value is the folder. A pointer in it is not followed to a sibling any more.
            ("a folder with a pointer and a .kaarne sibling", "KAARNE_HOME", at("moved/.other"), at("moved/.other")),
            ("the same, trailing separator", "KAARNE_HOME", at("moved/.other").join(""), at("moved/.other")),
            // Another spelling of the variable is not read: the folder is the profile's .kaarne.
            ("another variable spelling", "OTHER_HOME", at("moved/.other"), profile.join(".kaarne")),
            ("another variable spelling, a plain folder", "OTHER_HOME", at("plain/.other"), profile.join(".kaarne")),
        ];
        for (row, variable, value, folder) in &table {
            let found = record_path_with(&[(variable, value), ("USERPROFILE", &profile)]);
            assert_eq!(found, Some(folder.join("daemon-process.json")), "{row}");
        }

        // Set but empty: another variable is not read, and the empty KAARNE_HOME counts as no home variable.
        let other = at("plain/.other");
        let found = record_path_with(&[("KAARNE_HOME", Path::new("")), ("OTHER_HOME", &other), ("USERPROFILE", &profile)]);
        assert_eq!(found, Some(profile.join(".kaarne").join("daemon-process.json")));
        // Only another variable and no profile: nothing to read.
        assert_eq!(record_path_with(&[("OTHER_HOME", &other)]), None);
    }

    fn record(port: u16) -> DaemonRecord {
        DaemonRecord { exe: r"C:\work\proj\build\kaarne.exe".to_owned(), pid: 4242, port }
    }

    #[test]
    fn parse_record_reads_the_daemons_own_fields_and_refuses_incomplete_ones() {
        let parsed = parse_record(r#"{"pid":4242,"port":8779,"creationTime":134,"exe":"C:\\work\\proj\\build\\kaarne.exe"}"#).unwrap();
        assert_eq!(parsed, record(8779));
        assert!(parse_record(r#"{"pid":1,"port":8779,"exe":"kaarne.exe"}"#).is_err()); // no creationTime
        assert!(parse_record(r#"{"pid":1,"port":0,"creationTime":1,"exe":"kaarne.exe"}"#).is_err());
        assert!(parse_record(r#"{"pid":1,"port":8779,"creationTime":1}"#).is_err());
        assert!(parse_record("{not json").is_err());
    }

    #[test]
    fn only_a_server_on_this_computer_on_the_records_port_run_by_kaarne_exe_is_restarted() {
        let local = |text: &str| Url::parse(text).unwrap();
        assert!(check_target(&local("http://127.0.0.1:8779"), &record(8779)).is_ok());
        assert!(check_target(&local("http://localhost:8779/#/board"), &record(8779)).is_ok());
        assert!(check_target(&local("http://[::1]:8779"), &record(8779)).is_ok());
        assert!(check_target(&local("http://192.168.1.20:8779"), &record(8779)).is_err());
        assert!(check_target(&local("http://127.0.0.1:18779"), &record(8779)).is_err());
        assert!(check_target(&local("http://127.0.0.1"), &record(8779)).is_err()); // port 80
        let mut other = record(8779);
        other.exe = r"C:\Windows\System32\cmd.exe".to_owned();
        assert!(check_target(&local("http://127.0.0.1:8779"), &other).is_err());
    }

    #[test]
    fn a_record_run_by_kaarne_exe_is_restarted_and_nothing_else_is() {
        let local = Url::parse("http://127.0.0.1:8779").unwrap();
        let named = |exe: &str| {
            let mut target = record(8779);
            target.exe = exe.to_owned();
            target
        };
        for exe in [r"C:\work\proj\build\kaarne.exe", r"D:\x\KAARNE.EXE", "kaarne.exe"] {
            assert!(check_target(&local, &named(exe)).is_ok(), "{exe}");
        }
        for exe in [
            r"D:\x\kaarne_tests.exe",
            r"D:\x\kaarne-desktop.exe",
            r"D:\x\kaarned.exe",
            r"D:\kaarne.exe\cmd.exe",
            "kaarne",
        ] {
            let err = check_target(&local, &named(exe)).unwrap_err();
            assert_eq!(err, format!("daemon-process.json names \"{exe}\", which is not a kaarne.exe — refusing to run it."));
        }
    }

    #[test]
    fn the_confirm_dialog_says_every_agent_ends_and_names_the_pid() {
        let text = confirm_text(&record(8779));
        assert!(text.contains("ALL RUNNING AGENTS WILL END"));
        assert!(text.contains("pid 4242"));
        assert!(text.contains("port 8779"));
    }

    #[test]
    fn the_outcome_names_a_killed_pid_a_clean_stop_and_the_new_pid() {
        let killed = describe_outcome(
            Some(0),
            "{\"stopped\":\"killed\",\"killedPid\":57744,\"killReason\":\"stuck\",\"newPid\":61000,\"port\":8779,\"launchContext\":\"record\",\"exitCode\":0}\n",
            "",
        );
        assert!(killed.ok);
        assert!(killed.text.contains("Previous daemon did not stop, killed pid 57744"));
        assert!(killed.text.contains("New server: pid 61000 on port 8779."));

        let clean = describe_outcome(Some(0), "{\"stopped\":\"clean\",\"newPid\":5,\"port\":8779,\"launchContext\":\"inherited\"}", "");
        assert!(clean.ok);
        assert!(clean.text.contains("stopped cleanly"));
        assert!(clean.text.contains("this window's environment"));

        let failed = describe_outcome(
            Some(4),
            "{\"stopped\":\"not-stopped\",\"port\":8779,\"error\":\"pid(s) 7 were NOT killed\"}",
            "line one\nkaarne --restart: pid(s) 7 ...\n",
        );
        assert!(!failed.ok);
        assert!(failed.text.contains("did NOT stop"));
        assert!(failed.text.contains("Exit code 4."));

        let nothing = describe_outcome(None, "", "boom\n");
        assert!(!nothing.ok);
        assert!(nothing.text.contains("without a result"));
        assert!(nothing.text.contains("boom"));
    }
}
