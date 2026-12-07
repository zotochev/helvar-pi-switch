# helvar-pi-switch

Control the brightness of **Helvar ActiveAhead** office lamps from a Windows PC,
using a **Raspberry Pi Pico W** as a BLE bridge.

The Pico W broadcasts the same kind of BLE advertising packets the lamps already
respond to, so no gateway, hub, or cloud account is involved. A desktop app (or a
rotary encoder wired to the Pico) sets the level; the Pico does the broadcasting.

```
┌──────────────┐   USB serial / BLE GATT   ┌───────────┐   BLE adv bursts   ┌────────┐
│  Windows app │ ────────────────────────► │  Pico W   │ ─────────────────► │ lamps  │
│   (Helvar)   │                           │ firmware  │                    │ Helvar │
└──────────────┘                           └───────────┘                    └────────┘
                                                 ▲
                                           rotary encoder
                                            (optional)
```

## What you need

- A **Raspberry Pi Pico W** (the wireless one — BLE is required).
- A USB cable.
- One or more **Helvar ActiveAhead** lamps within BLE range.
- Windows 10/11 for the desktop app. (WebView2 ships with Windows 11; on Windows 10
  it is installed by most browsers already.)
- Optional: a KY-040 / EC11 rotary encoder for physical control (wiring in
  [`firmware/README.md`](firmware/README.md)).

## Repository layout

| Path | What it is |
| --- | --- |
| `firmware/controller/` | The main Pico W firmware: broadcasts lamp-control packets, exposes a USB serial + BLE GATT control interface, stores config in flash. |
| `firmware/hello_ble/`, `firmware/lamp_sniffer/` | Development/diagnostic firmwares used while reverse-engineering the protocol. |
| `tauri-app/` | The Windows desktop app (**Tauri v2**: Rust backend + vanilla-TS frontend, Material 3 UI). Connects over USB **or** Bluetooth. |
| `tray_app/` | An older Python/CustomTkinter tray app (USB only). Superseded by `tauri-app`, kept for reference. |
| `tools/` | Helper scripts (`lamp_gui.py`, `btsnoop_adv.py`). |

## Quick start

### 1. Flash the firmware

1. Hold **BOOTSEL** on the Pico W and plug in USB. A drive named `RPI-RP2` appears.
2. Copy `firmware/controller/.pio/build/pico_w/firmware.uf2` onto that drive.
   (Build it first — see below — or use a prebuilt `.uf2` if you have one.)
3. The board reboots on its own and shows up as a COM port.

### 2. Run the desktop app

Launch `Helvar.exe` (build it with `npm run tauri build`, output at
`tauri-app/src-tauri/target/release/Helvar.exe`). It is a single portable
executable — no installer.

1. Choose **USB**, pick the Pico's COM port, and click **Connect**.
2. Use **Find and add lamps**: change a lamp's brightness in its own app once, and
   the controller catches its address and adds it as a zone.
3. Drag a zone's slider to set brightness. Done.

## Bluetooth

The app can also control the Pico wirelessly over BLE.

- Bluetooth must be enabled on the device (toggle in **Device settings**, USB only).
- Connecting over BT requires the device **PIN** (default `0000`). The PIN can only
  be changed over USB.
- The device name (shown when scanning) is also set over USB.

Note: while a BT control link is up, the Pico briefly drops it to broadcast each
command to the lamp (a single radio can't do both at once) and the app reconnects
automatically. This is normal; a short reconnect after each change is expected.

## Building from source

### Firmware (PlatformIO)

```powershell
python -m platformio run -d firmware/controller
```

Produces `firmware/controller/.pio/build/pico_w/firmware.uf2`. With the board
attached you can flash directly:

```powershell
python -m platformio run -d firmware/controller -t upload
```

Toolchain: [PlatformIO](https://platformio.org/) with the arduino-pico
(earlephilhower) core and BTstack — configured in
`firmware/controller/platformio.ini`.

### Desktop app (Tauri)

Prerequisites: [Node.js](https://nodejs.org/), [Rust](https://rustup.rs/) (MSVC
toolchain), and the Tauri prerequisites for Windows.

```powershell
cd tauri-app
npm install
npm run tauri build
```

The portable exe is written to `tauri-app/src-tauri/target/release/Helvar.exe`.
For development with hot-reload: `npm run tauri dev`.

## How it works (protocol)

The lamps act on short BLE advertising bursts carrying manufacturer-specific data.
The firmware sends a 21-byte template in which three fields vary:

- a **lamp address** byte (the DALI short address, e.g. `7B`, `7C`),
- a **level** byte (0–254, a DALI arc-power curve; `0` = off, `254` = 100%),
- a **sequence** byte that increments per command (the lamp ignores repeats).

A fresh random MAC is used for every command, matching what the official phone app
does. Control is one-way: the lamp does not reply.

Over both USB serial and BLE GATT the firmware speaks the **same line-based text
protocol** (`lamp <idx>`, `set <pct>`, `lamps 7B 7C`, `scan`, `save`, …). See
[`firmware/README.md`](firmware/README.md) for the full command reference and the
reverse-engineering notes.

## Limitations

- **One-way control.** The system knows the state only of commands it sent itself.
  The phone app, wall switches, and motion sensors drive the lamps over Helvar's
  encrypted ActiveAhead Bluetooth mesh, which cannot be passively decoded without
  the network keys — so this bridge cannot observe brightness changes made by other
  controllers.
- Built and tested against a specific ActiveAhead setup; the packet template may
  need adjusting for other installations (the app and firmware let you edit it).

## License

No license is specified. This is a personal/reverse-engineering project; treat it
as all-rights-reserved unless the owner states otherwise.
