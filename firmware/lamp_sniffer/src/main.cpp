// =====================================================================
//  Helvar BLE "fake lamp" / sniffer — Raspberry Pi Pico W (arduino-pico)
//
//  Passively scans BLE legacy advertising, filters packets that look like
//  they come from the Helvar app (target MAC and/or Service UUID 0x1234),
//  prints them with a byte-by-byte diff against the previous packet from
//  the same sender, and "acts as a lamp": decodes brightness/seq at
//  configurable offsets and drives the LED.
//
//  Serial: 115200, line-based commands, type `help`.
// =====================================================================
#include <Arduino.h>
#include <btstack.h>
#include <pico/cyw43_arch.h>
#include <LittleFS.h>

// ----------------------------- pins ----------------------------------
static const int PIN_EXT_LED = 2;   // optional: LED + 330R -> GND, PWM-dimmed
static const int PIN_BTN     = 16;  // encoder SW (active low) -> prints MARK

// ----------------------------- config --------------------------------
enum FilterMode : uint8_t { F_MAC, F_UUID, F_ANY, F_ALL };
static const char* MODE_NAMES[] = {"mac", "uuid", "any", "all"};

struct Config {
  // Defaults come from btsnoop analysis (tools/btsnoop_adv.py):
  //   0D FF 00 00 | 1A DF 70 00 | 7C | B9 | 00 00 00 | 13 | 02 0A 01 | 03 03 34 12
  //   mfg hdr      network id?   lamp  lvl  colour     seq  txpower    UUID16 0x1234
  // Home capture with two lamps: [8] = 7B / 7C -> per-lamp address; [4..7] shared.
  // Level is a DALI arc level (app max 0xFE). seq is shared by all lamps, restarts at 0.
  // The phone uses a NEW random (RPA) address for every command -> filter by UUID.
  volatile FilterMode mode = F_UUID;
  uint8_t  mac[6] = {0x6c, 0x7a, 0xc1, 0x18, 0xa2, 0xf8};
  volatile int8_t rssiMin = -100;
  int      briOff = 9;                           // -1 = off
  int      seqOff = 13;                          // -1 = off
  int      seqLen = 1;
  bool     seqBE  = false;
  int      opOff  = 8;                           // lamp address byte (-1 = off)
  uint8_t  lampVal = 0x7B;                       // "my" lamp address
  bool     lampFilter = true;                    // fake lamp reacts only to its own address
  int      grpOff = 4, grpLen = 4;               // network/group id bytes (-1 = off)
  uint8_t  grpVal[8] = {0x1A, 0xDF, 0x70, 0x00};
  bool     grpFilter = false;                    // lamp ignores other networks if true
  bool     dali   = true;                        // level curve: DALI arc 0..254 (app max = 0xFE) or linear
  bool     seqStrict = false;                    // false: drop only repeated seq; true: drop older too
  bool     raw    = false;                       // print repeats too
} cfg;

// ------------------- ISR -> loop ring buffer --------------------------
struct Report {
  uint32_t t;
  uint8_t  addr[6];
  uint8_t  addrType;
  uint8_t  evtType;
  int8_t   rssi;
  uint8_t  len;
  uint8_t  data[31];
};
static const uint16_t RB_SIZE = 64;
static Report rb[RB_SIZE];
static volatile uint16_t rbHead = 0, rbTail = 0;
static volatile uint32_t statTotal = 0, statMatched = 0, statDropped = 0;
static volatile bool     btReady = false;

static bool hasUuid1234(const uint8_t* d, uint8_t len) {
  for (uint8_t i = 0; i + 1 < len; i++)
    if (d[i] == 0x34 && d[i + 1] == 0x12) return true;
  return false;
}

static bool matches(const uint8_t* addr, const uint8_t* d, uint8_t len, int8_t rssi) {
  if (rssi < cfg.rssiMin) return false;
  bool macOk = memcmp(addr, cfg.mac, 6) == 0;
  switch (cfg.mode) {
    case F_MAC:  return macOk;
    case F_UUID: return hasUuid1234(d, len);
    case F_ANY:  return macOk || hasUuid1234(d, len);
    default:     return true;
  }
}

static btstack_packet_callback_registration_t hciCbReg;

static void packetHandler(uint8_t type, uint16_t, uint8_t* packet, uint16_t) {
  if (type != HCI_EVENT_PACKET) return;
  switch (hci_event_packet_get_type(packet)) {
    case BTSTACK_EVENT_STATE:
      if (btstack_event_state_get_state(packet) == HCI_STATE_WORKING) {
        gap_set_scan_parameters(0 /*passive*/, 0x0030 /*30ms*/, 0x0030);
        gap_start_scan();
        btReady = true;
      }
      break;
    case GAP_EVENT_ADVERTISING_REPORT: {
      statTotal++;
      bd_addr_t a;
      gap_event_advertising_report_get_address(packet, a);
      uint8_t len = gap_event_advertising_report_get_data_length(packet);
      const uint8_t* d = gap_event_advertising_report_get_data(packet);
      int8_t rssi = (int8_t)gap_event_advertising_report_get_rssi(packet);
      if (len > 31) len = 31;
      if (!matches(a, d, len, rssi)) return;
      statMatched++;
      uint16_t next = (rbHead + 1) % RB_SIZE;
      if (next == rbTail) { statDropped++; return; }
      Report& r = rb[rbHead];
      r.t = millis();
      memcpy(r.addr, a, 6);
      r.addrType = gap_event_advertising_report_get_address_type(packet);
      r.evtType  = gap_event_advertising_report_get_advertising_event_type(packet);
      r.rssi = rssi;
      r.len = len;
      memcpy(r.data, d, len);
      __dmb();
      rbHead = next;
      break;
    }
    default: break;
  }
}

// --------------------------- per-sender state -------------------------
struct Source {
  bool     used = false;
  uint8_t  addr[6];
  uint8_t  last[31];
  uint8_t  lastLen = 0;
  uint32_t repeats = 0, count = 0, firstT = 0, lastT = 0, changeT = 0;
};
static const int MAX_SRC = 16;
static Source srcs[MAX_SRC];

static Source& getSource(const uint8_t* addr, uint32_t t, bool& isNew) {
  int lru = 0;
  for (int i = 0; i < MAX_SRC; i++) {
    if (srcs[i].used && memcmp(srcs[i].addr, addr, 6) == 0) { isNew = false; return srcs[i]; }
    if (!srcs[i].used) { lru = i; break; }
    if (srcs[i].lastT < srcs[lru].lastT) lru = i;
  }
  isNew = true;
  Source& s = srcs[lru];
  s = Source();
  s.used = true;
  memcpy(s.addr, addr, 6);
  s.firstT = t;
  return s;
}

// ------------------------------ lamp ----------------------------------
struct Lamp {
  uint8_t  brightness = 0;   // 0..255
  uint8_t  lastNonZero = 255;
  bool     haveSeq = false;
  uint32_t seq = 0;
  uint32_t cmds = 0;
} lamp;
static Report lastLampPkt;
static bool haveLastLampPkt = false;

static void lampOutput() {
  digitalWrite(LED_BUILTIN, lamp.brightness ? HIGH : LOW);  // on-board: on/off only
  analogWrite(PIN_EXT_LED, lamp.brightness);                 // external: real dimming
}

// ----------------------------- printing -------------------------------
static const char* addrKind(uint8_t addrType, const uint8_t* a) {
  if (addrType == 0) return "public";
  switch (a[0] >> 6) {
    case 0b11: return "rand-static";
    case 0b01: return "rand-RPA(rotates!)";
    case 0b00: return "rand-NRPA";
    default:   return "rand-?";
  }
}

static const char* evtName(uint8_t t) {
  switch (t) {
    case 0: return "ADV_IND";
    case 1: return "ADV_DIRECT_IND";
    case 2: return "ADV_SCAN_IND";
    case 3: return "ADV_NONCONN_IND";
    case 4: return "SCAN_RSP";
    default: return "EVT?";
  }
}

static const char* adTypeName(uint8_t t) {
  switch (t) {
    case 0x01: return "Flags";
    case 0x02: return "UUID16(part)";
    case 0x03: return "UUID16(full)";
    case 0x08: return "Name(short)";
    case 0x09: return "Name";
    case 0x0A: return "TxPower";
    case 0x16: return "SvcData16";
    case 0xFF: return "MfgData";
    default:   return "?";
  }
}

static void printAdStructures(const uint8_t* d, uint8_t len) {
  Serial.print("  AD  : ");
  uint8_t i = 0;
  while (i < len) {
    uint8_t l = d[i];
    if (l == 0) { Serial.print("[pad]"); break; }
    if (i + 1 + l > len) { Serial.printf("<malformed at %u: len=%u>", i, l); break; }
    Serial.printf("[@%u %s 0x%02X:", i, adTypeName(d[i + 1]), d[i + 1]);
    for (uint8_t k = 2; k <= l; k++) Serial.printf(" %02X", d[i + k]);
    Serial.print("] ");
    i += 1 + l;
  }
  Serial.println();
}

static void printBar(uint8_t v) {
  int n = (v * 20 + 127) / 255;
  Serial.print('[');
  for (int i = 0; i < 20; i++) Serial.print(i < n ? '#' : '.');
  Serial.print(']');
}

static uint32_t readSeq(const uint8_t* d) {
  uint32_t v = 0;
  for (int i = 0; i < cfg.seqLen; i++) {
    uint8_t b = d[cfg.seqOff + i];
    if (cfg.seqBE) v = (v << 8) | b;
    else v |= (uint32_t)b << (8 * i);
  }
  return v;
}

// DALI logarithmic dimming curve (IEC 62386): arc 1..254 -> 0.1%..100%, 0 = off.
static float daliPercent(uint8_t arc) {
  if (arc == 0) return 0;
  if (arc > 254) arc = 254;
  return powf(10.0f, (arc - 1) * 3.0f / 253.0f - 1.0f);
}

static void lampHandle(const Report& r) {
  // The lamp listens to packets with UUID 0x1234 (or the explicitly set MAC).
  bool forUs = hasUuid1234(r.data, r.len) || memcmp(r.addr, cfg.mac, 6) == 0;
  if (!forUs) return;
  lastLampPkt = r;
  haveLastLampPkt = true;

  // Decode fields at configured offsets (all assumptions, all adjustable).
  bool netOk = true, lampOk = true;
  Serial.print("  HLV :");
  if (cfg.grpOff >= 0 && cfg.grpOff + cfg.grpLen <= r.len) {
    Serial.print(" net=");
    for (int i = 0; i < cfg.grpLen; i++) {
      Serial.printf("%02X", r.data[cfg.grpOff + i]);
      netOk &= r.data[cfg.grpOff + i] == cfg.grpVal[i];
    }
    Serial.print(netOk ? "(mine)" : "(other)");
  }
  if (cfg.opOff >= 0 && cfg.opOff < r.len) {
    uint8_t a = r.data[cfg.opOff];
    lampOk = a == cfg.lampVal;
    Serial.printf(" lamp=0x%02X%s", a, lampOk ? "(ME)" : "(other lamp)");
  }
  if (cfg.briOff >= 0 && cfg.briOff < r.len) Serial.printf(" level=0x%02X", r.data[cfg.briOff]);
  if (cfg.seqOff >= 0 && cfg.seqOff < r.len) Serial.printf(" seq=0x%02X", r.data[cfg.seqOff]);
  Serial.println();
  if (cfg.grpFilter && !netOk) { Serial.println("  LAMP: other network -> IGNORED"); return; }
  if (cfg.lampFilter && !lampOk) { Serial.println("  LAMP: addressed to another lamp -> IGNORED"); return; }

  if (cfg.seqOff >= 0 && cfg.seqOff + cfg.seqLen <= r.len) {
    uint32_t s = readSeq(r.data);
    // serial-number arithmetic: counter wraps (1 byte -> after 0xFF comes 0x00)
    uint32_t mask = cfg.seqLen >= 4 ? 0xFFFFFFFFu : ((1u << (8 * cfg.seqLen)) - 1);
    uint32_t delta = (s - lamp.seq) & mask;
    // dedupe (default): only drop repeats of the same seq (one command = many identical adverts).
    // strict: also drop older seq. The app restarts seq at 0 every session, so strict is unlikely.
    bool reject = lamp.haveSeq && (delta == 0 || (cfg.seqStrict && delta > mask / 2));
    if (reject) {
      Serial.printf("  LAMP: seq %lu, last %lu -> IGNORED (replay/old)\n",
                    (unsigned long)s, (unsigned long)lamp.seq);
      return;
    }
    Serial.printf("  LAMP: seq %lu", (unsigned long)s);
    if (lamp.haveSeq) Serial.printf(" (+%lu)", (unsigned long)delta);
    Serial.println();
    lamp.seq = s;
    lamp.haveSeq = true;
  }

  if (cfg.briOff >= 0 && cfg.briOff < r.len) {
    uint8_t b = r.data[cfg.briOff];
    float lin = b * 100.0f / 255.0f;
    float dal = daliPercent(b);
    float pct = cfg.dali ? dal : lin;
    lamp.brightness = (uint8_t)(pct * 2.55f + 0.5f);
    if (lamp.brightness) lamp.lastNonZero = lamp.brightness;
    lamp.cmds++;
    lampOutput();
    // printf here has no %f support -> print tenths as integers
    auto t10 = [](float v) { return (int)(v * 10.0f + 0.5f); };
    Serial.printf("  LAMP: %s ", b ? "ON " : "OFF");
    printBar(lamp.brightness);
    Serial.printf(" %3d.%d%% [%s] (raw 0x%02X=%u @%d; lin %d.%d%% / dali %d.%d%%)  cmd #%lu\n",
                  t10(pct) / 10, t10(pct) % 10, cfg.dali ? "dali" : "lin", b, b, cfg.briOff,
                  t10(lin) / 10, t10(lin) % 10, t10(dal) / 10, t10(dal) % 10,
                  (unsigned long)lamp.cmds);
  }
}

static void handleReport(const Report& r) {
  // The Helvar app uses a new random address for every command, so diffing per MAC is useless.
  // All UUID-0x1234 packets go into one pseudo-sender "HLV stream" and are diffed against each other.
  static const uint8_t HLV_STREAM[6] = {0x48, 0x4C, 0x56, 0x00, 0x00, 0x00};
  bool helvar = hasUuid1234(r.data, r.len);
  bool isNew;
  Source& s = getSource(helvar ? HLV_STREAM : r.addr, r.t, isNew);
  s.count++;
  bool same = !isNew && s.lastLen == r.len && memcmp(s.last, r.data, r.len) == 0;
  s.lastT = r.t;
  if (same && !cfg.raw) { s.repeats++; return; }

  if (s.repeats) {
    Serial.printf("  ... previous payload repeated %lu more times over %lu ms\n",
                  (unsigned long)s.repeats, (unsigned long)(r.t - s.changeT));
  }

  Serial.println();
  Serial.printf("[%8lu.%03lu] %02X:%02X:%02X:%02X:%02X:%02X %-18s %-15s rssi %4d  len %2u  #%lu%s\n",
                (unsigned long)(r.t / 1000), (unsigned long)(r.t % 1000),
                r.addr[0], r.addr[1], r.addr[2], r.addr[3], r.addr[4], r.addr[5],
                addrKind(r.addrType, r.addr), evtName(r.evtType), r.rssi, r.len,
                (unsigned long)s.count,
                helvar ? (isNew ? "  [HLV stream, first]" : "  [HLV stream]")
                       : (isNew ? "  (NEW SENDER)" : ""));

  Serial.print("  idx :");
  for (uint8_t i = 0; i < r.len; i++) Serial.printf(" %2u", i);
  Serial.println();
  Serial.print("  hex :");
  for (uint8_t i = 0; i < r.len; i++) Serial.printf(" %02X", r.data[i]);
  Serial.println();

  if (!isNew) {
    Serial.print("  diff:");
    bool any = false;
    for (uint8_t i = 0; i < r.len; i++) {
      bool ch = i >= s.lastLen || s.last[i] != r.data[i];
      any |= ch;
      Serial.print(ch ? " ^^" : "   ");
    }
    if (r.len != s.lastLen) Serial.printf("  (len %u -> %u)", s.lastLen, r.len);
    Serial.println(any ? "" : "  (identical)");
    if (any) {
      Serial.print("  chg :");
      for (uint8_t i = 0; i < r.len && i < s.lastLen; i++)
        if (s.last[i] != r.data[i])
          Serial.printf(" [%u] %02X->%02X (%+d)", i, s.last[i], r.data[i], (int)r.data[i] - (int)s.last[i]);
      Serial.println();
    }
  }
  printAdStructures(r.data, r.len);

  memcpy(s.last, r.data, r.len);
  s.lastLen = r.len;
  s.repeats = 0;
  s.changeT = r.t;

  lampHandle(r);
}

// ------------------------------ commands ------------------------------
static void printConfig() {
  Serial.printf("config: mode=%s mac=%02X:%02X:%02X:%02X:%02X:%02X rssi>=%d raw=%s\n",
                MODE_NAMES[cfg.mode], cfg.mac[0], cfg.mac[1], cfg.mac[2], cfg.mac[3], cfg.mac[4],
                cfg.mac[5], cfg.rssiMin, cfg.raw ? "on" : "off");
  Serial.printf("        bri@%d curve=%s seq@%d/%d%s(%s) lamp@%d=%02X filter=%s net@%d/%d=", cfg.briOff,
                cfg.dali ? "dali" : "lin", cfg.seqOff, cfg.seqLen, cfg.seqBE ? "BE" : "LE",
                cfg.seqStrict ? "strict" : "dedupe", cfg.opOff, cfg.lampVal,
                cfg.lampFilter ? "on" : "off", cfg.grpOff, cfg.grpLen);
  for (int i = 0; i < cfg.grpLen; i++) Serial.printf("%02X", cfg.grpVal[i]);
  Serial.printf(" filter=%s\n", cfg.grpFilter ? "on" : "off");
}

// ------------------------- persistent config --------------------------
struct SavedCfg {
  uint32_t magic;
  uint8_t mode, mac[6];
  int8_t rssiMin;
  int16_t briOff, seqOff;
  uint8_t seqLen, seqBE, raw;
  int16_t opOff, grpOff;
  uint8_t grpLen, grpVal[8], grpFilter, dali, seqStrict, lampVal, lampFilter;
};
static const uint32_t CFG_MAGIC = 0x484C5635;  // "HLV5" (bump when layout/defaults change)
static const char* CFG_PATH = "/sniffer_cfg.bin";

static void saveConfig() {
  SavedCfg s{CFG_MAGIC, (uint8_t)cfg.mode, {}, cfg.rssiMin, (int16_t)cfg.briOff,
             (int16_t)cfg.seqOff, (uint8_t)cfg.seqLen, cfg.seqBE, cfg.raw,
             (int16_t)cfg.opOff, (int16_t)cfg.grpOff, (uint8_t)cfg.grpLen, {}, cfg.grpFilter,
             cfg.dali, cfg.seqStrict, cfg.lampVal, cfg.lampFilter};
  memcpy(s.mac, cfg.mac, 6);
  memcpy(s.grpVal, cfg.grpVal, 8);
  File f = LittleFS.open(CFG_PATH, "w");
  if (!f) { Serial.println("save: FAILED to open file"); return; }
  f.write((const uint8_t*)&s, sizeof(s));
  f.close();
  Serial.println("save: config stored in flash");
}

static void loadConfig() {
  File f = LittleFS.open(CFG_PATH, "r");
  if (!f) { Serial.println("cfg: no saved config, using defaults"); return; }
  SavedCfg s;
  size_t n = f.read((uint8_t*)&s, sizeof(s));
  f.close();
  if (n != sizeof(s) || s.magic != CFG_MAGIC) { Serial.println("cfg: saved config invalid, using defaults"); return; }
  cfg.mode = (FilterMode)(s.mode & 3);
  memcpy(cfg.mac, s.mac, 6);
  cfg.rssiMin = s.rssiMin;
  cfg.briOff = s.briOff;
  cfg.seqOff = s.seqOff;
  cfg.seqLen = s.seqLen;
  cfg.seqBE = s.seqBE;
  cfg.raw = s.raw;
  cfg.opOff = s.opOff;
  cfg.grpOff = s.grpOff;
  cfg.grpLen = s.grpLen > 8 ? 8 : s.grpLen;
  memcpy(cfg.grpVal, s.grpVal, 8);
  cfg.grpFilter = s.grpFilter;
  cfg.dali = s.dali;
  cfg.seqStrict = s.seqStrict;
  cfg.lampVal = s.lampVal;
  cfg.lampFilter = s.lampFilter;
  Serial.println("cfg: loaded from flash");
}

static void printHelp() {
  Serial.println(
      "commands:\n"
      "  help                     this text\n"
      "  cfg                      show config\n"
      "  mode mac|uuid|any|all    filter: target MAC / UUID 0x1234 / either / everything\n"
      "  mac 6c:7a:c1:18:a2:f8    target MAC\n"
      "  rssi -70                 ignore weaker packets (useful with 'mode all')\n"
      "  bri <off>                brightness byte offset (-1 = off)\n"
      "  seq <off> [1|2|4] [le|be] seq counter offset/len (-1 = off)\n"
      "  seq mode dedupe|strict   drop only repeated seq / also drop older seq\n"
      "  curve lin|dali           level -> %: linear 0..255 or DALI log 0..254\n"
      "  lamp <off> [hex]         lamp address byte + my address, e.g. lamp 8 7C\n"
      "  lamp filter on|off       react only to my lamp address\n"
      "  group <off> <len> [hex]  network id bytes, e.g. group 4 4 1ADF7000\n"
      "  group filter on|off      react only to my network id\n"
      "  learn                    take network + lamp address from the last packet\n"
      "  raw on|off               also print identical repeats\n"
      "  stats                    counters + list of senders\n"
      "  mark [text]              print a separator (encoder button does the same)\n"
      "  reset                    forget senders and lamp seq\n"
      "  save                     store current config in flash (survives reboot)\n"
      "  defaults                 delete saved config and reboot");
}

static void printStats() {
  Serial.printf("stats: total=%lu matched=%lu dropped=%lu lamp: bri=%u seq=%lu cmds=%lu\n",
                (unsigned long)statTotal, (unsigned long)statMatched, (unsigned long)statDropped,
                lamp.brightness, (unsigned long)lamp.seq, (unsigned long)lamp.cmds);
  for (int i = 0; i < MAX_SRC; i++) {
    if (!srcs[i].used) continue;
    const Source& s = srcs[i];
    Serial.printf("  %02X:%02X:%02X:%02X:%02X:%02X pkts=%lu last=%lus ago\n", s.addr[0], s.addr[1],
                  s.addr[2], s.addr[3], s.addr[4], s.addr[5], (unsigned long)s.count,
                  (unsigned long)((millis() - s.lastT) / 1000));
  }
}

static void mark(const String& text) {
  static int n = 0;
  Serial.printf("\n==================== MARK %d %s ====================\n", ++n, text.c_str());
}

static void handleCommand(String line) {
  line.trim();
  if (!line.length()) return;
  int sp = line.indexOf(' ');
  String cmd = sp < 0 ? line : line.substring(0, sp);
  String arg = sp < 0 ? "" : line.substring(sp + 1);
  arg.trim();
  cmd.toLowerCase();

  if (cmd == "help" || cmd == "?") printHelp();
  else if (cmd == "cfg") printConfig();
  else if (cmd == "mode") {
    for (int i = 0; i < 4; i++)
      if (arg == MODE_NAMES[i]) cfg.mode = (FilterMode)i;
    printConfig();
  } else if (cmd == "mac") {
    unsigned m[6];
    if (sscanf(arg.c_str(), "%x:%x:%x:%x:%x:%x", &m[0], &m[1], &m[2], &m[3], &m[4], &m[5]) == 6) {
      for (int i = 0; i < 6; i++) cfg.mac[i] = (uint8_t)m[i];
    } else Serial.println("bad mac");
    printConfig();
  } else if (cmd == "rssi") {
    cfg.rssiMin = (int8_t)arg.toInt();
    printConfig();
  } else if (cmd == "bri") {
    cfg.briOff = arg.toInt();
    printConfig();
  } else if (cmd == "seq" && arg.startsWith("mode")) {
    cfg.seqStrict = arg.endsWith("strict");
    lamp.haveSeq = false;
    printConfig();
  } else if (cmd == "seq") {
    int off = -1, len = 2;
    char order[4] = "le";
    sscanf(arg.c_str(), "%d %d %3s", &off, &len, order);
    if (len != 1 && len != 2 && len != 4) len = 2;
    cfg.seqOff = off;
    cfg.seqLen = len;
    cfg.seqBE = strcmp(order, "be") == 0;
    lamp.haveSeq = false;
    printConfig();
  } else if (cmd == "curve") {
    cfg.dali = arg == "dali";
    printConfig();
  } else if (cmd == "lamp" || cmd == "op") {
    // lamp <off> [hexaddr] | lamp filter on|off
    if (arg.startsWith("filter")) {
      cfg.lampFilter = arg.endsWith("on");
    } else {
      int off = -1;
      unsigned v = cfg.lampVal;
      int n = sscanf(arg.c_str(), "%d %x", &off, &v);
      if (n >= 1) cfg.opOff = off;
      if (n >= 2) cfg.lampVal = (uint8_t)v;
    }
    printConfig();
  } else if (cmd == "group") {
    if (arg.startsWith("filter")) {
      cfg.grpFilter = arg.endsWith("on");
    } else {
      int off = -1, len = 4;
      char hex[40] = "";
      int n = sscanf(arg.c_str(), "%d %d %39s", &off, &len, hex);
      if (len < 1 || len > 8) len = 4;
      cfg.grpOff = off;
      cfg.grpLen = len;
      if (n == 3) {
        for (int i = 0; i < len && hex[2 * i] && hex[2 * i + 1]; i++) {
          char b[3] = {hex[2 * i], hex[2 * i + 1], 0};
          cfg.grpVal[i] = (uint8_t)strtoul(b, nullptr, 16);
        }
      }
    }
    printConfig();
  } else if (cmd == "learn") {  // take group id from the last packet the lamp accepted
    if (!haveLastLampPkt || cfg.grpOff < 0 || cfg.grpOff + cfg.grpLen > lastLampPkt.len) {
      Serial.println("learn: no suitable packet yet (or group offset is off)");
    } else {
      memcpy(cfg.grpVal, &lastLampPkt.data[cfg.grpOff], cfg.grpLen);
      if (cfg.opOff >= 0 && cfg.opOff < lastLampPkt.len) cfg.lampVal = lastLampPkt.data[cfg.opOff];
      cfg.grpFilter = true;
      cfg.lampFilter = true;
      Serial.println("learn: network + lamp address taken from last packet, filters on ('save' to keep)");
    }
    printConfig();
  } else if (cmd == "raw") {
    cfg.raw = arg == "on";
    printConfig();
  } else if (cmd == "stats") printStats();
  else if (cmd == "mark") mark(arg);
  else if (cmd == "reset") {
    for (auto& s : srcs) s = Source();
    lamp.haveSeq = false;
    Serial.println("reset done");
  } else if (cmd == "save") saveConfig();
  else if (cmd == "defaults") {
    LittleFS.remove(CFG_PATH);
    Serial.println("saved config removed, rebooting...");
    Serial.flush();
    delay(200);
    rp2040.reboot();
  } else Serial.println("unknown command, type 'help'");
}

// ------------------------------- main ---------------------------------
void setup() {
  Serial.begin(115200);
  uint32_t t0 = millis();
  while (!Serial && millis() - t0 < 4000) delay(10);

  pinMode(LED_BUILTIN, OUTPUT);
  pinMode(PIN_EXT_LED, OUTPUT);
  pinMode(PIN_BTN, INPUT_PULLUP);
  analogWriteRange(255);
  analogWriteFreq(1000);
  lampOutput();

  Serial.println("\n=== Helvar BLE fake lamp / sniffer ===");
  if (LittleFS.begin()) loadConfig();
  else Serial.println("cfg: LittleFS mount failed, using defaults");
  printConfig();
  printHelp();

  async_context_t* ctx = cyw43_arch_async_context();
  async_context_acquire_lock_blocking(ctx);
  hciCbReg.callback = &packetHandler;
  hci_add_event_handler(&hciCbReg);
  hci_power_control(HCI_POWER_ON);
  async_context_release_lock(ctx);
  Serial.println("BT: powering on...");
}

void loop() {
  static bool announced = false;
  if (btReady && !announced) {
    announced = true;
    Serial.println("BT: ready, passive scan running (30ms/30ms). Waiting for packets...");
  }

  // drain reports
  while (rbTail != rbHead) {
    __dmb();
    Report r = rb[rbTail];
    rbTail = (rbTail + 1) % RB_SIZE;
    handleReport(r);
  }

  // serial commands
  static String line;
  while (Serial.available()) {
    char c = Serial.read();
    if (c == '\r') continue;
    if (c == '\n') { handleCommand(line); line = ""; }
    else if (line.length() < 120) line += c;
  }

  // encoder button -> MARK (debounced)
  static bool lastBtn = HIGH;
  static uint32_t btnT = 0;
  bool b = digitalRead(PIN_BTN);
  if (b != lastBtn && millis() - btnT > 40) {
    btnT = millis();
    lastBtn = b;
    if (b == LOW) mark("(button)");
  }

  // heartbeat
  static uint32_t hb = 0;
  if (millis() - hb > 10000) {
    hb = millis();
    Serial.printf("-- alive %lus: adv seen=%lu matched=%lu dropped=%lu | lamp %s %u%% --\n",
                  (unsigned long)(millis() / 1000), (unsigned long)statTotal,
                  (unsigned long)statMatched, (unsigned long)statDropped,
                  lamp.brightness ? "ON" : "OFF", (lamp.brightness * 100 + 127) / 255);
  }
}
