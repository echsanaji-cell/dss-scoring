#include <WiFi.h>
#include <esp_now.h>
#include <esp_wifi.h>

uint8_t RECEIVER_MAC[] = {0xB0, 0x3F, 0xD3, 0x7B, 0x99, 0x9C};

const int PIN_LED = 5;  // LED kuning + resistor 330 ohm ke GND: menyala = terhubung ke receiver
const uint8_t JUDGE_ID = 1;

// aksi 0..5 = Chung +1/+2/+3, Hong +1/+2/+3; 255 = detak (heartbeat)
const int BTN_PIN[6] = {4, 3, 1, 10, 6, 7};
const char *BTN_NAME[6] = {"Chung +1", "Chung +2", "Chung +3", "Hong +1", "Hong +2", "Hong +3"};

const int MAX_TRIES = 15;            // percobaan kirim per tekanan
const unsigned long RETRY_MS = 30;   // jeda antar percobaan (ditambah acak 0-9 ms)

struct __attribute__((packed)) Msg { uint8_t judge; uint8_t action; uint16_t session; uint32_t seq; };
struct __attribute__((packed)) Ack { uint8_t type; uint8_t action; uint16_t session; uint32_t seq; };  // type 0xA5

struct Pend { volatile bool used; uint8_t action; uint32_t seq; uint8_t tries; unsigned long next; };
Pend pend[8];

uint16_t session = 1;
uint32_t pressCount = 0, pressFailed = 0, retryCount = 0;
volatile uint32_t pressAcked = 0;
bool lastRaw[6], stable[6];
unsigned long lastChange[6];
unsigned long lastHb = 0, lastStat = 0, flashUntil = 0;
volatile unsigned long lastAck = 0;
bool wasConnected = false;

bool connected() { return lastAck && millis() - lastAck < 2500; }

void rawSend(uint8_t action, uint32_t seq) {
  Msg m = { JUDGE_ID, action, session, seq };
  esp_now_send(RECEIVER_MAC, (uint8_t *)&m, sizeof(m));
}

void onRecv(const esp_now_recv_info_t *info, const uint8_t *data, int len) {
  if (memcmp(info->src_addr, RECEIVER_MAC, 6) != 0) return;
  if (len != (int)sizeof(Ack)) return;
  Ack a;
  memcpy(&a, data, sizeof(a));
  if (a.type != 0xA5 || a.session != session) return;
  lastAck = millis();
  if (a.action == 255) return;
  for (int i = 0; i < 8; i++) {
    if (pend[i].used && pend[i].seq == a.seq) { pend[i].used = false; pressAcked++; }
  }
}

void sendPress(uint8_t action) {
  uint32_t n = ++pressCount;
  Serial.printf("tekan #%lu %s\n", (unsigned long)n, BTN_NAME[action]);
  rawSend(action, n);
  for (int i = 0; i < 8; i++) {
    if (!pend[i].used) {
      pend[i].action = action;
      pend[i].seq = n;
      pend[i].tries = 1;
      pend[i].next = millis() + RETRY_MS + random(0, 10);
      pend[i].used = true;
      return;
    }
  }
  Serial.println("antrean penuh: dikirim sekali tanpa pengulangan");
}

void setup() {
  Serial.begin(115200);
  delay(1500);
  for (int i = 0; i < 6; i++) {
    pinMode(BTN_PIN[i], INPUT_PULLUP);
    lastRaw[i] = stable[i] = HIGH;
  }
  pinMode(PIN_LED, OUTPUT);
  digitalWrite(PIN_LED, LOW);

  WiFi.mode(WIFI_STA);
  esp_wifi_set_channel(11, WIFI_SECOND_CHAN_NONE);
  WiFi.setTxPower(WIFI_POWER_8_5dBm);
  session = (uint16_t)random(1, 65535);
  if (esp_now_init() != ESP_OK) {
    Serial.println("ESP-NOW gagal start");
    return;
  }
  esp_now_peer_info_t peer = {};
  memcpy(peer.peer_addr, RECEIVER_MAC, 6);
  peer.channel = 11;
  peer.encrypt = false;
  if (esp_now_add_peer(&peer) != ESP_OK) Serial.println("gagal menambah peer");
  esp_now_register_recv_cb(onRecv);
  Serial.println("Controller siap (kirim ulang aktif)");
}

void loop() {
  for (int i = 0; i < 6; i++) {
    bool raw = digitalRead(BTN_PIN[i]);
    if (raw != lastRaw[i]) { lastRaw[i] = raw; lastChange[i] = millis(); }
    if (millis() - lastChange[i] > 30 && raw != stable[i]) {
      stable[i] = raw;
      if (stable[i] == LOW) { sendPress(i); flashUntil = millis() + 100; }
    }
  }

  for (int i = 0; i < 8; i++) {          // kirim ulang tekanan yang belum dibalas
    if (pend[i].used && millis() >= pend[i].next) {
      if (pend[i].tries >= MAX_TRIES) {
        pend[i].used = false;
        pressFailed++;
        Serial.printf("GAGAL #%lu %s (tidak ada balasan)\n", (unsigned long)pend[i].seq, BTN_NAME[pend[i].action]);
      } else {
        rawSend(pend[i].action, pend[i].seq);
        pend[i].tries++;
        retryCount++;
        pend[i].next = millis() + RETRY_MS + random(0, 10);
      }
    }
  }

  if (millis() - lastHb >= 1000) { lastHb = millis(); rawSend(255, pressCount); }  // detak: berisi jumlah tekanan

  if (millis() - lastStat >= 10000 && pressCount) {
    lastStat = millis();
    Serial.printf("[controller] tekanan %lu, terkonfirmasi %lu, gagal %lu, kirim ulang %lu\n",
                  (unsigned long)pressCount, (unsigned long)pressAcked, (unsigned long)pressFailed, (unsigned long)retryCount);
  }

  bool c = connected();
  if (c != wasConnected) { wasConnected = c; Serial.println(c ? "TERHUBUNG ke receiver" : "PUTUS dari receiver"); }
  bool on = c;
  if (millis() < flashUntil) on = !on;   // kedip singkat saat tombol ditekan
  digitalWrite(PIN_LED, on ? HIGH : LOW);
}