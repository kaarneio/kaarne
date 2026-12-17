// SPDX-License-Identifier: AGPL-3.0-or-later
use std::process::Command;

// Stamp the shell with the git sha it
// was built from, so a stale exe is visible (window title + SHELL_GUARD_JS). The
// Kaarne build launcher exports KAARNE_BUILD_SHA; a hand `cargo build` falls back to
// `git rev-parse HEAD`, and to "unknown" when git or the checkout is missing.
fn build_sha() -> String {
    if let Ok(sha) = std::env::var("KAARNE_BUILD_SHA") {
        let sha = sha.trim();
        if !sha.is_empty() {
            return sha.to_owned();
        }
    }
    Command::new("git")
        .args(["rev-parse", "HEAD"])
        .output()
        .ok()
        .filter(|out| out.status.success())
        .and_then(|out| String::from_utf8(out.stdout).ok())
        .map(|s| s.trim().to_owned())
        .filter(|s| !s.is_empty())
        .unwrap_or_else(|| "unknown".to_owned())
}

fn main() {
    #[cfg(windows)]
    ensure_rc_exe();
    println!("cargo:rerun-if-env-changed=KAARNE_BUILD_SHA");
    println!("cargo:rustc-env=KAARNE_BUILD_SHA={}", build_sha());
    tauri_build::build()
}

// tauri-winres -> embed-resource needs RC.EXE (Windows SDK) to
// embed the exe manifest/icon. embed-resource looks at $RC_<target> / $RC, then
// PATH, then the *native* registry view of HKLM\SOFTWARE\Microsoft\Windows
// Kits\Installed Roots. On machines where the 64-bit KitsRoot10 value points at
// a "C:\Program Files\Windows Kits\10" with no bin\ (the SDK itself lives under
// "Program Files (x86)", registered only in the WOW6432Node view) it finds
// nothing and a plain `cargo build --release` from an IDE or cmd panics with
// "Are you sure you have RC.EXE in your $PATH or ${RC_$TARGET} or $RC is set?".
// So when the user has not chosen an rc.exe, locate the newest SDK's one
// ourselves and hand it over via $RC (honours %WindowsSdkDir%/%WindowsSDKVersion%).
#[cfg(windows)]
fn ensure_rc_exe() {
    use std::env;
    use std::path::{Path, PathBuf};

    println!("cargo:rerun-if-env-changed=RC");
    println!("cargo:rerun-if-env-changed=WindowsSdkDir");
    println!("cargo:rerun-if-env-changed=WindowsSDKVersion");

    let target = env::var("TARGET").unwrap_or_default();
    let target_us = target.replace('-', "_");
    let user_set = [format!("RC_{target}"), format!("RC_{target_us}"), "RC".to_string()]
        .iter()
        .any(|k| env::var_os(k).is_some());
    if user_set {
        return;
    }
    if let Some(path) = env::var_os("PATH") {
        if env::split_paths(&path).any(|d| d.join("rc.exe").is_file()) {
            return;
        }
    }

    let arch = if cfg!(target_arch = "aarch64") { "arm64" } else { "x64" };
    let rc_in = |bin_ver_dir: &Path| -> Option<PathBuf> {
        let rc = bin_ver_dir.join(arch).join("rc.exe");
        rc.is_file().then_some(rc)
    };

    // 1. The Developer Command Prompt's own answer, when present.
    if let (Some(dir), Some(ver)) = (env::var_os("WindowsSdkDir"), env::var_os("WindowsSDKVersion")) {
        let ver = ver.to_string_lossy().trim_matches(|c| c == '\\' || c == '/').to_string();
        if let Some(rc) = rc_in(&PathBuf::from(dir).join("bin").join(ver)) {
            return set_rc(rc);
        }
    }

    // 2. Newest installed 10.0.* kit that actually ships rc.exe for this arch.
    let mut roots: Vec<PathBuf> = Vec::new();
    for var in ["ProgramFiles(x86)", "ProgramFiles"] {
        if let Some(pf) = env::var_os(var) {
            roots.push(PathBuf::from(pf).join("Windows Kits").join("10").join("bin"));
        }
    }
    let mut best: Option<(Vec<u32>, PathBuf)> = None;
    for root in roots {
        let Ok(entries) = std::fs::read_dir(&root) else { continue };
        for e in entries.flatten() {
            let name = e.file_name().to_string_lossy().to_string();
            if !name.starts_with("10.0.") {
                continue;
            }
            let key: Vec<u32> = name.split('.').map(|p| p.parse().unwrap_or(0)).collect();
            if best.as_ref().is_some_and(|(k, _)| *k >= key) {
                continue;
            }
            if let Some(rc) = rc_in(&e.path()) {
                best = Some((key, rc));
            }
        }
    }
    if let Some((_, rc)) = best {
        set_rc(rc);
    }
    // Nothing found: leave it to embed-resource, which then reports its usual error.
}

#[cfg(windows)]
fn set_rc(rc: std::path::PathBuf) {
    println!("cargo:warning=kaarne-desktop build.rs: using {}", rc.display());
    std::env::set_var("RC", rc);
}
