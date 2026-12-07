// =====================================================================
//  Helvar BLE desk controller — Raspberry Pi Pico W (arduino-pico + BTstack)
//
//  A rotary encoder sets the level of the selected lamp; every change is
//  broadcast as a burst of legacy BLE adverts in the format seen from the app:
//
//   idx: 0  1  2  3  4  5  6  7  8  9  10 11 12 13 14 15 16 17 18 19 20
//        0D FF 00 00 1A DF 70 00 7B E5 00 00 00 07 02 0A 01 03 03 34 12
//        mfg hdr     header/net  lamp lvl colour  seq TxPower  UUID 0x1234
//
//  Encoder:  turn       = level +/- step
//            short click = 0% <-> last level
//            long press  = select next lamp address
//
//  TWO ways to drive it:
//    * USB-CDC serial 115200 (type `help`) — full control AND device setup
//      (device name / BT PIN can be changed ONLY over USB).
//    * BLE: the Pico is also a connectable GATT peripheral. A PC connects,
//      writes the PIN to the auth characteristic, then writes the same text
//      commands to the command characteristic and reads back the same output
//      lines via notifications. Up to MAX_SLOT centrals at once; idle links
//      are dropped so other PCs can connect. Lamp commands briefly pause the
//      connectable advertising for the burst, then resume it — existing BT
//      connections stay up.
// =====================================================================
#include <Arduino.h>
#include <btstack.h>
#include <pico/cyw43_arch.h>
#include <LittleFS.h>
#include "ble/att_db_util.h"

static const int PIN_A = 14, PIN_B = 15, PIN_SW = 16;

// ------------------------------- config --------------------------------
struct Config {
  uint32_t magic = 0x48435433;  // "HCT3" (bumped: layout changed, old blobs ignored)
  uint8_t  tmpl[21] = {0x0D, 0xFF, 0x00, 0x00, 0x1A, 0xDF, 0x70, 0x00, 0x7B, 0x00, 0x00,
                       0x00, 0x00, 0x00, 0x02, 0x0A, 0x01, 0x03, 0x03, 0x34, 0x12};
  // No lamps by default, so a freshly flashed device (new owner / another office)
  // starts clean instead of showing zones that control nothing there. Provision
  // with the app's "Find and add lamps" or the zones editor, then `save`.
  // Reference — this office's values: lamps 7B 7C, network 1A DF 70 00 (tmpl[4..7]).
  uint8_t  lamps[8] = {0};  // lamp addresses to cycle through (DALI short addresses)
  uint8_t  nLamps   = 0;
  int8_t   lampOff  = 8, levelOff = 9, seqOff = 13;
  uint8_t  step     = 5;     // % per detent
  int8_t   dir      = 1;     // +1 / -1 to flip rotation direction
  uint8_t  dali     = 1;     // 1 = % -> DALI arc curve, 0 = linear 0..254
  uint16_t burstMs  = 1500;  // how long one command keeps advertising
  uint16_t interval = 100;   // advertising interval, ms
  // --- BLE peripheral (set over USB only) ---
  char     name[21] = "Helvar Desk";  // advertised BLE name
  char     pin[9]   = "0000";         // app-layer PIN gate for BT commands
  uint8_t  btEnabled = 1;             // advertise as connectable peripheral
  uint16_t btIdleMs  = 30000;         // drop an authorised link after this idle
  uint8_t  btAddr[6] = {0};           // static-random identity addr (0 = generate)
} cfg;

struct State {
  uint32_t magic = 0x48535432;  // "HST2"
  uint8_t  seq = 0;
  uint8_t  lampIdx = 0;
  uint8_t  level[8] = {0};
  uint8_t  lastNonZero[8] = {100, 100, 100, 100, 100, 100, 100, 100};
} st;

static uint32_t stateDirtyAt = 0;
static const uint32_t SAVE_DEBOUNCE_MS = 2500;
static const char* CFG_PATH = "/ctrl_cfg.bin";
static const char* ST_PATH  = "/ctrl_state.bin";

template <typename T> static bool loadBlob(const char* path, T& v, uint32_t magic) {
  File f = LittleFS.open(path, "r");
  if (!f) return false;
  T tmp;
  bool ok = f.read((uint8_t*)&tmp, sizeof(T)) == (int)sizeof(T) && *(uint32_t*)&tmp == magic;
  f.close();
  if (ok) v = tmp;
  return ok;
}
template <typename T> static void saveBlob(const char* path, const T& v) {
  File f = LittleFS.open(path, "w");
  if (!f) { Serial.printf("flash: cannot write %s\n", path); return; }
  f.write((const uint8_t*)&v, sizeof(T));
  f.close();
}
static void markDirty() { stateDirtyAt = millis() ? millis() : 1; }

// ------------------------------ level math -----------------------------
static uint8_t pctToArc(uint8_t pct) {
  if (pct == 0) return 0;
  if (pct >= 100) return 254;
  if (!cfg.dali) return (uint8_t)((pct * 254 + 50) / 100);
  int arc = (int)lroundf(1.0f + (log10f((float)pct) + 1.0f) * 253.0f / 3.0f);
  return (uint8_t)constrain(arc, 1, 254);
}

// --------------------------------- BLE ---------------------------------
static uint8_t pkt[21];
static btstack_packet_callback_registration_t hciCbReg;
static volatile bool btReady = false;
static uint32_t burstUntil = 0;

// advertising mode: either our connectable peripheral, or a one-shot lamp burst
enum AdvMode { ADV_OFF, ADV_PERIPHERAL, ADV_BURST };
static AdvMode advMode = ADV_OFF;
static bool    advDirty = false;      // loop should (re)apply peripheral advertising
static uint32_t reAdvAt = 0;          // deferred re-advertise deadline (0 = none)
static bool     pendingBurst = false; // a lamp burst waiting for the radio to be link-free

static inline void btLock()   { async_context_acquire_lock_blocking(cyw43_arch_async_context()); }
static inline void btUnlock() { async_context_release_lock(cyw43_arch_async_context()); }
static void withLock(void (*fn)()) { btLock(); fn(); btUnlock(); }

// ---- custom GATT service / characteristics (128-bit) ----
// att_db_util takes the UUID in big-endian (byte[0] = MSB), i.e. these arrays ARE
// the UUID as the client sees it on GATT discovery:
//   svc 5a4b3c2d-1e5f-3e9c-114b-9c7a0100b2a1   (NN=01)
//   pin ...0200b2a1  cmd ...0300b2a1  evt ...0400b2a1
// BLE advertising lists 128-bit UUIDs little-endian, so buildAdvData() reverses them.
#define UUID128(NN) {0x5A,0x4B,0x3C,0x2D,0x1E,0x5F,0x3E,0x9C,0x11,0x4B,0x9C,0x7A,(NN),0x00,0xB2,0xA1}
static const uint8_t UUID_SVC[16] = UUID128(0x01);
static const uint8_t UUID_PIN[16] = UUID128(0x02);
static const uint8_t UUID_CMD[16] = UUID128(0x03);
static const uint8_t UUID_EVT[16] = UUID128(0x04);

static uint16_t hNameVal = 0, hPinVal = 0, hCmdVal = 0, hEvtVal = 0, hEvtCcc = 0;

// adv + scan-response payloads for the connectable peripheral
static uint8_t advData[31]; static uint8_t advLen = 0;
static uint8_t srData[31];  static uint8_t srLen = 0;

static void buildAdvData() {
  int p = 0;
  advData[p++] = 2; advData[p++] = 0x01; advData[p++] = 0x06;   // Flags: LE general disc
  int nl = strlen(cfg.name);
  int room = 31 - p - 2 - 6; if (nl > room) nl = room; if (nl < 0) nl = 0;  // reserve 6 for mfg
  advData[p++] = nl + 1; advData[p++] = 0x09;                   // complete local name
  memcpy(advData + p, cfg.name, nl); p += nl;
  // Manufacturer-specific field so a scanner can tell, WITHOUT connecting, whether
  // a non-default PIN is needed (0000 is the "no PIN needed" default). Company id
  // 0xFFFF (reserved for local/dev use) + marker 'H' + flag byte.
  bool pinReq = strlen(cfg.pin) > 0 && strcmp(cfg.pin, "0000") != 0;
  advData[p++] = 5; advData[p++] = 0xFF;          // len, Manufacturer Specific Data
  advData[p++] = 0xFF; advData[p++] = 0xFF;       // company id 0xFFFF (little-endian)
  advData[p++] = 'H';                             // marker
  advData[p++] = pinReq ? 0x01 : 0x00;            // bit0 = non-default PIN required
  advLen = p;
  // scan response carries the 128-bit service UUID (complete list), little-endian
  srData[0] = 17; srData[1] = 0x07;
  for (int i = 0; i < 16; i++) srData[2 + i] = UUID_SVC[15 - i];
  srLen = 18;
}

// ---- per-connection state + lock-free SPSC byte rings ----
#define MAX_SLOT 3
#define OUT_RING 2048
#define IN_RING  256
struct Conn {
  bool     used = false, authd = false, subd = false, waiting = false;
  hci_con_handle_t h = 0;
  uint16_t mtu = 23;
  uint32_t lastMs = 0;
  btstack_context_callback_registration_t csr;
  uint8_t  ob[OUT_RING]; volatile uint32_t oh = 0, ot = 0;  // out: loop writes, BT ctx reads
  uint8_t  ib[IN_RING];  volatile uint32_t ih = 0, it = 0;  // in:  BT ctx writes, loop reads
};
static Conn conns[MAX_SLOT];

static int findConn(hci_con_handle_t h) {
  for (int i = 0; i < MAX_SLOT; i++) if (conns[i].used && conns[i].h == h) return i;
  return -1;
}
static int countConns() {
  int n = 0; for (int i = 0; i < MAX_SLOT; i++) if (conns[i].used) n++; return n;
}
static bool outWrite(Conn& c, const uint8_t* d, int n) {       // whole line or nothing
  if ((uint32_t)n > OUT_RING - (c.ot - c.oh)) return false;
  for (int k = 0; k < n; k++) c.ob[(c.ot + k) % OUT_RING] = d[k];
  c.ot += n; return true;
}

// Mirror a finished text line to USB serial and to every authorised subscriber.
static void emitf(const char* fmt, ...) {
  char buf[256];
  va_list ap; va_start(ap, fmt);
  int n = vsnprintf(buf, sizeof(buf), fmt, ap);
  va_end(ap);
  if (n < 0) return; if (n > (int)sizeof(buf) - 1) n = sizeof(buf) - 1;
  Serial.write((const uint8_t*)buf, n);
  for (int i = 0; i < MAX_SLOT; i++)
    if (conns[i].used && conns[i].authd && conns[i].subd) outWrite(conns[i], (const uint8_t*)buf, n);
}

// runs in BTstack context: push one MTU-sized chunk of this conn's out ring
static void canSendCb(void* ctx) {
  int i = (int)(intptr_t)ctx; Conn& c = conns[i];
  if (!c.used) { c.waiting = false; return; }
  int chunk = c.mtu > 3 ? c.mtu - 3 : 20; if (chunk > 240) chunk = 240;
  uint32_t avail = c.ot - c.oh;
  int nn = avail < (uint32_t)chunk ? (int)avail : chunk;
  if (nn > 0) {
    uint8_t tmp[240];
    for (int k = 0; k < nn; k++) tmp[k] = c.ob[(c.oh + k) % OUT_RING];
    att_server_notify(c.h, hEvtVal, tmp, nn);
    c.oh += nn;
  }
  if (c.ot - c.oh > 0) att_server_register_can_send_now_callback(&c.csr, c.h);
  else c.waiting = false;
}

// loop context: kick off notification flushing for conns with pending output
static void btPump() {
  for (int i = 0; i < MAX_SLOT; i++) {
    Conn& c = conns[i];
    if (c.used && c.authd && c.subd && !c.waiting && (c.ot - c.oh) > 0) {
      c.waiting = true;
      c.csr.callback = canSendCb;
      c.csr.context  = (void*)(intptr_t)i;
      btLock(); att_server_register_can_send_now_callback(&c.csr, c.h); btUnlock();
    }
  }
}

// ------------------------------- scan ----------------------------------
// `scan [sec]` briefly turns the radio to receive, lists nearby advertisers and
// flags the ones that look like Helvar / Bluetooth-mesh devices.
enum { FL_HLV = 1, FL_PROXY = 2, FL_PROV = 4, FL_MESH = 8 };
struct Dev {
  uint8_t  addr[6];
  uint8_t  addrType;
  int8_t   rssi;
  uint8_t  flags;
  uint8_t  nsvc;
  uint16_t svc[4];
  uint16_t company;
  char     name[21];
  uint16_t hits;
};
static const int MAX_DEV = 48;
static Dev devs[MAX_DEV];
static volatile int nDev = 0;
static volatile bool scanning = false;
static uint32_t scanUntil = 0;

static void scanAddReport(const uint8_t* addr, uint8_t addrType, int8_t rssi,
                          const uint8_t* d, uint8_t len) {
  Dev* dev = nullptr;
  for (int i = 0; i < nDev; i++)
    if (memcmp(devs[i].addr, addr, 6) == 0) { dev = &devs[i]; break; }
  if (!dev) {
    int slot;
    if (nDev < MAX_DEV) {
      slot = nDev;
      nDev = nDev + 1;
    } else {
      // table full: keep the strongest MAX_DEV, drop/replace the weakest
      int weak = 0;
      for (int i = 1; i < MAX_DEV; i++)
        if (devs[i].rssi < devs[weak].rssi) weak = i;
      if (rssi <= devs[weak].rssi) return;
      slot = weak;
    }
    dev = &devs[slot];
    memset(dev, 0, sizeof(*dev));
    memcpy(dev->addr, addr, 6);
    dev->addrType = addrType;
    dev->rssi = rssi;
  }
  if (rssi > dev->rssi) dev->rssi = rssi;
  dev->hits++;
  uint8_t i = 0;
  while (i < len) {
    uint8_t l = d[i];
    if (l == 0 || i + 1 + l > len) break;
    uint8_t t = d[i + 1];
    const uint8_t* p = &d[i + 2];
    uint8_t pl = l - 1;
    if (t == 0x08 || t == 0x09) {                 // shortened / complete name
      uint8_t n = pl < 20 ? pl : 20;
      memcpy(dev->name, p, n);
      dev->name[n] = 0;
    } else if (t == 0x02 || t == 0x03) {          // 16-bit service UUID list
      for (uint8_t k = 0; k + 1 < pl; k += 2) {
        uint16_t u = p[k] | (p[k + 1] << 8);
        if (u == 0x1827) dev->flags |= FL_PROV;
        if (u == 0x1828) dev->flags |= FL_PROXY;
        if (u == 0x1234) dev->flags |= FL_HLV;
        if (u == 0xFEF1) dev->flags |= FL_HLV;    // Helvar ActiveAhead service
        if (dev->nsvc < 4) dev->svc[dev->nsvc++] = u;
      }
    } else if (t == 0x16 && pl >= 2) {            // 16-bit service data
      uint16_t u = p[0] | (p[1] << 8);
      if (u == 0x1827) dev->flags |= FL_PROV;
      if (u == 0x1828) dev->flags |= FL_PROXY;
      if (u == 0xFEF1) dev->flags |= FL_HLV;
    } else if (t == 0xFF) {                        // manufacturer specific
      if (pl >= 2) dev->company = p[0] | (p[1] << 8);
      for (int k = 0; k + 3 < (int)pl; k++)
        if (p[k] == 0x1A && p[k + 1] == 0xDF && p[k + 2] == 0x70 && p[k + 3] == 0x00)
          dev->flags |= FL_HLV;
    } else if (t == 0x29 || t == 0x2A || t == 0x2B) {  // PB-ADV / Mesh Msg / Mesh Beacon
      dev->flags |= FL_MESH;
    }
    i += 1 + l;
  }
}

// -------- learn: catch lamp ids from the app's own command packets ------
static bool hasUuid1234(const uint8_t* d, uint8_t len) {
  for (uint8_t i = 0; i + 1 < len; i++)
    if (d[i] == 0x34 && d[i + 1] == 0x12) return true;
  return false;
}
struct Found {
  uint8_t  lamp;
  uint8_t  net[4];
  uint8_t  level;
  uint8_t  seq;
  int8_t   rssi;
  uint16_t hits;
};
static const int MAX_FOUND = 16;
static Found found[MAX_FOUND];
static volatile int nFound = 0;
static volatile bool learning = false;
static uint32_t learnUntil = 0;

static void learnAddReport(int8_t rssi, const uint8_t* d, uint8_t len) {
  if (len < 14 || !hasUuid1234(d, len)) return;     // only the app's command packets
  uint8_t lamp = d[8];
  Found* f = nullptr;
  for (int i = 0; i < nFound; i++)
    if (found[i].lamp == lamp) { f = &found[i]; break; }
  if (!f) {
    if (nFound >= MAX_FOUND) return;
    int slot = nFound;
    nFound = nFound + 1;
    f = &found[slot];
    memset(f, 0, sizeof(*f));
    f->lamp = lamp;
    f->rssi = rssi;
    memcpy(f->net, &d[4], 4);
  }
  if (rssi > f->rssi) f->rssi = rssi;
  f->level = d[9];
  f->seq = d[13];
  f->hits++;
}

// ------------------------- HCI / scan packet handler -------------------
static void packetHandler(uint8_t type, uint16_t, uint8_t* packet, uint16_t) {
  if (type != HCI_EVENT_PACKET) return;
  uint8_t et = hci_event_packet_get_type(packet);
  if (et == BTSTACK_EVENT_STATE &&
      btstack_event_state_get_state(packet) == HCI_STATE_WORKING) {
    btReady = true;
  } else if (et == GAP_EVENT_ADVERTISING_REPORT && (scanning || learning)) {
    bd_addr_t a;
    gap_event_advertising_report_get_address(packet, a);
    uint8_t len = gap_event_advertising_report_get_data_length(packet);
    const uint8_t* d = gap_event_advertising_report_get_data(packet);
    int8_t rssi = (int8_t)gap_event_advertising_report_get_rssi(packet);
    if (len > 31) len = 31;
    if (scanning)
      scanAddReport(a, gap_event_advertising_report_get_address_type(packet), rssi, d, len);
    else
      learnAddReport(rssi, d, len);
  }
}

// ------------------------- ATT server packet handler -------------------
static void attPacketHandler(uint8_t type, uint16_t, uint8_t* packet, uint16_t) {
  if (type != HCI_EVENT_PACKET) return;
  switch (hci_event_packet_get_type(packet)) {
    case ATT_EVENT_CONNECTED: {
      hci_con_handle_t h = att_event_connected_get_handle(packet);
      for (int i = 0; i < MAX_SLOT; i++) if (!conns[i].used) {
        Conn& c = conns[i];
        c.used = true; c.authd = false; c.subd = false; c.waiting = false;
        c.h = h; c.mtu = 23; c.lastMs = millis();
        c.oh = c.ot = c.ih = c.it = 0;
        break;
      }
      // Defer resuming advertising: re-enabling the radio toggles the controller
      // in/out of advertising, and doing that inside the fresh link's setup window
      // makes the central's first CCC (notify subscribe) write fail on some hosts
      // (Windows/WinRT: 0x800704C7). Wait until the new central has had time to
      // finish service discovery + subscribe, then re-advertise for more PCs.
      reAdvAt = millis() + 3000;
      if (reAdvAt == 0) reAdvAt = 1;
      break;
    }
    case ATT_EVENT_DISCONNECTED: {
      int i = findConn(att_event_disconnected_get_handle(packet));
      if (i >= 0) conns[i].used = false;
      advDirty = true;
      break;
    }
    case ATT_EVENT_MTU_EXCHANGE_COMPLETE: {
      int i = findConn(att_event_mtu_exchange_complete_get_handle(packet));
      if (i >= 0) conns[i].mtu = att_event_mtu_exchange_complete_get_MTU(packet);
      break;
    }
    default: break;
  }
}

// read callback: only the device-name characteristic is readable
static uint16_t attReadCb(hci_con_handle_t, uint16_t attH, uint16_t offset,
                          uint8_t* buffer, uint16_t bufferSize) {
  if (attH == hNameVal)
    return att_read_callback_handle_blob((const uint8_t*)cfg.name, strlen(cfg.name),
                                         offset, buffer, bufferSize);
  return 0;
}

// write callback: PIN auth, command intake, notify subscribe. Runs in BT context,
// so commands are queued to the conn's in-ring and executed later from loop().
static int attWriteCb(hci_con_handle_t h, uint16_t attH, uint16_t txnMode,
                      uint16_t, uint8_t* buffer, uint16_t size) {
  if (txnMode != ATT_TRANSACTION_MODE_NONE) return 0;
  int i = findConn(h);
  if (i < 0) return 0;
  Conn& c = conns[i];
  c.lastMs = millis();
  if (attH == hPinVal) {
    size_t pl = strlen(cfg.pin);
    c.authd = (size == pl && memcmp(buffer, cfg.pin, pl) == 0);
  } else if (attH == hCmdVal) {
    if (c.authd)
      for (int k = 0; k < size; k++) { if (c.it - c.ih < IN_RING) c.ib[c.it % IN_RING] = buffer[k], c.it++; }
  } else if (attH == hEvtCcc) {
    c.subd = (size >= 2 && buffer[0] == 0x01);
  }
  return 0;
}

// ------------------------- advertising control -------------------------
// Build the 21-byte packet for the current lamp/level and start a burst.
static void sendCurrent() {
  // The lamp-control broadcast shares the single radio with any BLE connection,
  // and on this controller it does NOT reach the lamp while a link is held
  // (confirmed: works over USB with no link, fails over BT with one). So if a
  // link is up (command arrived over BT), drop it and defer the burst; loop()
  // runs the burst once the radio is free — exactly like the USB path, with a
  // fresh random MAC — and the app reconnects afterwards.
  if (countConns() > 0) {
    for (int i = 0; i < MAX_SLOT; i++)
      if (conns[i].used) { btLock(); gap_disconnect(conns[i].h); btUnlock(); }
    pendingBurst = true;
    return;
  }

  uint8_t lamp = st.lampIdx < cfg.nLamps ? cfg.lamps[st.lampIdx] : cfg.lamps[0];
  uint8_t pct = st.level[st.lampIdx];
  memcpy(pkt, cfg.tmpl, 21);
  if (cfg.lampOff  >= 0 && cfg.lampOff  < 21) pkt[cfg.lampOff]  = lamp;
  if (cfg.levelOff >= 0 && cfg.levelOff < 21) pkt[cfg.levelOff] = pctToArc(pct);
  if (cfg.seqOff   >= 0 && cfg.seqOff   < 21) pkt[cfg.seqOff]   = st.seq;

  static uint8_t p[21];
  memcpy(p, pkt, 21);
  withLock([] {
    bd_addr_t rnd;
    for (int i = 0; i < 6; i++) rnd[i] = random(256);
    rnd[5] = (rnd[5] & 0x3F) | 0xC0;  // random static
    gap_advertisements_set_params(cfg.interval * 8 / 5, cfg.interval * 8 / 5, 0x02, 0, (uint8_t*)"\0\0\0\0\0\0", 0x07, 0);
    gap_advertisements_enable(0);
    gap_random_address_set(rnd);
    gap_advertisements_set_data(21, p);
    gap_advertisements_enable(1);
  });
  advMode = ADV_BURST;
  burstUntil = millis() + cfg.burstMs;

  String hex;
  for (int i = 0; i < 21; i++) { char b[4]; snprintf(b, sizeof(b), " %02X", p[i]); hex += b; }
  emitf("TX lamp=0x%02X level=%u%% (arc 0x%02X) seq=%u  pkt:%s\n", lamp, pct,
        pctToArc(pct), st.seq, hex.c_str());

  st.seq++;
  markDirty();
}

// (Re)start the connectable peripheral advertising using the stored identity addr.
static void applyPeripheralAdv() {
  advDirty = false;
  if (scanning || learning || advMode == ADV_BURST) return;  // radio busy; retry later
  btLock();
  gap_advertisements_enable(0);
  if (cfg.btEnabled && countConns() < MAX_SLOT) {
    gap_random_address_set(cfg.btAddr);
    bd_addr_t none = {0};
    gap_advertisements_set_params(0x00A0, 0x00A0, 0x00, 0, none, 0x07, 0);  // ADV_IND ~100ms
    gap_advertisements_set_data(advLen, advData);
    gap_scan_response_set_data(srLen, srData);
    gap_advertisements_enable(1);
    advMode = ADV_PERIPHERAL;
  } else {
    advMode = ADV_OFF;
  }
  btUnlock();
}

// called when a lamp-command burst expires: hand the radio back to the peripheral
static void endBurst() {
  advMode = ADV_OFF;
  emitf("TX idle\n");
  applyPeripheralAdv();
}

static void startScan(int sec) {
  if (sec < 1) sec = 4;
  if (sec > 20) sec = 20;
  nDev = 0;
  withLock([] {
    gap_advertisements_enable(0);
    gap_set_scan_parameters(1 /*active*/, 0x0030, 0x0030);
    gap_start_scan();
  });
  advMode = ADV_OFF;
  scanning = true;
  scanUntil = millis() + (uint32_t)sec * 1000;
  emitf("SCAN start %ds...\n", sec);
}

static const char* flagStr(uint8_t f) {
  static char b[40];
  b[0] = 0;
  if (f & FL_HLV)   strcat(b, "HELVAR ");
  if (f & FL_PROXY) strcat(b, "mesh-proxy ");
  if (f & FL_PROV)  strcat(b, "mesh-prov ");
  if (f & FL_MESH)  strcat(b, "mesh ");
  if (!b[0]) strcat(b, "-");
  return b;
}

static void finishScan() {
  withLock([] { gap_stop_scan(); });
  scanning = false;
  for (int i = 0; i < nDev; i++)             // sort by rssi, strongest first
    for (int j = i + 1; j < nDev; j++)
      if (devs[j].rssi > devs[i].rssi) { Dev t = devs[i]; devs[i] = devs[j]; devs[j] = t; }
  for (int i = 0; i < nDev; i++) {
    Dev& x = devs[i];
    String extra;
    if (x.company) { char b[12]; snprintf(b, sizeof(b), " mfg=%04X", x.company); extra += b; }
    if (x.nsvc) { extra += " uuids="; for (int k = 0; k < x.nsvc; k++) { char b[8]; snprintf(b, sizeof(b), "%04X,", x.svc[k]); extra += b; } }
    if (x.name[0]) { extra += " name=\""; extra += x.name; extra += "\""; }
    emitf("SCAN dev=%02X:%02X:%02X:%02X:%02X:%02X rssi=%d type=%u hits=%u flags=%s%s\n",
          x.addr[0], x.addr[1], x.addr[2], x.addr[3], x.addr[4], x.addr[5],
          x.rssi, x.addrType, x.hits, flagStr(x.flags), extra.c_str());
  }
  emitf("SCAN done %d devices\n", nDev);
  applyPeripheralAdv();
}

static void startLearn(int sec) {
  if (sec < 1) sec = 8;
  if (sec > 30) sec = 30;
  nFound = 0;
  withLock([] {
    gap_advertisements_enable(0);
    gap_set_scan_parameters(0 /*passive*/, 0x0030, 0x0030);
    gap_start_scan();
  });
  advMode = ADV_OFF;
  learning = true;
  learnUntil = millis() + (uint32_t)sec * 1000;
  emitf("LEARN start %ds - change brightness per lamp in the app...\n", sec);
}

static void finishLearn() {
  withLock([] { gap_stop_scan(); });
  learning = false;
  for (int i = 0; i < nFound; i++) {
    Found& f = found[i];
    emitf("LEARN lamp=0x%02X net=%02X%02X%02X%02X level=0x%02X seq=%u rssi=%d hits=%u\n",
          f.lamp, f.net[0], f.net[1], f.net[2], f.net[3], f.level, f.seq, f.rssi, f.hits);
  }
  emitf("LEARN done %d lamps\n", nFound);
  applyPeripheralAdv();
}

// ------------------------------- actions -------------------------------
static void setLevel(int pct) {
  pct = constrain(pct, 0, 100);
  st.level[st.lampIdx] = pct;
  if (pct) st.lastNonZero[st.lampIdx] = pct;
  sendCurrent();
}
static void nudge(int deltaSteps) {
  setLevel(st.level[st.lampIdx] + deltaSteps * cfg.step);
}
static void toggle() {
  setLevel(st.level[st.lampIdx] ? 0 : st.lastNonZero[st.lampIdx]);
}
static void nextLamp() {
  st.lampIdx = (st.lampIdx + 1) % (cfg.nLamps ? cfg.nLamps : 1);
  emitf("selected lamp #%u = 0x%02X\n", st.lampIdx, cfg.lamps[st.lampIdx]);
  sendCurrent();
}

// ------------------------------- encoder -------------------------------
static volatile int8_t encDelta = 0;
static uint8_t encPrev = 0;
static const int8_t ENC_LUT[16] = {0, -1, 1, 0, 1, 0, 0, -1, -1, 0, 0, 1, 0, 1, -1, 0};
static int8_t encAccum = 0;

static void encoderPoll() {
  uint8_t s = (digitalRead(PIN_A) << 1) | digitalRead(PIN_B);
  if (s == encPrev) return;
  encAccum += ENC_LUT[(encPrev << 2) | s];
  encPrev = s;
  if (encAccum >= 4) { encDelta += cfg.dir; encAccum = 0; }
  else if (encAccum <= -4) { encDelta -= cfg.dir; encAccum = 0; }
}

// ------------------------------ commands -------------------------------
static void printConfig() {
  String t; for (int i = 0; i < 21; i++) { char b[4]; snprintf(b, sizeof(b), " %02X", cfg.tmpl[i]); t += b; }
  emitf("template:%s\n", t.c_str());
  String lp; for (int i = 0; i < cfg.nLamps; i++) { char b[6]; snprintf(b, sizeof(b), " %02X", cfg.lamps[i]); lp += b; }
  emitf("lamps:%s  (selected #%u = 0x%02X)\n", lp.c_str(), st.lampIdx, cfg.lamps[st.lampIdx]);
  emitf("offsets: lamp@%d level@%d seq@%d | step=%u%% dir=%d curve=%s\n", cfg.lampOff,
        cfg.levelOff, cfg.seqOff, cfg.step, cfg.dir, cfg.dali ? "dali" : "lin");
  emitf("burst=%ums interval=%ums  seq now=%u\n", cfg.burstMs, cfg.interval, st.seq);
  String lv; for (int i = 0; i < cfg.nLamps; i++) { char b[16]; snprintf(b, sizeof(b), " [%02X]=%u%%", cfg.lamps[i], st.level[i]); lv += b; }
  emitf("levels:%s\n", lv.c_str());
  emitf("name:\"%s\" bt:%s idle=%ums pin:%s addr=%02X:%02X:%02X:%02X:%02X:%02X conns=%d/%d\n",
        cfg.name, cfg.btEnabled ? "on" : "off", cfg.btIdleMs, strlen(cfg.pin) ? "set" : "none",
        cfg.btAddr[0], cfg.btAddr[1], cfg.btAddr[2], cfg.btAddr[3], cfg.btAddr[4], cfg.btAddr[5],
        countConns(), MAX_SLOT);
}

static void printHelp() {
  Serial.println(
      "commands:\n"
      "  help | cfg                   this text / show config\n"
      "  set <pct>                    set selected lamp level 0..100\n"
      "  lamp <idx>                   select lamp by index\n"
      "  lamps <hex...>               list of lamp address bytes, e.g. lamps 7B 7C\n"
      "  tmpl <21 hex bytes>          raw packet template\n"
      "  byte <idx> <hex>             patch one template byte\n"
      "  off lamp|level|seq <idx>     field offsets inside the packet\n"
      "  step <pct> | dir 1|-1        encoder step / direction\n"
      "  curve lin|dali               % -> level mapping\n"
      "  burst <ms> | interval <ms>   advertising timing\n"
      "  seq <n>                      set the sequence counter\n"
      "  scan [sec]                   list nearby BLE devices (mesh/Helvar flagged)\n"
      "  listen [sec]                 catch lamp ids: wiggle brightness in the app\n"
      "  name <text>                  BLE device name          (USB only)\n"
      "  pin <0-8 chars>              BLE command PIN           (USB only)\n"
      "  bt on|off                    BLE peripheral on/off     (USB only)\n"
      "  btidle <ms>                  drop idle BT link after   (USB only)\n"
      "  save | defaults              store config / wipe and reboot");
}

static int hexByte(const String& s) { return (int)strtoul(s.c_str(), nullptr, 16); }

// fromBt=true means the command arrived over a BLE link: device-identity and
// security settings (name/pin/bt/btidle/defaults) are refused there.
static void handleCommand(String line, bool fromBt = false, int conn = -1) {
  (void)conn;
  line.trim();
  if (!line.length()) return;
  int sp = line.indexOf(' ');
  String cmd = (sp < 0 ? line : line.substring(0, sp));
  String arg = (sp < 0 ? "" : line.substring(sp + 1));
  arg.trim();
  cmd.toLowerCase();

  if (fromBt && (cmd == "name" || cmd == "pin" || cmd == "bt" || cmd == "btidle" || cmd == "defaults")) {
    emitf("err: '%s' requires USB\n", cmd.c_str());
    return;
  }

  if (cmd == "help" || cmd == "?") printHelp();
  else if (cmd == "cfg") printConfig();
  else if (cmd == "set") setLevel(arg.toInt());
  else if (cmd == "lamp") { st.lampIdx = constrain(arg.toInt(), 0, cfg.nLamps - 1); sendCurrent(); }
  else if (cmd == "lamps") {
    uint8_t n = 0;
    int i = 0;
    while (n < 8 && i < (int)arg.length()) {
      while (i < (int)arg.length() && arg[i] == ' ') i++;
      if (i >= (int)arg.length()) break;
      cfg.lamps[n++] = hexByte(arg.substring(i, i + 2));
      i += 2;
    }
    if (n) { cfg.nLamps = n; st.lampIdx = 0; }
    printConfig();
  } else if (cmd == "tmpl") {
    int i = 0, n = 0;
    while (n < 21 && i < (int)arg.length()) {
      while (i < (int)arg.length() && arg[i] == ' ') i++;
      if (i + 1 >= (int)arg.length()) break;
      cfg.tmpl[n++] = hexByte(arg.substring(i, i + 2));
      i += 2;
    }
    emitf("template: %d bytes set\n", n);
    printConfig();
  } else if (cmd == "byte") {
    int idx = arg.toInt();
    int sp2 = arg.indexOf(' ');
    if (idx >= 0 && idx < 21 && sp2 > 0) cfg.tmpl[idx] = hexByte(arg.substring(sp2 + 1));
    printConfig();
  } else if (cmd == "off") {
    int sp2 = arg.indexOf(' ');
    String what = arg.substring(0, sp2 < 0 ? arg.length() : sp2);
    int v = sp2 < 0 ? -1 : arg.substring(sp2 + 1).toInt();
    if (what == "lamp") cfg.lampOff = v;
    else if (what == "level") cfg.levelOff = v;
    else if (what == "seq") cfg.seqOff = v;
    printConfig();
  } else if (cmd == "step") { cfg.step = constrain(arg.toInt(), 1, 100); printConfig(); }
  else if (cmd == "dir") { cfg.dir = arg.toInt() < 0 ? -1 : 1; printConfig(); }
  else if (cmd == "curve") { cfg.dali = (arg == "dali"); printConfig(); }
  else if (cmd == "burst") { cfg.burstMs = constrain(arg.toInt(), 100, 10000); printConfig(); }
  else if (cmd == "interval") { cfg.interval = constrain(arg.toInt(), 20, 1000); printConfig(); }
  else if (cmd == "seq") { st.seq = arg.toInt(); markDirty(); printConfig(); }
  else if (cmd == "scan") { startScan(arg.toInt()); }
  else if (cmd == "listen" || cmd == "learn") { startLearn(arg.toInt()); }
  else if (cmd == "name") {
    arg.toCharArray(cfg.name, sizeof(cfg.name));
    buildAdvData();
    advDirty = true;
    emitf("name set: \"%s\"\n", cfg.name);
  } else if (cmd == "pin") {
    if (arg.length() > 8) arg = arg.substring(0, 8);
    arg.toCharArray(cfg.pin, sizeof(cfg.pin));
    for (int i = 0; i < MAX_SLOT; i++) conns[i].authd = false;  // re-auth needed
    buildAdvData(); advDirty = true;  // refresh the advertised "PIN required" flag
    emitf("pin set (%d chars)\n", (int)strlen(cfg.pin));
  } else if (cmd == "bt") {
    cfg.btEnabled = (arg == "on" || arg == "1");
    if (!cfg.btEnabled) for (int i = 0; i < MAX_SLOT; i++) if (conns[i].used) { btLock(); gap_disconnect(conns[i].h); btUnlock(); }
    advDirty = true;
    emitf("bt %s\n", cfg.btEnabled ? "on" : "off");
  } else if (cmd == "btidle") {
    cfg.btIdleMs = constrain(arg.toInt(), 3000, 600000);
    emitf("btidle=%ums\n", cfg.btIdleMs);
  } else if (cmd == "save") { saveBlob(CFG_PATH, cfg); saveBlob(ST_PATH, st); emitf("saved\n"); }
  else if (cmd == "defaults") {
    LittleFS.remove(CFG_PATH); LittleFS.remove(ST_PATH);
    Serial.println("wiped, rebooting..."); Serial.flush(); delay(200); rp2040.reboot();
  } else emitf("unknown command, type 'help'\n");
}

// ----------------------- BT maintenance (loop ctx) ----------------------
static void btService() {
  // execute queued commands that arrived over BLE, line by line
  for (int i = 0; i < MAX_SLOT; i++) {
    Conn& c = conns[i];
    static String cmdline[MAX_SLOT];
    while (c.ih != c.it) {
      char ch = (char)c.ib[c.ih % IN_RING]; c.ih++;
      if (ch == '\r') continue;
      if (ch == '\n') { handleCommand(cmdline[i], true, i); cmdline[i] = ""; }
      else if (cmdline[i].length() < 160) cmdline[i] += ch;
    }
  }
  // drop idle links so other PCs can take the slot
  uint32_t now = millis();
  for (int i = 0; i < MAX_SLOT; i++) {
    Conn& c = conns[i];
    if (!c.used) continue;
    // Authenticated links get a generous idle window (>= 2 min) so a normal
    // pause between slider moves never drops the link; unauthenticated ones are
    // dropped quickly. The configured value can raise the window but not take it
    // below 2 min.
    uint32_t authLimit = cfg.btIdleMs < 120000 ? 120000 : cfg.btIdleMs;
    uint32_t limit = c.authd ? authLimit : 10000;
    if (now - c.lastMs > limit) { btLock(); gap_disconnect(c.h); btUnlock(); }
  }
  btPump();
}

// --------------------------------- main --------------------------------
void setup() {
  Serial.begin(115200);
  uint32_t t0 = millis();
  while (!Serial && millis() - t0 < 3000) delay(10);

  pinMode(PIN_A, INPUT_PULLUP);
  pinMode(PIN_B, INPUT_PULLUP);
  pinMode(PIN_SW, INPUT_PULLUP);
  encPrev = (digitalRead(PIN_A) << 1) | digitalRead(PIN_B);
  randomSeed(micros());

  Serial.println("\n=== Helvar BLE desk controller ===");
  if (LittleFS.begin()) {
    if (loadBlob(CFG_PATH, cfg, cfg.magic)) Serial.println("cfg: loaded from flash");
    if (loadBlob(ST_PATH, st, st.magic)) Serial.printf("state: loaded, seq=%u\n", st.seq);
  } else Serial.println("cfg: LittleFS mount failed, using defaults");

  // generate a stable static-random BT identity address if we don't have one
  bool zero = true; for (int i = 0; i < 6; i++) if (cfg.btAddr[i]) zero = false;
  if (zero) { for (int i = 0; i < 6; i++) cfg.btAddr[i] = random(256); cfg.btAddr[5] = (cfg.btAddr[5] & 0x3F) | 0xC0; }

  buildAdvData();
  printConfig();
  printHelp();

  // Build the GATT database before att_server_init.
  att_db_util_init();
  att_db_util_add_service_uuid16(0x1800);  // GAP
  hNameVal = att_db_util_add_characteristic_uuid16(
      0x2A00, ATT_PROPERTY_READ | ATT_PROPERTY_DYNAMIC, ATT_SECURITY_NONE, ATT_SECURITY_NONE, NULL, 0);
  att_db_util_add_service_uuid128((uint8_t*)UUID_SVC);
  hPinVal = att_db_util_add_characteristic_uuid128(
      (uint8_t*)UUID_PIN, ATT_PROPERTY_WRITE | ATT_PROPERTY_WRITE_WITHOUT_RESPONSE | ATT_PROPERTY_DYNAMIC,
      ATT_SECURITY_NONE, ATT_SECURITY_NONE, NULL, 0);
  hCmdVal = att_db_util_add_characteristic_uuid128(
      (uint8_t*)UUID_CMD, ATT_PROPERTY_WRITE | ATT_PROPERTY_WRITE_WITHOUT_RESPONSE | ATT_PROPERTY_DYNAMIC,
      ATT_SECURITY_NONE, ATT_SECURITY_NONE, NULL, 0);
  hEvtVal = att_db_util_add_characteristic_uuid128(
      (uint8_t*)UUID_EVT, ATT_PROPERTY_READ | ATT_PROPERTY_NOTIFY | ATT_PROPERTY_DYNAMIC,
      ATT_SECURITY_NONE, ATT_SECURITY_NONE, NULL, 0);
  hEvtCcc = hEvtVal + 1;  // att_db_util appends the CCC descriptor right after

  withLock([] {
    hciCbReg.callback = &packetHandler;
    hci_add_event_handler(&hciCbReg);
    l2cap_init();
    sm_init();
    sm_set_io_capabilities(IO_CAPABILITY_NO_INPUT_NO_OUTPUT);
    sm_set_authentication_requirements(0);  // no bonding: we gate with an app PIN
    att_server_init(att_db_util_get_address(), attReadCb, attWriteCb);
    att_server_register_packet_handler(attPacketHandler);
    hci_power_control(HCI_POWER_ON);
  });
  Serial.println("BT: powering on...");
}

void loop() {
  static bool announced = false;
  if (btReady && !announced) {
    announced = true;
    advDirty = true;
    Serial.println("BT: ready. Turn the encoder, type 'set <pct>', or connect over BLE.");
  }

  // during scan/listen the radio is receiving: finish on timeout, skip TX/encoder.
  if (scanning) {
    if ((int32_t)(millis() - scanUntil) >= 0) finishScan();
  } else if (learning) {
    if ((int32_t)(millis() - learnUntil) >= 0) finishLearn();
  } else {
    encoderPoll();
    if (encDelta && btReady) {
      noInterrupts();
      int d = encDelta;
      encDelta = 0;
      interrupts();
      nudge(d);
    }

    // button: short = toggle, long (>800ms) = next lamp
    static bool lastSw = HIGH;
    static uint32_t downAt = 0;
    static bool longDone = false;
    bool sw = digitalRead(PIN_SW);
    if (sw == LOW && lastSw == HIGH) { downAt = millis(); longDone = false; }
    if (sw == LOW && !longDone && millis() - downAt > 800) { longDone = true; if (btReady) nextLamp(); }
    if (sw == HIGH && lastSw == LOW) {
      if (!longDone && millis() - downAt > 30 && btReady) toggle();
    }
    lastSw = sw;

    // end the advert burst when it expires, handing the radio back to peripheral adv
    if (advMode == ADV_BURST && (int32_t)(millis() - burstUntil) >= 0) endBurst();

    // fire a deferred re-advertise once the new central's setup window has passed
    if (reAdvAt && (int32_t)(millis() - reAdvAt) >= 0) { reAdvAt = 0; advDirty = true; }

    // (re)apply connectable advertising if something changed it
    if (btReady && advDirty) applyPeripheralAdv();

    // once the deferred link has actually dropped, broadcast the pending burst
    if (pendingBurst && btReady && countConns() == 0) { pendingBurst = false; sendCurrent(); }
  }

  if (btReady) btService();

  // debounced flash write for seq/levels
  if (stateDirtyAt && millis() - stateDirtyAt > SAVE_DEBOUNCE_MS) {
    stateDirtyAt = 0;
    saveBlob(ST_PATH, st);
    Serial.println("state: autosaved to flash");
  }

  // serial commands
  static String sline;
  while (Serial.available()) {
    char c = Serial.read();
    if (c == '\r') continue;
    if (c == '\n') { handleCommand(sline, false, -1); sline = ""; }
    else if (sline.length() < 160) sline += c;
  }
}
