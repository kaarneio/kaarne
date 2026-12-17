// SPDX-License-Identifier: AGPL-3.0-or-later
// The alert's Restart: START ONLY.
//
// `kaarne.exe --restart` (restart.rs) stops the old daemon first and, when it
// is stuck, terminates the record's process. Against a daemon that is
// verifiably dead it does neither -- but it is not start-only by
// construction: if something is alive on the port by the time it looks (a
// person restarted the server a moment earlier, the daemon was only frozen),
// it signals it and eventually ends that process. The alert's button must
// never be able to do that, so it does not use --restart.
//
// It runs what scripts/dev/deploy-build.bat / scripts/dev/run-live-server.bat run to bring the
// server up -- `<kaarne.exe> --detach --port <p>` -- with the launch context the
// dead daemon recorded in daemon-process.json (cwd + the KAARNE_* paths and
// ports, exactly the set DaemonControl.cpp's launch_env_names() replays), so
// the new daemon opens the same database and web root. Only the KAARNE_*
// names are read: a record entry under any other name replays nothing.
// `--detach` signals and ends nothing; if a daemon is already up it just says
// so.
//
// Before it spawns anything it re-checks that the daemon really is gone: the
// port is silent AND the record's process (pid + creation time) is not alive.
// After it spawns, it re-polls /api/version and reports what answered.

use crate::daemon_watch::{fetch_identity, Identity, ProcState};
use crate::restart::DaemonRecord;
use serde_json::Value;
use std::path::{Path, PathBuf};
use std::time::Duration;
use tauri::Url;

/// Mirror of DaemonControl.cpp launch_env_names(); a cargo test compares the two.
pub const LAUNCH_ENV_NAMES: [&str; 15] = [
    "KAARNE_PROJECT_ROOT",
    "KAARNE_REPO_ROOT",
    "KAARNE_WEB_ROOT",
    "KAARNE_HTTP_BIND",
    "KAARNE_HTTP_PORT",
    "KAARNE_LAN_SCOPE",
    "KAARNE_HOME",
    "KAARNE_BUILD_ROOT",
    "KAARNE_CACHE_ROOT",
    "KAARNE_WORKTREES_ROOT",
    "KAARNE_QUICK_CHAT_ROOT",
    "KAARNE_ATTACHMENTS_ROOT",
    "KAARNE_DEFAULT_WORKSPACE",
    "KAARNE_GATE_LOCK_DIR",
    "KAARNE_DAEMON_CONTROL_LOG",
];

/// Mirror of DaemonControl.cpp is_secret_env_name().
pub fn is_secret_env_name(name: &str) -> bool {
    let upper = name.to_ascii_uppercase();
    ["TOKEN", "PASSWORD", "PASSWD", "SECRET", "KEY", "DSN", "CREDENTIAL"].iter().any(|word| upper.contains(word))
}

/// What daemon-process.json records beyond what restart::parse_record reads.
#[derive(Debug, Clone, Default, PartialEq)]
pub struct LaunchContext {
    pub creation_time: Option<u64>,
    pub cwd: Option<String>,
    /// `None` = a record from before launch-context recording (nothing to replay).
    pub env: Option<Vec<(String, String)>>,
    pub server_log: Option<String>,
    pub stdout_log: Option<String>,
}

pub fn parse_launch_context(text: &str) -> LaunchContext {
    let Ok(value) = serde_json::from_str::<Value>(text) else {
        return LaunchContext::default();
    };
    let string = |key: &str| value.get(key).and_then(Value::as_str).filter(|s| !s.is_empty()).map(str::to_owned);
    let env = value.get("launchEnv").and_then(Value::as_object).map(|object| {
        object
            .iter()
            .filter_map(|(name, value)| value.as_str().map(|v| (name.clone(), v.to_owned())))
            .filter(|(name, _)| !is_secret_env_name(name))
            .collect()
    });
    LaunchContext {
        creation_time: value.get("creationTime").and_then(Value::as_u64),
        cwd: string("cwd"),
        env,
        server_log: string("serverLog"),
        stdout_log: string("stdoutLog"),
    }
}

/// The one process the Restart starts.
#[derive(Debug, Clone, PartialEq)]
pub struct StartSpec {
    pub exe: PathBuf,
    pub args: Vec<String>,
    pub cwd: Option<PathBuf>,
    pub env_set: Vec<(String, String)>,
    pub env_remove: Vec<String>,
}

/// The daemon binary beside kaarne-desktop.exe: the installed layout's copy.
pub fn installed_sibling_exe() -> Option<PathBuf> {
    let exe = std::env::current_exe().ok()?;
    Some(sibling_exe_in(exe.parent()?))
}

/// kaarne.exe in `dir`, whether or not it is there: build_start_spec reports a missing one.
fn sibling_exe_in(dir: &Path) -> PathBuf {
    dir.join("kaarne.exe")
}

/// The detached start command for the dead daemon. The exe is the one the
/// record names (the build/install copy that started it), else the kaarne.exe
/// beside this desktop -- never a hard-coded build path.
pub fn build_start_spec(
    record: &DaemonRecord,
    context: &LaunchContext,
    sibling: Option<PathBuf>,
    file_exists: &dyn Fn(&Path) -> bool,
    dir_exists: &dyn Fn(&Path) -> bool,
) -> Result<StartSpec, String> {
    let recorded = PathBuf::from(&record.exe);
    let exe = if file_exists(&recorded) {
        recorded
    } else if let Some(sibling) = sibling.filter(|path| file_exists(path)) {
        sibling
    } else {
        return Err(format!(
            "Cannot start the daemon: daemon-process.json names {}, which no longer exists, and there is no kaarne.exe beside this window's kaarne-desktop.exe.",
            record.exe
        ));
    };
    let mut env_set = Vec::new();
    let mut env_remove = Vec::new();
    let mut cwd = None;
    if let Some(recorded_env) = &context.env {
        // Mirror of DaemonControl.cpp replay_launch_env(): the KAARNE_* names only, and nothing this window inherited.
        for name in LAUNCH_ENV_NAMES {
            match recorded_env.iter().find(|(key, _)| key == name) {
                Some((_, value)) if !is_secret_env_name(name) => env_set.push((name.to_owned(), value.clone())),
                _ => env_remove.push(name.to_owned()),
            }
        }
        cwd = context.cwd.as_deref().map(PathBuf::from).filter(|dir| dir_exists(dir));
    }
    Ok(StartSpec { exe, args: vec!["--detach".to_owned(), "--port".to_owned(), record.port.to_string()], cwd, env_set, env_remove })
}

// ---------------------------------------------------------------------------
// The start, with its preflight and its re-poll.
// ---------------------------------------------------------------------------

pub struct SpawnResult {
    pub exit_code: Option<i32>,
    pub stdout: String,
    pub stderr: String,
    /// The process could not be created at all.
    pub error: Option<String>,
}

pub trait StartEnv {
    fn health(&mut self) -> Result<Identity, String>;
    /// State of the process daemon-process.json names (pid + creation time).
    fn record_process(&mut self) -> ProcState;
    fn spawn(&mut self, spec: &StartSpec) -> SpawnResult;
    fn sleep(&mut self, duration: Duration);
}

#[derive(Debug, Clone, Copy)]
pub struct Repoll {
    pub tries: u32,
    pub interval: Duration,
}

impl Default for Repoll {
    fn default() -> Self {
        // --detach already waited for /api/status; this is the independent check.
        Self { tries: 10, interval: Duration::from_secs(1) }
    }
}

#[derive(Debug, Clone, PartialEq)]
pub enum StartOutcome {
    /// Nothing was started: the daemon is answering, or its process is alive.
    Refused(String),
    /// The daemon answers; this is who.
    Started(Identity),
    /// The start command failed (could not run, or exited non-zero and nothing answers).
    StartFailed(String),
    /// The start command succeeded but nothing answers /api/version.
    NotAnswering(String),
}

fn tail(text: &str, lines: usize) -> String {
    let all: Vec<&str> = text.lines().filter(|line| !line.trim().is_empty()).collect();
    all[all.len().saturating_sub(lines)..].join("\n")
}

pub fn start_after_down(env: &mut dyn StartEnv, spec: &StartSpec, port: u16, repoll: &Repoll) -> StartOutcome {
    if let Ok(identity) = env.health() {
        return StartOutcome::Refused(format!(
            "Nothing was started: a Kaarne daemon is already answering on :{port} (pid {}).",
            identity.pid.map_or("unknown".to_owned(), |pid| pid.to_string())
        ));
    }
    if env.record_process() == ProcState::Alive {
        return StartOutcome::Refused(format!(
            "Nothing was started: the daemon process on :{port} is still running (not answering). A plain start would do nothing; use Server > Restart Kaarne server…."
        ));
    }
    let spawned = env.spawn(spec);
    if let Some(error) = &spawned.error {
        return StartOutcome::StartFailed(format!("Could not run {}: {error}", spec.exe.display()));
    }
    let mut last_error = String::new();
    for attempt in 0..repoll.tries.max(1) {
        if attempt > 0 {
            env.sleep(repoll.interval);
        }
        match env.health() {
            Ok(identity) => return StartOutcome::Started(identity),
            Err(error) => last_error = error,
        }
    }
    match spawned.exit_code {
        Some(0) => StartOutcome::NotAnswering(format!(
            "The start command finished but nothing answers on :{port} ({last_error})."
        )),
        code => StartOutcome::StartFailed(format!(
            "The start command exited with code {}.\n{}",
            code.map_or("none".to_owned(), |c| c.to_string()),
            tail(&format!("{}\n{}", spawned.stderr, spawned.stdout), 12)
        )),
    }
}

/// (ok, text) for the dialog and the log.
pub fn describe_start(outcome: &StartOutcome, port: u16) -> (bool, String) {
    match outcome {
        StartOutcome::Started(id) => (
            true,
            format!(
                "back on :{port} pid {} commit {}",
                id.pid.map_or("unknown".to_owned(), |p| p.to_string()),
                id.commit.as_deref().unwrap_or("unknown")
            ),
        ),
        StartOutcome::Refused(text) | StartOutcome::StartFailed(text) | StartOutcome::NotAnswering(text) => (false, text.clone()),
    }
}

#[cfg(windows)]
mod native {
    use super::*;
    use std::os::windows::process::CommandExt;
    use std::process::{Command, Stdio};

    const CREATE_NO_WINDOW: u32 = 0x0800_0000;

    /// Runs the spec: one `Command`, one process, to completion.
    pub fn run_spec(spec: &StartSpec) -> SpawnResult {
        let mut command = Command::new(&spec.exe);
        command.args(&spec.args).stdin(Stdio::null()).creation_flags(CREATE_NO_WINDOW);
        if let Some(cwd) = &spec.cwd {
            command.current_dir(cwd);
        }
        for name in &spec.env_remove {
            command.env_remove(name);
        }
        for (name, value) in &spec.env_set {
            command.env(name, value);
        }
        match command.output() {
            Ok(output) => SpawnResult {
                exit_code: output.status.code(),
                stdout: String::from_utf8_lossy(&output.stdout).into_owned(),
                stderr: String::from_utf8_lossy(&output.stderr).into_owned(),
                error: None,
            },
            Err(err) => SpawnResult { exit_code: None, stdout: String::new(), stderr: String::new(), error: Some(err.to_string()) },
        }
    }

    pub struct RealStartEnv {
        server_url: Url,
        record_pid: u64,
        record_creation: Option<u64>,
    }

    impl RealStartEnv {
        pub fn new(server_url: Url, record_pid: u64, record_creation: Option<u64>) -> Self {
            Self { server_url, record_pid, record_creation }
        }
    }

    impl StartEnv for RealStartEnv {
        fn health(&mut self) -> Result<Identity, String> {
            fetch_identity(&self.server_url)
        }
        fn record_process(&mut self) -> ProcState {
            crate::daemon_watch::native::probe_pid(self.record_pid, self.record_creation)
        }
        fn spawn(&mut self, spec: &StartSpec) -> SpawnResult {
            run_spec(spec)
        }
        fn sleep(&mut self, duration: Duration) {
            std::thread::sleep(duration);
        }
    }
}

#[cfg(windows)]
pub use native::RealStartEnv;
#[cfg(all(windows, test))]
use native::run_spec;

#[cfg(test)]
mod tests {
    use super::*;
    use std::collections::VecDeque;

    fn record(port: u16) -> DaemonRecord {
        DaemonRecord { exe: r"C:\Kaarne\kaarne.exe".to_owned(), pid: 4242, port }
    }

    fn context() -> LaunchContext {
        LaunchContext {
            creation_time: Some(134),
            cwd: Some(r"C:\Kaarne".to_owned()),
            env: Some(vec![("KAARNE_HOME".to_owned(), r"C:\Users\x\.kaarne".to_owned()), ("KAARNE_HTTP_PORT".to_owned(), "8779".to_owned())]),
            server_log: Some(r"C:\Users\x\.kaarne\server.log".to_owned()),
            stdout_log: None,
        }
    }

    fn ident(pid: u64) -> Identity {
        Identity { pid: Some(pid), commit: Some("abc1234".to_owned()), started_at: None }
    }

    /// Scripted environment: `health` pops one answer per call (the last repeats).
    struct Fake {
        health: VecDeque<Result<Identity, String>>,
        process: ProcState,
        spawned: Vec<StartSpec>,
        spawn_result: Option<SpawnResult>,
        slept: u32,
    }

    impl Fake {
        fn new(health: Vec<Result<Identity, String>>, process: ProcState) -> Fake {
            Fake { health: health.into(), process, spawned: Vec::new(), spawn_result: None, slept: 0 }
        }
    }

    impl StartEnv for Fake {
        fn health(&mut self) -> Result<Identity, String> {
            if self.health.len() > 1 { self.health.pop_front().unwrap() } else { self.health.front().cloned().unwrap() }
        }
        fn record_process(&mut self) -> ProcState {
            self.process.clone()
        }
        fn spawn(&mut self, spec: &StartSpec) -> SpawnResult {
            self.spawned.push(spec.clone());
            self.spawn_result.take().unwrap_or(SpawnResult { exit_code: Some(0), stdout: String::new(), stderr: String::new(), error: None })
        }
        fn sleep(&mut self, _: Duration) {
            self.slept += 1;
        }
    }

    fn spec() -> StartSpec {
        build_start_spec(&record(8779), &context(), None, &|_| true, &|_| true).unwrap()
    }

    const FAST: Repoll = Repoll { tries: 4, interval: Duration::from_millis(1) };

    #[test]
    fn the_start_command_is_the_detached_start_with_the_recorded_launch_context() {
        let spec = spec();
        assert_eq!(spec.exe, PathBuf::from(r"C:\Kaarne\kaarne.exe"));
        assert_eq!(spec.args, ["--detach", "--port", "8779"]);
        assert_eq!(spec.cwd, Some(PathBuf::from(r"C:\Kaarne")));
        assert!(spec.env_set.contains(&("KAARNE_HOME".to_owned(), r"C:\Users\x\.kaarne".to_owned())));
        assert!(spec.env_set.contains(&("KAARNE_HTTP_PORT".to_owned(), "8779".to_owned())));
        // Every other replayed name is unset, like replay_launch_env does.
        assert!(spec.env_remove.contains(&"KAARNE_WEB_ROOT".to_owned()));
        assert_eq!(spec.env_set.len() + spec.env_remove.len(), LAUNCH_ENV_NAMES.len(), "one entry per name, all KAARNE_: nothing for another name");
        assert!(spec.env_remove.iter().chain(spec.env_set.iter().map(|(name, _)| name)).all(|name| name.starts_with("KAARNE_")));
        // A record from before launch-context recording replays nothing.
        let old = build_start_spec(&record(8779), &LaunchContext::default(), None, &|_| true, &|_| true).unwrap();
        assert_eq!((old.cwd, old.env_set, old.env_remove), (None, vec![], vec![]));
        // An unusable recorded cwd is dropped, not invented.
        let no_dir = build_start_spec(&record(8779), &context(), None, &|_| true, &|_| false).unwrap();
        assert_eq!(no_dir.cwd, None);
    }

    /// A record with KAARNE_* names starts the daemon on the recorded values; a record whose names have
    /// another prefix carries nothing that is replayed.
    #[test]
    fn a_kaarne_record_starts_the_daemon_with_its_values_and_other_names_replay_nothing() {
        let from_record = |launch_env: &str| {
            let text = format!(r#"{{"pid":4242,"port":8779,"creationTime":134,"exe":"C:\\Kaarne\\kaarne.exe","cwd":"C:\\Kaarne","launchEnv":{launch_env}}}"#);
            build_start_spec(&record(8779), &parse_launch_context(&text), None, &|_| true, &|_| true).unwrap()
        };
        let other = from_record(r#"{"OTHER_HOME":"C:\\h","OTHER_PROJECT_ROOT":"C:\\p","OTHER_HTTP_BIND":"0.0.0.0"}"#);
        let new = from_record(r#"{"KAARNE_HOME":"C:\\h","KAARNE_PROJECT_ROOT":"C:\\p","KAARNE_HTTP_BIND":"0.0.0.0"}"#);
        let set = |name: &str, value: &str| (name.to_owned(), value.to_owned());
        assert_eq!(new.env_set, vec![set("KAARNE_PROJECT_ROOT", r"C:\p"), set("KAARNE_HTTP_BIND", "0.0.0.0"), set("KAARNE_HOME", r"C:\h")], "a record with KAARNE_ names");
        assert_eq!(other.env_set, vec![], "a record with other names: no value reaches the daemon");
        assert_eq!(other.env_remove.len(), LAUNCH_ENV_NAMES.len(), "every replayed name is unset, like replay_launch_env does");
        for name in LAUNCH_ENV_NAMES {
            assert!(name.starts_with("KAARNE_"), "{name} is not a KAARNE_ name");
            assert!(other.env_remove.contains(&name.to_owned()), "{name}: unset when the record has no value for it");
            let is_set = new.env_set.iter().any(|(key, _)| key == name);
            assert_ne!(is_set, new.env_remove.contains(&name.to_owned()), "{name}: set from the record, else removed");
        }
        // Both in one record: only the KAARNE_ name counts.
        let both = from_record(r#"{"OTHER_HOME":"C:\\stale","KAARNE_HOME":"C:\\h"}"#);
        assert_eq!(both.env_set, vec![set("KAARNE_HOME", r"C:\h")]);
        assert!(!both.env_set.iter().chain(&new.env_set).any(|(_, value)| value == r"C:\stale"));
    }

    #[test]
    fn the_installed_sibling_is_kaarne_exe_and_nothing_else() {
        let dir = Path::new("apps");
        let kaarne_exe = dir.join("kaarne.exe");
        let other_exe = dir.join("daemon.exe");
        assert_eq!(sibling_exe_in(dir), kaarne_exe);
        // An exe of another name alone is no sibling: build_start_spec finds nothing there and says so.
        let only_other = |p: &Path| p == other_exe.as_path();
        let err = build_start_spec(&record(8779), &context(), Some(sibling_exe_in(dir)), &|p| only_other(p), &|_| true).unwrap_err();
        assert!(err.contains("no kaarne.exe beside"), "{err}");
    }

    #[test]
    fn the_exe_comes_from_the_record_then_the_installed_layout_and_never_a_build_path() {
        let sibling = PathBuf::from(r"D:\Apps\Kaarne\kaarne.exe");
        let only_sibling = |p: &Path| p == Path::new(r"D:\Apps\Kaarne\kaarne.exe");
        let spec = build_start_spec(&record(8779), &context(), Some(sibling.clone()), &only_sibling, &|_| true).unwrap();
        assert_eq!(spec.exe, sibling);
        let err = build_start_spec(&record(8779), &context(), Some(sibling), &|_| false, &|_| true).unwrap_err();
        assert!(err.contains(r"C:\Kaarne\kaarne.exe") && err.contains("no kaarne.exe beside"), "{err}");
        assert!(!include_str!("daemon_start.rs").contains(&["build", "kaarne.exe"].join("\\")), "no hard-coded build path");
    }

    #[test]
    fn restart_spawns_exactly_one_process_with_the_expected_command_line() {
        let mut env = Fake::new(vec![Err("connection refused".into()), Ok(ident(5001))], ProcState::Exited { code: Some(1) });
        let outcome = start_after_down(&mut env, &spec(), 8779, &FAST);
        assert_eq!(outcome, StartOutcome::Started(ident(5001)));
        assert_eq!(env.spawned.len(), 1, "exactly one process");
        assert_eq!(env.spawned[0], spec());
        assert_eq!(env.spawned[0].args, ["--detach", "--port", "8779"], "the start command, not --restart or --stop");
    }

    #[test]
    fn restart_refuses_and_spawns_nothing_when_the_daemon_is_already_back_or_its_process_is_alive() {
        let mut back = Fake::new(vec![Ok(ident(7))], ProcState::Exited { code: None });
        let StartOutcome::Refused(text) = start_after_down(&mut back, &spec(), 8779, &FAST) else { panic!("expected Refused") };
        assert!(text.contains("already answering") && text.contains("pid 7"), "{text}");
        assert!(back.spawned.is_empty());
        let mut frozen = Fake::new(vec![Err("timed out".into())], ProcState::Alive);
        let StartOutcome::Refused(text) = start_after_down(&mut frozen, &spec(), 8779, &FAST) else { panic!("expected Refused") };
        assert!(text.contains("still running"), "{text}");
        assert!(frozen.spawned.is_empty(), "a live process is never started over");
    }

    #[test]
    fn the_repoll_succeeds_after_a_slow_start_and_reports_port_pid_and_commit() {
        let mut env = Fake::new(
            vec![Err("refused".into()), Err("refused".into()), Err("refused".into()), Ok(ident(6100))],
            ProcState::Exited { code: Some(0) },
        );
        let outcome = start_after_down(&mut env, &spec(), 8779, &FAST);
        assert_eq!(env.slept, 2, "polled three times after the spawn (two sleeps), then it answered");
        assert_eq!(describe_start(&outcome, 8779), (true, "back on :8779 pid 6100 commit abc1234".to_owned()));
    }

    #[test]
    fn the_repoll_failure_paths_say_what_went_wrong() {
        // Started fine, never answers.
        let mut silent = Fake::new(vec![Err("connection refused".into())], ProcState::Exited { code: None });
        let outcome = start_after_down(&mut silent, &spec(), 8779, &FAST);
        let (ok, text) = describe_start(&outcome, 8779);
        assert!(!ok && text.contains("nothing answers on :8779") && text.contains("connection refused"), "{text}");
        assert_eq!(silent.slept, 3, "tries - 1 sleeps");
        // The start command itself failed.
        let mut failed = Fake::new(vec![Err("refused".into())], ProcState::Exited { code: None });
        failed.spawn_result = Some(SpawnResult { exit_code: Some(1), stdout: String::new(), stderr: "port in use\n".into(), error: None });
        let (ok, text) = describe_start(&start_after_down(&mut failed, &spec(), 8779, &FAST), 8779);
        assert!(!ok && text.contains("exited with code 1") && text.contains("port in use"), "{text}");
        // Could not even create the process.
        let mut missing = Fake::new(vec![Err("refused".into())], ProcState::Exited { code: None });
        missing.spawn_result = Some(SpawnResult { exit_code: None, stdout: String::new(), stderr: String::new(), error: Some("not found".into()) });
        let outcome = start_after_down(&mut missing, &spec(), 8779, &FAST);
        assert!(matches!(&outcome, StartOutcome::StartFailed(text) if text.contains("Could not run") && text.contains("not found")), "{outcome:?}");
        assert_eq!(missing.slept, 0, "no re-poll when nothing was started");
        // A failing start command that nevertheless left a daemon answering is a success.
        let mut raced = Fake::new(vec![Err("refused".into()), Ok(ident(88))], ProcState::Exited { code: None });
        raced.spawn_result = Some(SpawnResult { exit_code: Some(2), stdout: String::new(), stderr: "already running".into(), error: None });
        assert!(matches!(start_after_down(&mut raced, &spec(), 8779, &FAST), StartOutcome::Started(_)));
    }

    #[test]
    fn the_record_is_read_for_its_launch_context_and_secret_names_are_dropped() {
        let text = r#"{"pid":4242,"port":8779,"creationTime":134,"exe":"C:\\Kaarne\\kaarne.exe","serverLog":"C:\\h\\server.log","stdoutLog":"C:\\h\\daemon-stdout.log",
                        "cwd":"C:\\Kaarne","launchEnv":{"KAARNE_HOME":"C:\\h","KAARNE_API_TOKEN":"nope"}}"#;
        let ctx = parse_launch_context(text);
        assert_eq!(ctx.creation_time, Some(134));
        assert_eq!(ctx.cwd.as_deref(), Some(r"C:\Kaarne"));
        assert_eq!(ctx.env, Some(vec![("KAARNE_HOME".to_owned(), r"C:\h".to_owned())]));
        assert_eq!(ctx.server_log.as_deref(), Some(r"C:\h\server.log"));
        assert_eq!(parse_launch_context(r#"{"pid":1}"#).env, None);
        assert_eq!(parse_launch_context("{nope"), LaunchContext::default());
        assert!(is_secret_env_name("KAARNE_API_TOKEN") && is_secret_env_name("db_dsn") && !is_secret_env_name("KAARNE_HOME"));
    }

    #[test]
    fn the_replayed_env_names_match_the_daemons_own_list() {
        let path = Path::new(env!("CARGO_MANIFEST_DIR")).join("../../src/kaarne/DaemonControl.cpp");
        let Ok(source) = std::fs::read_to_string(&path) else {
            eprintln!("skipped: {} not readable (desktop built outside the repo)", path.display());
            return;
        };
        let start = source.find("std::vector<std::string>& launch_env_names()").expect("launch_env_names in DaemonControl.cpp");
        let block = &source[start..];
        let block = &block[..block.find("};").expect("end of the list")];
        let names: Vec<String> = block.split('"').skip(1).step_by(2).map(str::to_owned).collect();
        assert_eq!(names, LAUNCH_ENV_NAMES, "DaemonControl.cpp launch_env_names() changed: update LAUNCH_ENV_NAMES");
    }

    #[test]
    fn the_start_path_has_no_way_to_end_a_process() {
        let source = include_str!("daemon_start.rs");
        let code = source.split("#[cfg(test)]").next().unwrap();
        let code: String = code.lines().filter(|line| !line.trim_start().starts_with("//")).collect::<Vec<_>>().join("\n");
        for word in [["ki", "ll"].concat(), ["termin", "ate"].concat(), ["Termin", "ateProcess"].concat(), ["task", "kill"].concat()] {
            assert!(!code.contains(&word), "daemon_start.rs must not contain `{word}`");
        }
        assert!(!code.contains("--restart") && !code.contains("--stop"));
    }

    #[cfg(windows)]
    #[test]
    fn a_real_spawn_runs_one_process_with_the_command_line_cwd_and_env_and_touches_no_other_pid() {
        use std::process::{Command, Stdio};
        let dir = std::env::temp_dir().join(format!("kaarne-desktop-test-start-{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&dir);
        let workdir = dir.join("work");
        std::fs::create_dir_all(&workdir).unwrap();
        let out = dir.join("out.txt");
        // A stand-in for kaarne.exe: records how it was run.
        let script = dir.join("standin.bat");
        std::fs::write(
            &script,
            "@echo off\r\necho ARGS=%* > \"%STANDIN_OUT%\"\r\necho CWD=%CD% >> \"%STANDIN_OUT%\"\r\necho HOME=%KAARNE_HOME% >> \"%STANDIN_OUT%\"\r\necho WEB=%KAARNE_WEB_ROOT% >> \"%STANDIN_OUT%\"\r\nexit /b 0\r\n",
        )
        .unwrap();
        // A bystander the start must not disturb.
        let mut bystander = Command::new("cmd").args(["/c", "ping -n 30 127.0.0.1 >nul"]).stdin(Stdio::null()).stdout(Stdio::null()).spawn().unwrap();
        let spec = StartSpec {
            exe: script,
            args: vec!["--detach".into(), "--port".into(), "8779".into()],
            cwd: Some(workdir.clone()),
            env_set: vec![("KAARNE_HOME".into(), "scratch-home".into()), ("STANDIN_OUT".into(), out.display().to_string())],
            env_remove: vec!["KAARNE_WEB_ROOT".into()],
        };
        let result = run_spec(&spec);
        assert!(result.error.is_none() && result.exit_code == Some(0), "{:?} {}", result.exit_code, result.stderr);
        let text = std::fs::read_to_string(&out).unwrap();
        assert!(text.contains("ARGS=--detach --port 8779"), "{text}");
        assert!(text.to_lowercase().contains(&format!("cwd={}", workdir.display()).to_lowercase()), "{text}");
        assert!(text.contains("HOME=scratch-home"), "{text}");
        assert!(text.contains("WEB=\r\n") || text.trim_end().ends_with("WEB="), "an env_remove'd name is unset: {text}");
        assert!(bystander.try_wait().unwrap().is_none(), "the bystander process is untouched");
        bystander.kill().unwrap();
        bystander.wait().unwrap();
        let _ = std::fs::remove_dir_all(&dir);
    }
}
