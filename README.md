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

## Provisioning for a new installation

A freshly flashed controller ships with **no lamps configured** — on first connect
the app shows an empty zone list and the **Add lamps** card. This is intentional:
the lamp addresses and the network ID are specific to one ActiveAhead installation,
so defaults from another office would only show zones that control nothing.

To make the device control a given set of lamps it needs two things:

1. **Lamp addresses** — the DALI short address of each lamp (one byte, e.g. `7B`, `7C`).
2. **Network ID** — a 4-byte site identifier carried in the packet template
   (`tmpl[4..7]`, e.g. `1A DF 70 00`).

Two ways to provision, both in the app (USB or BT):

- **Find and add lamps** — captures both the address and the network ID from the
  air while you change a lamp's brightness in its own app. Note: this only works if
  that control traffic is sent as the open broadcast packets this project uses; if
  the installation drives its lamps over the encrypted ActiveAhead mesh, nothing is
  captured (see Limitations).
- **Zones → Edit** — type the lamp addresses manually (needs the network ID already
  set in the template; adjust it with the firmware `byte 4 1A` … or `tmpl …`
  commands, or the editor hint).

After provisioning, `save` writes it to flash so it persists across power cycles.
(This office's values, for reference: lamps `7B 7C`, network `1A DF 70 00`.)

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

This section documents the reverse-engineered BLE control protocol as implemented
by the firmware. It was derived from btsnoop HCI captures of the official phone app
(`tools/btsnoop_adv.py`) and confirmed by live sniffing (see `firmware/lamp_sniffer/`).

### Radio layer

Lamps act on **connectionless BLE advertising bursts** — there is no GATT
connection to the lamp and no pairing. Each command is a short burst of identical
advertising PDUs:

| Property | Value |
| --- | --- |
| PDU type | `ADV_SCAN_IND` (scannable undirected), legacy PDU |
| PHY | LE 1M |
| Channels | 37/38/39 (all three) |
| Advertising interval | ~100 ms (configurable; `interval*1.6` in 0.625 ms units) |
| Burst duration | ~1.5 s per command, or until the next command |
| Advertiser address | **fresh random MAC per command** (random-static; the phone uses RPAs) |

Because the source address changes every command, receivers must filter on the
payload (service UUID `0x1234` / the manufacturer data), **not** on MAC address.
Control is strictly one-way — the lamp never replies.

### Advertising payload (21 bytes)

The payload is three standard AD structures. Example template (`cfg.tmpl`):

```
idx: 0  1  2  3  4  5  6  7  8  9  10 11 12 13 14 15 16 17 18 19 20
     0D FF 00 00 1A DF 70 00 7B LV 00 00 00 SQ 02 0A 01 03 03 34 12
     └──────── AD #1: Manufacturer Specific Data ─────┘ └AD#2┘ └─ AD #3 ─┘
```

**AD #1 — Manufacturer Specific Data** (`len=0x0D`, type `0xFF`):

| Bytes | Field | Meaning |
| --- | --- | --- |
| `[2..3]` | Company ID | `0x0000` (little-endian; not a real assigned ID) |
| `[4..7]` | Network / site ID | `1A DF 70 00` — identifies the ActiveAhead network |
| `[8]` | **Lamp address** | DALI short address, e.g. `0x7B`, `0x7C` |
| `[9]` | **Level** | brightness as a DALI *arc power level*, `0x00`–`0xFE` (see below) |
| `[10..12]` | (reserved / color) | always `00 00 00` in captures |
| `[13]` | **Sequence** | 1-byte counter, shared across lamps (see below) |

**AD #2 — Tx Power Level** (`02 0A 01`): type `0x0A`, value `0x01`.

**AD #3 — Complete List of 16-bit Service UUIDs** (`03 03 34 12`): UUID `0x1234`
(little-endian). This is the most reliable field to filter on.

### Level encoding (DALI arc power)

The level byte is a logarithmic DALI dimming curve, not a linear percentage:

```
arc(0%)   = 0
arc(pct)  = round( 1 + (log10(pct) + 1) * 253 / 3 )   for 1..100%, clamped to [1, 254]
```

So `0x00` = off, `0x55` (85) ≈ 1%, `0xE5` (229) ≈ 50%, `0xFE` (254) = 100%. There is
no separate on/off command — `0%` is just level `0x00`. (The firmware can also send a
plain linear 0–254 mapping via `curve lin`.)

### Sequence byte

`[13]` is a single counter shared by all lamps, starting at `0x00` for a fresh
controller session and incrementing per command. The lamp drops **exact duplicate**
packets (same bytes) but not "older" sequence numbers, so a session's first packet
repeats byte-for-byte across sessions. Switching the target lamp consumes one
sequence number.

### Control interface (controller ↔ host)

Separately from the air protocol above, the host (desktop app) talks to the Pico
over a **line-based text protocol**, identical on USB serial (115200 8N1) and over
BLE GATT. Selected commands:

| Command | Effect |
| --- | --- |
| `lamp <idx>` | select the lamp to act on, by index into the lamp list |
| `set <pct>` | set the selected lamp's level, 0–100% |
| `lamps 7B 7C` | set the list of lamp addresses |
| `byte <i> <hex>` / `tmpl <21 hex>` | patch one byte / the whole 21-byte template |
| `off level 9` | set the field offsets (lamp/level/seq) within the packet |
| `curve dali\|lin` | choose the %→level mapping |
| `scan [sec]` | sniff nearby BLE devices (`SCAN dev=… / SCAN done N`) |
| `listen [sec]` | capture lamp-control packets in the air to learn lamp/network IDs |
| `save` | persist config to flash |

Emitted lines the host parses include `TX lamp=0x7C level=65% …` (every outgoing
burst, including those from the encoder), `lamps: …`, `levels: …`, and the
`SCAN`/`LEARN` results. The GATT service is custom (128-bit UUID
`5a4b3c2d-1e5f-3e9c-114b-9c7a0100b2a1`) with PIN, command, and event characteristics;
BLE access is gated by a PIN set over USB.

For the full command list, the encoder wiring, and the raw capture notes, see
[`firmware/README.md`](firmware/README.md).

## Testing without real lamps

You can develop and exercise the whole system with just a Pico W and a laptop — no
office lamps required. The laptop's built-in Bluetooth acts as a **fake lamp**: it
listens for the controller's bursts and decodes the level in real time. The Pico can
run on battery; nothing needs to be plugged in.

```powershell
pip install bleak
python tools/fake_lamp.py        # console: prints each lamp's level as it changes
# or
python tools/lamp_gui.py         # window: a 0–100 bar per lamp
```

Drive the controller from the same laptop — either with the desktop app over
Bluetooth, or headless with the CLI:

```powershell
python tools/bt_set.py 0 50 100          # set 0% -> 50% -> 100% over BT
```

The full loop runs on the one built-in adapter: `bt_set.py` / the app sends a
command over GATT, the Pico re-broadcasts it, and `fake_lamp.py` catches the burst
and prints the matching percentage. (If you run the scanner-based fake lamp and
`bt_set.py` at the same time, give `bt_set.py --addr <BT address>` so it connects
without a second scan — WinRT dislikes two simultaneous scans.)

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
