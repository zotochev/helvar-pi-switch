// =====================================================================
//  Hello BLE — Raspberry Pi Pico W (arduino-pico + BTstack)
//
//  Advertises as "PicoW-Hello" (legacy advertising, LE 1M) and puts a
//  counter into Manufacturer Specific Data that changes every second.
//  On-board LED blinks with every update. Status goes to USB serial.
//
//  How to see it from Windows without installing anything:
//    Edge/Chrome -> edge://bluetooth-internals -> Devices -> Start Scan
//  or Settings -> Bluetooth & devices -> Add device -> Bluetooth.
// =====================================================================
#include <Arduino.h>
#include <btstack.h>
#include <pico/cyw43_arch.h>

static const char NAME[] = "PicoW-Hello";

// AD structures:
//   02 01 06                    Flags (LE General Discoverable, BR/EDR not supported)
//   0C 09 'PicoW-Hello'         Complete Local Name
//   07 FF FF FF  C0 DE  cc cc   Manufacturer data: company 0xFFFF (test), magic C0DE, counter
static uint8_t adv[3 + 2 + sizeof(NAME) - 1 + 2 + 6];
static uint8_t counterPos;
static btstack_packet_callback_registration_t hciCbReg;
static volatile bool ready = false;
static uint16_t counter = 0;

static void buildAdv() {
  uint8_t i = 0;
  adv[i++] = 0x02; adv[i++] = 0x01; adv[i++] = 0x06;
  adv[i++] = sizeof(NAME);  // len = type byte + name chars
  adv[i++] = 0x09;
  memcpy(&adv[i], NAME, sizeof(NAME) - 1);
  i += sizeof(NAME) - 1;
  adv[i++] = 0x07; adv[i++] = 0xFF;
  adv[i++] = 0xFF; adv[i++] = 0xFF;   // company id 0xFFFF = "no company / testing"
  adv[i++] = 0xC0; adv[i++] = 0xDE;
  counterPos = i;
  adv[i++] = counter & 0xFF; adv[i++] = counter >> 8;
}

static void packetHandler(uint8_t type, uint16_t, uint8_t* packet, uint16_t) {
  if (type != HCI_EVENT_PACKET) return;
  if (hci_event_packet_get_type(packet) == BTSTACK_EVENT_STATE &&
      btstack_event_state_get_state(packet) == HCI_STATE_WORKING) {
    bd_addr_t none = {0};
    // 100 ms interval, ADV_IND (connectable undirected), all 3 channels
    gap_advertisements_set_params(0x00A0, 0x00A0, 0, 0, none, 0x07, 0);
    gap_advertisements_set_data(sizeof(adv), adv);
    gap_advertisements_enable(1);
    ready = true;
  }
}

void setup() {
  Serial.begin(115200);
  uint32_t t0 = millis();
  while (!Serial && millis() - t0 < 4000) delay(10);
  pinMode(LED_BUILTIN, OUTPUT);

  Serial.println("\n=== Hello BLE (Pico W) ===");
  buildAdv();

  async_context_t* ctx = cyw43_arch_async_context();
  async_context_acquire_lock_blocking(ctx);
  l2cap_init();
  sm_init();
  hciCbReg.callback = &packetHandler;
  hci_add_event_handler(&hciCbReg);
  hci_power_control(HCI_POWER_ON);
  async_context_release_lock(ctx);
  Serial.println("BT: powering on...");
}

void loop() {
  static bool announced = false;
  static uint32_t last = 0;

  if (ready && !announced) {
    announced = true;
    bd_addr_t a;
    gap_local_bd_addr(a);
    Serial.printf("BT: ready. Advertising as \"%s\", address %s\n", NAME, bd_addr_to_str(a));
    Serial.println("Look for it in edge://bluetooth-internals -> Devices -> Start Scan");
  }

  if (ready && millis() - last >= 1000) {
    last = millis();
    counter++;
    async_context_t* ctx = cyw43_arch_async_context();
    async_context_acquire_lock_blocking(ctx);
    adv[counterPos] = counter & 0xFF;
    adv[counterPos + 1] = counter >> 8;
    gap_advertisements_set_data(sizeof(adv), adv);  // buffer must stay valid; call re-sends it
    async_context_release_lock(ctx);

    digitalWrite(LED_BUILTIN, counter & 1);
    Serial.printf("[%5lus] adv counter=%u  payload:", (unsigned long)(millis() / 1000), counter);
    for (uint8_t i = 0; i < sizeof(adv); i++) Serial.printf(" %02X", adv[i]);
    Serial.println();
  }
}
