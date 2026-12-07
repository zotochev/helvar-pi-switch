mod ble;
mod serial;

use std::sync::Mutex;

use serde::Serialize;
use serialport::SerialPortType;
use tauri::menu::{Menu, MenuItem};
use tauri::tray::{MouseButton, MouseButtonState, TrayIconBuilder, TrayIconEvent};
use tauri::{AppHandle, Emitter, Manager, State, WindowEvent};

// ---- shared state ----
pub enum CmdTx {
    Usb(std::sync::mpsc::Sender<String>),
    Bt(tauri::async_runtime::Sender<String>),
}

#[derive(Default)]
pub struct AppState {
    pub link: Mutex<Option<CmdTx>>,
}

#[derive(Serialize, Clone)]
pub struct Status {
    pub connected: bool,
    pub kind: String,
    pub label: String,
    pub error: Option<String>,
}

#[derive(Serialize)]
pub struct PortInfo {
    pub name: String,
    pub is_pico: bool,
    pub descr: String,
}

// ---- transport commands ----
#[tauri::command]
fn list_serial_ports() -> Vec<PortInfo> {
    serialport::available_ports()
        .unwrap_or_default()
        .into_iter()
        .map(|p| {
            let (is_pico, descr) = match &p.port_type {
                SerialPortType::UsbPort(u) => (
                    u.vid == 0x2E8A,
                    format!(
                        "{:04x}:{:04x} {}",
                        u.vid,
                        u.pid,
                        u.product.clone().unwrap_or_default()
                    ),
                ),
                _ => (false, String::new()),
            };
            PortInfo { name: p.port_name, is_pico, descr }
        })
        .collect()
}

#[tauri::command]
fn connect_usb(app: AppHandle, state: State<AppState>, port: String) -> Result<(), String> {
    *state.link.lock().unwrap() = None; // drop any existing link
    let handle = serial::open(&port)?;
    let (tx, rx) = std::sync::mpsc::channel::<String>();
    let app2 = app.clone();
    let label = port.clone();
    std::thread::spawn(move || serial::run(app2, handle, rx, label));
    *state.link.lock().unwrap() = Some(CmdTx::Usb(tx));
    Ok(())
}

#[tauri::command]
fn connect_bt(app: AppHandle, state: State<AppState>, address: String, pin: String) {
    *state.link.lock().unwrap() = None;
    let (tx, rx) = tauri::async_runtime::channel::<String>(64);
    *state.link.lock().unwrap() = Some(CmdTx::Bt(tx));
    tauri::async_runtime::spawn(ble::run(app, address, pin, rx));
}

#[tauri::command]
fn disconnect(state: State<AppState>) {
    *state.link.lock().unwrap() = None; // dropping the sender stops the worker
}

#[tauri::command]
fn send(state: State<AppState>, line: String) -> Result<(), String> {
    let g = state.link.lock().unwrap();
    match &*g {
        Some(CmdTx::Usb(tx)) => tx.send(line).map_err(|e| e.to_string()),
        Some(CmdTx::Bt(tx)) => tx.try_send(line).map_err(|e| e.to_string()),
        None => Err("not connected".into()),
    }
}

#[tauri::command]
async fn bt_available() -> bool {
    ble::available().await
}

#[tauri::command]
async fn scan_devices(ms: Option<u64>) -> Result<Vec<ble::Dev>, String> {
    ble::scan(ms.unwrap_or(4000)).await
}

// ---- app config persistence (zones / presets / per-device pin) ----
fn config_path(app: &AppHandle) -> Result<std::path::PathBuf, String> {
    let dir = app.path().app_config_dir().map_err(|e| e.to_string())?;
    std::fs::create_dir_all(&dir).map_err(|e| e.to_string())?;
    Ok(dir.join("config.json"))
}

#[tauri::command]
fn load_app_config(app: AppHandle) -> serde_json::Value {
    config_path(&app)
        .ok()
        .and_then(|p| std::fs::read_to_string(p).ok())
        .and_then(|s| serde_json::from_str(&s).ok())
        .unwrap_or(serde_json::Value::Null)
}

#[tauri::command]
fn save_app_config(app: AppHandle, cfg: serde_json::Value) -> Result<(), String> {
    let p = config_path(&app)?;
    std::fs::write(p, serde_json::to_string_pretty(&cfg).unwrap()).map_err(|e| e.to_string())
}

// ---- tray / window ----
fn show_main(app: &AppHandle) {
    if let Some(w) = app.get_webview_window("main") {
        let _ = w.show();
        let _ = w.unminimize();
        let _ = w.set_focus();
    }
}

#[cfg_attr(mobile, tauri::mobile_entry_point)]
pub fn run() {
    tauri::Builder::default()
        .plugin(tauri_plugin_opener::init())
        .manage(AppState::default())
        .invoke_handler(tauri::generate_handler![
            list_serial_ports,
            connect_usb,
            connect_bt,
            disconnect,
            send,
            bt_available,
            scan_devices,
            load_app_config,
            save_app_config,
        ])
        .setup(|app| {
            let show = MenuItem::with_id(app, "show", "Показать", true, None::<&str>)?;
            let quit = MenuItem::with_id(app, "quit", "Выход", true, None::<&str>)?;
            let menu = Menu::with_items(app, &[&show, &quit])?;
            TrayIconBuilder::with_id("tray")
                .tooltip("Helvar")
                .icon(app.default_window_icon().unwrap().clone())
                .menu(&menu)
                .show_menu_on_left_click(false)
                .on_menu_event(|app, event| match event.id.as_ref() {
                    "show" => show_main(app),
                    "quit" => app.exit(0),
                    _ => {}
                })
                .on_tray_icon_event(|tray, event| {
                    if let TrayIconEvent::Click {
                        button: MouseButton::Left,
                        button_state: MouseButtonState::Up,
                        ..
                    } = event
                    {
                        let app = tray.app_handle();
                        if let Some(w) = app.get_webview_window("main") {
                            if w.is_visible().unwrap_or(false) {
                                let _ = w.hide();
                            } else {
                                show_main(app);
                            }
                        }
                    }
                })
                .build(app)?;
            Ok(())
        })
        .on_window_event(|window, event| {
            if let WindowEvent::CloseRequested { api, .. } = event {
                // minimise to tray instead of quitting
                api.prevent_close();
                let _ = window.hide();
            }
        })
        .run(tauri::generate_context!())
        .expect("error while running tauri application");
}
