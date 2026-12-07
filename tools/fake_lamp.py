"""Headless fake lamp — console BLE listener for the laptop's built-in Bluetooth.

Listens for the controller's Helvar-style advertising bursts and prints the decoded
brightness of each lamp in real time. No lamp hardware and no USB needed: the Pico
can run on battery. This is the no-GUI companion to `lamp_gui.py` (same decode),
handy for quick checks, logging, or headless/CI runs.

Run:
    pip install bleak
    python tools/fake_lamp.py [seconds]      # default: run until Ctrl+C

Packet (manufacturer-specific AD, company id 0x0000; company id is stripped into
the dict key by the OS, so offsets below are into the remaining bytes):
    1A DF 70 00 | 7B | E5 | 00 00 00 | 07
    header/net    lamp  lvl  colour     seq
"""
import asyncio
import sys
import time

from bleak import BleakScanner

MFG_COMPANY = 0x0000
OFF_LAMP, OFF_LEVEL, OFF_SEQ = 4, 5, 9
HEADER = bytes([0x1A, 0xDF, 0x70, 0x00])

_t0 = time.time()
_last: "dict[int, tuple[int, int]]" = {}


def arc_to_pct(arc: int) -> float:
    """DALI arc level 0..254 -> percent (log curve, inverse of the firmware's pctToArc)."""
    if arc <= 0:
        return 0.0
    if arc >= 254:
        return 100.0
    return 10.0 ** ((arc - 1) * 3.0 / 253.0 - 1.0)


def _on_adv(dev, adv):
    data = adv.manufacturer_data.get(MFG_COMPANY)
    if not data or len(data) <= OFF_SEQ or bytes(data[:len(HEADER)]) != HEADER:
        return
    lamp, arc, seq = data[OFF_LAMP], data[OFF_LEVEL], data[OFF_SEQ]
    if _last.get(lamp) == (arc, seq):
        return  # drop exact repeats within a burst
    _last[lamp] = (arc, seq)
    print(f"[{time.time() - _t0:7.2f}s]  lamp 0x{lamp:02X} = {arc_to_pct(arc):5.1f}%"
          f"  (arc 0x{arc:02X}, seq {seq})  {adv.rssi} dBm")
    sys.stdout.flush()


async def main(duration: "float | None"):
    print("Fake lamp — listening on the built-in Bluetooth adapter"
          + (f" for {duration:.0f}s" if duration else " (Ctrl+C to stop)"))
    sys.stdout.flush()
    scanner = BleakScanner(_on_adv)
    await scanner.start()
    try:
        if duration:
            await asyncio.sleep(duration)
        else:
            while True:
                await asyncio.sleep(3600)
    finally:
        await scanner.stop()


if __name__ == "__main__":
    dur = float(sys.argv[1]) if len(sys.argv) > 1 else None
    try:
        asyncio.run(main(dur))
    except KeyboardInterrupt:
        pass
