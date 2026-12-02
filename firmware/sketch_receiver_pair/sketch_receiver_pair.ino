// Receiver DSS dengan pairing, sampai 3 juri (ESP32 WROOM-32U)
#include <WiFi.h>
#include <esp_now.h>
#include <esp_wifi.h>
#include <esp_mac.h>
#include <Preferences.h>

const uint8_t CHANNEL = 11;
const int PIN_LED = 2;
const bool LED_ACTIVE_LOW = false;
const int JUDGES = 3;
const int PAIR_MIN_RSSI = -55;               // controller harus dekat; disesuaikan setelah uji
const unsigned long PAIR_WINDOW_MS = 30000;  // lama menunggu controller
const unsigned long PAIR_COLLECT_MS = 1200;  // cek apakah ada controller kedua
const char *ACT_NAME[6] = {"Chung +1", "Chung +2", "Chung +3", "Hong +1", "Hong +2", "Hong +3"};

struct __attribute__((packed)) Msg { uint8_t judge; uint8_t action; uint16_t session; uint32_t seq; };
struct __attribute__((packed)) Ack { uint8_t type; uint8_t action; uint16_t session; uint32_t seq; };  // type 0xA5
// pesan pairing: type 1 = permintaan controller, 2 = diterima receiver
struct __attribute__((packed)) Pair { char magic[4]; uint8_t version; uint8_t type; uint8_t judge; uint16_t nonce; };
struct Pkt { uint8_t mac[6]; int rssi; int len; uint8_t data[16]; };
struct Judge {
  bool paired, online;
  uint8_t mac[6];
  uint16_t session, nonce;
  uint32_t ring[16];
  uint8_t ringPos;
  uint32_t unique, dup, pressed;
  uint8_t battery;  // persen dari detak controller; 0 = tidak diketahui
  unsigned long lastSeen;
};

Judge judges[JUDGES];
Preferences prefs;
QueueHandle_t rxQueue;
int pairSlot = -1;                           // -1 = tidak sedang pairing
bool haveCand = false;
uint8_t candMac[6];
uint16_t candNonce = 0;
unsigned long pairUntil = 0, candAt = 0, ledOffAt = 0, lastStat = 0, lastWeak = 0;

void ledSet(bool on) { digitalWrite(PIN_LED, (on ^ LED_ACTIVE_LOW) ? HIGH : LOW); }

void printMac(const uint8_t *m) {
  Serial.printf("%02X:%02X:%02X:%02X:%02X:%02X", m[0], m[1], m[2], m[3], m[4], m[5]);
}

const char *keyOf(int i) { return i == 0 ? "mac1" : i == 1 ? "mac2" : "mac3"; }

void addPeer(const uint8_t *mac) {
  if (esp_now_is_peer_exist(mac)) return;
  esp_now_peer_info_t peer = {};
  memcpy(peer.peer_addr, mac, 6);
  peer.channel = CHANNEL;
  peer.encrypt = false;
  if (esp_now_add_peer(&peer) != ESP_OK) Serial.println("gagal menambah peer");
}

int findJudge(const uint8_t *mac) {
  for (int i = 0; i < JUDGES; i++)
    if (judges[i].paired && memcmp(judges[i].mac, mac, 6) == 0) return i;
  return -1;
}

void clearSlot(int i) {
  if (judges[i].paired) esp_now_del_peer(judges[i].mac);
  if (prefs.isKey(keyOf(i))) prefs.remove(keyOf(i));
  judges[i] = Judge();
}

void setSlot(int i, const uint8_t *mac) {
  int old = findJudge(mac);
  if (old >= 0) clearSlot(old);              // satu controller hanya untuk satu juri
  clearSlot(i);                              // controller lama di nomor ini ditolak
  judges[i].paired = true;
  memcpy(judges[i].mac, mac, 6);
  prefs.putBytes(keyOf(i), mac, 6);
  addPeer(mac);
}

void listJudges() {
  for (int i = 0; i < JUDGES; i++) {
    Serial.printf("Juri %d: ", i + 1);
    if (!judges[i].paired) { Serial.println("kosong"); continue; }
    printMac(judges[i].mac);
    if (judges[i].online && judges[i].battery) Serial.printf(" baterai=%u", (unsigned)judges[i].battery);
    Serial.println(judges[i].online ? " (terhubung)" : " (tidak terhubung)");
  }
}

void handleCmd(const char *c) {
  if (strncmp(c, "PAIR ", 5) == 0 && c[5] >= '1' && c[5] <= '3' && c[6] == 0) {
    pairSlot = c[5] - '1';
    haveCand = false;
    pairUntil = millis() + PAIR_WINDOW_MS;
    Serial.printf("[pair] Juri %d: menunggu controller (30 detik)\n", pairSlot + 1);
  } else if (strcmp(c, "LIST") == 0) {
    listJudges();
  } else if (strcmp(c, "BATAL") == 0) {
    pairSlot = -1;
    Serial.println("[pair] dibatalkan");
  } else if (strcmp(c, "HAPUS") == 0) {
    for (int i = 0; i < JUDGES; i++) clearSlot(i);
    pairSlot = -1;
    Serial.println("[pair] semua pairing dihapus");
  } else {
    Serial.println("Perintah: PAIR 1, PAIR 2, PAIR 3, LIST, BATAL, HAPUS");
  }
}

void readSerial() {
  static char buf[16];
  static int n = 0;
  while (Serial.available()) {
    char c = Serial.read();
    if (c == '\n' || c == '\r') {
      if (n) { buf[n] = 0; handleCmd(buf); n = 0; }
    } else if (n < 15) {
      buf[n++] = toupper(c);
    }
  }
}

void sendPairOk(int i) {
  Pair r = { {'D', 'S', 'S', 'P'}, 1, 2, (uint8_t)(i + 1), judges[i].nonce };
  esp_now_send(judges[i].mac, (uint8_t *)&r, sizeof(r));
}

void handlePair(const Pkt &p) {
  Pair m;
  memcpy(&m, p.data, sizeof(m));
  if (memcmp(m.magic, "DSSP", 4) != 0 || m.version != 1 || m.type != 1) return;
  int j = findJudge(p.mac);
  if (j >= 0 && judges[j].nonce == m.nonce) { sendPairOk(j); return; }  // balasan sebelumnya tidak sampai
  if (pairSlot < 0) return;
  if (p.rssi < PAIR_MIN_RSSI) {
    if (millis() - lastWeak > 1000) {
      lastWeak = millis();
      Serial.printf("[pair] sinyal terlalu lemah (RSSI=%d), dekatkan controller\n", p.rssi);
    }
    return;
  }
  if (!haveCand) {
    haveCand = true;
    memcpy(candMac, p.mac, 6);
    candAt = millis();
    Serial.printf("[pair] controller ditemukan, RSSI=%d\n", p.rssi);
  } else if (memcmp(candMac, p.mac, 6) != 0) {
    pairSlot = -1;
    Serial.println("[pair] GAGAL: ada lebih dari satu controller, ulangi satu per satu");
    return;
  }
  candNonce = m.nonce;
}

void handleMsg(const Pkt &p) {
  int j = findJudge(p.mac);
  if (j < 0) return;                         // controller tidak dikenal diabaikan
  Judge &g = judges[j];
  Msg m;
  memcpy(&m, p.data, sizeof(m));
  if (m.session != g.session) {              // controller baru menyala / restart
    g.session = m.session;
    memset(g.ring, 0, sizeof(g.ring));
    g.ringPos = 0; g.unique = 0; g.dup = 0; g.pressed = 0;
    Serial.printf("[J%d] sesi baru\n", j + 1);
  }
  Ack a = { 0xA5, m.action, m.session, m.seq };
  if (esp_now_send(g.mac, (uint8_t *)&a, sizeof(a)) != ESP_OK)  // selalu dibalas, termasuk duplikat
    Serial.printf("[J%d] gagal mengirim balasan #%lu\n", j + 1, (unsigned long)m.seq);
  g.lastSeen = millis();
  if (!g.online) { g.online = true; Serial.printf("[J%d] TERHUBUNG\n", j + 1); }
  if (m.action == 255) { g.pressed = m.seq; g.battery = m.judge; return; }  // detak: jumlah tekanan dan baterai
  if (m.action >= 6) return;
  for (int i = 0; i < 16; i++) if (g.ring[i] == m.seq) {
    g.dup++;
    Serial.printf("[J%d] duplikat #%lu RSSI=%d\n", j + 1, (unsigned long)m.seq, p.rssi);
    return;
  }
  g.ring[g.ringPos] = m.seq;
  g.ringPos = (g.ringPos + 1) % 16;
  g.unique++;
  if (m.seq > g.pressed) g.pressed = m.seq;
  Serial.printf("J%d %s #%lu RSSI=%d\n", j + 1, ACT_NAME[m.action], (unsigned long)m.seq, p.rssi);
  ledSet(true);
  ledOffAt = millis() + 150;
}

void onRecv(const esp_now_recv_info_t *info, const uint8_t *data, int len) {
  if (len != (int)sizeof(Msg) && len != (int)sizeof(Pair)) return;
  Pkt p;
  memcpy(p.mac, info->src_addr, 6);
  p.rssi = info->rx_ctrl ? info->rx_ctrl->rssi : -127;
  p.len = len;
  memcpy(p.data, data, len);
  xQueueSend(rxQueue, &p, 0);
}

void setup() {
  Serial.begin(115200);
  delay(1500);
  pinMode(PIN_LED, OUTPUT);
  ledSet(false);
  rxQueue = xQueueCreate(32, sizeof(Pkt));

  WiFi.mode(WIFI_STA);
  esp_wifi_set_channel(CHANNEL, WIFI_SECOND_CHAN_NONE);
  if (esp_now_init() != ESP_OK) {
    Serial.println("ESP-NOW gagal start");
    while (true) delay(1000);
  }
  prefs.begin("dssrx", false);
  for (int i = 0; i < JUDGES; i++) {
    if (prefs.isKey(keyOf(i)) && prefs.getBytes(keyOf(i), judges[i].mac, 6) == 6) {
      judges[i].paired = true;
      addPeer(judges[i].mac);
    }
  }
  esp_now_register_recv_cb(onRecv);
  uint8_t mac[6];
  esp_read_mac(mac, ESP_MAC_WIFI_STA);
  Serial.print("Receiver siap. MAC: ");
  printMac(mac);
  Serial.println();
  listJudges();
}

void loop() {
  readSerial();

  Pkt p;
  while (xQueueReceive(rxQueue, &p, 0) == pdTRUE) {
    if (p.len == (int)sizeof(Pair)) handlePair(p);
    else handleMsg(p);
  }

  if (pairSlot >= 0 && haveCand && millis() - candAt >= PAIR_COLLECT_MS) {
    int i = pairSlot;
    setSlot(i, candMac);
    judges[i].nonce = candNonce;
    sendPairOk(i);
    pairSlot = -1;
    Serial.printf("[pair] Juri %d terpasang: ", i + 1);
    printMac(candMac);
    Serial.println();
  } else if (pairSlot >= 0 && !haveCand && millis() > pairUntil) {
    pairSlot = -1;
    Serial.println("[pair] waktu habis, tidak ada controller");
  }

  for (int i = 0; i < JUDGES; i++) {
    if (judges[i].online && millis() - judges[i].lastSeen > 2500) {
      judges[i].online = false;
      judges[i].battery = 0;
      Serial.printf("[J%d] PUTUS\n", i + 1);
    }
  }

  if (millis() - lastStat >= 10000) {
    lastStat = millis();
    for (int i = 0; i < JUDGES; i++) {
      Judge &g = judges[i];
      if (!g.online) continue;
      long lost = (long)g.pressed - (long)g.unique;
      if (lost < 0) lost = 0;
      Serial.printf("[stat J%d] tekanan diterima %lu dari %lu (hilang %ld), duplikat dibuang %lu\n", i + 1,
                    (unsigned long)g.unique, (unsigned long)g.pressed, lost, (unsigned long)g.dup);
    }
  }

  if (pairSlot >= 0) ledSet((millis() / 250) % 2);                 // kedip selama pairing
  else if (millis() > ledOffAt) ledSet(false);
}