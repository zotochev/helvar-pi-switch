# Helvar — Windows 11 tray app

A compact system-tray app that controls zones (lamp addresses) over USB Serial to
a Pico W running the `controller` firmware. The sliders in the window and the
physical encoder on the Pico share the same state and stay in sync both ways.

No drivers needed on the office PC: the Pico enumerates as a standard USB-CDC
device (`usbser.sys`, built into Windows). The app builds into a single `.exe`.

## What it does

* **Tray icon** by the clock. Click it and a compact window pops up above the tray.
* **Per zone**: name, on/off button (⏻), a 0–100% slider, and the current percentage.
* **"All zones" presets**: Off / 25% / 50% / 100% (in the window and in the tray menu).
* **Sync with the knob**: turn the encoder on the Pico and the matching zone's
  slider moves on its own; a yellow dot on the left marks the active zone.
* **Zone management** (the "Zones…" button): add/remove a lamp address and set a
  name. The address list is written to the firmware too (`lamps … ; save`), while
  the names go into `config.json` next to the program.
* **Air scan** (the "Scan" button): for ~6 s the Pico switches its radio to
  receive and returns a list of nearby BLE devices (MAC, RSSI, name, services,
  mfg). Ones that look like Helvar/Bluetooth-mesh (services `0x1827`/`0x1828`,
  mesh beacons, header `1A DF 70 00`, UUID `0x1234`) are highlighted. Handy for
  "looking around" in the office. Caveat: control addresses (`7B/7C`) come from
  the app's command packets (sniffer); the lamps' own beacons usually don't carry
  them, so the scan won't show them.
* **Automatic port discovery** by USB VID `2E8A`, plus reconnection when the cable
  is unplugged.

## Running from source (for development at home)

```powershell
pip install -r tray_app/requirements.txt
```

```powershell
python tray_app/helvar_tray.py
```

## Building the .exe (for the office)

```powershell
powershell -ExecutionPolicy Bypass -File tray_app\build.ps1
```

The resulting file: `tray_app/dist/HelvarTray.exe`. Only **this single file** gets
copied to the office PC — no install, no drivers, no admin rights.

## config.json

Created automatically on first launch next to the program. Edit it in place
without rebuilding:

```json
{
  "com_port": "auto",            // "auto" = find by VID 2E8A, or "COM6"
  "presets": [0, 25, 50, 100],
  "zones": [
    { "addr": "7B", "name": "Zone 1" },
    { "addr": "7C", "name": "Zone 2" }
  ]
}
```

`addr` is the lamp's address byte `[8]` from the BLE packet. Zones are also picked
up from the firmware automatically: on connect the app asks for `cfg` and adds any
addresses that aren't in the config.

## How it works (protocol)

The app talks to the firmware using its text commands (115200):

* sending: `lamp <idx>` (select a zone), `set <pct>` (level 0–100),
  `scan <sec>` (air scan);
* receiving: lines `TX lamp=0x7C level=65% …` (every packet sent out, including
  ones from the encoder), `lamps: …`, `levels: …`, `selected lamp #…`,
  `SCAN dev=… / SCAN done …` — the UI updates from these.

"All zones" is just sending the level to each address in turn; the firmware has no
separate group mode (confirmed by reverse-engineering: lamps are distinguished by
byte `[8]`, not by a separate MAC).

## Open question (office)

Everything has been verified at home except one thing: whether a real fixture will
accept a packet from the Pico's "foreign" MAC address. If it won't, pin the
required MAC in the `controller` firmware (right now it's random on every packet,
like a phone).
