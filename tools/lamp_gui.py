"""Fake-lamp GUI listener for the laptop.

Scans BLE for the controller's Helvar-style adverts and shows a 0..100 bar per
lamp that follows the encoder in real time. No lamp hardware needed.

Run:
    pip install bleak
    python tools/lamp_gui.py

Packet layout (adjust OFF_* / HEADER below if your capture differs):
    0D FF 00 00 1A DF 70 00  7B  E5  00 00 00  07  02 0A 01 03 03 34 12
    ^MfgData    ^header/net  ^lamp ^lvl        ^seq            ^UUID 0x1234
"""
import asyncio
import threading
import queue
import tkinter as tk
from tkinter import ttk

from bleak import BleakScanner

# Windows hands us the Manufacturer-Specific AD structure only (company id stripped
# into the dict key). TxPower and the 0x1234 UUID are SEPARATE AD structures and do
# not appear here. So offsets below are into the manufacturer-data bytes, where:
#   0A DF 70 00 | 7B | E5 | 00 00 00 | 07
#   header/net   lamp  lvl  colour     seq
MFG_COMPANY = 0x0000                      # company id the app/controller uses
OFF_LAMP, OFF_LEVEL, OFF_SEQ = 4, 5, 9    # into manufacturer-data bytes
HEADER = bytes([0x1A, 0xDF, 0x70, 0x00])  # first 4 mfg bytes; identifies our stream

events: "queue.Queue[dict]" = queue.Queue()


def arc_to_pct(arc: int) -> float:
    """DALI arc level 0..254 -> percent (log curve, IEC 62386)."""
    if arc <= 0:
        return 0.0
    if arc >= 254:
        return 100.0
    return 10.0 ** ((arc - 1) * 3.0 / 253.0 - 1.0)


def detection(dev, adv):
    data = adv.manufacturer_data.get(MFG_COMPANY)
    if not data or len(data) <= max(OFF_LAMP, OFF_LEVEL, OFF_SEQ):
        return
    if HEADER and not bytes(data[:len(HEADER)]) == HEADER:
        return
    events.put({
        "lamp": data[OFF_LAMP],
        "arc": data[OFF_LEVEL],
        "seq": data[OFF_SEQ],
        "rssi": adv.rssi,
        "hex": bytes(data).hex(" "),
    })


async def scan_loop(stop: threading.Event):
    scanner = BleakScanner(detection)
    await scanner.start()
    try:
        while not stop.is_set():
            await asyncio.sleep(0.2)
    finally:
        await scanner.stop()


def run_scanner(stop: threading.Event):
    asyncio.run(scan_loop(stop))


# ------------------------------------ GUI -------------------------------------
class LampRow:
    def __init__(self, parent, lamp_addr: int):
        self.addr = lamp_addr
        self.frame = ttk.Frame(parent, padding=(8, 6))
        self.frame.pack(fill="x", expand=True)
        ttk.Label(self.frame, text=f"Lamp 0x{lamp_addr:02X}", width=10,
                  font=("Segoe UI", 11, "bold")).pack(side="left")
        self.var = tk.DoubleVar(value=0)
        self.bar = ttk.Progressbar(self.frame, maximum=100, variable=self.var, length=360)
        self.bar.pack(side="left", padx=10, fill="x", expand=True)
        self.pct = ttk.Label(self.frame, text="  0%", width=6, font=("Consolas", 12))
        self.pct.pack(side="left")
        self.meta = ttk.Label(self.frame, text="seq -- | -- dBm", width=20,
                              foreground="#888", font=("Consolas", 9))
        self.meta.pack(side="left")

    def update(self, pct: float, seq: int, rssi: int):
        self.var.set(pct)
        self.pct.config(text=f"{pct:3.0f}%")
        self.meta.config(text=f"seq {seq:3d} | {rssi:4d} dBm")


class App:
    def __init__(self, root):
        root.title("Helvar fake lamp")
        root.geometry("640x420")
        self.root = root
        ttk.Label(root, text="Fake lamp — listening for the Pico controller",
                  font=("Segoe UI", 13, "bold")).pack(pady=(12, 2))
        self.status = ttk.Label(root, text="scanning for BLE adverts…", foreground="#2a7")
        self.status.pack()
        self.rows_frame = ttk.Frame(root)
        self.rows_frame.pack(fill="x", pady=8)
        self.rows: dict[int, LampRow] = {}

        logbox = ttk.Frame(root)
        logbox.pack(fill="both", expand=True, padx=8, pady=(4, 8))
        ttk.Label(logbox, text="Packet log (newest on top):").pack(anchor="w")
        self.log = tk.Text(logbox, height=10, font=("Consolas", 9), bg="#111", fg="#cfc")
        self.log.pack(fill="both", expand=True)

        self.count = 0
        self.root.after(50, self.poll)

    def row_for(self, lamp: int) -> LampRow:
        if lamp not in self.rows:
            self.rows[lamp] = LampRow(self.rows_frame, lamp)
        return self.rows[lamp]

    def poll(self):
        got = False
        while True:
            try:
                e = events.get_nowait()
            except queue.Empty:
                break
            got = True
            pct = arc_to_pct(e["arc"])
            self.row_for(e["lamp"]).update(pct, e["seq"], e["rssi"])
            self.count += 1
            self.log.insert("1.0", f"lamp 0x{e['lamp']:02X}  arc 0x{e['arc']:02X} = {pct:5.1f}%"
                                   f"  seq {e['seq']:3d}  {e['rssi']:4d}dBm   {e['hex']}\n")
            self.log.delete("400.0", "end")
        if got:
            self.status.config(text=f"receiving — {self.count} packets", foreground="#2a7")
        self.root.after(50, self.poll)


def main():
    stop = threading.Event()
    t = threading.Thread(target=run_scanner, args=(stop,), daemon=True)
    t.start()
    root = tk.Tk()
    App(root)
    try:
        root.mainloop()
    finally:
        stop.set()


if __name__ == "__main__":
    main()
