// USB-CDC serial transport: one thread does duplex (short read timeout + drain tx).
use std::io::Write;
use std::sync::mpsc::{Receiver, TryRecvError};
use std::time::Duration;

use serialport::SerialPort;
use tauri::{AppHandle, Emitter};

use crate::Status;

pub fn open(port: &str) -> Result<Box<dyn SerialPort>, String> {
    let mut p = serialport::new(port, 115200)
        .timeout(Duration::from_millis(40))
        .open()
        .map_err(|e| e.to_string())?;
    // The Pico's USB-CDC (TinyUSB) only flushes its output once the host raises
    // DTR — pyserial does this on open, serialport-rs does not. Without it the
    // device receives commands but its replies never reach us.
    let _ = p.write_data_terminal_ready(true);
    let _ = p.write_request_to_send(true);
    Ok(p)
}

pub fn run(app: AppHandle, mut port: Box<dyn SerialPort>, rx: Receiver<String>, label: String) {
    let _ = app.emit(
        "status",
        Status { connected: true, kind: "usb".into(), label: label.clone(), error: None },
    );

    let mut acc: Vec<u8> = Vec::with_capacity(256);
    let mut buf = [0u8; 512];
    loop {
        // drain pending outgoing commands
        loop {
            match rx.try_recv() {
                Ok(line) => {
                    if port.write_all(line.as_bytes()).is_err() || port.write_all(b"\n").is_err() {
                        finish(&app, Some("write failed".into()));
                        return;
                    }
                }
                Err(TryRecvError::Empty) => break,
                Err(TryRecvError::Disconnected) => {
                    finish(&app, None); // explicit disconnect
                    return;
                }
            }
        }
        // read whatever is available
        match port.read(&mut buf) {
            Ok(0) => {}
            Ok(n) => emit_lines(&app, &mut acc, &buf[..n]),
            Err(ref e) if e.kind() == std::io::ErrorKind::TimedOut => {}
            Err(e) => {
                finish(&app, Some(e.to_string()));
                return;
            }
        }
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

fn finish(app: &AppHandle, error: Option<String>) {
    let _ = app.emit(
        "status",
        Status { connected: false, kind: "usb".into(), label: String::new(), error },
    );
}
