# Pico W firmware

| Project | What it does |
| --- | --- |
| `hello_ble/` | Hello world: the Pico W broadcasts a BLE advertisement with the name `PicoW-Hello` and a counter that changes once a second. A check that the radio works and the PC can see it. |
| `lamp_sniffer/` | "Fake lamp": listens to the air, catches Helvar packets (MAC `6c:7a:c1:18:a2:f8` and/or UUID `0x1234`), prints their hex dump with a per-byte diff, and tries to decode brightness and `seq`. |
| `controller/` | Remote: the encoder turns the level of the selected lamp, and the Pico broadcasts the same packets as the app. `seq` and levels are stored in flash. |

A companion to the controller is `tools/lamp_gui.py`: a window on a laptop with a 0–100 bar per lamp that moves as you turn the encoder. No lamp is needed to test it: the laptop listens to the air with its own Bluetooth.

## Wiring the encoder to the Pico W

A KY-040 / EC11 module (five pins). The Pico's logic is **3.3 V**; don't connect anything to `VBUS/5V`.

| Module pin | Pico W pin | Purpose |
| :-- | :-- | :-- |
| GND | GND (pin 38) | common |
| + (VCC) | 3V3(OUT) (pin 36) | power for the module's pull-ups |
| CLK (A) | GP14 (pin 19) | phase A |
| DT (B) | GP15 (pin 20) | phase B |
| SW | GP16 (pin 21) | button (active low) |

A bare EC11 encoder with no board: the middle of the three pins (common) goes to GND, the outer ones to GP14 and GP15; of the two button legs, one goes to GP16 and the other to GND. Internal pull-ups are enabled in the firmware, so no external resistors are needed. If the knob turns "backwards", swap CLK and DT or enter the command `dir -1`.

Controls: turning — level ±5%, a short click — 0% / last level, a long press (>0.8 s) — next lamp.

## controller: commands (serial, 115200)

```
set 50           # level of the selected lamp, 0..100
lamp 1           # select a lamp by index
lamps 7B 7C      # list of lamp addresses
byte 8 7C        # patch one byte of the packet template
tmpl 0D FF ...   # the whole 21-byte template
off level 9      # offsets of the lamp/level/seq fields in the packet
step 5 / dir -1  # encoder step and direction
curve dali|lin   # % -> level
scan [sec]       # air scan: list of nearby BLE devices, Helvar/mesh flagged
save             # save to flash
```

`scan` mutes advertising for a couple of seconds and switches the radio to
receive: it collects unique devices (MAC, RSSI, name, services, mfg), flags ones
that look like Helvar/mesh (services `0x1827`/`0x1828`, mesh beacons, header
`1A DF 70 00`, UUID `0x1234`), and prints `SCAN dev=… / SCAN done N`. The "Scan"
button in the tray (`tools`/`tray_app`) does the same and draws the list.

## tools/lamp_gui.py (laptop)

```powershell
pip install bleak
```

```powershell
python tools/lamp_gui.py
```

The window shows one row per lamp (`0x7B`, `0x7C`): a 0–100 bar, the percentage,
`seq` and RSSI, and below that a log of received packets. Turn the encoder on the
Pico and the bar moves.

## Office PC: nothing to install

* **Firmware** is flashed without any program. Hold `BOOTSEL` on the Pico W and plug in USB. An `RPI-RP2` drive appears; copy `firmware.uf2` onto it. The board reboots on its own.
* **Serial (COM port)** works with the built-in Windows driver (`usbser.sys`, USB CDC); no drivers to install.
* **To see the BLE advertisement**, use the browser's built-in page `edge://bluetooth-internals` (in Chrome: `chrome://bluetooth-internals`), the *Devices* tab, the *Start Scan* button.
* **To read serial**: a Web Serial web console works (in progress, `tools/`), or PowerShell. For PowerShell, substitute your own port number (visible in *Device Manager*, under *Ports (COM & LPT)*):

```powershell
$p = [System.IO.Ports.SerialPort]::new('COM5',115200); $p.DtrEnable=$true; $p.Open(); while($true){ $p.ReadLine() }
```

The `.uf2` is built at home (or in CI); only the file is carried to the office.

## Building (at home)

```powershell
pip install platformio
```

```powershell
pio run -d firmware/hello_ble
```

The resulting file is at `firmware/hello_ble/.pio/build/pico_w/firmware.uf2`. If the board is connected, you can flash it right away with `pio run -d firmware/hello_ble -t upload`, and watch the log via `pio device monitor`.

## hello_ble: what to expect

1. In serial: `BT: ready. Advertising as "PicoW-Hello", address 28:CD:C1:...`, then once a second a line with the payload. The LED blinks.
2. In `edge://bluetooth-internals` → *Devices* → *Start Scan*, `PicoW-Hello` appears with an RSSI.
3. Phone: nRF Connect / LightBlue will also show the device and Manufacturer Data `FFFF C0DE <counter>`.

## lamp_sniffer: cheat sheet

Commands over serial (`help` prints the full list):

```
mode uuid           # only packets with UUID 0x1234 (default)
mode all            # everything; combine with: rssi -60  (nearby devices only)
lamp 8 7C           # "I" am the lamp with address 7C (default 7B)
lamp filter off     # react to commands from any lamp
learn               # take the network and lamp address from the last packet
curve dali          # level -> % by the DALI curve (lin — linear)
bri 9 / seq 13 1    # level and counter offsets
mark slider 50      # a separator in the log (the encoder button does the same)
save                # save settings to flash
```

How to use it: start the sniffer, in the phone app change the brightness one step
at a time, and place a `mark` between actions. The `chg :` lines will show which
bytes change: one grows by 1 with each command (that's `seq`), another follows the
slider (that's brightness).

## What the btsnoop log showed (`python tools/btsnoop_adv.py logs/btsnoop_hci.log`)

```
idx: 0  1  2  3  4  5  6  7  8  9  10 11 12 13 14 15 16 17 18 19 20
     0D FF 00 00 1A DF 70 00 7C B9 00 00 00 13 02 0A 01 03 03 34 12
     └MfgData─┘  └─net?─────┘ lmp lv └color─┘ seq └TxPwr┘ └UUID 0x1234┘
```

Confirmed by the home sniffer log (`logs/sniffer_home_2.txt`, two lamps, slider 0–100% only):

* **`[8]` — the lamp address**: `7B` and `7C` on the two lamps. `[4..7]` = `1A DF 70 00` on both, probably the network/site ID.
* **`[9]` — the level as a DALI arc level** `0..254`: maximum `FE`, the slider's minimum `55` ≈ 1%, `E5` ≈ 50%. There is no separate on/off command, 0% = `00`.
* **`[13]` — `seq`, 1 byte, shared across all lamps**, starting from `00` at a new app session. The session's first packet repeats byte-for-byte between sessions, which means the lamp only drops duplicates, not "old" `seq` values. When the lamp changes, one number is skipped.
* **The lamp doesn't reply**; the link is one-way. For debugging you don't need a lamp nearby, just the app.
* **The sender address changes with every command** (RPA), so you have to filter by UUID `0x1234`, not by MAC.
* The phone sends via the Extended Advertising API but with legacy PDUs (`ADV_SCAN_IND`, LE 1M), interval 100–131 ms, up to 5 s per command (or until the next command).

Open questions: the purpose of `[2..3]` (company `0x0000`) and `[10..12]` (always `00`); whether the lamp accepts packets from a "foreign" MAC.
