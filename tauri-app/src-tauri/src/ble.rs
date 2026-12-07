// BLE central transport (btleplug / WinRT). Discovers the Pico by our service UUID,
// writes the PIN, subscribes to the event characteristic and bridges text lines.
use std::str::FromStr;
use std::time::Duration;

use btleplug::api::{BDAddr, Central, Manager as _, Peripheral as _, ScanFilter, WriteType};
use btleplug::platform::{Adapter, Manager, Peripheral};
use futures::StreamExt;
use serde::Serialize;
use tauri::{AppHandle, Emitter};
use uuid::Uuid;

const SVC: Uuid = Uuid::from_u128(0x5a4b3c2d_1e5f_3e9c_114b_9c7a0100b2a1);
const PIN: Uuid = Uuid::from_u128(0x5a4b3c2d_1e5f_3e9c_114b_9c7a0200b2a1);
const CMD: Uuid = Uuid::from_u128(0x5a4b3c2d_1e5f_3e9c_114b_9c7a0300b2a1);
const EVT: Uuid = Uuid::from_u128(0x5a4b3c2d_1e5f_3e9c_114b_9c7a0400b2a1);

use crate::Status;

#[derive(Serialize, Clone)]
pub struct Dev {
    pub address: String,
    pub name: String,
    pub rssi: i16,
    // true only if the device positively advertised that a non-default PIN is
    // required (manufacturer field company 0xFFFF, marker 'H', flag byte). Absent
    // flag / default PIN -> false, so the app can connect with 0000 silently.
    pub pin_required: bool,
}

// One shared adapter for the whole app. Creating a fresh Manager/Adapter per
// call churns the WinRT advertisement watcher, which makes a follow-up scan
// (e.g. the one inside connect) silently return no peripherals -> "device not
// found" even though the device is advertising. Reusing a single adapter also
// means a device found by `scan_devices` is still known when we connect.
static ADAPTER: tokio::sync::OnceCell<Adapter> = tokio::sync::OnceCell::const_new();

async fn first_adapter() -> Result<Adapter, String> {
    let a = ADAPTER
        .get_or_try_init(|| async {
            let m = Manager::new().await.map_err(|e| e.to_string())?;
            m.adapters()
                .await
                .map_err(|e| e.to_string())?
                .into_iter()
                .next()
                .ok_or_else(|| "no Bluetooth adapter".to_string())
        })
        .await?;
    Ok(a.clone())
}

pub async fn available() -> bool {
    first_adapter().await.is_ok()
}

pub async fn scan(ms: u64) -> Result<Vec<Dev>, String> {
    let a = first_adapter().await?;
    a.start_scan(ScanFilter { services: vec![SVC] }).await.map_err(|e| e.to_string())?;
    tokio::time::sleep(Duration::from_millis(ms)).await;
    let mut out: Vec<Dev> = Vec::new();
    for p in a.peripherals().await.map_err(|e| e.to_string())? {
        if let Ok(Some(props)) = p.properties().await {
            let name = props.local_name.unwrap_or_default();
            // btleplug/WinRT ignores the scan ScanFilter and reports every BLE
            // device nearby, so filter here: keep only our controllers (they
            // advertise our service UUID, or carry the Helvar name).
            let is_ours = props.services.contains(&SVC) || name.contains("Helvar");
            if !is_ours {
                continue;
            }
            // read the advertised "PIN required" flag (company 0xFFFF, marker 'H')
            let pin_required = props
                .manufacturer_data
                .get(&0xFFFF)
                .map(|d| d.first() == Some(&b'H') && d.get(1) == Some(&1u8))
                .unwrap_or(false);
            out.push(Dev {
                address: p.address().to_string(),
                name: if name.is_empty() { "Helvar Desk".into() } else { name },
                rssi: props.rssi.unwrap_or(0),
                pin_required,
            });
        }
    }
    a.stop_scan().await.ok();
    out.sort_by(|x, y| y.rssi.cmp(&x.rssi));
    out.dedup_by(|x, y| x.address == y.address);
    Ok(out)
}

// step logger -> %TEMP%/helvar_ble.log; off unless HELVAR_BLE_LOG is set
fn blog(msg: &str) {
    use std::io::Write;
    if std::env::var_os("HELVAR_BLE_LOG").is_none() {
        return;
    }
    let ts = std::time::SystemTime::now()
        .duration_since(std::time::UNIX_EPOCH)
        .map(|d| d.as_millis())
        .unwrap_or(0);
    let path = std::env::temp_dir().join("helvar_ble.log");
    if let Ok(mut f) = std::fs::OpenOptions::new().create(true).append(true).open(path) {
        let _ = writeln!(f, "{ts} {msg}");
    }
}

pub async fn run(
    app: AppHandle,
    address: String,
    pin: String,
    mut cmd_rx: tauri::async_runtime::Receiver<String>,
) {
    blog(&format!("=== run start addr={address}"));
    // Auto-reconnect loop. A session ends either because the user disconnected
    // (channel closed) or because the link dropped (device idle-kick, write
    // error). On a drop we transparently reconnect and keep serving the same
    // command channel, so the UI stays "connected" and the next slider move just
    // works. We only surface an error (and give up) if we repeatedly can't even
    // establish a link.
    let mut outcome_err: Option<String> = None;
    // Guard against a tight reconnect loop: count sessions that died almost
    // immediately. A session that lived a while (real use) resets the streak.
    let mut dead_streak = 0u8;
    loop {
        let t0 = std::time::Instant::now();
        let outcome = run_inner(&app, &address, &pin, &mut cmd_rx).await;
        let short = t0.elapsed() < Duration::from_secs(2);
        match outcome {
            End::User => {
                blog("session end: user disconnect");
                break;
            }
            End::LinkLost => {
                if short { dead_streak += 1 } else { dead_streak = 0 }
                blog(&format!("session end: link lost (short={short}, streak={dead_streak}) -> reconnect"));
                if dead_streak >= 5 {
                    outcome_err = Some("Bluetooth connection is unstable".into());
                    break;
                }
                tokio::time::sleep(Duration::from_millis(600)).await;
                continue;
            }
            End::SetupFailed(e) => {
                dead_streak += 1;
                blog(&format!("session end: setup failed (streak={dead_streak}): {e}"));
                if dead_streak >= 5 {
                    outcome_err = Some(e);
                    break;
                }
                tokio::time::sleep(Duration::from_millis(800)).await;
                continue;
            }
        }
    }
    blog(&format!("run end err={outcome_err:?}"));
    let _ = app.emit(
        "status",
        Status { connected: false, kind: "bt".into(), label: String::new(), error: outcome_err },
    );
}

enum End {
    User,
    LinkLost,
    SetupFailed(String),
}

async fn run_inner(
    app: &AppHandle,
    address: &str,
    pin: &str,
    cmd_rx: &mut tauri::async_runtime::Receiver<String>,
) -> End {
    let a = match first_adapter().await {
        Ok(a) => a,
        Err(e) => return End::SetupFailed(e),
    };
    blog("got adapter");
    let target = match BDAddr::from_str(address) {
        Ok(t) => t,
        Err(e) => return End::SetupFailed(e.to_string()),
    };
    if let Err(e) = a.start_scan(ScanFilter { services: vec![SVC] }).await {
        return End::SetupFailed(e.to_string());
    }
    blog("scan started, searching for target");

    let mut periph: Option<Peripheral> = None;
    for i in 0..40 {
        if let Ok(list) = a.peripherals().await {
            if i % 10 == 0 {
                blog(&format!("poll {i}: {} peripherals known", list.len()));
            }
            if let Some(p) = list.into_iter().find(|p| p.address() == target) {
                periph = Some(p);
                break;
            }
        }
        tokio::time::sleep(Duration::from_millis(100)).await;
    }
    a.stop_scan().await.ok();
    let p = match periph {
        Some(p) => p,
        None => {
            blog("device not found in connect scan");
            return End::SetupFailed("device not found".to_string());
        }
    };
    blog("target found, bringing link up");

    // Bring the link up: connect → discover → settle → subscribe → auth. One
    // clean retry, and we FULLY disconnect on every failure so a half-open link
    // is never left behind — a leaked link keeps the device "connected" to
    // Windows, so it then vanishes from scans and its slot on the device stays
    // used. The firmware now defers its post-connect re-advertise, so a short
    // settle before the CCC (subscribe) write is enough to dodge WinRT 0x800704C7.
    let settle = Duration::from_millis(900);
    let mut session = None;
    let mut last_err = String::new();
    for attempt in 0..2u8 {
        match setup_link(&p, pin, settle).await {
            Ok(s) => {
                session = Some(s);
                break;
            }
            Err(e) => {
                last_err = e;
                let _ = tokio::time::timeout(Duration::from_secs(5), p.disconnect()).await;
                if attempt == 0 {
                    tokio::time::sleep(Duration::from_millis(1200)).await;
                }
            }
        }
    }
    let (c_cmd, mut notif) = match session {
        Some(s) => s,
        None => {
            let _ = tokio::time::timeout(Duration::from_secs(5), p.disconnect()).await;
            return End::SetupFailed(last_err);
        }
    };

    let _ = app.emit(
        "status",
        Status { connected: true, kind: "bt".into(), label: address.to_string(), error: None },
    );

    let mut acc: Vec<u8> = Vec::with_capacity(256);
    let end;
    loop {
        tokio::select! {
            cmd = cmd_rx.recv() => {
                match cmd {
                    Some(line) => {
                        blog(&format!("BT tx cmd: {line}"));
                        let mut d = line.into_bytes();
                        d.push(b'\n');
                        match tokio::time::timeout(
                            Duration::from_secs(6),
                            p.write(&c_cmd, &d, WriteType::WithoutResponse),
                        )
                        .await
                        {
                            Ok(Ok(())) => {}
                            Ok(Err(e)) => {
                                blog(&format!("BT tx write error: {e} -> link lost"));
                                end = End::LinkLost;
                                break;
                            }
                            Err(_) => {
                                blog("BT tx write timed out -> link lost");
                                end = End::LinkLost;
                                break;
                            }
                        }
                    }
                    None => {
                        blog("BT cmd channel closed -> user disconnect");
                        end = End::User;
                        break;
                    }
                }
            }
            n = notif.next() => {
                match n {
                    Some(v) => {
                        blog(&format!("BT rx {} bytes", v.value.len()));
                        emit_lines(app, &mut acc, &v.value);
                    }
                    None => {
                        blog("BT notif stream ended -> link lost");
                        end = End::LinkLost;
                        break;
                    }
                }
            }
        }
    }
    let _ = tokio::time::timeout(Duration::from_secs(5), p.disconnect()).await;
    end
}

type NotifStream =
    std::pin::Pin<Box<dyn futures::Stream<Item = btleplug::api::ValueNotification> + Send>>;

// Connect + discover + subscribe + authenticate. Returns the command
// characteristic and the notification stream on success. The caller always
// disconnects on failure, so this never leaves a half-open link behind.
async fn setup_link(
    p: &Peripheral,
    pin: &str,
    settle: Duration,
) -> Result<(btleplug::api::Characteristic, NotifStream), String> {
    // Every btleplug/WinRT call below can block indefinitely (a stuck connect
    // or GATT op never returns an error on Windows), which would hang the app's
    // "Connecting…" spinner forever. Bound each one so we always either succeed
    // or surface a real error.
    blog("setup: connecting");
    tmo(8, "connect", p.connect()).await?;
    blog("setup: connected, discovering");
    tmo(8, "discover", p.discover_services()).await?;
    let chars = p.characteristics();
    blog(&format!("setup: discovered {} chars", chars.len()));
    let find = |u: Uuid| chars.iter().find(|c| c.uuid == u).cloned();
    let c_cmd = find(CMD).ok_or("command characteristic missing")?;
    let c_evt = find(EVT).ok_or("event characteristic missing")?;
    let c_pin = find(PIN).ok_or("PIN characteristic missing")?;
    // let the link stabilise before the CCC (subscribe) write
    tokio::time::sleep(settle).await;
    blog("setup: subscribing");
    tmo(8, "subscribe", p.subscribe(&c_evt)).await?;
    blog("setup: subscribed, writing pin");
    tmo(6, "pin write", p.write(&c_pin, pin.as_bytes(), WriteType::WithResponse)).await?;
    blog("setup: pin written, getting notif stream");
    let notif = tmo(6, "notifications", p.notifications()).await?;
    blog("setup: OK");
    Ok((c_cmd, notif))
}

// Await a btleplug future with a timeout, mapping both the timeout and the
// inner error to a labelled String.
async fn tmo<T, F>(secs: u64, label: &str, fut: F) -> Result<T, String>
where
    F: std::future::Future<Output = btleplug::Result<T>>,
{
    match tokio::time::timeout(Duration::from_secs(secs), fut).await {
        Err(_) => Err(format!("{label} timed out after {secs}s")),
        Ok(Err(e)) => Err(format!("{label}: {e}")),
        Ok(Ok(v)) => Ok(v),
    }
}

fn emit_lines(app: &AppHandle, acc: &mut Vec<u8>, data: &[u8]) {
    for &b in data {
        if b == b'\r' {
            continue;
        }
        if b == b'\n' {
            let line = String::from_utf8_lossy(acc).to_string();
            acc.clear();
            if !line.is_empty() {
                let _ = app.emit("line", line);
            }
        } else {
            acc.push(b);
            if acc.len() > 1024 {
                acc.clear();
            }
        }
    }
}
