// SPDX-License-Identifier: AGPL-3.0-or-later
// The pure logic behind
// "View -> Hide menu bar" -- the persisted flag and the two page->shell bridge
// actions. Everything that touches a window lives in main.rs; this file has no
// window, no process and no tauri type, so it is plain unit-testable.
//
// The flag lives in the same settings file as the daemon-alert mute
// (`kaarne-desktop-settings.json`, daemon_watch::SETTINGS_FILE_NAME) under its
// own key; each writer rewrites only its own key and keeps the rest.

use std::path::Path;

use serde_json::Value;

/// The settings-file key (a JSON bool).
pub const SETTINGS_KEY: &str = "hideMenuBar";

/// The menu item id of the "Hide menu bar" check item.
pub const MENU_ID: &str = "hide-menu-bar";

/// What the page asks of the shell, spelled as the path below
/// `/__kaarne-shell/` the page navigates to (main.rs's on_navigation cancels
/// the navigation after dispatching it -- the page never leaves).
#[derive(Debug, PartialEq, Eq, Clone, Copy)]
pub enum BarAction {
    /// Alt tapped / F10: show the hidden bar until the next action.
    Peek,
    /// The next click, key or focus change: hide it again.
    Unpeek,
}

pub fn parse_bridge_action(action: &str) -> Option<BarAction> {
    match action {
        "menu-bar/peek" => Some(BarAction::Peek),
        "menu-bar/unpeek" => Some(BarAction::Unpeek),
        _ => None,
    }
}

/// Whether the settings text says the bar is hidden. Anything that is not an
/// object with a boolean `hideMenuBar: true` is "shown" (the default).
pub fn parse_hidden(text: &str) -> bool {
    serde_json::from_str::<Value>(text).ok().and_then(|v| v.get(SETTINGS_KEY).and_then(Value::as_bool)).unwrap_or(false)
}

/// Settings text with only `hideMenuBar` set to `hidden`; every other key of
/// `existing` is kept. Unreadable or non-object `existing` starts afresh.
pub fn with_hidden(existing: Option<&str>, hidden: bool) -> String {
    let mut value = existing
        .and_then(|text| serde_json::from_str::<Value>(text).ok())
        .filter(Value::is_object)
        .unwrap_or_else(|| serde_json::json!({}));
    value[SETTINGS_KEY] = Value::Bool(hidden);
    serde_json::to_string_pretty(&value).unwrap_or_default()
}

/// The saved flag; a missing or unreadable file is "shown".
pub fn file_hidden(settings_path: &Path) -> bool {
    std::fs::read_to_string(settings_path).ok().is_some_and(|text| parse_hidden(&text))
}

/// Persists the flag, keeping the other keys of the file.
pub fn write_hidden(settings_path: &Path, hidden: bool) -> std::io::Result<()> {
    let existing = std::fs::read_to_string(settings_path).ok();
    if let Some(dir) = settings_path.parent() {
        std::fs::create_dir_all(dir)?;
    }
    std::fs::write(settings_path, with_hidden(existing.as_deref(), hidden))
}

#[cfg(test)]
mod tests {
    use super::*;

    fn scratch(name: &str) -> std::path::PathBuf {
        let dir = std::env::temp_dir().join(format!("kaarne-menu-bar-{}-{name}", std::process::id()));
        let _ = std::fs::remove_dir_all(&dir);
        dir.join("settings.json")
    }

    #[test]
    fn the_bar_is_shown_unless_the_file_says_otherwise() {
        assert!(!parse_hidden(""));
        assert!(!parse_hidden("not json"));
        assert!(!parse_hidden("[]"));
        assert!(!parse_hidden("{}"));
        assert!(!parse_hidden(r#"{"hideMenuBar": "yes"}"#));
        assert!(!parse_hidden(r#"{"hideMenuBar": 1}"#));
        assert!(!parse_hidden(r#"{"hideMenuBar": false}"#));
        assert!(parse_hidden(r#"{"hideMenuBar": true}"#));
        assert!(parse_hidden(r#"{"muteDaemonAlert": false, "hideMenuBar": true}"#));
    }

    #[test]
    fn with_hidden_sets_only_its_own_key() {
        let out = with_hidden(Some(r#"{"muteDaemonAlert": true, "other": 7}"#), true);
        let value: Value = serde_json::from_str(&out).unwrap();
        assert_eq!(value["hideMenuBar"], Value::Bool(true));
        assert_eq!(value["muteDaemonAlert"], Value::Bool(true));
        assert_eq!(value["other"], serde_json::json!(7));
        let back = with_hidden(Some(&out), false);
        assert!(!parse_hidden(&back));
        assert_eq!(serde_json::from_str::<Value>(&back).unwrap()["muteDaemonAlert"], Value::Bool(true));
    }

    #[test]
    fn with_hidden_starts_afresh_from_nothing_or_garbage() {
        for existing in [None, Some(""), Some("not json"), Some("[1,2]"), Some("\"text\"")] {
            let out = with_hidden(existing, true);
            assert!(parse_hidden(&out), "{existing:?}");
            assert_eq!(serde_json::from_str::<Value>(&out).unwrap().as_object().unwrap().len(), 1);
        }
    }

    #[test]
    fn the_flag_survives_a_write_and_a_read_of_the_real_file() {
        let path = scratch("roundtrip");
        assert!(!file_hidden(&path), "no file yet means shown");
        write_hidden(&path, true).unwrap();
        assert!(file_hidden(&path));
        write_hidden(&path, false).unwrap();
        assert!(!file_hidden(&path));
        let _ = std::fs::remove_dir_all(path.parent().unwrap());
    }

    #[test]
    fn the_flag_write_keeps_the_mute_setting_the_daemon_watch_owns() {
        let path = scratch("sibling");
        crate::daemon_watch::write_muted(&path, true).unwrap();
        write_hidden(&path, true).unwrap();
        assert!(file_hidden(&path));
        assert!(crate::daemon_watch::file_muted(&path), "hiding the bar must not unmute the alert");
        crate::daemon_watch::write_muted(&path, false).unwrap();
        assert!(file_hidden(&path), "unmuting must not show the bar again");
        let _ = std::fs::remove_dir_all(path.parent().unwrap());
    }

    #[test]
    fn the_bridge_knows_exactly_two_actions() {
        assert_eq!(parse_bridge_action("menu-bar/peek"), Some(BarAction::Peek));
        assert_eq!(parse_bridge_action("menu-bar/unpeek"), Some(BarAction::Unpeek));
        for other in ["", "menu-bar", "menu-bar/", "menu-bar/peek/", "menu-bar/Peek", "peek", "reload", "stale", "menu-bar/hide"] {
            assert_eq!(parse_bridge_action(other), None, "{other:?}");
        }
    }
}

// Item 3 of the task: do the View accelerators (F5, F12, Ctrl+R ...) still fire
// while the bar is hidden? tauri's message hook (tauri-2.11.5 src/app.rs, the
// `msg_hook`) runs TranslateAcceleratorW with the menu's accelerator TABLE
// (muda `Menu::haccel`) -- a table the menu owns, not the HMENU that SetMenu
// attaches -- and `Window::hide_menu` only detaches the HMENU
// (muda windows/mod.rs `hide_for_hwnd`: SetMenu(hwnd, NULL)); the subclass that
// turns WM_COMMAND into the menu event stays installed. This test pins that
// against muda itself: a real window, a real menu with a real accelerator
// table, the same two calls tauri makes.
#[cfg(all(test, windows))]
mod accelerator_with_the_bar_hidden {
    use muda::accelerator::Accelerator;
    use muda::{Menu, MenuEvent, MenuItem, Submenu};
    use windows_sys::Win32::Foundation::HWND;
    use windows_sys::Win32::UI::WindowsAndMessaging::{
        CreateWindowExW, DestroyWindow, GetMenu, TranslateAcceleratorW, MSG, WM_KEYDOWN, WS_OVERLAPPEDWINDOW,
    };

    // muda's MenuEvent channel is process-global: the two tests must not interleave.
    static ONE_AT_A_TIME: std::sync::Mutex<()> = std::sync::Mutex::new(());

    const VK_F5: u16 = 0x74;
    const VK_F12: u16 = 0x7B;

    fn wide(text: &str) -> Vec<u16> {
        text.encode_utf16().chain(std::iter::once(0)).collect()
    }

    fn test_window() -> HWND {
        let class = wide("STATIC");
        let title = wide("kaarne-menu-bar-test");
        let hwnd = unsafe {
            CreateWindowExW(0, class.as_ptr(), title.as_ptr(), WS_OVERLAPPEDWINDOW, 0, 0, 200, 100, std::ptr::null_mut(), std::ptr::null_mut(), std::ptr::null_mut(), std::ptr::null())
        };
        assert!(!hwnd.is_null(), "test window");
        hwnd
    }

    fn press(hwnd: HWND, menu: &Menu, vk: u16) -> bool {
        let msg = MSG { hwnd, message: WM_KEYDOWN, wParam: vk as usize, lParam: 0, time: 0, pt: windows_sys::Win32::Foundation::POINT { x: 0, y: 0 } };
        unsafe { TranslateAcceleratorW(hwnd, menu.haccel() as _, &msg) != 0 }
    }

    fn drain_ids() -> Vec<String> {
        let mut ids = Vec::new();
        while let Ok(event) = MenuEvent::receiver().try_recv() {
            ids.push(event.id().0.clone());
        }
        ids
    }

    // Characterises the muda behaviour build_view_menu works around. If a muda
    // upgrade makes this fail, the workaround (and the ordering comment) can go.
    #[test]
    fn a_submenu_filled_before_it_is_attached_binds_no_accelerators() {
        let _guard = ONE_AT_A_TIME.lock().unwrap_or_else(|e| e.into_inner());
        let menu = Menu::new();
        let view = Submenu::new("View", true);
        view.append(&MenuItem::with_id("reload-f5", "Reload (F5)", true, Some("F5".parse::<Accelerator>().unwrap()))).unwrap();
        menu.append(&view).unwrap();
        let hwnd = test_window();
        unsafe { menu.init_for_hwnd(hwnd as isize).unwrap() };
        let _ = drain_ids();
        assert!(!press(hwnd, &menu, VK_F5));
        assert!(drain_ids().is_empty());
        unsafe { DestroyWindow(hwnd) };
    }

    #[test]
    fn f5_and_f12_fire_with_the_menu_attached_and_after_it_is_hidden() {
        let _guard = ONE_AT_A_TIME.lock().unwrap_or_else(|e| e.into_inner());
        let menu = Menu::new();
        let view = Submenu::new("View", true);
        // The order matters (see build_view_menu): the submenu goes into the menu
        // FIRST, its items after. The other way round muda never puts the items'
        // accelerators into the menu's table and no key fires, bar shown or not.
        menu.append(&view).unwrap();
        view.append(&MenuItem::with_id("reload-f5", "Reload (F5)", true, Some("F5".parse::<Accelerator>().unwrap()))).unwrap();
        view.append(&MenuItem::with_id("devtools", "Toggle DevTools", true, Some("F12".parse::<Accelerator>().unwrap()))).unwrap();

        let hwnd = test_window();
        unsafe { menu.init_for_hwnd(hwnd as isize).unwrap() };
        assert!(!unsafe { GetMenu(hwnd) }.is_null(), "the bar is attached after init");
        let _ = drain_ids();

        assert!(press(hwnd, &menu, VK_F5), "F5 translates with the bar shown");
        assert_eq!(drain_ids(), vec!["reload-f5"]);

        unsafe { menu.hide_for_hwnd(hwnd as isize).unwrap() };
        assert!(unsafe { GetMenu(hwnd) }.is_null(), "hiding detaches the HMENU");
        assert!(press(hwnd, &menu, VK_F5), "F5 still translates with the bar hidden");
        assert_eq!(drain_ids(), vec!["reload-f5"], "...and the menu event still fires");
        assert!(press(hwnd, &menu, VK_F12));
        assert_eq!(drain_ids(), vec!["devtools"]);

        unsafe { menu.show_for_hwnd(hwnd as isize).unwrap() };
        assert!(!unsafe { GetMenu(hwnd) }.is_null(), "showing re-attaches it");
        assert!(press(hwnd, &menu, VK_F5));
        assert_eq!(drain_ids(), vec!["reload-f5"]);
        unsafe { DestroyWindow(hwnd) };
    }
}
