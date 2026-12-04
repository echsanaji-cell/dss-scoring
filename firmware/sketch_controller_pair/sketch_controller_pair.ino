// Controller juri DSS dengan pairing (ESP32-C3 SuperMini)
#include <WiFi.h>
#include <esp_now.h>
#include <esp_wifi.h>
#include <Preferences.h>
#include <esp_mac.h>
#include <WebServer.h>
#include <Update.h>

const uint8_t CHANNEL = 11;
const int PIN_LED = 5;  // LED kuning + resistor 330 ohm ke GND: menyala = terhubung ke receiver

// aksi 0..5 = Chung +1/+2/+3, Hong +1/+2/+3; 255 = detak (heartbeat)
const int BTN_PIN[6] = {4, 3, 1, 10, 6, 7};
const char *BTN_NAME[6] = {"Chung +1", "Chung +2", "Chung +3", "Hong +1", "Hong +2", "Hong +3"};

const int MAX_TRIES = 15;            // percobaan kirim per tekanan
const unsigned long RETRY_MS = 30;   // jeda antar percobaan (ditambah acak 0-9 ms)

struct __attribute__((packed)) Msg { uint8_t judge; uint8_t action; uint16_t session; uint32_t seq; };
struct __attribute__((packed)) Ack { uint8_t type; uint8_t action; uint16_t session; uint32_t seq; };  // type 0xA5
// pesan pairing: type 1 = permintaan controller, 2 = diterima receiver
struct __attribute__((packed)) Pair { char magic[4]; uint8_t version; uint8_t type; uint8_t judge; uint16_t nonce; };
struct Pend { volatile bool used; uint8_t action; uint32_t seq; uint8_t tries; unsigned long next; };

Pend pend[8];
Preferences prefs;
uint8_t BROADCAST[] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
uint8_t rxMac[6], newMac[6];
bool paired = false;
volatile bool pairing = false, gotPair = false;
volatile uint8_t newJudge = 0;
uint16_t pairNonce = 0, session = 1;
uint32_t pressCount = 0, pressFailed = 0, retryCount = 0;
volatile uint32_t pressAcked = 0;
bool lastRaw[6], stable[6];
unsigned long lastChange[6];
unsigned long lastHb = 0, lastStat = 0, flashUntil = 0;
volatile unsigned long lastAck = 0;
bool wasConnected = false;

bool connected() { return lastAck && millis() - lastAck < 2500; }

// ----- baterai: pembagi tegangan 2 x 100k ke pin 0, LED hijau (pin 20) dan merah (pin 21) -----
const int PIN_BAT = 0;
const int PIN_LED_G = 20, PIN_LED_R = 21;
const float BAT_CAL = 1.00;  // koreksi: tegangan multimeter dibagi tegangan [baterai] di Serial Monitor
float batV = 0;
uint8_t batPct = 1;
bool ledG = false, ledR = false;

uint8_t pctFromV(float v) {
  static const float V[9] = {3.30, 3.50, 3.60, 3.70, 3.80, 3.90, 4.00, 4.10, 4.20};
  static const float P[9] = {1, 10, 20, 35, 50, 65, 80, 90, 100};
  if (v <= V[0]) return 1;
  if (v >= V[8]) return 100;
  for (int i = 0; i < 8; i++)
    if (v < V[i + 1]) return (uint8_t)(P[i] + (P[i + 1] - P[i]) * (v - V[i]) / (V[i + 1] - V[i]));
  return 100;
}

void readBattery(bool first) {
  uint32_t sum = 0;
  for (int i = 0; i < 16; i++) { sum += analogReadMilliVolts(PIN_BAT); delayMicroseconds(200); }
  float v = sum / 16.0 / 1000.0 * 2.0 * BAT_CAL;  // pembagi 1:2
  batV = (first || batV == 0) ? v : batV * 0.9 + v * 0.1;
  batPct = pctFromV(batV);
  if (batPct >= 90) ledG = true; else if (batPct < 85) ledG = false;  // hijau: penuh (dengan histeresis)
  if (batPct < 20) ledR = true; else if (batPct >= 25) ledR = false;  // merah: lemah
}

void batteryTick() {
  static unsigned long lastRead = 0, lastPrint = 0;
  if (millis() - lastRead >= 500) { lastRead = millis(); readBattery(false); }
  digitalWrite(PIN_LED_G, ledG);
  digitalWrite(PIN_LED_R, ledR);
  if (millis() - lastPrint >= 10000) {
    lastPrint = millis();
    Serial.printf("[baterai] %.2f V, %u%%\n", batV, (unsigned)batPct);
  }
}

bool addPeer(const uint8_t *mac) {
  esp_now_peer_info_t peer = {};
  memcpy(peer.peer_addr, mac, 6);
  peer.channel = CHANNEL;
  peer.encrypt = false;
  return esp_now_add_peer(&peer) == ESP_OK;
}

void rawSend(uint8_t action, uint32_t seq) {
  Msg m = { (uint8_t)(action == 255 ? batPct : 0), action, session, seq };  // detak membawa persen baterai
  esp_now_send(rxMac, (uint8_t *)&m, sizeof(m));
}

void onRecv(const esp_now_recv_info_t *info, const uint8_t *data, int len) {
  if (pairing) {
    if (gotPair || len != (int)sizeof(Pair)) return;
    Pair r;
    memcpy(&r, data, sizeof(r));
    if (memcmp(r.magic, "DSSP", 4) != 0 || r.version != 1 || r.type != 2 || r.nonce != pairNonce) return;
    memcpy(newMac, info->src_addr, 6);
    newJudge = r.judge;
    gotPair = true;
    return;
  }
  if (!paired || memcmp(info->src_addr, rxMac, 6) != 0) return;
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

void runPairing() {
  Serial.println("[pair] mode pairing (30 detik)");
  if (!esp_now_is_peer_exist(BROADCAST) && !addPeer(BROADCAST)) Serial.println("gagal menambah peer broadcast");
  pairNonce = (uint16_t)random(1, 65535);
  pairing = true;
  unsigned long start = millis(), lastReq = 0;
  while (!gotPair && millis() - start < 30000) {
    if (millis() - lastReq >= 300) {
      lastReq = millis();
      Pair q = { {'D', 'S', 'S', 'P'}, 1, 1, 0, pairNonce };
      esp_now_send(BROADCAST, (uint8_t *)&q, sizeof(q));
    }
    digitalWrite(PIN_LED, (millis() / 100) % 2);  // kedip cepat
    delay(5);
  }
  pairing = false;
  digitalWrite(PIN_LED, LOW);
  if (gotPair) {
    memcpy(rxMac, newMac, 6);
    paired = true;
    prefs.putBytes("rx", rxMac, 6);
    Serial.printf("[pair] berhasil, controller ini Juri %u\n", newJudge);
  } else {
    Serial.println("[pair] gagal, pairing lama tidak diubah");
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

// ----- update firmware lewat Wi-Fi (tanpa kabel USB) -----
const char *OTA_PASS = "dssupdate123";  // kata sandi Wi-Fi mode update (minimal 8 karakter)
WebServer ota(80);
bool otaDone = false;

void runOta() {
  uint8_t mac[6];
  char name[20];
  esp_read_mac(mac, ESP_MAC_WIFI_STA);
  snprintf(name, sizeof(name), "DSS-JOY-%02X%02X", mac[4], mac[5]);
  WiFi.mode(WIFI_AP);
  WiFi.softAP(name, OTA_PASS);
  WiFi.setTxPower(WIFI_POWER_8_5dBm);  // daya penuh bermasalah di board ini
  Serial.printf("[update] sambungkan ke Wi-Fi %s lalu buka http://192.168.4.1\n", name);

  ota.on("/", HTTP_GET, []() {
    ota.send(200, "text/html", "<h3>Update firmware joystick</h3><form method='POST' action='/update' enctype='multipart/form-data'>"
                               "<input type='file' name='f' accept='.bin'> <button>Upload</button></form>");
  });
  ota.on("/update", HTTP_POST, []() {
    String msg = "BERHASIL. Joystick menyala ulang.";
    if (!otaDone) msg = String("GAGAL: ") + Update.errorString() + ". Matikan, ulangi, dan pilih file .ino.bin";
    ota.send(200, "text/plain", msg);
    delay(1000);
    if (otaDone) ESP.restart();
  }, []() {
    HTTPUpload &u = ota.upload();
    if (u.status == UPLOAD_FILE_START) {
      otaDone = false;
      if (!Update.begin(UPDATE_SIZE_UNKNOWN)) Update.printError(Serial);
    } else if (u.status == UPLOAD_FILE_WRITE) {
      if (Update.write(u.buf, u.currentSize) != u.currentSize) Update.printError(Serial);
    } else if (u.status == UPLOAD_FILE_END) {
      otaDone = Update.end(true);
      if (!otaDone) Update.printError(Serial);
    } else if (u.status == UPLOAD_FILE_ABORTED) {
      Update.abort();
    }
  });
  ota.begin();
  while (true) {  // keluar dengan mematikan joystick
    ota.handleClient();
    digitalWrite(PIN_LED, (millis() / 60) % 2);  // kedip sangat cepat = mode update
    delay(2);
  }
}

void setup() {
  Serial.begin(115200);
  for (int i = 0; i < 6; i++) pinMode(BTN_PIN[i], INPUT_PULLUP);
  pinMode(PIN_LED, OUTPUT);
  pinMode(PIN_LED_G, OUTPUT); digitalWrite(PIN_LED_G, LOW);
  pinMode(PIN_LED_R, OUTPUT); digitalWrite(PIN_LED_R, LOW);
  analogSetAttenuation(ADC_11db);
  readBattery(true);
  pinMode(20, OUTPUT); digitalWrite(20, LOW);  // LED hijau, mati dulu
  pinMode(21, OUTPUT); digitalWrite(21, LOW);  // LED merah, mati dulu
  digitalWrite(PIN_LED, LOW);
  delay(1500);

  // Chung +3 dan Hong +3 ditahan saat dinyalakan = mode update firmware
  if (digitalRead(BTN_PIN[2]) == LOW && digitalRead(BTN_PIN[5]) == LOW) runOta();

  WiFi.mode(WIFI_STA);
  esp_wifi_set_channel(CHANNEL, WIFI_SECOND_CHAN_NONE);
  WiFi.setTxPower(WIFI_POWER_8_5dBm);
  session = (uint16_t)random(1, 65535);
  if (esp_now_init() != ESP_OK) {
    Serial.println("ESP-NOW gagal start");
    while (true) delay(1000);
  }
  esp_now_register_recv_cb(onRecv);
  prefs.begin("dssjoy", false);
  paired = prefs.isKey("rx") && prefs.getBytes("rx", rxMac, 6) == 6;

  // 8 detik setelah dinyalakan: tahan Chung +1 dan Hong +1 selama 1 detik = pairing
  unsigned long t0 = millis(), held = 0;
  while (millis() - t0 < 8000 || held) {
    if (digitalRead(BTN_PIN[0]) == LOW && digitalRead(BTN_PIN[3]) == LOW) {
      if (!held) held = millis();
      if (millis() - held >= 1000) { runPairing(); break; }
    } else {
      held = 0;
    }
    digitalWrite(PIN_LED, (millis() / 400) % 2);  // kedip sedang = jendela pairing
    delay(10);
  }
  digitalWrite(PIN_LED, LOW);

  if (paired) {
    if (!addPeer(rxMac)) Serial.println("gagal menambah peer receiver");
    Serial.println("Controller siap");
  } else {
    Serial.println("Belum dipasangkan");
  }
  // tombol yang masih ditahan tidak dihitung sebagai tekanan
  for (int i = 0; i < 6; i++) lastRaw[i] = stable[i] = digitalRead(BTN_PIN[i]);
}

void loop() {
  batteryTick();
  if (!paired) {  // kedip pelan = belum dipasangkan
    static unsigned long heldSince = 0, lastInfo = 0;
    bool c1 = digitalRead(BTN_PIN[0]) == LOW, h1 = digitalRead(BTN_PIN[3]) == LOW;
    if (millis() - lastInfo >= 500) {
      lastInfo = millis();
      Serial.printf("Belum dipasangkan | C+1 %s, H+1 %s\n", c1 ? "DITEKAN" : "-", h1 ? "DITEKAN" : "-");
    }
    if (!(c1 && h1)) heldSince = 0;
    else if (!heldSince) heldSince = millis();
    else if (millis() - heldSince >= 2000) {  // ditahan 2 detik = pairing
      heldSince = 0;
      runPairing();
      if (paired) {
        if (!addPeer(rxMac)) Serial.println("gagal menambah peer receiver");
        for (int i = 0; i < 6; i++) lastRaw[i] = stable[i] = digitalRead(BTN_PIN[i]);
      }
    }
    digitalWrite(PIN_LED, millis() % 2000 < 100 ? HIGH : LOW);
    delay(10);
    return;
  }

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