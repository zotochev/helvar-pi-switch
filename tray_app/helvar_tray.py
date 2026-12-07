"""Helvar BLE desk controller — Windows 11 system-tray app.

Talks to the Pico W `controller` firmware over USB Serial (115200, text
protocol) and shows a compact window with a slider per zone. Turning the
physical encoder on the Pico moves the sliders here in real time, and moving a
slider here drives the Pico — one shared state, two ways in.

No drivers to install on the office PC: the Pico enumerates as a standard USB
CDC serial device (usbser.sys, built into Windows). Package to a single .exe
with build.ps1 (PyInstaller, no console window).

Requires: pyserial, pystray, pillow, customtkinter  (see requirements.txt)
"""
from __future__ import annotations

import json
import queue
import re
import sys
import threading
import time
from pathlib import Path
from tkinter import ttk

import serial
import serial.tools.list_ports
import customtkinter as ctk
from PIL import Image, ImageDraw
import pystray

PICO_VID = 0x2E8A                 # Raspberry Pi / Pico W USB vendor id
BAUD = 115200

# Keep config.json next to the program. In a PyInstaller one-file build __file__
# points at the temporary extraction dir (wiped on exit), so use the exe's folder.
if getattr(sys, "frozen", False):
    APP_DIR = Path(sys.executable).parent
else:
    APP_DIR = Path(__file__).parent
CONFIG_PATH = APP_DIR / "config.json"


def arc_to_pct(arc: int) -> float:
    """DALI arc level 0..254 -> percent (log curve, IEC 62386)."""
    if arc <= 0:
        return 0.0
    if arc >= 254:
        return 100.0
    return 10.0 ** ((arc - 1) * 3.0 / 253.0 - 1.0)

DEFAULT_CONFIG = {
    "com_port": "auto",                       # "auto" = find by VID, or e.g. "COM6"
    "presets": [0, 25, 50, 100],
    # zones overlay friendly names onto the firmware's lamp addresses.
    "zones": [
        {"addr": "7B", "name": "Zone 1"},
        {"addr": "7C", "name": "Zone 2"},
    ],
}


# --------------------------------------------------------------------------- #
#  Config                                                                      #
# --------------------------------------------------------------------------- #
class Config:
    def __init__(self) -> None:
        self.data = dict(DEFAULT_CONFIG)
        if CONFIG_PATH.exists():
            try:
                self.data.update(json.loads(CONFIG_PATH.read_text("utf-8")))
            except Exception as e:  # noqa: BLE001 - corrupt config must not crash the app
                print("config load failed, using defaults:", e)
        else:
            self.save()

    def save(self) -> None:
        try:
            CONFIG_PATH.write_text(json.dumps(self.data, ensure_ascii=False, indent=2), "utf-8")
        except Exception as e:  # noqa: BLE001
            print("config save failed:", e)

    def name_for(self, addr: str) -> str:
        for z in self.data["zones"]:
            if z["addr"].upper() == addr.upper():
                return z["name"]
        return f"0x{addr.upper()}"


# --------------------------------------------------------------------------- #
#  Serial link to the Pico                                                     #
# --------------------------------------------------------------------------- #
class SerialLink(threading.Thread):
    """Background thread: auto-connect by VID, read/parse lines, send commands.

    Events are pushed to `ui` (a Queue) as tuples the UI thread drains:
        ("status", connected: bool, port: str|None)
        ("lamps",  [addr_hex, ...])          # firmware lamp list + order
        ("levels", {addr_hex: pct, ...})     # from `cfg`
        ("tx",     addr_hex, pct)            # a packet went out (also = active)
        ("selected", idx)                    # active lamp changed
    """

    def __init__(self, cfg: Config, ui: queue.Queue) -> None:
        super().__init__(daemon=True)
        self.cfg = cfg
        self.ui = ui
        self._out: queue.Queue[str] = queue.Queue()
        self._stop = threading.Event()
        self._sp: serial.Serial | None = None
        self.lamps: list[str] = []            # firmware lamp order, e.g. ["7B","7C"]

    # ---- public, thread-safe --------------------------------------------- #
    def send(self, line: str) -> None:
        self._out.put(line)

    def scan(self, sec: int = 6) -> None:
        self.send(f"scan {int(sec)}")

    def learn(self, sec: int = 15) -> None:
        self.send(f"listen {int(sec)}")

    def stop(self) -> None:
        self._stop.set()

    def idx_of(self, addr: str) -> int:
        a = addr.upper()
        return self.lamps.index(a) if a in self.lamps else -1

    # ---- connection ------------------------------------------------------ #
    def _find_port(self) -> str | None:
        want = self.cfg.data.get("com_port", "auto")
        ports = list(serial.tools.list_ports.comports())
        if want and want != "auto":
            for p in ports:
                if p.device.upper() == want.upper():
                    return p.device
            return None
        for p in ports:
            if (p.vid or 0) == PICO_VID:
                return p.device
        return None

    def _open(self) -> bool:
        port = self._find_port()
        if not port:
            return False
        try:
            self._sp = serial.Serial(port, BAUD, timeout=0.2, write_timeout=1.0)
            self._sp.dtr = True
            time.sleep(0.2)
            self._sp.reset_input_buffer()
            self.ui.put(("status", True, port))
            self.send("cfg")                  # learn lamps + current levels
            return True
        except Exception as e:  # noqa: BLE001 - port may be busy / vanished
            print("open failed:", e)
            self._sp = None
            return False

    def _close(self) -> None:
        if self._sp:
            try:
                self._sp.close()
            except Exception:  # noqa: BLE001
                pass
        self._sp = None
        self.ui.put(("status", False, None))

    # ---- parsing --------------------------------------------------------- #
    def _parse(self, line: str) -> None:
        line = line.strip()
        if not line:
            return
        if line.startswith("TX lamp=0x"):
            # TX lamp=0x7C level=65% (arc 0xEE) seq=211  pkt: ...
            try:
                addr = line.split("lamp=0x", 1)[1][:2].upper()
                pct = int(line.split("level=", 1)[1].split("%", 1)[0])
                self.ui.put(("tx", addr, pct))
            except (IndexError, ValueError):
                pass
        elif line.startswith("lamps:"):
            # lamps: 7B 7C  (selected #0 = 0x7B)
            body = line[len("lamps:"):].split("(", 1)[0]
            self.lamps = [tok.upper() for tok in body.split()]
            self.ui.put(("lamps", list(self.lamps)))
            if "selected #" in line:
                try:
                    self.ui.put(("selected", int(line.split("selected #", 1)[1].split(" ", 1)[0])))
                except (IndexError, ValueError):
                    pass
        elif line.startswith("levels:"):
            # levels: [7B]=0% [7C]=100%
            out = {}
            for chunk in line.split("[")[1:]:
                try:
                    addr = chunk.split("]", 1)[0].upper()
                    pct = int(chunk.split("=", 1)[1].split("%", 1)[0])
                    out[addr] = pct
                except (IndexError, ValueError):
                    continue
            if out:
                self.ui.put(("levels", out))
        elif line.startswith("selected lamp #"):
            try:
                self.ui.put(("selected", int(line.split("#", 1)[1].split(" ", 1)[0])))
            except (IndexError, ValueError):
                pass
        elif line.startswith("SCAN start"):
            self.ui.put(("scanstart",))
        elif line.startswith("SCAN done"):
            try:
                n = int(line.split("done", 1)[1].split("device", 1)[0])
            except (IndexError, ValueError):
                n = 0
            self.ui.put(("scandone", n))
        elif line.startswith("SCAN dev="):
            d = self._parse_scan_dev(line)
            if d:
                self.ui.put(("scandev", d))
        elif line.startswith("LEARN start"):
            self.ui.put(("learnstart",))
        elif line.startswith("LEARN done"):
            try:
                n = int(line.split("done", 1)[1].split("lamp", 1)[0])
            except (IndexError, ValueError):
                n = 0
            self.ui.put(("learndone", n))
        elif line.startswith("LEARN lamp="):
            d = self._parse_learn_dev(line)
            if d:
                self.ui.put(("learndev", d))

    @staticmethod
    def _parse_scan_dev(line: str) -> dict | None:
        # SCAN dev=1B:.. rssi=-45 type=1 hits=21 flags=HELVAR mesh .. [mfg=..] [uuids=..] [name=".."]
        m = re.match(r'SCAN dev=(?P<mac>\S+) rssi=(?P<rssi>-?\d+) type=(?P<type>\d+) '
                     r'hits=(?P<hits>\d+) flags=(?P<rest>.*)$', line)
        if not m:
            return None
        rest = m.group("rest")
        name = None
        nm = re.search(r' name="(.*)"$', rest)
        if nm:
            name = nm.group(1)
            rest = rest[:nm.start()]
        mfg = None
        mm = re.search(r' mfg=([0-9A-Fa-f]+)', rest)
        if mm:
            mfg = mm.group(1)
            rest = rest[:mm.start()] + rest[mm.end():]
        uuids = None
        um = re.search(r' uuids=(\S+)', rest)
        if um:
            uuids = um.group(1).rstrip(",")
            rest = rest[:um.start()] + rest[um.end():]
        flags = rest.strip()
        return {"mac": m.group("mac"), "rssi": int(m.group("rssi")), "type": int(m.group("type")),
                "hits": int(m.group("hits")), "flags": flags, "mfg": mfg, "uuids": uuids, "name": name}

    @staticmethod
    def _parse_learn_dev(line: str) -> dict | None:
        # LEARN lamp=0x7B net=1ADF7000 level=0xE5 seq=3 rssi=-55 hits=4
        m = re.match(r'LEARN lamp=0x(?P<lamp>[0-9A-Fa-f]+) net=(?P<net>[0-9A-Fa-f]+) '
                     r'level=0x(?P<level>[0-9A-Fa-f]+) seq=(?P<seq>\d+) '
                     r'rssi=(?P<rssi>-?\d+) hits=(?P<hits>\d+)', line)
        if not m:
            return None
        return {"lamp": m.group("lamp").upper(), "net": m.group("net").upper(),
                "level": int(m.group("level"), 16), "seq": int(m.group("seq")),
                "rssi": int(m.group("rssi")), "hits": int(m.group("hits"))}

    # ---- main loop ------------------------------------------------------- #
    def run(self) -> None:
        buf = b""
        while not self._stop.is_set():
            if self._sp is None:
                if not self._open():
                    time.sleep(1.0)
                    continue
            try:
                while not self._out.empty():
                    self._sp.write((self._out.get_nowait() + "\n").encode())
                chunk = self._sp.read(256)
                if chunk:
                    buf += chunk
                    while b"\n" in buf:
                        raw, buf = buf.split(b"\n", 1)
                        self._parse(raw.decode("utf-8", "replace"))
            except Exception as e:  # noqa: BLE001 - unplugged cable etc.
                print("serial dropped:", e)
                self._close()
                buf = b""
                time.sleep(0.5)
        self._close()


# --------------------------------------------------------------------------- #
#  Tray icon                                                                   #
# --------------------------------------------------------------------------- #
def make_icon_image(level: int = 100) -> Image.Image:
    img = Image.new("RGBA", (64, 64), (0, 0, 0, 0))
    d = ImageDraw.Draw(img)
    glow = max(40, int(60 + level * 1.95))         # brighter = warmer/lighter
    d.ellipse((10, 6, 54, 50), fill=(glow, glow, 40, 255))   # bulb
    d.rectangle((26, 48, 38, 58), fill=(90, 90, 90, 255))    # base
    return img


# --------------------------------------------------------------------------- #
#  Zone row widget                                                             #
# --------------------------------------------------------------------------- #
class ZoneRow:
    def __init__(self, parent, app: "TrayApp", addr: str) -> None:
        self.app = app
        self.addr = addr
        self.level = 0
        self.last_nonzero = 100
        self._suppress = False

        self.frame = ctk.CTkFrame(parent)
        self.frame.pack(fill="x", padx=8, pady=4)

        top = ctk.CTkFrame(self.frame, fg_color="transparent")
        top.pack(fill="x", padx=8, pady=(6, 0))
        self.dot = ctk.CTkLabel(top, text="●", width=16, text_color="#444")
        self.dot.pack(side="left")
        self.name = ctk.CTkLabel(top, text=app.cfg.name_for(addr),
                                 font=ctk.CTkFont(size=13, weight="bold"))
        self.name.pack(side="left", padx=(2, 0))
        self.pct = ctk.CTkLabel(top, text="0%", width=44, anchor="e",
                                font=ctk.CTkFont(family="Consolas", size=13))
        self.pct.pack(side="right")
        self.onoff = ctk.CTkButton(top, text="⏻", width=30, command=self.toggle)
        self.onoff.pack(side="right", padx=6)

        self.slider = ctk.CTkSlider(self.frame, from_=0, to=100, number_of_steps=100,
                                    command=self._on_slide)
        self.slider.set(0)
        self.slider.pack(fill="x", padx=8, pady=(2, 8))

    def toggle(self) -> None:
        self.app.set_zone(self.addr, 0 if self.level else self.last_nonzero)

    def _on_slide(self, value) -> None:
        if self._suppress:
            return
        self.app.set_zone(self.addr, int(round(float(value))), throttle=True)

    def show_level(self, pct: int) -> None:
        """Update from firmware (no command sent back)."""
        self.level = pct
        if pct:
            self.last_nonzero = pct
        self._suppress = True
        self.slider.set(pct)
        self._suppress = False
        self.pct.configure(text=f"{pct}%")
        self.onoff.configure(fg_color=("#1f6aa5" if pct else "#555"))

    def set_active(self, active: bool) -> None:
        self.dot.configure(text_color="#f6c344" if active else "#444")


# --------------------------------------------------------------------------- #
#  Scan dialog                                                                 #
# --------------------------------------------------------------------------- #
class ScanDialog:
    """Modal-ish window: asks the Pico to scan BLE and lists what it found."""

    def __init__(self, app: "TrayApp") -> None:
        self.app = app
        self.win = ctk.CTkToplevel(app.root)
        self.win.title("BLE scan")
        self.win.geometry("580x440")
        self.win.transient(app.root)
        self.win.protocol("WM_DELETE_WINDOW", self.close)

        self.status = ctk.CTkLabel(self.win, text="", font=ctk.CTkFont(size=12))
        self.status.pack(pady=(10, 4))

        cols = ("rssi", "mac", "flags", "name", "extra")
        self.tree = ttk.Treeview(self.win, columns=cols, show="headings", height=12)
        for c, w, t in [("rssi", 56, "RSSI"), ("mac", 140, "MAC"), ("flags", 130, "Flags"),
                        ("name", 120, "Name"), ("extra", 120, "mfg / uuids")]:
            self.tree.heading(c, text=t)
            self.tree.column(c, width=w, anchor="w")
        self.tree.tag_configure("hlv", background="#5a4500")
        self.tree.pack(fill="both", expand=True, padx=10, pady=4)

        ctk.CTkLabel(
            self.win, wraplength=550, justify="left", text_color="#999",
            text="Shows nearby BLE devices; those resembling Helvar/mesh are highlighted. "
                 "Control addresses (7B/7C) come from the app's command packets (sniffer) — "
                 "the lamps' own beacons usually don't carry them.",
        ).pack(fill="x", padx=10, pady=(0, 4))

        btns = ctk.CTkFrame(self.win, fg_color="transparent")
        btns.pack(fill="x", padx=10, pady=(0, 10))
        self.again = ctk.CTkButton(btns, text="Rescan", width=100, command=self.rescan)
        self.again.pack(side="left")
        ctk.CTkButton(btns, text="Close", width=100, fg_color="#555",
                      command=self.close).pack(side="right")

        self.rescan()

    def rescan(self) -> None:
        for i in self.tree.get_children():
            self.tree.delete(i)
        self.status.configure(text="Scanning ~6 s…", text_color="#e0a030")
        self.again.configure(state="disabled")
        self.app.link.scan(6)

    def on_dev(self, d: dict) -> None:
        extra = d.get("mfg") or ""
        if d.get("uuids"):
            extra = (extra + " " + d["uuids"]).strip()
        interesting = bool(d["flags"]) and d["flags"] != "-"
        self.tree.insert("", "end",
                         values=(d["rssi"], d["mac"], d["flags"], d.get("name") or "", extra),
                         tags=("hlv",) if interesting else ())

    def on_done(self, n: int) -> None:
        self.status.configure(text=f"Devices found: {n}. Helvar/mesh highlighted in yellow.",
                              text_color="#3aa655")
        self.again.configure(state="normal")

    def close(self) -> None:
        self.app.scan_win = None
        self.win.destroy()


# --------------------------------------------------------------------------- #
#  Learn dialog — catch lamp ids from the app's command packets               #
# --------------------------------------------------------------------------- #
class LearnDialog:
    def __init__(self, app: "TrayApp") -> None:
        self.app = app
        self.found: list[dict] = []
        self.win = ctk.CTkToplevel(app.root)
        self.win.title("Catch lamps")
        self.win.geometry("560x440")
        self.win.transient(app.root)
        self.win.protocol("WM_DELETE_WINDOW", self.close)

        ctk.CTkLabel(self.win, text="Catch lamp addresses",
                     font=ctk.CTkFont(size=14, weight="bold")).pack(pady=(10, 0))
        ctk.CTkLabel(
            self.win, wraplength=530, justify="left", text_color="#bbb",
            text="Press “Listen”, then in the Helvar app drag the brightness slider "
                 "for each lamp. The caught addresses appear below — the button adds them "
                 "to zones (the network address is written to the firmware automatically).",
        ).pack(fill="x", padx=10, pady=(2, 6))

        self.status = ctk.CTkLabel(self.win, text="ready", text_color="#888")
        self.status.pack()

        cols = ("lamp", "net", "level", "rssi", "hits")
        self.tree = ttk.Treeview(self.win, columns=cols, show="headings", height=9)
        for c, w, t in [("lamp", 90, "Lamp"), ("net", 130, "Network"), ("level", 80, "Level"),
                        ("rssi", 70, "RSSI"), ("hits", 70, "Packets")]:
            self.tree.heading(c, text=t)
            self.tree.column(c, width=w, anchor="w")
        self.tree.pack(fill="both", expand=True, padx=10, pady=4)

        btns = ctk.CTkFrame(self.win, fg_color="transparent")
        btns.pack(fill="x", padx=10, pady=(0, 10))
        self.listen_btn = ctk.CTkButton(btns, text="Listen (15 s)", width=120, command=self.listen)
        self.listen_btn.pack(side="left")
        self.add_btn = ctk.CTkButton(btns, text="Add to zones", width=140,
                                     command=self.add_zones, state="disabled")
        self.add_btn.pack(side="left", padx=6)
        ctk.CTkButton(btns, text="Close", width=90, fg_color="#555",
                      command=self.close).pack(side="right")

    def listen(self) -> None:
        self.found.clear()
        for i in self.tree.get_children():
            self.tree.delete(i)
        self.add_btn.configure(state="disabled")
        self.listen_btn.configure(state="disabled")
        self.status.configure(text="Listening ~15 s — drag the brightness slider in the app…",
                              text_color="#e0a030")
        self.app.link.learn(15)

    def on_dev(self, d: dict) -> None:
        self.found.append(d)
        pct = arc_to_pct(d["level"])
        self.tree.insert("", "end",
                         values=(f"0x{d['lamp']}", d["net"], f"{pct:.0f}%", d["rssi"], d["hits"]))

    def on_done(self, n: int) -> None:
        self.listen_btn.configure(state="normal")
        if n:
            self.status.configure(text=f"Lamps caught: {n}. You can add them to zones.",
                                  text_color="#3aa655")
            self.add_btn.configure(state="normal")
        else:
            self.status.configure(text="Caught nothing. Is the app open? Did you move the brightness?",
                                  text_color="#c0504d")

    def add_zones(self) -> None:
        if not self.found:
            return
        # network: take the strongest lamp's net, patch firmware template bytes [4..7]
        net = max(self.found, key=lambda f: f["rssi"])["net"]
        for i in range(4):
            self.app.link.send(f"byte {4 + i} {net[i * 2:i * 2 + 2]}")
        addrs, seen = [], set()
        for f in self.found:                       # dedupe, keep order
            if f["lamp"] not in seen:
                seen.add(f["lamp"])
                addrs.append(f["lamp"])
        self.app.link.send("lamps " + " ".join(addrs))
        self.app.link.send("save")
        existing = {z["addr"].upper(): z["name"] for z in self.app.cfg.data["zones"]}
        zones = [{"addr": a, "name": existing.get(a, f"Zone {i}")} for i, a in enumerate(addrs, 1)]
        self.app.cfg.data["zones"] = zones
        self.app.cfg.save()
        self.app.active_idx = -1
        self.app._rebuild_rows(addrs)
        self.app.link.send("cfg")
        self.status.configure(text=f"Zones added: {len(addrs)} (network {net} written).",
                              text_color="#3aa655")
        self.add_btn.configure(state="disabled")

    def close(self) -> None:
        self.app.learn_win = None
        self.win.destroy()


# --------------------------------------------------------------------------- #
#  Application                                                                 #
# --------------------------------------------------------------------------- #
class TrayApp:
    def __init__(self) -> None:
        self.cfg = Config()
        self.ui_q: queue.Queue = queue.Queue()
        self.link = SerialLink(self.cfg, self.ui_q)

        self.active_idx = -1
        self.rows: dict[str, ZoneRow] = {}
        self._throttle: dict[str, int | None] = {}   # addr -> pending pct
        self._throttle_job = None
        self.scan_win: "ScanDialog | None" = None
        self.learn_win: "LearnDialog | None" = None

        ctk.set_appearance_mode("system")
        ctk.set_default_color_theme("blue")
        self.root = ctk.CTk()
        self.root.title("Helvar zones")
        self.root.geometry("360x440")
        self.root.resizable(False, False)
        self.root.protocol("WM_DELETE_WINDOW", self.hide)

        self._build_ui()
        self._rebuild_rows([z["addr"] for z in self.cfg.data["zones"]])

        self.link.start()
        self.root.after(50, self._drain)

        self.icon = pystray.Icon(
            "helvar", make_icon_image(), "Helvar zones",
            menu=pystray.Menu(
                pystray.MenuItem("Open", self._tray_open, default=True),
                pystray.MenuItem("All zones", pystray.Menu(
                    *[pystray.MenuItem(f"{p}%", (lambda p: lambda: self._all_zones_tray(p))(p))
                      for p in self.cfg.data["presets"]])),
                pystray.Menu.SEPARATOR,
                pystray.MenuItem("Quit", self._tray_quit),
            ),
        )

    # ---- UI construction ------------------------------------------------- #
    def _build_ui(self) -> None:
        head = ctk.CTkFrame(self.root, fg_color="transparent")
        head.pack(fill="x", padx=10, pady=(10, 0))
        ctk.CTkLabel(head, text="Helvar", font=ctk.CTkFont(size=16, weight="bold")).pack(side="left")
        self.status = ctk.CTkLabel(head, text="searching for Pico…", text_color="#e0a030",
                                   font=ctk.CTkFont(size=11))
        self.status.pack(side="right")

        self.zone_box = ctk.CTkScrollableFrame(self.root, height=250)
        self.zone_box.pack(fill="both", expand=True, padx=6, pady=6)

        presets = ctk.CTkFrame(self.root, fg_color="transparent")
        presets.pack(fill="x", padx=10, pady=(0, 4))
        ctk.CTkLabel(presets, text="All zones:", font=ctk.CTkFont(size=11)).pack(side="left")
        for p in self.cfg.data["presets"]:
            label = "Off" if p == 0 else f"{p}%"
            ctk.CTkButton(presets, text=label, width=52,
                          command=(lambda p: lambda: self._all_zones(p))(p)).pack(side="left", padx=3)

        foot = ctk.CTkFrame(self.root, fg_color="transparent")
        foot.pack(fill="x", padx=10, pady=(0, 10))
        ctk.CTkButton(foot, text="Zones", width=54, fg_color="#555",
                      command=self.open_zone_manager).pack(side="left")
        ctk.CTkButton(foot, text="Scan", width=54, fg_color="#555",
                      command=self.open_scan).pack(side="left", padx=5)
        ctk.CTkButton(foot, text="Catch lamps", width=118, fg_color="#555",
                      command=self.open_learn).pack(side="left")
        ctk.CTkButton(foot, text="Minimize", width=78, fg_color="#555",
                      command=self.hide).pack(side="right")

    def _rebuild_rows(self, addrs: list[str]) -> None:
        for r in self.rows.values():
            r.frame.destroy()
        self.rows.clear()
        for addr in addrs:
            self.rows[addr.upper()] = ZoneRow(self.zone_box, self, addr.upper())

    # ---- sending --------------------------------------------------------- #
    def set_zone(self, addr: str, pct: int, throttle: bool = False) -> None:
        pct = max(0, min(100, pct))
        row = self.rows.get(addr.upper())
        if row:
            row.show_level(pct)
        if throttle:
            self._throttle[addr.upper()] = pct
            if self._throttle_job is None:
                self._throttle_job = self.root.after(120, self._flush_throttle)
        else:
            self._send_zone(addr, pct)

    def _flush_throttle(self) -> None:
        self._throttle_job = None
        pending = self._throttle
        self._throttle = {}
        for addr, pct in pending.items():
            if pct is not None:
                self._send_zone(addr, pct)

    def _send_zone(self, addr: str, pct: int) -> None:
        idx = self.link.idx_of(addr)
        if idx < 0:
            return
        if idx != self.active_idx:
            self.link.send(f"lamp {idx}")
            self.active_idx = idx
            self._refresh_active()
        self.link.send(f"set {pct}")

    def _all_zones(self, pct: int) -> None:
        for addr in list(self.rows.keys()):
            self._send_zone(addr, pct)
            row = self.rows.get(addr)
            if row:
                row.show_level(pct)

    # ---- event draining (serial/tray -> UI thread) ----------------------- #
    def _drain(self) -> None:
        try:
            while True:
                ev = self.ui_q.get_nowait()
                self._handle(ev)
        except queue.Empty:
            pass
        self.root.after(50, self._drain)

    def _handle(self, ev: tuple) -> None:
        kind = ev[0]
        if kind == "status":
            _, ok, port = ev
            self.status.configure(
                text=f"● {port}" if ok else "no link",
                text_color="#3aa655" if ok else "#c0504d")
        elif kind == "lamps":
            fw = [a.upper() for a in ev[1]]
            known = [z["addr"].upper() for z in self.cfg.data["zones"]]
            for a in fw:
                if a not in known:
                    self.cfg.data["zones"].append({"addr": a, "name": f"0x{a}"})
            order = fw + [a for a in known if a not in fw]
            self._rebuild_rows(order)
        elif kind == "levels":
            for addr, pct in ev[1].items():
                if addr in self.rows:
                    self.rows[addr].show_level(pct)
        elif kind == "tx":
            _, addr, pct = ev
            if addr in self.rows:
                self.rows[addr].show_level(pct)
            self.active_idx = self.link.idx_of(addr)
            self._refresh_active()
            self.icon.icon = make_icon_image(pct)
        elif kind == "selected":
            self.active_idx = ev[1]
            self._refresh_active()
        elif kind == "scandev":
            if self.scan_win:
                self.scan_win.on_dev(ev[1])
        elif kind == "scandone":
            if self.scan_win:
                self.scan_win.on_done(ev[1])
        elif kind == "learndev":
            if self.learn_win:
                self.learn_win.on_dev(ev[1])
        elif kind == "learndone":
            if self.learn_win:
                self.learn_win.on_done(ev[1])
        elif kind == "show":
            self._do_show()

    def _refresh_active(self) -> None:
        for addr, row in self.rows.items():
            row.set_active(self.link.idx_of(addr) == self.active_idx)

    # ---- scan ------------------------------------------------------------ #
    def open_scan(self) -> None:
        if self.scan_win is not None:
            self.scan_win.win.lift()
            return
        self.scan_win = ScanDialog(self)

    def open_learn(self) -> None:
        if self.learn_win is not None:
            self.learn_win.win.lift()
            return
        self.learn_win = LearnDialog(self)

    # ---- zone manager ---------------------------------------------------- #
    def open_zone_manager(self) -> None:
        win = ctk.CTkToplevel(self.root)
        win.title("Zone management")
        win.geometry("360x400")
        win.transient(self.root)
        win.grab_set()

        ctk.CTkLabel(win, text="Zones (lamp address + name)",
                     font=ctk.CTkFont(size=13, weight="bold")).pack(pady=(10, 4))
        box = ctk.CTkScrollableFrame(win, height=240)
        box.pack(fill="both", expand=True, padx=10)

        entries: list[tuple[ctk.CTkEntry, ctk.CTkEntry]] = []

        def add_row(addr: str = "", name: str = "") -> None:
            fr = ctk.CTkFrame(box)
            fr.pack(fill="x", pady=3)
            a = ctk.CTkEntry(fr, width=56, placeholder_text="7B")
            a.insert(0, addr)
            a.pack(side="left", padx=4, pady=4)
            n = ctk.CTkEntry(fr, placeholder_text="Zone name")
            n.insert(0, name)
            n.pack(side="left", fill="x", expand=True, padx=4)
            ent = (a, n)

            def remove() -> None:
                entries.remove(ent)
                fr.destroy()
            ctk.CTkButton(fr, text="✕", width=28, fg_color="#a33",
                          command=remove).pack(side="right", padx=4)
            entries.append(ent)

        for z in self.cfg.data["zones"]:
            add_row(z["addr"], z["name"])

        btns = ctk.CTkFrame(win, fg_color="transparent")
        btns.pack(fill="x", padx=10, pady=8)
        ctk.CTkButton(btns, text="+ zone", width=80,
                      command=lambda: add_row()).pack(side="left")

        def apply_zones() -> None:
            zones = []
            for a, n in entries:
                addr = a.get().strip().upper().replace("0X", "")
                if not addr:
                    continue
                zones.append({"addr": addr, "name": n.get().strip() or f"0x{addr}"})
            if not zones:
                return
            self.cfg.data["zones"] = zones
            self.cfg.save()
            # push the address list to the firmware and persist it there too
            self.link.send("lamps " + " ".join(z["addr"] for z in zones))
            self.link.send("save")
            self.active_idx = -1
            self._rebuild_rows([z["addr"] for z in zones])
            self.link.send("cfg")
            win.destroy()

        ctk.CTkButton(btns, text="Save", command=apply_zones).pack(side="right")
        ctk.CTkButton(btns, text="Cancel", fg_color="#555",
                      command=win.destroy).pack(side="right", padx=6)

    # ---- window show/hide ------------------------------------------------ #
    def _do_show(self) -> None:
        self.root.deiconify()
        self.root.lift()
        self.root.attributes("-topmost", True)
        self.root.after(300, lambda: self.root.attributes("-topmost", False))
        # park near the tray (bottom-right)
        self.root.update_idletasks()
        sw, sh = self.root.winfo_screenwidth(), self.root.winfo_screenheight()
        w, h = self.root.winfo_width(), self.root.winfo_height()
        self.root.geometry(f"+{sw - w - 24}+{sh - h - 64}")

    def hide(self) -> None:
        self.root.withdraw()

    # ---- tray callbacks (pystray thread) --------------------------------- #
    def _tray_open(self, *_):
        self.ui_q.put(("show",))

    def _all_zones_tray(self, pct: int):
        self.root.after(0, lambda: self._all_zones(pct))

    def _tray_quit(self, *_):
        self.link.stop()
        self.icon.stop()
        self.root.after(0, self.root.destroy)

    # ---- run ------------------------------------------------------------- #
    def run(self) -> None:
        threading.Thread(target=self.icon.run, daemon=True).start()
        self.root.withdraw()            # start hidden in the tray
        self.root.mainloop()


def main() -> None:
    TrayApp().run()


if __name__ == "__main__":
    main()
