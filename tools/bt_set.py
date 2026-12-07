"""Set a lamp level on the controller over Bluetooth, from the laptop.

A tiny CLI stand-in for the desktop app, for testing the controller without real
lamps (pair it with `fake_lamp.py` / `lamp_gui.py` to see the result). It connects
to the Pico over the custom GATT service, authenticates with the PIN, and sends one
`set <pct>` per level.

Note: a single `set` both updates the level and makes the firmware broadcast the
lamp burst; to free the shared radio the firmware then drops the BLE link
(disconnect-during-burst), so one level = one connect. That is expected.

Run:
    pip install bleak
    python tools/bt_set.py 50                 # find "Helvar Desk", set 50%
    python tools/bt_set.py 0 100 50 --pin 1234
    python tools/bt_set.py 50 --addr C9:FB:F0:26:E9:EA   # skip the scan

If a scanner-based fake lamp (`fake_lamp.py`/`lamp_gui.py`) is already running on the
same adapter, pass --addr: connecting by address avoids a second scan, which WinRT
does not like running at the same time as an active advertisement watcher.
"""
import argparse
import asyncio
import sys

from bleak import BleakClient, BleakScanner

NAME = "Helvar Desk"
CH_PIN = "5a4b3c2d-1e5f-3e9c-114b-9c7a0200b2a1"
CH_CMD = "5a4b3c2d-1e5f-3e9c-114b-9c7a0300b2a1"


async def set_level(target, pin: str, pct: int):
    async with BleakClient(target, timeout=12.0) as c:
        await c.write_gatt_char(CH_PIN, pin.encode(), response=True)
        await c.write_gatt_char(CH_CMD, f"set {pct}\n".encode(), response=False)
        print(f"  set {pct}%")
        sys.stdout.flush()
        await asyncio.sleep(0.6)  # let the write land before the link drops


async def main():
    ap = argparse.ArgumentParser(description="Set lamp level(s) over BT")
    ap.add_argument("levels", nargs="+", type=int, help="percent value(s) 0..100")
    ap.add_argument("--pin", default="0000", help="device PIN (default 0000)")
    ap.add_argument("--addr", help="BT address (skip the name scan)")
    ap.add_argument("--gap", type=float, default=3.0, help="seconds between levels")
    args = ap.parse_args()

    target = args.addr
    if not target:
        dev = await BleakScanner.find_device_by_name(NAME, timeout=8.0)
        if not dev:
            print(f"'{NAME}' not found. Is it powered and in range?")
            return
        target = dev
        print(f"found {dev.address}")

    for i, pct in enumerate(args.levels):
        pct = max(0, min(100, pct))
        try:
            await set_level(target, args.pin, pct)
        except Exception as e:
            print(f"  set {pct}%: {type(e).__name__} (link drop after the burst is expected)")
        if i < len(args.levels) - 1:
            await asyncio.sleep(args.gap)


if __name__ == "__main__":
    asyncio.run(main())
