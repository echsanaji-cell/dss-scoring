// Receiver DSS dengan pairing, sampai 3 juri (ESP32 WROOM-32U)
#include <WiFi.h>
#include <esp_now.h>
#include <esp_wifi.h>
#include <esp_mac.h>
#include <Preferences.h>
#include "psa/crypto.h"
#include <esp_random.h>


const uint8_t CHANNEL = 11;
const int PIN_LED = 2;
const bool LED_ACTIVE_LOW = false;
const int JUDGES = 3;
const bool ALLOW_LEGACY = false;  // false = hanya pesan bertanda tangan yang diterima (joystick harus dipairing v2)
const int PAIR_MIN_RSSI = -55;               // controller harus dekat; disesuaikan setelah uji
const unsigned long PAIR_WINDOW_MS = 30000;  // lama menunggu controller
const unsigned long PAIR_COLLECT_MS = 1200;  // cek apakah ada controller kedua
const char *ACT_NAME[6] = {"Chung +1", "Chung +2", "Chung +3", "Hong +1", "Hong +2", "Hong +3"};

struct __attribute__((packed)) Msg { uint8_t judge; uint8_t action; uint16_t session; uint32_t seq; };
struct __attribute__((packed)) Ack { uint8_t type; uint8_t action; uint16_t session; uint32_t seq; };  // type 0xA5
// pairing v2 (ECDH): tipe 1 = permintaan controller, 2 = jawaban receiver, 3 = konfirmasi controller, 4 = penutup receiver
struct __attribute__((packed)) PairReq { char magic[4]; uint8_t version; uint8_t type; uint8_t nonceC[8]; uint8_t pubC[65]; };
struct __attribute__((packed)) PairRsp { char magic[4]; uint8_t version; uint8_t type; uint8_t judge; uint8_t nonceC[8]; uint8_t nonceR[8]; uint8_t pubR[65]; };
struct __attribute__((packed)) PairTag { char magic[4]; uint8_t version; uint8_t type; uint8_t nonceC[8]; uint8_t tag[8]; };
// data v2: 24 byte controller ke receiver, balasan 20 byte; tag = 8 byte pertama HMAC-SHA256(kunci sesi, label | isi sebelum tag)
struct __attribute__((packed)) DMsg { uint8_t ver; uint8_t action; uint8_t bat; uint8_t pad; uint32_t epoch; uint32_t seq; uint32_t aux; uint8_t tag[8]; };
struct __attribute__((packed)) DAck { uint8_t ver; uint8_t action; uint8_t pad[2]; uint32_t epoch; uint32_t seq; uint8_t tag[8]; };
struct Pkt { uint8_t mac[6]; int rssi; int len; uint8_t data[96]; };
struct EcKey { psa_key_id_t id; uint8_t pub[65]; };  // pub = titik tidak terkompresi 0x04||X||Y
struct Judge {
  bool paired, online;
  uint8_t mac[6];
  uint16_t session, nonce;
  uint32_t ring[16];
  uint8_t ringPos;
  uint32_t unique, dup, pressed;
  uint8_t battery;  // persen dari detak controller; 0 = tidak diketahui
  unsigned long lastSeen;
  bool hasKey;  // pairing v2: kunci sesi ada
  uint8_t key[32];
  uint8_t nonceC[8], nonceR[8];
  uint32_t epoch, hi, bm;  // anti putar ulang v2: epoch controller, nomor tertinggi, bitmap 32 nomor terakhir
};

Judge judges[JUDGES];
Preferences prefs;
QueueHandle_t rxQueue;
int pairSlot = -1;                           // -1 = tidak sedang pairing
bool haveCand = false;
uint8_t candMac[6];
uint8_t candNonce[8], candPub[65];
// jabat tangan pairing yang sedang berjalan: jawaban sudah dikirim, menunggu konfirmasi controller
bool hsActive = false;
int hsSlot = 0;
uint8_t hsMac[6], hsKey[32];
PairRsp hsRsp;
unsigned long hsUntil = 0;
unsigned long pairUntil = 0, candAt = 0, ledOffAt = 0, lastStat = 0, lastWeak = 0;

// ----- SHA-256 dan HMAC-SHA256 mandiri (tanpa mbedtls); HARUS sama persis di receiver dan controller -----
static const uint32_t K256[64] = {
  0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
  0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
  0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
  0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
  0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
  0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
  0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
  0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
};

struct Sha256 { uint32_t h[8]; uint8_t buf[64]; uint32_t n; uint64_t total; };

#define ROR32(x, k) (((x) >> (k)) | ((x) << (32 - (k))))

static void sha256Block(Sha256 &s, const uint8_t *p) {
  uint32_t w[64];
  for (int i = 0; i < 16; i++)
    w[i] = ((uint32_t)p[4 * i] << 24) | ((uint32_t)p[4 * i + 1] << 16) | ((uint32_t)p[4 * i + 2] << 8) | p[4 * i + 3];
  for (int i = 16; i < 64; i++) {
    uint32_t s0 = ROR32(w[i - 15], 7) ^ ROR32(w[i - 15], 18) ^ (w[i - 15] >> 3);
    uint32_t s1 = ROR32(w[i - 2], 17) ^ ROR32(w[i - 2], 19) ^ (w[i - 2] >> 10);
    w[i] = w[i - 16] + s0 + w[i - 7] + s1;
  }
  uint32_t a = s.h[0], b = s.h[1], c = s.h[2], d = s.h[3], e = s.h[4], f = s.h[5], g = s.h[6], h = s.h[7];
  for (int i = 0; i < 64; i++) {
    uint32_t t1 = h + (ROR32(e, 6) ^ ROR32(e, 11) ^ ROR32(e, 25)) + ((e & f) ^ (~e & g)) + K256[i] + w[i];
    uint32_t t2 = (ROR32(a, 2) ^ ROR32(a, 13) ^ ROR32(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
    h = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
  }
  s.h[0] += a; s.h[1] += b; s.h[2] += c; s.h[3] += d; s.h[4] += e; s.h[5] += f; s.h[6] += g; s.h[7] += h;
}

static void sha256Init(Sha256 &s) {
  static const uint32_t H0[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
  for (int i = 0; i < 8; i++) s.h[i] = H0[i];
  s.n = 0; s.total = 0;
}

static void sha256Update(Sha256 &s, const uint8_t *d, size_t len) {
  s.total += len;
  while (len--) {
    s.buf[s.n++] = *d++;
    if (s.n == 64) { sha256Block(s, s.buf); s.n = 0; }
  }
}

static void sha256Final(Sha256 &s, uint8_t out[32]) {
  uint64_t bits = s.total * 8;
  uint8_t pad = 0x80;
  sha256Update(s, &pad, 1);
  pad = 0;
  while (s.n != 56) sha256Update(s, &pad, 1);
  uint8_t L[8];
  for (int i = 0; i < 8; i++) L[i] = (uint8_t)(bits >> (56 - 8 * i));
  sha256Update(s, L, 8);
  for (int i = 0; i < 8; i++) { out[4 * i] = s.h[i] >> 24; out[4 * i + 1] = s.h[i] >> 16; out[4 * i + 2] = s.h[i] >> 8; out[4 * i + 3] = s.h[i]; }
}

static bool hmac256(const uint8_t *key, size_t klen, const uint8_t *msg, size_t mlen, uint8_t out[32]) {
  uint8_t k[64] = {0}, ip[64], op[64], inner[32];
  if (klen > 64) { Sha256 t; sha256Init(t); sha256Update(t, key, klen); sha256Final(t, k); }
  else memcpy(k, key, klen);
  for (int i = 0; i < 64; i++) { ip[i] = k[i] ^ 0x36; op[i] = k[i] ^ 0x5c; }
  Sha256 s;
  sha256Init(s); sha256Update(s, ip, 64); sha256Update(s, msg, mlen); sha256Final(s, inner);
  sha256Init(s); sha256Update(s, op, 64); sha256Update(s, inner, 32); sha256Final(s, out);
  return true;
}

static bool ctEqual(const uint8_t *a, const uint8_t *b, size_t n) {  // perbandingan waktu-tetap
  uint8_t d = 0;
  for (size_t i = 0; i < n; i++) d |= a[i] ^ b[i];
  return d == 0;
}

static void cryptoSelfTest() {  // vektor uji RFC 4231 kasus 2
  static const uint8_t expect[32] = {0x5b,0xdc,0xc1,0x46,0xbf,0x60,0x75,0x4e,0x6a,0x04,0x24,0x26,0x08,0x95,0x75,0xc7,
                                     0x5a,0x00,0x3f,0x08,0x9d,0x27,0x39,0x83,0x9d,0xec,0x58,0xb9,0x64,0xec,0x38,0x43};
  const char *m = "what do ya want for nothing?";
  uint8_t out[32];
  bool ok = hmac256((const uint8_t *)"Jefe", 4, (const uint8_t *)m, strlen(m), out) && ctEqual(out, expect, 32);
  Serial.println(ok ? "[tes] HMAC-SHA256 OK" : "[tes] HMAC-SHA256 GAGAL");
}

// ----- ECDH P-256 (API PSA) dan penurunan kunci sesi; HARUS sama persis di receiver dan controller -----
// (struct EcKey ada di bagian atas file, bersama struct lain)

static bool ecGen(EcKey &k) {  // pasangan kunci sementara, hanya di RAM
  k.id = 0;
  if (psa_crypto_init() != PSA_SUCCESS) return false;
  psa_key_attributes_t at = PSA_KEY_ATTRIBUTES_INIT;
  psa_set_key_type(&at, PSA_KEY_TYPE_ECC_KEY_PAIR(PSA_ECC_FAMILY_SECP_R1));
  psa_set_key_bits(&at, 256);
  psa_set_key_usage_flags(&at, PSA_KEY_USAGE_DERIVE);
  psa_set_key_algorithm(&at, PSA_ALG_ECDH);
  if (psa_generate_key(&at, &k.id) != PSA_SUCCESS) { k.id = 0; return false; }
  size_t n = 0;
  if (psa_export_public_key(k.id, k.pub, sizeof(k.pub), &n) != PSA_SUCCESS || n != 65) {
    psa_destroy_key(k.id); k.id = 0; return false;
  }
  return true;
}

static void ecFree(EcKey &k) {
  if (k.id) psa_destroy_key(k.id);
  k.id = 0;
  memset(k.pub, 0, sizeof(k.pub));
}

static bool ecShared(const EcKey &k, const uint8_t peerPub[65], uint8_t out[32]) {  // titik tidak valid ditolak
  size_t n = 0;
  if (!k.id || peerPub[0] != 0x04) return false;
  if (psa_raw_key_agreement(PSA_ALG_ECDH, k.id, peerPub, 65, out, 32, &n) != PSA_SUCCESS || n != 32) return false;
  return true;
}

// tanda konfirmasi pairing: 8 byte pertama HMAC-SHA256(kunci sesi, label | nonceC | nonceR); label 'C' = controller, 'F' = receiver
static void pairTag(const uint8_t key[32], char label, const uint8_t nC[8], const uint8_t nR[8], uint8_t tag[8]) {
  uint8_t m[17], full[32];
  m[0] = (uint8_t)label;
  memcpy(m + 1, nC, 8);
  memcpy(m + 9, nR, 8);
  hmac256(key, 32, m, sizeof(m), full);
  memcpy(tag, full, 8);
}

// tanda pesan data: 8 byte pertama HMAC-SHA256(kunci sesi, label | isi); label 'D' = data controller, 'A' = balasan receiver; n <= 16
static void dataTag(const uint8_t key[32], char label, const uint8_t *msg, size_t n, uint8_t tag[8]) {
  uint8_t m[17], full[32];
  m[0] = (uint8_t)label;
  memcpy(m + 1, msg, n);
  hmac256(key, 32, m, n + 1, full);
  memcpy(tag, full, 8);
}

// kunci sesi = HMAC-SHA256(rahasia bersama, "DSS-JOY-v2" | nonceC | nonceR | macC | macR)
static bool deriveKey(const uint8_t secret[32], const uint8_t nonceC[8], const uint8_t nonceR[8],
                      const uint8_t macC[6], const uint8_t macR[6], uint8_t key[32]) {
  uint8_t m[10 + 8 + 8 + 6 + 6];
  memcpy(m, "DSS-JOY-v2", 10);
  memcpy(m + 10, nonceC, 8);
  memcpy(m + 18, nonceR, 8);
  memcpy(m + 26, macC, 6);
  memcpy(m + 32, macR, 6);
  return hmac256(secret, 32, m, sizeof(m), key);
}

static void ecdhSelfTest() {
  unsigned long t0 = millis();
  EcKey a, b;
  uint8_t sa[32], sb[32], ka[32], kb[32], kc[32];
  const uint8_t nC[8] = {1, 2, 3, 4, 5, 6, 7, 8}, nR[8] = {9, 8, 7, 6, 5, 4, 3, 2};
  const uint8_t mC[6] = {1, 1, 1, 1, 1, 1}, mR[6] = {2, 2, 2, 2, 2, 2};
  bool ok = ecGen(a) && ecGen(b);
  ok = ok && ecShared(a, b.pub, sa) && ecShared(b, a.pub, sb) && ctEqual(sa, sb, 32);
  ok = ok && deriveKey(sa, nC, nR, mC, mR, ka) && deriveKey(sb, nC, nR, mC, mR, kb) && ctEqual(ka, kb, 32);
  ok = ok && deriveKey(sa, nR, nC, mC, mR, kc) && !ctEqual(ka, kc, 32);  // nonce lain, kunci lain
  uint8_t bad[65];
  if (ok) { memcpy(bad, b.pub, 65); bad[64] ^= 1; ok = !ecShared(a, bad, sa); }  // titik di luar kurva ditolak
  ecFree(a); ecFree(b);
  Serial.printf("[tes] ECDH P-256 %s (%lu ms)\n", ok ? "OK" : "GAGAL", millis() - t0);
}

void ledSet(bool on) { digitalWrite(PIN_LED, (on ^ LED_ACTIVE_LOW) ? HIGH : LOW); }

void printMac(const uint8_t *m) {
  Serial.printf("%02X:%02X:%02X:%02X:%02X:%02X", m[0], m[1], m[2], m[3], m[4], m[5]);
}

const char *keyOf(int i) { return i == 0 ? "mac1" : i == 1 ? "mac2" : "mac3"; }
const char *kkeyOf(int i) { return i == 0 ? "key1" : i == 1 ? "key2" : "key3"; }
const char *ekeyOf(int i) { return i == 0 ? "ep1" : i == 1 ? "ep2" : "ep3"; }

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
  if (prefs.isKey(kkeyOf(i))) prefs.remove(kkeyOf(i));
  if (prefs.isKey(ekeyOf(i))) prefs.remove(ekeyOf(i));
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

void hsCancel() {  // batalkan jabat tangan yang sedang berjalan
  if (hsActive && findJudge(hsMac) < 0) esp_now_del_peer(hsMac);  // buang peer sementara
  hsActive = false;
  memset(hsKey, 0, sizeof(hsKey));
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
    hsCancel();
    pairSlot = c[5] - '1';
    haveCand = false;
    pairUntil = millis() + PAIR_WINDOW_MS;
    Serial.printf("[pair] Juri %d: menunggu controller (30 detik)\n", pairSlot + 1);
  } else if (strcmp(c, "LIST") == 0) {
    listJudges();
  } else if (strcmp(c, "BATAL") == 0) {
    hsCancel();
    pairSlot = -1;
    Serial.println("[pair] dibatalkan");
  } else if (strcmp(c, "HAPUS") == 0) {
    hsCancel();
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

void sendRsp() {  // jawaban pairing; peer sementara dibuat bila belum ada
  addPeer(hsMac);
  esp_now_send(hsMac, (uint8_t *)&hsRsp, sizeof(hsRsp));
}

void sendFin(int i) {  // penutup pairing: bukti receiver juga memegang kunci
  PairTag f = { {'D', 'S', 'S', 'P'}, 2, 4, {0}, {0} };
  memcpy(f.nonceC, judges[i].nonceC, 8);
  pairTag(judges[i].key, 'F', judges[i].nonceC, judges[i].nonceR, f.tag);
  esp_now_send(judges[i].mac, (uint8_t *)&f, sizeof(f));
}

void startHandshake() {  // dipanggil sekali setelah satu controller ditemukan
  EcKey k;
  uint8_t secret[32], own[6];
  int slot = pairSlot;
  pairSlot = -1;
  esp_read_mac(own, ESP_MAC_WIFI_STA);
  hsRsp = PairRsp{ {'D', 'S', 'S', 'P'}, 2, 2, (uint8_t)(slot + 1), {0}, {0}, {0} };
  memcpy(hsRsp.nonceC, candNonce, 8);
  esp_fill_random(hsRsp.nonceR, 8);
  bool ok = ecGen(k);
  if (ok) { memcpy(hsRsp.pubR, k.pub, 65); ok = ecShared(k, candPub, secret); }
  ecFree(k);
  if (ok) ok = deriveKey(secret, hsRsp.nonceC, hsRsp.nonceR, candMac, own, hsKey);
  memset(secret, 0, sizeof(secret));
  if (!ok) { Serial.println("[pair] GAGAL: kunci tidak bisa dibuat, ulangi"); return; }
  memcpy(hsMac, candMac, 6);
  hsSlot = slot;
  hsActive = true;
  hsUntil = millis() + 10000;
  sendRsp();
  Serial.println("[pair] bertukar kunci dengan controller...");
}

void handleConf(const Pkt &p) {  // konfirmasi controller (22 byte)
  PairTag m;
  memcpy(&m, p.data, sizeof(m));
  if (memcmp(m.magic, "DSSP", 4) != 0 || m.version != 2 || m.type != 3) return;
  uint8_t want[8];
  if (hsActive && memcmp(hsMac, p.mac, 6) == 0 && memcmp(hsRsp.nonceC, m.nonceC, 8) == 0) {
    pairTag(hsKey, 'C', hsRsp.nonceC, hsRsp.nonceR, want);
    if (!ctEqual(want, m.tag, 8)) return;  // konfirmasi salah: abaikan
    int i = hsSlot;
    setSlot(i, hsMac);
    judges[i].hasKey = true;
    memcpy(judges[i].key, hsKey, 32);
    memcpy(judges[i].nonceC, hsRsp.nonceC, 8);
    memcpy(judges[i].nonceR, hsRsp.nonceR, 8);
    prefs.putBytes(kkeyOf(i), hsKey, 32);
    hsActive = false;
    memset(hsKey, 0, sizeof(hsKey));
    sendFin(i);
    Serial.printf("[pair] Juri %d terpasang: ", i + 1);
    printMac(judges[i].mac);
    Serial.println();
    return;
  }
  int j = findJudge(p.mac);  // sudah terpasang, tetapi penutup tidak sampai: kirim lagi
  if (j >= 0 && judges[j].hasKey && memcmp(judges[j].nonceC, m.nonceC, 8) == 0) {
    pairTag(judges[j].key, 'C', judges[j].nonceC, judges[j].nonceR, want);
    if (ctEqual(want, m.tag, 8)) sendFin(j);
  }
}

void handlePair(const Pkt &p) {  // permintaan pairing controller (79 byte)
  PairReq m;
  memcpy(&m, p.data, sizeof(m));
  if (memcmp(m.magic, "DSSP", 4) != 0 || m.version != 2 || m.type != 1) return;
  if (hsActive && memcmp(hsMac, p.mac, 6) == 0 && memcmp(hsRsp.nonceC, m.nonceC, 8) == 0) { sendRsp(); return; }  // jawaban tidak sampai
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
  memcpy(candNonce, m.nonceC, 8);
  memcpy(candPub, m.pubC, 65);
}

// jendela anti putar ulang: 0 = baru, 1 = duplikat, 2 = ditolak (nomor 0 atau lebih lama dari 32 nomor)
static int winCheck(uint32_t &hi, uint32_t &bm, uint32_t seq) {
  if (seq == 0) return 2;
  if (seq > hi) {
    uint32_t d = seq - hi;
    bm = (d >= 32) ? 0 : (bm << d);
    bm |= 1;
    hi = seq;
    return 0;
  }
  uint32_t d = hi - seq;
  if (d >= 32) return 2;
  if (bm & (1u << d)) return 1;
  bm |= (1u << d);
  return 0;
}

void handleData(const Pkt &p) {  // pesan data v2 bertanda tangan (24 byte)
  int j = findJudge(p.mac);
  if (j < 0 || !judges[j].hasKey) return;
  Judge &g = judges[j];
  DMsg m;
  memcpy(&m, p.data, sizeof(m));
  uint8_t want[8];
  dataTag(g.key, 'D', p.data, 16, want);
  if (m.ver != 2 || !ctEqual(want, m.tag, 8)) {  // palsu atau rusak: dibuang tanpa balasan
    static unsigned long lastBad = 0;
    if (millis() - lastBad > 5000) { lastBad = millis(); Serial.printf("[J%d] pesan ditolak (tanda salah)\n", j + 1); }
    return;
  }
  if (m.epoch < g.epoch) return;             // dari controller yang sudah dinyalakan ulang: pesan lama
  if (m.epoch > g.epoch) {                   // controller baru menyala: epoch baru
    g.epoch = m.epoch;
    g.hi = 0; g.bm = 0;
    g.unique = 0; g.dup = 0; g.pressed = 0;
    prefs.putUInt(ekeyOf(j), g.epoch);
    Serial.printf("[J%d] sesi baru\n", j + 1);
  }
  int w = winCheck(g.hi, g.bm, m.seq);
  if (w == 2) return;
  DAck a = { 2, m.action, {0, 0}, m.epoch, m.seq, {0} };
  dataTag(g.key, 'A', (const uint8_t *)&a, 12, a.tag);
  if (esp_now_send(g.mac, (uint8_t *)&a, sizeof(a)) != ESP_OK)  // selalu dibalas, termasuk duplikat
    Serial.printf("[J%d] gagal mengirim balasan #%lu\n", j + 1, (unsigned long)m.aux);
  if (w == 1) {                              // duplikat: jangan sentuh status online
    if (m.action < 6) {
      g.dup++;
      Serial.printf("[J%d] duplikat #%lu RSSI=%d\n", j + 1, (unsigned long)m.aux, p.rssi);
    }
    return;
  }
  g.lastSeen = millis();
  if (!g.online) { g.online = true; Serial.printf("[J%d] TERHUBUNG\n", j + 1); }
  if (m.action == 255) { g.pressed = m.aux; g.battery = m.bat; return; }  // detak: jumlah tekanan dan baterai
  if (m.action >= 6) return;
  g.unique++;
  if (m.aux > g.pressed) g.pressed = m.aux;
  Serial.printf("J%d %s #%lu RSSI=%d\n", j + 1, ACT_NAME[m.action], (unsigned long)m.aux, p.rssi);
  ledSet(true);
  ledOffAt = millis() + 150;
}

void handleMsg(const Pkt &p) {
  int j = findJudge(p.mac);
  if (j < 0) return;                         // controller tidak dikenal diabaikan
  if (judges[j].hasKey || !ALLOW_LEGACY) return;  // joystick berkunci hanya boleh memakai pesan bertanda tangan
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
  if (len != (int)sizeof(Msg) && len != (int)sizeof(PairReq) && len != (int)sizeof(PairTag) && len != (int)sizeof(DMsg)) return;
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
  cryptoSelfTest();
  ecdhSelfTest();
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
      if (prefs.isKey(kkeyOf(i)) && prefs.getBytes(kkeyOf(i), judges[i].key, 32) == 32) judges[i].hasKey = true;
      judges[i].epoch = prefs.getUInt(ekeyOf(i), 0);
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
    if (p.len == (int)sizeof(PairReq)) handlePair(p);
    else if (p.len == (int)sizeof(PairTag)) handleConf(p);
    else if (p.len == (int)sizeof(DMsg)) handleData(p);
    else handleMsg(p);
  }

  if (pairSlot >= 0 && haveCand && millis() - candAt >= PAIR_COLLECT_MS) {
    startHandshake();
  } else if (pairSlot >= 0 && !haveCand && millis() > pairUntil) {
    pairSlot = -1;
    Serial.println("[pair] waktu habis, tidak ada controller");
  }
  if (hsActive && millis() > hsUntil) {
    hsCancel();
    Serial.println("[pair] GAGAL: controller tidak mengonfirmasi, ulangi");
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

  if (pairSlot >= 0 || hsActive) ledSet((millis() / 250) % 2);                 // kedip selama pairing
  else if (millis() > ledOffAt) ledSet(false);
}