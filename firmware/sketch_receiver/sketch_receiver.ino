#include <WiFi.h>
#include <esp_now.h>
#include <esp_wifi.h>
#include <esp_mac.h>

uint8_t CONTROLLER_MAC[] = {0x44, 0xBD, 0x8D, 0x29, 0x82, 0x48};

const int PIN_LED = 2;             // LED biru bawaan ESP32 DevKit (umumnya pin 2)
const bool LED_ACTIVE_LOW = false; // kalau nyalanya terbalik, ganti ke true
const char *ACT_NAME[6] = {"Chung +1", "Chung +2", "Chung +3", "Hong +1", "Hong +2", "Hong +3"};

struct __attribute__((packed)) Msg { uint8_t judge; uint8_t action; uint16_t session; uint32_t seq; };
struct __attribute__((packed)) Ack { uint8_t type; uint8_t action; uint16_t session; uint32_t seq; };  // type 0xA5

const int QN = 16;                       // antrean balasan
Ack ackQ[QN];
volatile uint8_t qHead = 0, qTail = 0;

uint16_t curSession = 0;
uint32_t ring[16];                       // nomor tekanan yang baru diterima (untuk membuang duplikat)
uint8_t ringPos = 0;
volatile uint32_t rxUnique = 0, rxDup = 0, hbPress = 0;
volatile unsigned long ledOffAt = 0;
unsigned long lastStat = 0;

void ledSet(bool on) {
  digitalWrite(PIN_LED, (on ^ LED_ACTIVE_LOW) ? HIGH : LOW);
}

void pushAck(const Ack &a) {
  uint8_t nt = (qTail + 1) % QN;
  if (nt == qHead) return;               // antrean penuh
  ackQ[qTail] = a;
  qTail = nt;
}

bool seen(uint32_t seq) {
  for (int i = 0; i < 16; i++) if (ring[i] == seq) return true;
  return false;
}

void onRecv(const esp_now_recv_info_t *info, const uint8_t *data, int len) {
  if (memcmp(info->src_addr, CONTROLLER_MAC, 6) != 0) return;
  if (len != (int)sizeof(Msg)) return;
  Msg m;
  memcpy(&m, data, sizeof(m));
  if (m.session != curSession) {         // controller baru menyala / restart
    curSession = m.session;
    memset(ring, 0, sizeof(ring));
    ringPos = 0; rxUnique = 0; rxDup = 0; hbPress = 0;
    Serial.println("[sesi baru] controller mulai atau restart");
  }
  Ack a = { 0xA5, m.action, m.session, m.seq };
  pushAck(a);                            // selalu dibalas, termasuk duplikat
  if (m.action == 255) { hbPress = m.seq; return; }  // detak: berisi jumlah tekanan yang sudah dikirim
  if (seen(m.seq)) { rxDup++; return; }  // duplikat (kirim ulang): dibuang
  ring[ringPos] = m.seq;
  ringPos = (ringPos + 1) % 16;
  rxUnique++;
  if (m.seq > hbPress) hbPress = m.seq;
  int rssi = info->rx_ctrl ? info->rx_ctrl->rssi : 0;
  Serial.printf("J%u %s #%lu RSSI=%d\n", m.judge, m.action < 6 ? ACT_NAME[m.action] : "?", (unsigned long)m.seq, rssi);
  ledSet(true);
  ledOffAt = millis() + 150;
}

void setup() {
  Serial.begin(115200);
  delay(1500);
  pinMode(PIN_LED, OUTPUT);
  ledSet(false);

  WiFi.mode(WIFI_STA);
  esp_wifi_set_channel(11, WIFI_SECOND_CHAN_NONE);
  if (esp_now_init() != ESP_OK) {
    Serial.println("ESP-NOW gagal start");
    return;
  }
  esp_now_peer_info_t peer = {};
  memcpy(peer.peer_addr, CONTROLLER_MAC, 6);
  peer.channel = 11;
  peer.encrypt = false;
  if (esp_now_add_peer(&peer) != ESP_OK) Serial.println("gagal menambah peer controller");
  esp_now_register_recv_cb(onRecv);
  uint8_t mac[6];
  esp_read_mac(mac, ESP_MAC_WIFI_STA);
  Serial.printf("Receiver siap. MAC: %02X:%02X:%02X:%02X:%02X:%02X\n", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
}

void loop() {
  if (qHead != qTail) {
    Ack a = ackQ[qHead];
    qHead = (qHead + 1) % QN;
    esp_now_send(CONTROLLER_MAC, (uint8_t *)&a, sizeof(a));
  }
  if (millis() - lastStat >= 10000 && curSession) {
    lastStat = millis();
    long lost = (long)hbPress - (long)rxUnique;
    if (lost < 0) lost = 0;
    Serial.printf("[stat] tekanan diterima %lu dari %lu (hilang %ld), duplikat dibuang %lu\n",
                  (unsigned long)rxUnique, (unsigned long)hbPress, lost, (unsigned long)rxDup);
  }
  if (ledOffAt && millis() > ledOffAt) {
    ledSet(false);
    ledOffAt = 0;
  }
}