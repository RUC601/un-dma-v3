#![cfg_attr(not(debug_assertions), windows_subsystem = "windows")]
mod portable;
use serde::Serialize;
use serde_json::{json, Value};
use std::{
    fs,
    io::{BufRead, BufReader, Write},
    path::{Path, PathBuf},
    process::{ChildStdin, Command, Stdio},
    sync::{
        atomic::{AtomicBool, Ordering},
        Arc, Mutex,
    },
    time::{Duration, Instant},
};
use tauri::{Emitter, Manager, State};
use tauri_plugin_updater::{Update, UpdaterExt};
#[cfg(windows)]
use windows::Win32::{
    Foundation::HWND,
    Graphics::Dwm::{
        DwmSetWindowAttribute, DWMSBT_NONE, DWMSBT_TRANSIENTWINDOW, DWMWA_BORDER_COLOR,
        DWMWA_COLOR_NONE, DWMWA_SYSTEMBACKDROP_TYPE, DWMWA_WINDOW_CORNER_PREFERENCE, DWMWCP_ROUND,
        DWMWINDOWATTRIBUTE,
    },
};

const RUNTIME_LOG_MAX_BYTES: u64 = 4 * 1024 * 1024;
const CONFIG_DIR: &str = "config_remake";
const LEGACY_CONFIG_DIR: &str = "config";

struct RuntimeLogWriter {
    path: PathBuf,
    max_bytes: u64,
    bytes_written: u64,
    file: Option<fs::File>,
}

impl RuntimeLogWriter {
    fn open(path: PathBuf, max_bytes: u64) -> std::io::Result<Self> {
        if let Some(parent) = path.parent() {
            fs::create_dir_all(parent)?;
        }
        let max_bytes = max_bytes.max(1);
        let existing_len = fs::metadata(&path).map(|m| m.len()).unwrap_or(0);
        if existing_len >= max_bytes {
            let _ = fs::rename(&path, Self::rotated_path(&path));
        }
        let file = Self::open_append(&path)?;
        let bytes_written = file.metadata().map(|m| m.len()).unwrap_or(0);
        Ok(Self {
            path,
            max_bytes,
            bytes_written,
            file: Some(file),
        })
    }

    fn rotated_path(path: &Path) -> PathBuf {
        let mut rotated = path.as_os_str().to_os_string();
        rotated.push(".1");
        PathBuf::from(rotated)
    }

    fn open_append(path: &Path) -> std::io::Result<fs::File> {
        fs::OpenOptions::new().create(true).append(true).open(path)
    }

    fn write_line(&mut self, line: &str) {
        let line_bytes = line.len() as u64 + 1;
        if self.bytes_written > 0
            && self.bytes_written.saturating_add(line_bytes) > self.max_bytes
            && fs::rename(&self.path, Self::rotated_path(&self.path)).is_ok()
        {
            self.file = None;
        }
        // A failed rename leaves the current file open for appending.
        if self.file.is_none() {
            self.file = Self::open_append(&self.path).ok();
            self.bytes_written = self
                .file
                .as_ref()
                .and_then(|file| file.metadata().ok())
                .map_or(0, |meta| meta.len());
        }
        if let Some(f) = self.file.as_mut() {
            if writeln!(f, "{}", line).is_ok() {
                self.bytes_written = self.bytes_written.saturating_add(line_bytes);
            }
        }
    }
}

#[derive(Clone, Default, Serialize)]
struct Status {
    phase: String,
    version: String,
    received: u64,
    total: Option<u64>,
    error: String,
}
struct Native {
    input: Mutex<ChildStdin>,
    running: AtomicBool,
    reader_done: AtomicBool,
    saved: AtomicBool,
    save_failed: AtomicBool,
}
#[derive(Default)]
struct Runtime {
    native: Mutex<Option<Arc<Native>>>,
    update: Mutex<Option<Update>>,
    status: Mutex<Status>,
    downloaded: Mutex<Option<PathBuf>>,
    busy: AtomicBool,
    installing: AtomicBool,
}
fn root() -> Result<PathBuf, String> {
    Ok(std::env::current_exe()
        .map_err(|e| e.to_string())?
        .parent()
        .ok_or("Missing executable directory")?
        .to_owned())
}
fn ui_preferences_path(root: &Path) -> PathBuf {
    root.join(CONFIG_DIR).join("ui-preferences.json")
}
fn legacy_ui_preferences_path(root: &Path) -> PathBuf {
    root.join(LEGACY_CONFIG_DIR).join("ui-preferences.json")
}
fn ini_language_from_dir(directory: &Path) -> Option<u8> {
    if !directory.is_dir() {
        return None;
    }
    let read = |name: &str| -> String {
        let path = directory.join(name);
        if fs::metadata(&path).is_ok_and(|m| m.len() <= 4_000_000) {
            fs::read_to_string(path).unwrap_or_default()
        } else {
            String::new()
        }
    };
    let profile = ini_value(&read("app-state.ini"), "Application", "activeProfile");
    let profile = profile
        .filter(|p| {
            !p.is_empty()
                && !p.contains(['/', '\\', ':'])
                && p != ".."
                && directory.join(p).is_file()
        })
        .unwrap_or_else(|| "config.ini".into());
    ini_value(&read(&profile), "Global", "uiLanguage")
        .and_then(|v| v.parse::<u8>().ok())
        .filter(|v| *v <= 1)
}
fn prefs_from_root(root: &Path) -> Result<Value, String> {
    let primary = ui_preferences_path(root);
    let legacy = legacy_ui_preferences_path(root);
    let p = if primary.exists() {
        Some(primary)
    } else if legacy.exists() {
        Some(legacy)
    } else {
        None
    };
    let Some(p) = p else {
        let language = ini_language_from_dir(&root.join(CONFIG_DIR))
            .or_else(|| ini_language_from_dir(&root.join(LEGACY_CONFIG_DIR)))
            .unwrap_or(1);
        return Ok(json!({
            "version": 4,
            "language": language,
            "loginGlass": true,
            "reducedMotion": false,
            "reducedTransparency": false,
            "highContrast": false
        }));
    };
    if fs::metadata(&p).map_err(|e| e.to_string())?.len() > 131072 {
        return Err("Invalid UI preferences file size".into());
    }
    let v: Value = serde_json::from_slice(&fs::read(p).map_err(|e| e.to_string())?)
        .map_err(|e| e.to_string())?;
    if !v.is_object() {
        return Err("Invalid UI preferences JSON".into());
    }
    if v.get("version")
        .is_some_and(|version| !matches!(version.as_u64(), Some(1..=5)))
    {
        return Err("Unsupported UI preferences version".into());
    }
    Ok(v)
}
fn prefs() -> Result<Value, String> {
    prefs_from_root(&root()?)
}
fn ini_value(text: &str, section: &str, key: &str) -> Option<String> {
    let mut active = false;
    for line in text.lines() {
        let line = line.trim().trim_start_matches('\u{feff}');
        if line.starts_with('[') && line.ends_with(']') {
            active = line[1..line.len() - 1].eq_ignore_ascii_case(section);
            continue;
        }
        if active && !line.starts_with([';', '#']) {
            if let Some((name, value)) = line.split_once('=') {
                if name.trim().eq_ignore_ascii_case(key) {
                    return Some(value.trim().to_owned());
                }
            }
        }
    }
    None
}
fn save_preferences_to_root(root: &Path, value: &Value) -> Result<(), String> {
    let dir = root.join(CONFIG_DIR);
    fs::create_dir_all(&dir).map_err(|e| e.to_string())?;
    let temp = dir.join("ui-preferences.launcher.tmp");
    let mut f = fs::File::create(&temp).map_err(|e| e.to_string())?;
    f.write_all(&serde_json::to_vec_pretty(value).map_err(|e| e.to_string())?)
        .map_err(|e| e.to_string())?;
    f.sync_all().map_err(|e| e.to_string())?;
    drop(f);
    // Windows rename cannot replace an existing file; use the platform's atomic replacement.
    portable::replace_file(&temp, &dir.join("ui-preferences.json"))
}
fn save_preferences(value: &Value) -> Result<(), String> {
    save_preferences_to_root(&root()?, value)
}
fn send(native: &Native, value: Value) -> Result<(), String> {
    let mut input = native.input.lock().map_err(|e| e.to_string())?;
    writeln!(input, "{}", value).map_err(|e| e.to_string())?;
    input.flush().map_err(|e| e.to_string())
}
fn publish(app: &tauri::AppHandle, status: Status) {
    let state = app.state::<Runtime>();
    *state.status.lock().unwrap() = status.clone();
    let _ = app.emit("update-state", &status);
    if let Some(n) = state.native.lock().unwrap().as_ref() {
        if n.running.load(Ordering::Acquire) {
            let _ = send(n, json!({"command":"update","state":status}));
        }
    };
}
#[cfg(windows)]
fn set_dwm_attribute<T>(hwnd: HWND, attribute: DWMWINDOWATTRIBUTE, value: T) -> bool {
    // DWM reads the value synchronously using the supplied byte count.
    unsafe {
        DwmSetWindowAttribute(
            hwnd,
            attribute,
            std::ptr::from_ref(&value).cast(),
            std::mem::size_of::<T>() as u32,
        )
        .is_ok()
    }
}

fn appearance_preferences(_app: &tauri::AppHandle, mut value: Value) -> Value {
    let reduced_motion = value["reducedMotion"].as_bool().unwrap_or(false);
    let reduced_transparency = value["reducedTransparency"].as_bool().unwrap_or(false);
    let high_contrast = value["highContrast"].as_bool().unwrap_or(false);
    #[cfg(windows)]
    let native_acrylic = _app
        .get_webview_window("main")
        .and_then(|window| window.hwnd().ok())
        .is_some_and(|hwnd| {
            let enabled = value["loginGlass"].as_bool().unwrap_or(true)
                && !reduced_transparency
                && !high_contrast;
            let backdrop = if enabled {
                DWMSBT_TRANSIENTWINDOW
            } else {
                DWMSBT_NONE
            };
            // The documented desktop Acrylic attribute is unavailable on Windows 10.
            set_dwm_attribute(hwnd, DWMWA_SYSTEMBACKDROP_TYPE, backdrop) && enabled
        });
    #[cfg(not(windows))]
    let native_acrylic = false;

    value["nativeAcrylic"] = json!(native_acrylic);
    value["reducedMotion"] = json!(reduced_motion);
    value["reducedTransparency"] = json!(reduced_transparency);
    value["highContrast"] = json!(high_contrast);
    value
}
#[tauri::command]
fn preferences(app: tauri::AppHandle) -> Result<Value, String> {
    prefs().map(|p| appearance_preferences(&app, p))
}
#[tauri::command]
fn set_language(language: u8, app: tauri::AppHandle, state: State<Runtime>) -> Result<(), String> {
    if language > 1 {
        return Err("Invalid language".into());
    }
    if state
        .native
        .lock()
        .unwrap()
        .as_ref()
        .is_some_and(|n| n.running.load(Ordering::Acquire))
    {
        return Err("Console owns preferences while running".into());
    }
    let mut p = prefs()?;
    p["language"] = json!(language);
    save_preferences(&p)?;
    app.emit("preferences", appearance_preferences(&app, p))
        .map_err(|e| e.to_string())
}
#[tauri::command]
fn close_launcher(app: tauri::AppHandle, state: State<Runtime>) -> Result<(), String> {
    if state
        .native
        .lock()
        .unwrap()
        .as_ref()
        .is_some_and(|n| n.running.load(Ordering::Acquire))
    {
        if let Some(w) = app.get_webview_window("main") {
            w.hide().map_err(|e| e.to_string())?;
        }
    } else {
        app.exit(0);
    }
    Ok(())
}
#[tauri::command]
async fn authorize(app: tauri::AppHandle, username: String) -> Result<(), String> {
    let state = app.state::<Runtime>();
    let mut slot = state.native.lock().unwrap();
    if slot
        .as_ref()
        .is_some_and(|n| n.running.load(Ordering::Acquire))
    {
        return Ok(());
    }
    let dir = root()?;
    // The launcher owns this file until the child is spawned; if only legacy
    // config/ui-preferences.json exists, this migrates it into config_remake/.
    if !ui_preferences_path(&dir).exists() {
        save_preferences(&prefs()?)?;
    }
    let binary = dir.join("UNDMA_V3.exe");
    if !binary.is_file() {
        return Err("UNDMA_V3.exe is missing. Rebuild the portable package.".into());
    }
    use std::os::windows::process::CommandExt;
    let mut child = Command::new(binary)
        .arg("--launcher-stdio")
        .current_dir(dir)
        .creation_flags(0x08000000)
        .stdin(Stdio::piped())
        .stdout(Stdio::piped())
        .stderr(Stdio::null())
        .spawn()
        .map_err(|e| e.to_string())?;
    let output = child.stdout.take().ok_or("Missing runtime output")?;
    let native = Arc::new(Native {
        input: Mutex::new(child.stdin.take().ok_or("Missing runtime input")?),
        running: AtomicBool::new(true),
        reader_done: AtomicBool::new(false),
        saved: AtomicBool::new(false),
        save_failed: AtomicBool::new(false),
    });
    *slot = Some(native.clone());
    drop(slot);
    let read_app = app.clone();
    let read_native = native.clone();
    std::thread::spawn(move || {
        let mut log = root()
            .ok()
            .and_then(|p| RuntimeLogWriter::open(p.join("logs").join("launcher-runtime.log"), RUNTIME_LOG_MAX_BYTES).ok());
        for line in BufReader::new(output).lines().map_while(Result::ok) {
            if let Some(raw) = line.strip_prefix("UNIPC ") {
                if let Ok(v) = serde_json::from_str::<Value>(raw) {
                    match v["event"].as_str() {
                        Some("ready") => {
                            let _ = send(&read_native, json!({"command":"account","username":username}));
                            if let Some(w) = read_app.get_webview_window("main") {
                                let _ = w.hide();
                            }
                            let s = read_app.state::<Runtime>().status.lock().unwrap().clone();
                            let _ = send(&read_native, json!({"command":"update","state":s}));
                        }
                        Some("saved") => {
                            read_native.saved.store(true, Ordering::Release);
                        }
                        Some("save_failed") => {
                            read_native.save_failed.store(true, Ordering::Release);
                        }
                        Some("preferences") => {
                            let preferences = appearance_preferences(&read_app, v);
                            let _ = read_app.emit("preferences", preferences);
                        }
                        Some("download") => {
                            let a = read_app.clone();
                            tauri::async_runtime::spawn(async move {
                                let _ = download_update(a).await;
                            });
                        }
                        Some("check") => {
                            let a = read_app.clone();
                            tauri::async_runtime::spawn(async move {
                                let _ = check_update(a).await;
                            });
                        }
                        Some("install") => {
                            let a = read_app.clone();
                            tauri::async_runtime::spawn(async move {
                                let _ = install_update(a).await;
                            });
                        }
                        _ => {}
                    }
                }
            } else if let Some(writer) = log.as_mut() {
                writer.write_line(&line);
            }
        }
        read_native.reader_done.store(true, Ordering::Release);
    });
    std::thread::spawn(move || {
        let result = child.wait();
        native.running.store(false, Ordering::Release);
        let state = app.state::<Runtime>();
        if !state.installing.load(Ordering::Acquire) {
            if let Some(w) = app.get_webview_window("main") {
                let _ = w.show();
                let _ = w.set_focus();
            }
            if !result.is_ok_and(|s| s.success()) {
                let _ = app.emit(
                    "runtime-error",
                    "Runtime exited unexpectedly; see logs/launcher-runtime.log",
                );
            }
        }
    });
    Ok(())
}
#[tauri::command]
async fn check_update(app: tauri::AppHandle) -> Result<(), String> {
    let state = app.state::<Runtime>();
    if state.busy.swap(true, Ordering::AcqRel) {
        return Ok(());
    }
    publish(
        &app,
        Status {
            phase: "checking".into(),
            ..Default::default()
        },
    );
    let result = async {
        let u = app
            .updater()
            .map_err(|e| e.to_string())?
            .check()
            .await
            .map_err(|e| e.to_string())?;
        let status = if let Some(ref u) = u {
            Status {
                phase: "available".into(),
                version: u.version.clone(),
                ..Default::default()
            }
        } else {
            Status {
                phase: "current".into(),
                ..Default::default()
            }
        };
        *state.update.lock().unwrap() = u;
        *state.downloaded.lock().unwrap() = None;
        publish(&app, status);
        Ok::<(), String>(())
    }
    .await;
    state.busy.store(false, Ordering::Release);
    if let Err(ref e) = result {
        publish(
            &app,
            Status {
                phase: "error".into(),
                error: e.clone(),
                ..Default::default()
            },
        );
    }
    result
}
#[tauri::command]
async fn download_update(app: tauri::AppHandle) -> Result<(), String> {
    let state = app.state::<Runtime>();
    if state.busy.swap(true, Ordering::AcqRel) {
        return Ok(());
    }
    let result = async {
        let update = state
            .update
            .lock()
            .unwrap()
            .clone()
            .ok_or("No available update")?;
        let progress_app = app.clone();
        let version = update.version.clone();
        let progress_version = version.clone();
        let mut received = 0;
        let mut last_progress=Instant::now();
        publish(
            &app,
            Status {
                phase: "downloading".into(),
                version: version.clone(),
                ..Default::default()
            },
        );
        // Official updater verifies the complete download before returning bytes.
        let bytes = update
            .download(
                move |chunk, total| {
                    received += chunk as u64;
                    if last_progress.elapsed()<Duration::from_millis(100){return;}
                    last_progress=Instant::now();
                    publish(
                        &progress_app,
                        Status {
                            phase: "downloading".into(),
                            version: progress_version.clone(),
                            received,
                            total,
                            ..Default::default()
                        },
                    );
                },
                || {},
            )
            .await
            .map_err(|e| e.to_string())?;
        let staged = portable::stage(&root()?, &version, &bytes)?;
        fs::write(staged.join("verified.zip"), &bytes).map_err(|e| e.to_string())?;
        fs::write(
            staged.join("release.json"),
            serde_json::to_vec(&update.raw_json).map_err(|e| e.to_string())?,
        )
        .map_err(|e| e.to_string())?;
        *state.downloaded.lock().unwrap() = Some(staged);
        publish(
            &app,
            Status {
                phase: "ready".into(),
                version,
                ..Default::default()
            },
        );
        Ok::<(), String>(())
    }
    .await;
    state.busy.store(false, Ordering::Release);
    if let Err(ref e) = result {
        publish(
            &app,
            Status {
                phase: "error".into(),
                error: e.clone(),
                ..Default::default()
            },
        );
    }
    result
}
#[tauri::command]
async fn install_update(app: tauri::AppHandle) -> Result<(), String> {
    let state = app.state::<Runtime>();
    if state.installing.swap(true, Ordering::AcqRel) {
        return Ok(());
    }
    let result = async {
        if state.busy.load(Ordering::Acquire) {
            return Err("Download is still active".into());
        }
        let staged = state
            .downloaded
            .lock()
            .unwrap()
            .clone()
            .ok_or("No verified update is ready")?;
        let update = state
            .update
            .lock()
            .unwrap()
            .clone()
            .ok_or("Missing update metadata")?;
        update
            .verify(&fs::read(staged.join("verified.zip")).map_err(|e| e.to_string())?)
            .map_err(|e| e.to_string())?;
        let previous = state.status.lock().unwrap().clone();
        publish(
            &app,
            Status {
                phase: "stopping".into(),
                ..previous
            },
        );
        let native = state.native.lock().unwrap().clone();
        if let Some(n) = native {
            if n.running.load(Ordering::Acquire) {
                n.saved.store(false, Ordering::Release);
                n.save_failed.store(false, Ordering::Release);
                send(&n, json!({"command":"save_exit"}))?;
                let deadline = Instant::now() + Duration::from_secs(30);
                while n.running.load(Ordering::Acquire) || !n.reader_done.load(Ordering::Acquire) {
                    if n.save_failed.load(Ordering::Acquire) {
                        return Err("Saving failed; update was stopped".into());
                    }
                    if Instant::now() > deadline {
                        return Err("Runtime exit timed out; update was stopped".into());
                    }
                    tauri::async_runtime::spawn_blocking(|| {
                        std::thread::sleep(Duration::from_millis(100))
                    })
                    .await
                    .map_err(|e| e.to_string())?;
                }
                if !n.saved.load(Ordering::Acquire) {
                    return Err("Runtime closed without a successful save acknowledgement".into());
                }
            }
        }
        portable::launch_helper(&root()?, &staged)?;
        app.exit(0);
        Ok::<(), String>(())
    }
    .await;
    if let Err(ref e) = result {
        state.installing.store(false, Ordering::Release);
        publish(
            &app,
            Status {
                phase: "error".into(),
                error: e.clone(),
                ..Default::default()
            },
        );
        if let Some(w) = app.get_webview_window("main") {
            let _ = w.show();
        }
    }
    result
}
fn main() {
    if portable::helper_entry() {
        return;
    }
    tauri::Builder::default()
        .plugin(tauri_plugin_single_instance::init(|app, _, _| {
            if let Some(w) = app.get_webview_window("main") {
                let _ = w.show();
                let _ = w.set_focus();
            }
        }))
        .plugin(tauri_plugin_updater::Builder::new().build())
        .manage(Runtime::default())
        .on_window_event(|window, event| {
            if let tauri::WindowEvent::CloseRequested { api, .. } = event {
                let state = window.state::<Runtime>();
                if state
                    .native
                    .lock()
                    .unwrap()
                    .as_ref()
                    .is_some_and(|n| n.running.load(Ordering::Acquire))
                {
                    api.prevent_close();
                    let _ = window.hide();
                }
            }
        })
        .invoke_handler(tauri::generate_handler![
            preferences,
            set_language,
            authorize,
            close_launcher,
            check_update,
            download_update,
            install_update
        ])
        .setup(|app| {
            #[cfg(windows)]
            if let Some(hwnd) = app
                .get_webview_window("main")
                .and_then(|window| window.hwnd().ok())
            {
                set_dwm_attribute(hwnd, DWMWA_WINDOW_CORNER_PREFERENCE, DWMWCP_ROUND);
                set_dwm_attribute(hwnd, DWMWA_BORDER_COLOR, DWMWA_COLOR_NONE);
            }
            if let Some(path) = std::env::args().skip_while(|a| a != "--update-ack").nth(1) {
                let _ = fs::write(path, b"ready");
            }
            Ok(())
        })
        .run(tauri::generate_context!())
        .expect("UNLEASHED launcher failed");
}

#[cfg(test)]
mod tests {
    use super::RuntimeLogWriter;
    use std::{fs, time::{SystemTime, UNIX_EPOCH}};

    fn test_log_dir() -> std::path::PathBuf {
        let nanos = SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .unwrap()
            .as_nanos();
        let dir = std::env::temp_dir().join(format!("undma_v3_log_rotate_test_{}", nanos));
        fs::create_dir(&dir).unwrap();
        dir
    }

    #[test]
    fn runtime_log_rotates_on_size_limit_and_startup() {
        let dir = test_log_dir();
        let log_path = dir.join("launcher-runtime.log");
        let backup_path = dir.join("launcher-runtime.log.1");

        {
            let mut writer = RuntimeLogWriter::open(log_path.clone(), 32).unwrap();
            writer.write_line("first-line-1234567890");
            writer.write_line("second-line-1234567890");
            writer.write_line("third-line-1234567890");
        }

        assert!(log_path.is_file());
        assert!(backup_path.is_file());
        let current = fs::read_to_string(&log_path).unwrap();
        let backup = fs::read_to_string(&backup_path).unwrap();
        assert!(current.contains("third-line-1234567890"));
        assert!(!current.contains("first-line-1234567890"));
        assert!(backup.contains("second-line-1234567890"));
        assert!(fs::metadata(&log_path).unwrap().len() <= 32);

        // Oversized file on startup rotates before appending new lines.
        fs::write(&log_path, "0123456789012345678901234567890123456789").unwrap();
        {
            let mut writer = RuntimeLogWriter::open(log_path.clone(), 32).unwrap();
            writer.write_line("fresh-session");
        }
        let after_restart = fs::read_to_string(&log_path).unwrap();
        let rotated_after_restart = fs::read_to_string(&backup_path).unwrap();
        assert_eq!(after_restart.trim(), "fresh-session");
        assert!(rotated_after_restart.starts_with("0123456789"));

        let _ = fs::remove_dir_all(&dir);
    }

    #[cfg(windows)]
    #[test]
    fn runtime_log_preserves_both_files_when_backup_is_locked() {
        use std::os::windows::fs::OpenOptionsExt;

        let dir = test_log_dir();
        let log_path = dir.join("launcher-runtime.log");
        let backup_path = dir.join("launcher-runtime.log.1");
        fs::write(&backup_path, "previous rotation").unwrap();
        let backup_lock = fs::OpenOptions::new()
            .read(true)
            .share_mode(0x0000_0001 | 0x0000_0002) // Allow reads and writes, deny deletion.
            .open(&backup_path)
            .unwrap();

        let mut writer = RuntimeLogWriter::open(log_path.clone(), 12).unwrap();
        writer.write_line("first");
        writer.write_line("second");
        assert_eq!(fs::read_to_string(&log_path).unwrap(), "first\nsecond\n");
        assert_eq!(fs::read_to_string(&backup_path).unwrap(), "previous rotation");

        drop(writer);
        let mut writer = RuntimeLogWriter::open(log_path.clone(), 12).unwrap();
        writer.write_line("restart");
        assert_eq!(fs::read_to_string(&log_path).unwrap(), "first\nsecond\nrestart\n");
        assert_eq!(fs::read_to_string(&backup_path).unwrap(), "previous rotation");

        drop(backup_lock);
        writer.write_line("recovered");
        assert_eq!(fs::read_to_string(&log_path).unwrap(), "recovered\n");
        assert_eq!(fs::read_to_string(&backup_path).unwrap(), "first\nsecond\nrestart\n");
        drop(writer);
        let _ = fs::remove_dir_all(&dir);
    }

    #[test]
    fn preferences_accept_v1_to_v5_and_preserve_native_fields() {
        use super::{prefs_from_root, save_preferences_to_root};
        use serde_json::json;
        let dir = test_log_dir();
        let cfg = dir.join("config_remake");
        fs::create_dir_all(&cfg).unwrap();
        let path = cfg.join("ui-preferences.json");

        // Native V4 schema (version 4) with extended theme, visibility, and accessibility fields.
        let v4 = json!({
            "version": 4,
            "language": 1,
            "loginGlass": false,
            "reducedMotion": true,
            "reducedTransparency": true,
            "highContrast": false,
            "visibilityMode": 2,
            "rayBackend": 1,
            "activeThemeId": "custom-1",
            "baseDark": [0.05, 0.06, 0.08, 1.0],
            "accent": [0.2, 0.8, 0.6, 1.0],
            "customThemes": [
                {"id": "custom-1", "name": "Mint", "baseDark": [0.05, 0.06, 0.08, 1.0], "accent": [0.2, 0.8, 0.6, 1.0]}
            ]
        });
        fs::write(&path, serde_json::to_vec_pretty(&v4).unwrap()).unwrap();

        let mut loaded = prefs_from_root(&dir).expect("v4 preferences must load");
        assert_eq!(loaded["version"].as_u64(), Some(4));
        assert_eq!(loaded["loginGlass"].as_bool(), Some(false));
        assert_eq!(loaded["reducedMotion"].as_bool(), Some(true));
        assert_eq!(loaded["reducedTransparency"].as_bool(), Some(true));
        assert_eq!(loaded["highContrast"].as_bool(), Some(false));
        assert_eq!(loaded["visibilityMode"].as_u64(), Some(2));
        loaded["language"] = json!(0);
        save_preferences_to_root(&dir, &loaded).expect("v4 preferences must save");

        let reloaded = prefs_from_root(&dir).expect("reloaded v4 preferences must load");
        assert_eq!(reloaded["version"].as_u64(), Some(4));
        assert_eq!(reloaded["language"].as_u64(), Some(0));
        assert_eq!(reloaded["reducedMotion"].as_bool(), Some(true));
        assert_eq!(reloaded["reducedTransparency"].as_bool(), Some(true));
        assert_eq!(reloaded["highContrast"].as_bool(), Some(false));
        assert_eq!(reloaded["visibilityMode"].as_u64(), Some(2));
        assert_eq!(reloaded["rayBackend"].as_u64(), Some(1));
        assert_eq!(reloaded["activeThemeId"].as_str(), Some("custom-1"));
        assert_eq!(reloaded["customThemes"].as_array().map(|a| a.len()), Some(1));

        // Legacy v1..v3 and forward v5 remain accepted.
        for ver in [1u64, 2u64, 3u64, 5u64] {
            fs::write(&path, serde_json::to_vec(&json!({"version": ver, "language": 1})).unwrap()).unwrap();
            assert_eq!(prefs_from_root(&dir).unwrap()["version"].as_u64(), Some(ver));
        }

        // Future schema version > 5 must still be rejected.
        fs::write(&path, serde_json::to_vec(&json!({"version": 6, "language": 1})).unwrap()).unwrap();
        assert!(prefs_from_root(&dir).is_err());

        let _ = fs::remove_dir_all(&dir);
    }

    #[test]
    fn preferences_fall_back_from_legacy_config_and_save_to_config_remake() {
        use super::{prefs_from_root, save_preferences_to_root};
        use serde_json::json;
        let dir = test_log_dir();
        let legacy_cfg = dir.join("config");
        fs::create_dir_all(&legacy_cfg).unwrap();
        let legacy_path = legacy_cfg.join("ui-preferences.json");
        let primary_path = dir.join("config_remake").join("ui-preferences.json");

        fs::write(
            &legacy_path,
            serde_json::to_vec_pretty(&json!({
                "version": 4,
                "language": 0,
                "loginGlass": false,
                "highContrast": true,
                "visibilityMode": 3
            }))
            .unwrap(),
        )
        .unwrap();

        // Fallback reads legacy config/ui-preferences.json when config_remake/ is absent.
        let mut loaded = prefs_from_root(&dir).expect("legacy preferences must load");
        assert_eq!(loaded["language"].as_u64(), Some(0));
        assert_eq!(loaded["highContrast"].as_bool(), Some(true));
        assert_eq!(loaded["visibilityMode"].as_u64(), Some(3));
        assert!(!primary_path.exists());

        // Saving writes atomically into config_remake/ui-preferences.json.
        loaded["language"] = json!(1);
        save_preferences_to_root(&dir, &loaded).expect("save to config_remake must succeed");
        assert!(primary_path.is_file());

        // Subsequent loads must prefer config_remake/ over legacy config/.
        let reloaded = prefs_from_root(&dir).expect("primary preferences must load");
        assert_eq!(reloaded["language"].as_u64(), Some(1));
        assert_eq!(reloaded["highContrast"].as_bool(), Some(true));
        assert_eq!(reloaded["visibilityMode"].as_u64(), Some(3));

        let _ = fs::remove_dir_all(&dir);
    }
}
