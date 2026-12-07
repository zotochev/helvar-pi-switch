import "./styles.css";
import "@fontsource/roboto/300.css";
import "@fontsource/roboto/400.css";
import "@fontsource/roboto/500.css";
import "material-symbols/outlined.css";
import { invoke } from "@tauri-apps/api/core";
import { listen } from "@tauri-apps/api/event";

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
    renderZones();
  } else if ((m = line.match(/^TX lamp=0x([0-9A-Fa-f]{2}) level=(\d+)%/))) {
    const z = zones.find((z) => z.addr.toUpperCase() === m![1].toUpperCase());
    if (z && Date.now() > z.suppress) { z.level = +m[2]; if (z.level) z.last = z.level; renderZones(); }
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
      name: cfg.names[addr] || prev?.name || `Зона ${i + 1}`,
      level: prev?.level ?? 0,
      last: prev?.last ?? 100,
      suppress: 0,
    };
  });
  renderZones();
}

// ---------- rendering ----------
function renderZones() {
  const box = $("#zones");
  const empty = $("#zones-empty");
  if (!connected || zones.length === 0) {
    box.innerHTML = "";
    empty.classList.remove("hidden");
    return;
  }
  empty.classList.add("hidden");
  box.innerHTML = "";
  zones.forEach((z, i) => {
    const row = el("div", "zone");
    // switch
    const sw = el("label", "switch");
    sw.innerHTML = `<input type="checkbox" ${z.level > 0 ? "checked" : ""}/><span class="track"></span><span class="thumb"></span>`;
    (sw.querySelector("input") as HTMLInputElement).onchange = (e) => {
      const on = (e.target as HTMLInputElement).checked;
      const pct = on ? z.last || 100 : 0;
      applyLocal(i, pct);
    };
    // middle
    const mid = el("div");
    mid.innerHTML = `<div class="name">${escapeHtml(z.name)}</div>`;
    const sw2 = el("div", "sliderwrap");
    const range = el("input") as HTMLInputElement;
    range.type = "range"; range.min = "0"; range.max = "100"; range.value = String(z.level);
    range.oninput = (e) => applyLocal(i, +(e.target as HTMLInputElement).value, true);
    const pct = el("span", "pct", `${z.level}%`);
    sw2.append(range, pct);
    mid.append(sw2);
    row.append(sw, mid);
    box.append(row);
  });
}

const sendTimers: Record<number, number> = {};
function applyLocal(i: number, pct: number, drag = false) {
  const z = zones[i];
  z.level = pct;
  if (pct) z.last = pct;
  // Over BT each command briefly drops the link (the device must free the radio
  // to broadcast to the lamp, then the app reconnects), so coalesce drags into
  // one send and keep the UI from being overwritten during the reconnect.
  const bt = connKind === "bt";
  z.suppress = Date.now() + (bt ? 3000 : 900);
  renderZones();
  clearTimeout(sendTimers[i]);
  const delay = drag ? (bt ? 450 : 110) : 0;
  sendTimers[i] = window.setTimeout(() => setZone(i, pct), delay);
}

function escapeHtml(s: string) {
  return s.replace(/[&<>"]/g, (c) => ({ "&": "&amp;", "<": "&lt;", ">": "&gt;", '"': "&quot;" }[c]!));
}

// ---------- presets ----------
function renderPresets() {
  const box = $("#presets");
  box.innerHTML = "";
  cfg.presets.forEach((p) => {
    const b = el("button", "btn tonal", `${p}%`) as HTMLButtonElement;
    b.onclick = async () => {
      for (let i = 0; i < zones.length; i++) { applyLocal(i, p); await setZone(i, p); }
    };
    box.append(b);
  });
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
  } catch (e) { toast("Не удалось открыть порт: " + e); }
}

async function connectBt(address: string) {
  const pin = ($("#bt-pin") as HTMLInputElement).value || "0000";
  cfg.pin = pin; saveCfg();
  await invoke("connect_bt", { address, pin });
  toast("Подключение по Bluetooth…");
}

async function scanBt() {
  const list = $("#bt-list");
  list.innerHTML = `<div class="list-item"><span class="spin"></span><span>Поиск устройств…</span></div>`;
  try {
    const devs: { address: string; name: string; rssi: number }[] = await invoke("scan_devices", { ms: 4000 });
    list.innerHTML = "";
    if (devs.length === 0) { list.innerHTML = `<div class="muted" style="padding:8px 10px">Устройства не найдены.</div>`; return; }
    devs.forEach((d) => {
      const it = el("div", "list-item");
      it.innerHTML = `${sym("bluetooth")}<div class="grow"><div>${escapeHtml(d.name)}</div><div class="mono">${d.address} · ${d.rssi} dBm</div></div>`;
      const b = el("button", "btn filled", "Подключить") as HTMLButtonElement;
      b.onclick = () => connectBt(d.address);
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
    txt.textContent = s.error ? "Ошибка: " + s.error : "Не подключено";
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
}
function closeDialog() { $("#scrim").classList.remove("open"); scanDlg.active = false; learnDlg.active = false; }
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
    const head = el("div", "list-item", `<span class="spin"></span><span>Сканирование…</span>`);
    this.listEl = el("div", "list");
    body.append(head, this.listEl);
    openDialog("Устройства в эфире", body, [dlgBtn("Закрыть", "text", closeDialog)]);
    send("scan 5");
  },
  feed(line: string) {
    let m: RegExpMatchArray | null;
    if ((m = line.match(/^SCAN dev=(\S+) rssi=(-?\d+).*?flags=([A-Za-z- ]*?)(?:\s+mfg=|\s+uuids=|\s+name=|\s*$)/))) {
      const addr = m[1], rssi = m[2], flags = m[3].trim();
      const nameM = line.match(/name="(.*?)"/);
      const helvar = /HELVAR/.test(flags);
      const it = el("div", "list-item" + (helvar ? " hl" : ""));
      it.innerHTML = `${sym(helvar ? "lightbulb" : "bluetooth")}<div class="grow"><div>${escapeHtml(nameM ? nameM[1] : "(без имени)")}</div><div class="mono">${addr} · ${rssi} dBm${flags && flags !== "-" ? " · " + flags : ""}</div></div>${helvar ? '<span class="tag">Helvar</span>' : ""}`;
      this.listEl?.append(it);
    } else if (line.startsWith("SCAN done")) {
      const head = $("#dlg-body").querySelector(".list-item");
      if (head) head.innerHTML = `${sym("check")}<span>${escapeHtml(line.replace("SCAN done", "Найдено:").replace("devices", "устройств"))}</span>`;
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
    body.append(el("div", "muted", "Покрутите яркость каждой лампы в её родном приложении — устройство поймает их адреса."));
    const head = el("div", "list-item", `<span class="spin"></span><span>Слушаю 8 c…</span>`);
    this.listEl = el("div", "list");
    body.append(head, this.listEl);
    const addBtn = dlgBtn("Добавить в зоны", "filled", () => this.add());
    (addBtn as HTMLButtonElement).disabled = true;
    (addBtn as HTMLButtonElement).id = "learn-add";
    openDialog("Добавить лампы", body, [dlgBtn("Закрыть", "text", closeDialog), addBtn]);
    send("listen 8");
  },
  feed(line: string) {
    let m: RegExpMatchArray | null;
    if ((m = line.match(/^LEARN lamp=0x([0-9A-Fa-f]{2}) net=([0-9A-Fa-f]{8}) level=0x[0-9A-Fa-f]+ seq=\d+ rssi=(-?\d+)/))) {
      const lamp = m[1].toUpperCase();
      if (this.found.some((f) => f.lamp === lamp)) return;
      this.found.push({ lamp, net: m[2].toUpperCase(), rssi: m[3] });
      const it = el("div", "list-item");
      it.innerHTML = `${sym("lightbulb")}<div class="grow"><div>Лампа 0x${lamp}</div><div class="mono">net ${m[2].toUpperCase()} · ${m[3]} dBm</div></div>`;
      this.listEl?.append(it);
      const add = $("#learn-add") as HTMLButtonElement; if (add) add.disabled = false;
    } else if (line.startsWith("LEARN done")) {
      const head = $("#dlg-body").querySelector(".list-item");
      if (head) head.innerHTML = `${sym("check")}<span>Поймано ламп: ${this.found.length}</span>`;
    }
  },
  async add() {
    if (this.found.length === 0) return;
    const net = this.found[0].net; // 1A DF 70 00
    for (let i = 0; i < 4; i++) await send(`byte ${4 + i} ${net.substr(i * 2, 2)}`);
    await send("lamps " + this.found.map((f) => f.lamp).join(" "));
    this.found.forEach((f, i) => { cfg.names[f.lamp] = cfg.names[f.lamp] || `Зона ${i + 1}`; });
    saveCfg();
    await send("save");
    await send("cfg");
    closeDialog();
  },
};

// zones editor — add/remove/rename lamps by DALI address, pushed to the device
function openZonesEditor() {
  if (!connected) { toast("Подключитесь к устройству, чтобы править зоны."); return; }
  const work: { addr: string; name: string }[] = zones.map((z) => ({ addr: z.addr, name: z.name }));
  const body = el("div");
  body.append(el("div", "muted", "Адрес лампы — две hex-цифры (напр. 7B, 7C). Если не знаете адрес — используйте «Найти и добавить лампы», крутя яркость в родном приложении."));
  const rows = el("div", "list");
  function redraw() {
    rows.innerHTML = "";
    work.forEach((w, idx) => {
      const r = el("div", "list-item");
      const wrap = el("div", "grow"); wrap.style.display = "flex"; wrap.style.gap = "8px"; wrap.style.alignItems = "center";
      const a = el("input") as HTMLInputElement; a.className = "addr"; a.value = w.addr; a.maxLength = 2; a.placeholder = "7B";
      a.oninput = () => { w.addr = a.value.toUpperCase().replace(/[^0-9A-F]/g, "").slice(0, 2); a.value = w.addr; };
      const n = el("input") as HTMLInputElement; n.value = w.name; n.style.flex = "1"; n.placeholder = "Название зоны";
      n.oninput = () => (w.name = n.value);
      wrap.append(a, n);
      const del = el("button", "btn icon", sym("delete")) as HTMLButtonElement;
      del.onclick = () => { work.splice(idx, 1); redraw(); };
      r.append(wrap, del);
      rows.append(r);
    });
    if (work.length === 0) rows.append(el("div", "muted", "Нет ламп — добавьте по адресу."));
  }
  redraw();
  body.append(rows);
  const addBtn = dlgBtn("Добавить лампу", "tonal", () => { work.push({ addr: "", name: `Зона ${work.length + 1}` }); redraw(); });
  addBtn.style.marginTop = "6px";
  body.append(addBtn);

  openDialog("Зоны / лампы", body, [
    dlgBtn("Отмена", "text", closeDialog),
    dlgBtn("Сохранить", "filled", async () => {
      const valid = work.filter((w) => /^[0-9A-F]{2}$/.test(w.addr));
      const seen = new Set<string>();
      const uniq = valid.filter((w) => (seen.has(w.addr) ? false : seen.add(w.addr)));
      if (uniq.length === 0) { toast("Добавьте хотя бы одну лампу с корректным адресом (2 hex-цифры)."); return; }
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
  if (!usb) body.append(el("div", "banner", `${sym("info")}<span>Имя, PIN и Bluetooth меняются только при подключении по USB.</span>`));

  const nameF = el("div", "field"); nameF.innerHTML = `<label>Имя устройства (для поиска по BT)</label>`;
  const nameI = el("input") as HTMLInputElement; nameI.value = deviceName; nameI.maxLength = 20; nameI.disabled = !usb;
  nameF.append(nameI); body.append(nameF);

  const pinF = el("div", "field"); pinF.innerHTML = `<label>PIN (0–8 символов)</label>`;
  const pinI = el("input") as HTMLInputElement; pinI.maxLength = 8; pinI.placeholder = "не менять"; pinI.disabled = !usb;
  pinF.append(pinI); body.append(pinF);

  const btF = el("label", "row"); btF.style.alignItems = "center";
  btF.innerHTML = `<span class="switch"><input type="checkbox" ${btOn ? "checked" : ""} ${usb ? "" : "disabled"}/><span class="track"></span><span class="thumb"></span></span><span>Bluetooth включён</span>`;
  body.append(btF);

  const actions = [dlgBtn("Закрыть", "text", closeDialog)];
  if (usb) {
    actions.push(dlgBtn("Применить", "filled", async () => {
      if (nameI.value.trim() && nameI.value.trim() !== deviceName) await send(`name ${nameI.value.trim()}`);
      if (pinI.value) await send(`pin ${pinI.value}`);
      const on = (btF.querySelector("input") as HTMLInputElement).checked;
      if (on !== btOn) await send(`bt ${on ? "on" : "off"}`);
      await send("save");
      await send("cfg");
      closeDialog();
    }));
  }
  openDialog("Настройки устройства", body, actions);
}

// ---------- config persistence ----------
async function loadCfg() {
  const v = await invoke<any>("load_app_config");
  if (v && typeof v === "object") cfg = { ...DEFAULT_CFG, ...v, names: v.names || {} };
  ($("#bt-pin") as HTMLInputElement).value = cfg.pin || "0000";
}
let saveTimer = 0;
function saveCfg() { clearTimeout(saveTimer); saveTimer = window.setTimeout(() => invoke("save_app_config", { cfg }), 200); }

// ---------- init ----------
window.addEventListener("DOMContentLoaded", async () => {
  await loadCfg();
  renderPresets();
  renderZones();
  await refreshPorts();

  $("#transport").querySelectorAll("button").forEach((b) =>
    b.addEventListener("click", () => setTransport((b as HTMLElement).dataset.t as "usb" | "bt")));
  $("#usb-refresh").addEventListener("click", refreshPorts);
  $("#usb-connect").addEventListener("click", connectUsb);
  $("#bt-scan").addEventListener("click", scanBt);
  $("#disconnect").addEventListener("click", () => invoke("disconnect"));
  $("#btn-scan").addEventListener("click", () => { if (connected) scanDlg.open(); else toast("Сначала подключитесь к устройству."); });
  $("#btn-learn").addEventListener("click", () => { if (connected) learnDlg.open(); else toast("Сначала подключитесь к устройству."); });
  $("#btn-zones").addEventListener("click", openZonesEditor);
  $("#btn-settings").addEventListener("click", openSettings);
  $("#scrim").addEventListener("click", (e) => { if (e.target === $("#scrim")) closeDialog(); });

  await listen<string>("line", (e) => handleLine(e.payload));
  await listen<any>("status", (e) => onStatus(e.payload));
});
