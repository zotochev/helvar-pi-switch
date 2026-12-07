import "./styles.css";
import "@fontsource/roboto/300.css";
import "@fontsource/roboto/400.css";
import "@fontsource/roboto/500.css";
import "material-symbols/outlined.css";
import { invoke } from "@tauri-apps/api/core";
import { listen } from "@tauri-apps/api/event";
import { getCurrentWindow, LogicalSize } from "@tauri-apps/api/window";

// ---------- types ----------
interface Zone { addr: string; name: string; level: number; last: number; suppress: number; }
interface AppConfig { pin: string; presets: number[]; names: Record<string, string>; lastPort?: string; }

const DEFAULT_CFG: AppConfig = { pin: "0000", presets: [0, 25, 50, 100], names: {} };

// ---------- state ----------
let cfg: AppConfig = { ...DEFAULT_CFG };
let connected = false;
let connKind = "";
let zones: Zone[] = [];
let deviceName = "";
let btOn = true;

// ---------- dom helpers ----------
const $ = <T extends HTMLElement = HTMLElement>(s: string) => document.querySelector(s) as T;
const el = (tag: string, cls?: string, html?: string) => {
  const e = document.createElement(tag);
  if (cls) e.className = cls;
  if (html !== undefined) e.innerHTML = html;
  return e;
};
const sym = (name: string) => `<span class="material-symbols-outlined">${name}</span>`;

// ---------- auto-fit window to content (no scrollbars) ----------
// The page never scrolls (body is overflow:hidden); instead the window shrinks
// or grows to exactly the content height whenever the content changes. Width is
// left under the user's control.
const appWindow = getCurrentWindow();
let lastFitH = 0;
let fitQueued = false;
async function fitWindow() {
  let h = Math.ceil(document.body.getBoundingClientRect().height);
  // When a dialog is open keep enough room for it (it's a fixed overlay, so it
  // doesn't add to the page's own height).
  if ($("#scrim").classList.contains("open")) h = Math.max(h, 520);
  if (h <= 0 || Math.abs(h - lastFitH) < 2) return;
  lastFitH = h;
  try {
    const w = Math.max(1, Math.ceil(window.innerWidth));
    await appWindow.setSize(new LogicalSize(w, h));
  } catch (e) {
    console.warn("fitWindow failed", e);
  }
}
function scheduleFit() {
  if (fitQueued) return;
  fitQueued = true;
  requestAnimationFrame(() => { fitQueued = false; fitWindow(); });
}

// ---------- link ----------
async function send(line: string) {
  try { await invoke("send", { line }); } catch (e) { console.warn("send failed", e); }
}
// set a zone's level: select its lamp index then set percent
async function setZone(i: number, pct: number) {
  await send(`lamp ${i}`);
  await send(`set ${pct}`);
}

// ---------- line parsing (same text protocol over USB and BT) ----------
function handleLine(line: string) {
  if (scanDlg.active) scanDlg.feed(line);
  if (learnDlg.active) learnDlg.feed(line);

  let m: RegExpMatchArray | null;
  if ((m = line.match(/^lamps:\s*([0-9A-Fa-f ]+?)\s*\(selected #(\d+)/))) {
    const addrs = m[1].trim().split(/\s+/).filter(Boolean);
    syncZonesFromLamps(addrs);
  } else if (line.startsWith("levels:")) {
    const re = /\[([0-9A-Fa-f]{2})\]=(\d+)%/g;
    let mm: RegExpExecArray | null;
    while ((mm = re.exec(line))) {
      const z = zones.find((z) => z.addr.toUpperCase() === mm![1].toUpperCase());
      if (z && Date.now() > z.suppress) { z.level = +mm[2]; if (z.level) z.last = z.level; }
    }
    syncZones();
  } else if ((m = line.match(/^TX lamp=0x([0-9A-Fa-f]{2}) level=(\d+)%/))) {
    const z = zones.find((z) => z.addr.toUpperCase() === m![1].toUpperCase());
    if (z && Date.now() > z.suppress) { z.level = +m[2]; if (z.level) z.last = z.level; syncZones(); }
  } else if ((m = line.match(/^name:"(.*?)" bt:(on|off)/))) {
    deviceName = m[1]; btOn = m[2] === "on";
  }
}

function syncZonesFromLamps(addrs: string[]) {
  zones = addrs.map((a, i) => {
    const addr = a.toUpperCase();
    const prev = zones.find((z) => z.addr === addr);
    return {
      addr,
      name: cfg.names[addr] || prev?.name || `Zone ${i + 1}`,
      level: prev?.level ?? 0,
      last: prev?.last ?? 100,
      suppress: 0,
    };
  });
  renderZones();
}

// ---------- rendering ----------
interface ZoneView { sw: HTMLInputElement; range: HTMLInputElement; pct: HTMLElement; }
let views: ZoneView[] = [];
let dragging = -1; // index of the slider the user is currently dragging, or -1

// Build the zone rows from scratch. Call this only when the SET of zones changes
// (connect, add/remove lamps) — never on a slider move, or the <input> being
// dragged would be recreated and the drag would break.
function renderZones() {
  const box = $("#zones");
  const empty = $("#zones-empty");
  views = [];
  box.innerHTML = "";
  if (!connected || zones.length === 0) {
    empty.textContent = connected
      ? "No lamps yet — use “Find and add lamps” below."
      : "Connect to a device to see its zones.";
    empty.classList.remove("hidden");
    return;
  }
  empty.classList.add("hidden");
  zones.forEach((z, i) => {
    const row = el("div", "zone");
    const sw = el("label", "switch");
    sw.innerHTML = `<input type="checkbox" ${z.level > 0 ? "checked" : ""}/><span class="track"></span><span class="thumb"></span>`;
    const swInput = sw.querySelector("input") as HTMLInputElement;
    swInput.onchange = (e) => applyLocal(i, (e.target as HTMLInputElement).checked ? z.last || 100 : 0);
    const mid = el("div");
    mid.innerHTML = `<div class="name">${escapeHtml(z.name)}</div>`;
    const sw2 = el("div", "sliderwrap");
    const range = el("input") as HTMLInputElement;
    range.type = "range"; range.min = "0"; range.max = "100"; range.value = String(z.level);
    // USB: send live (debounced) while dragging. BT: update the UI only during
    // the drag and send once on release — each mid-drag BT send makes the firmware
    // drop the link and reconnect (~3–5 s), so dragging would churn the link.
    range.oninput = (e) =>
      applyLocal(i, +(e.target as HTMLInputElement).value, { drag: true, send: connKind !== "bt" });
    range.onpointerdown = () => { dragging = i; };
    // `change` fires when the value is committed (mouse release, or a keyboard
    // step). Clear the drag flag and, over BT, push the final value now.
    range.onchange = (e) => {
      dragging = -1;
      if (connKind === "bt") applyLocal(i, +(e.target as HTMLInputElement).value, { drag: true });
    };
    const endDrag = () => { if (dragging === i) dragging = -1; };
    range.onpointerup = endDrag; range.onpointercancel = endDrag;
    const pct = el("span", "pct", `${z.level}%`);
    sw2.append(range, pct);
    mid.append(sw2);
    row.append(sw, mid);
    box.append(row);
    views[i] = { sw: swInput, range, pct };
  });
}

// Update existing rows' values from state WITHOUT rebuilding the DOM, so an active
// drag survives. Used for incoming level updates. Falls back to a full rebuild if
// the zone set changed.
function syncZones() {
  if (!connected || zones.length !== views.length) { renderZones(); return; }
  zones.forEach((z, i) => {
    const v = views[i];
    if (!v || dragging === i) return; // don't fight the slider under the user's finger
    if (+v.range.value !== z.level) v.range.value = String(z.level);
    v.pct.textContent = `${z.level}%`;
    v.sw.checked = z.level > 0;
  });
}

const sendTimers: Record<number, number> = {};
// Update a zone's local state + this row's UI, and (unless send:false) schedule a
// send to the device. `send:false` is used for BT mid-drag frames: the UI and the
// suppress window update, but no command goes out until release.
function applyLocal(i: number, pct: number, opts: { drag?: boolean; send?: boolean } = {}) {
  const drag = opts.drag ?? false;
  const send = opts.send ?? true;
  const z = zones[i];
  z.level = pct;
  if (pct) z.last = pct;
  // Over BT each command briefly drops the link (the device must free the radio
  // to broadcast to the lamp, then the app reconnects), so coalesce drags into
  // one send and keep the UI from being overwritten during the reconnect.
  const bt = connKind === "bt";
  z.suppress = Date.now() + (bt ? 3000 : 900);
  // Update just this row's readout in place; never rebuild while interacting. Don't
  // write back the slider value during a drag — that's where the user's finger is.
  const v = views[i];
  if (v) {
    v.pct.textContent = `${pct}%`;
    v.sw.checked = pct > 0;
    if (!drag && +v.range.value !== pct) v.range.value = String(pct);
  }
  if (!send) return;
  clearTimeout(sendTimers[i]);
  const delay = drag ? (bt ? 450 : 110) : 0;
  sendTimers[i] = window.setTimeout(() => setZone(i, pct), delay);
}

function escapeHtml(s: string) {
  return s.replace(/[&<>"]/g, (c) => ({ "&": "&amp;", "<": "&lt;", ">": "&gt;", '"': "&quot;" }[c]!));
}

// ---------- connection ----------
function setTransport(t: "usb" | "bt") {
  $("#transport").querySelectorAll("button").forEach((b) => b.classList.toggle("sel", (b as HTMLElement).dataset.t === t));
  $("#pane-usb").classList.toggle("hidden", t !== "usb");
  $("#pane-bt").classList.toggle("hidden", t !== "bt");
  if (t === "bt") checkBt();
}

async function refreshPorts() {
  const ports: { name: string; is_pico: boolean; descr: string }[] = await invoke("list_serial_ports");
  const sel = $("#usb-port") as HTMLSelectElement;
  sel.innerHTML = "";
  ports.forEach((p) => {
    const o = el("option") as HTMLOptionElement;
    o.value = p.name;
    o.textContent = p.is_pico ? `${p.name} — Pico` : p.name + (p.descr ? ` — ${p.descr}` : "");
    sel.append(o);
  });
  const pico = ports.find((p) => p.is_pico);
  if (pico) sel.value = pico.name;
  else if (cfg.lastPort && ports.some((p) => p.name === cfg.lastPort)) sel.value = cfg.lastPort;
}

async function checkBt() {
  const ok: boolean = await invoke("bt_available");
  $("#bt-missing").classList.toggle("hidden", ok);
  $("#bt-ui").classList.toggle("hidden", !ok);
}

async function connectUsb() {
  const port = ($("#usb-port") as HTMLSelectElement).value;
  if (!port) return;
  try {
    await invoke("connect_usb", { port });
    cfg.lastPort = port; saveCfg();
  } catch (e) { toast("Could not open port: " + e); }
}

// Discovery needs no PIN. Devices advertise whether a non-default PIN is required
// (Dev.pin_required from the scan); only then do we ask. Default devices connect
// with 0000 silently.
async function connectBt(address: string, pin = "0000") {
  await invoke("connect_bt", { address, pin });
  toast("Connecting over Bluetooth…");
}

// Ask for a PIN, then connect. Used only for devices that advertise pin_required.
function connectWithPin(address: string) {
  const body = el("div");
  body.append(el("div", "muted", "This device is protected by a PIN. Enter it to connect."));
  const f = el("div", "field");
  const inp = el("input") as HTMLInputElement;
  inp.maxLength = 8; inp.inputMode = "numeric"; inp.placeholder = "PIN";
  inp.value = cfg.pin && cfg.pin !== "0000" ? cfg.pin : "";
  f.append(inp); body.append(f);
  const go = () => {
    const p = inp.value || "0000";
    cfg.pin = p; saveCfg();
    closeDialog();
    connectBt(address, p);
  };
  inp.addEventListener("keydown", (e) => { if (e.key === "Enter") go(); });
  openDialog("Device PIN", body, [dlgBtn("Cancel", "text", closeDialog), dlgBtn("Connect", "filled", go)]);
  setTimeout(() => inp.focus(), 50);
}

async function scanBt() {
  const list = $("#bt-list");
  list.innerHTML = `<div class="list-item"><span class="spin"></span><span>Searching for devices…</span></div>`;
  try {
    const devs: { address: string; name: string; rssi: number; pin_required: boolean }[] =
      await invoke("scan_devices", { ms: 4000 });
    list.innerHTML = "";
    if (devs.length === 0) { list.innerHTML = `<div class="muted" style="padding:8px 10px">No devices found.</div>`; return; }
    devs.forEach((d) => {
      const it = el("div", "list-item");
      const lock = d.pin_required ? ` ${sym("lock")}` : "";
      it.innerHTML = `${sym("bluetooth")}<div class="grow"><div>${escapeHtml(d.name)}${lock}</div><div class="mono">${d.address} · ${d.rssi} dBm</div></div>`;
      const b = el("button", "btn filled", "Connect") as HTMLButtonElement;
      b.onclick = () => (d.pin_required ? connectWithPin(d.address) : connectBt(d.address));
      it.append(b);
      list.append(it);
    });
  } catch (e) { list.innerHTML = `<div class="banner">${sym("error")}<span>${escapeHtml(String(e))}</span></div>`; }
}

function onStatus(s: { connected: boolean; kind: string; label: string; error?: string | null }) {
  connected = s.connected;
  connKind = s.kind;
  const chip = $("#status"); const txt = $("#status-text");
  chip.classList.toggle("on", connected);
  if (connected) {
    txt.textContent = (s.kind === "usb" ? "USB " : "Bluetooth ") + s.label;
    $("#disconnect-row").style.display = "flex";
    send("cfg"); // pull lamps + levels + name
  } else {
    txt.textContent = s.error ? "Error: " + s.error : "Not connected";
    $("#disconnect-row").style.display = "none";
    zones = []; renderZones();
    if (s.error) toast(s.error);
  }
  refreshSettingsDlg();
}

// ---------- dialogs ----------
function openDialog(title: string, body: HTMLElement, actions: HTMLElement[]) {
  $("#dlg-title").textContent = title;
  const b = $("#dlg-body"); b.innerHTML = ""; b.append(body);
  const a = $("#dlg-actions"); a.innerHTML = ""; actions.forEach((x) => a.append(x));
  $("#scrim").classList.add("open");
  scheduleFit();
}
function closeDialog() { $("#scrim").classList.remove("open"); scanDlg.active = false; learnDlg.active = false; scheduleFit(); }
function dlgBtn(label: string, cls: string, fn: () => void) {
  const b = el("button", "btn " + cls, label) as HTMLButtonElement; b.onclick = fn; return b;
}
function toast(msg: string) {
  const t = el("div", "toast", escapeHtml(msg));
  t.style.cssText =
    "position:fixed;left:50%;bottom:24px;transform:translateX(-50%);" +
    "background:var(--md-sys-color-inverse-surface,#2f2f33);" +
    "color:var(--md-sys-color-inverse-on-surface,#f3f3f3);" +
    "padding:10px 16px;border-radius:10px;z-index:9999;max-width:88%;" +
    "box-shadow:0 3px 12px rgba(0,0,0,.35);font-size:14px;text-align:center;";
  document.body.append(t);
  setTimeout(() => t.remove(), 2800);
}

// scan dialog (firmware `scan`)
const scanDlg = {
  active: false,
  listEl: null as HTMLElement | null,
  open() {
    this.active = true;
    const body = el("div");
    const head = el("div", "list-item", `<span class="spin"></span><span>Scanning…</span>`);
    this.listEl = el("div", "list");
    body.append(head, this.listEl);
    openDialog("Nearby devices", body, [dlgBtn("Close", "text", closeDialog)]);
    send("scan 5");
  },
  feed(line: string) {
    let m: RegExpMatchArray | null;
    if ((m = line.match(/^SCAN dev=(\S+) rssi=(-?\d+).*?flags=([A-Za-z- ]*?)(?:\s+mfg=|\s+uuids=|\s+name=|\s*$)/))) {
      const addr = m[1], rssi = m[2], flags = m[3].trim();
      const nameM = line.match(/name="(.*?)"/);
      const helvar = /HELVAR/.test(flags);
      const it = el("div", "list-item" + (helvar ? " hl" : ""));
      it.innerHTML = `${sym(helvar ? "lightbulb" : "bluetooth")}<div class="grow"><div>${escapeHtml(nameM ? nameM[1] : "(no name)")}</div><div class="mono">${addr} · ${rssi} dBm${flags && flags !== "-" ? " · " + flags : ""}</div></div>${helvar ? '<span class="tag">Helvar</span>' : ""}`;
      this.listEl?.append(it);
    } else if (line.startsWith("SCAN done")) {
      const head = $("#dlg-body").querySelector(".list-item");
      if (head) head.innerHTML = `${sym("check")}<span>${escapeHtml(line.replace("SCAN done", "Found:"))}</span>`;
    }
  },
};

// learn dialog (firmware `listen`)
const learnDlg = {
  active: false,
  found: [] as { lamp: string; net: string; rssi: string }[],
  listEl: null as HTMLElement | null,
  open() {
    this.active = true;
    this.found = [];
    const body = el("div");
    body.append(el("div", "muted", "Change the brightness of each lamp in its own app — the device will catch their addresses."));
    const head = el("div", "list-item", `<span class="spin"></span><span>Listening for 8 s…</span>`);
    this.listEl = el("div", "list");
    body.append(head, this.listEl);
    const addBtn = dlgBtn("Add to zones", "filled", () => this.add());
    (addBtn as HTMLButtonElement).disabled = true;
    (addBtn as HTMLButtonElement).id = "learn-add";
    openDialog("Add lamps", body, [dlgBtn("Close", "text", closeDialog), addBtn]);
    send("listen 8");
  },
  feed(line: string) {
    let m: RegExpMatchArray | null;
    if ((m = line.match(/^LEARN lamp=0x([0-9A-Fa-f]{2}) net=([0-9A-Fa-f]{8}) level=0x[0-9A-Fa-f]+ seq=\d+ rssi=(-?\d+)/))) {
      const lamp = m[1].toUpperCase();
      if (this.found.some((f) => f.lamp === lamp)) return;
      this.found.push({ lamp, net: m[2].toUpperCase(), rssi: m[3] });
      const it = el("div", "list-item");
      it.innerHTML = `${sym("lightbulb")}<div class="grow"><div>Lamp 0x${lamp}</div><div class="mono">net ${m[2].toUpperCase()} · ${m[3]} dBm</div></div>`;
      this.listEl?.append(it);
      const add = $("#learn-add") as HTMLButtonElement; if (add) add.disabled = false;
    } else if (line.startsWith("LEARN done")) {
      const head = $("#dlg-body").querySelector(".list-item");
      if (head) head.innerHTML = `${sym("check")}<span>Lamps caught: ${this.found.length}</span>`;
    }
  },
  async add() {
    if (this.found.length === 0) return;
    const net = this.found[0].net; // 1A DF 70 00
    for (let i = 0; i < 4; i++) await send(`byte ${4 + i} ${net.substr(i * 2, 2)}`);
    await send("lamps " + this.found.map((f) => f.lamp).join(" "));
    this.found.forEach((f, i) => { cfg.names[f.lamp] = cfg.names[f.lamp] || `Zone ${i + 1}`; });
    saveCfg();
    await send("save");
    await send("cfg");
    closeDialog();
  },
};

// zones editor — add/remove/rename lamps by DALI address, pushed to the device
function openZonesEditor() {
  if (!connected) { toast("Connect to a device to edit zones."); return; }
  const work: { addr: string; name: string }[] = zones.map((z) => ({ addr: z.addr, name: z.name }));
  const body = el("div");
  body.append(el("div", "muted", "A lamp address is two hex digits (e.g. 7B, 7C). If you don't know the address, use “Find and add lamps” and change the brightness in the lamp's own app."));
  body.append(el("div", "muted", "This office: lamps 7B, 7C · network 1A DF 70 00."));
  const rows = el("div", "list");
  function redraw() {
    rows.innerHTML = "";
    work.forEach((w, idx) => {
      const r = el("div", "list-item");
      const wrap = el("div", "grow"); wrap.style.display = "flex"; wrap.style.gap = "8px"; wrap.style.alignItems = "center";
      const a = el("input") as HTMLInputElement; a.className = "addr"; a.value = w.addr; a.maxLength = 2; a.placeholder = "7B";
      a.oninput = () => { w.addr = a.value.toUpperCase().replace(/[^0-9A-F]/g, "").slice(0, 2); a.value = w.addr; };
      const n = el("input") as HTMLInputElement; n.value = w.name; n.style.flex = "1"; n.placeholder = "Zone name";
      n.oninput = () => (w.name = n.value);
      wrap.append(a, n);
      const del = el("button", "btn icon", sym("delete")) as HTMLButtonElement;
      del.onclick = () => { work.splice(idx, 1); redraw(); };
      r.append(wrap, del);
      rows.append(r);
    });
    if (work.length === 0) rows.append(el("div", "muted", "No lamps — add one by address."));
  }
  redraw();
  body.append(rows);
  const addBtn = dlgBtn("Add lamp", "tonal", () => { work.push({ addr: "", name: `Zone ${work.length + 1}` }); redraw(); });
  addBtn.style.marginTop = "6px";
  body.append(addBtn);

  openDialog("Zones / lamps", body, [
    dlgBtn("Cancel", "text", closeDialog),
    dlgBtn("Save", "filled", async () => {
      const valid = work.filter((w) => /^[0-9A-F]{2}$/.test(w.addr));
      const seen = new Set<string>();
      const uniq = valid.filter((w) => (seen.has(w.addr) ? false : seen.add(w.addr)));
      if (uniq.length === 0) { toast("Add at least one lamp with a valid address (2 hex digits)."); return; }
      uniq.forEach((w) => { cfg.names[w.addr] = w.name.trim() || cfg.names[w.addr] || `0x${w.addr}`; });
      saveCfg();
      await send("lamps " + uniq.map((w) => w.addr).join(" "));
      await send("save");
      await send("cfg");
      closeDialog();
    }),
  ]);
}

// settings (name / pin / bt — only editable over USB)
function refreshSettingsDlg() { /* dialog rebuilt on open */ }
function openSettings() {
  const usb = connected && connKind === "usb";
  const body = el("div");
  if (!usb) body.append(el("div", "banner", `${sym("info")}<span>Name, PIN and Bluetooth can only be changed while connected over USB.</span>`));

  const nameF = el("div", "field"); nameF.innerHTML = `<label>Device name (shown when scanning over BT)</label>`;
  const nameI = el("input") as HTMLInputElement; nameI.value = deviceName; nameI.maxLength = 20; nameI.disabled = !usb;
  nameF.append(nameI); body.append(nameF);

  const pinF = el("div", "field"); pinF.innerHTML = `<label>PIN (0–8 characters)</label>`;
  const pinI = el("input") as HTMLInputElement; pinI.maxLength = 8; pinI.placeholder = "leave unchanged"; pinI.disabled = !usb;
  pinF.append(pinI); body.append(pinF);

  const btF = el("label", "row"); btF.style.alignItems = "center";
  btF.innerHTML = `<span class="switch"><input type="checkbox" ${btOn ? "checked" : ""} ${usb ? "" : "disabled"}/><span class="track"></span><span class="thumb"></span></span><span>Bluetooth enabled</span>`;
  body.append(btF);

  const actions = [dlgBtn("Close", "text", closeDialog)];
  if (usb) {
    actions.push(dlgBtn("Apply", "filled", async () => {
      if (nameI.value.trim() && nameI.value.trim() !== deviceName) await send(`name ${nameI.value.trim()}`);
      if (pinI.value) await send(`pin ${pinI.value}`);
      const on = (btF.querySelector("input") as HTMLInputElement).checked;
      if (on !== btOn) await send(`bt ${on ? "on" : "off"}`);
      await send("save");
      await send("cfg");
      closeDialog();
    }));
  }
  openDialog("Device settings", body, actions);
}

// ---------- config persistence ----------
async function loadCfg() {
  const v = await invoke<any>("load_app_config");
  if (v && typeof v === "object") cfg = { ...DEFAULT_CFG, ...v, names: v.names || {} };
}
let saveTimer = 0;
function saveCfg() { clearTimeout(saveTimer); saveTimer = window.setTimeout(() => invoke("save_app_config", { cfg }), 200); }

// ---------- init ----------
window.addEventListener("DOMContentLoaded", async () => {
  await loadCfg();
  renderZones();
  await refreshPorts();

  $("#transport").querySelectorAll("button").forEach((b) =>
    b.addEventListener("click", () => setTransport((b as HTMLElement).dataset.t as "usb" | "bt")));
  $("#usb-refresh").addEventListener("click", refreshPorts);
  $("#usb-connect").addEventListener("click", connectUsb);
  $("#bt-scan").addEventListener("click", scanBt);
  $("#disconnect").addEventListener("click", () => invoke("disconnect"));
  $("#btn-scan").addEventListener("click", () => { if (connected) scanDlg.open(); else toast("Connect to a device first."); });
  $("#btn-learn").addEventListener("click", () => { if (connected) learnDlg.open(); else toast("Connect to a device first."); });
  $("#btn-zones").addEventListener("click", openZonesEditor);
  $("#btn-settings").addEventListener("click", openSettings);
  $("#scrim").addEventListener("click", (e) => { if (e.target === $("#scrim")) closeDialog(); });

  await listen<string>("line", (e) => handleLine(e.payload));
  await listen<any>("status", (e) => onStatus(e.payload));

  // Keep the window sized to its content so there's never a scrollbar.
  new ResizeObserver(() => scheduleFit()).observe(document.body);
  scheduleFit();
});
