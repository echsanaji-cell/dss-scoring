// Controller juri DSS dengan pairing (ESP32-C3 SuperMini)
#include <WiFi.h>
#include <esp_now.h>
#include <esp_wifi.h>
#include <Preferences.h>
#include <esp_mac.h>
#include <WebServer.h>
#include <Update.h>
#include "psa/crypto.h"
#include <esp_random.h>


const uint8_t CHANNEL = 11;
const int PIN_LED = 5;  // LED kuning + resistor 330 ohm ke GND: menyala = terhubung ke receiver

// aksi 0..5 = Chung +1/+2/+3, Hong +1/+2/+3; 255 = detak (heartbeat)
const int BTN_PIN[6] = {4, 3, 1, 10, 6, 7};
const char *BTN_NAME[6] = {"Chung +1", "Chung +2", "Chung +3", "Hong +1", "Hong +2", "Hong +3"};

const int MAX_TRIES = 15;            // percobaan kirim per tekanan
const unsigned long RETRY_MS = 30;   // jeda antar percobaan (ditambah acak 0-9 ms)

struct __attribute__((packed)) Msg { uint8_t judge; uint8_t action; uint16_t session; uint32_t seq; };
struct __attribute__((packed)) Ack { uint8_t type; uint8_t action; uint16_t session; uint32_t seq; };  // type 0xA5
// pairing v2 (ECDH): tipe 1 = permintaan controller, 2 = jawaban receiver, 3 = konfirmasi controller, 4 = penutup receiver
struct __attribute__((packed)) PairReq { char magic[4]; uint8_t version; uint8_t type; uint8_t nonceC[8]; uint8_t pubC[65]; };
struct __attribute__((packed)) PairRsp { char magic[4]; uint8_t version; uint8_t type; uint8_t judge; uint8_t nonceC[8]; uint8_t nonceR[8]; uint8_t pubR[65]; };
struct __attribute__((packed)) PairTag { char magic[4]; uint8_t version; uint8_t type; uint8_t nonceC[8]; uint8_t tag[8]; };
// data v2: 24 byte controller ke receiver, balasan 20 byte; tag = 8 byte pertama HMAC-SHA256(kunci sesi, label | isi sebelum tag)
struct __attribute__((packed)) DMsg { uint8_t ver; uint8_t action; uint8_t bat; uint8_t pad; uint32_t epoch; uint32_t seq; uint32_t aux; uint8_t tag[8]; };
struct __attribute__((packed)) DAck { uint8_t ver; uint8_t action; uint8_t pad[2]; uint32_t epoch; uint32_t seq; uint8_t tag[8]; };
struct Pend { volatile bool used; uint8_t action; uint32_t seq; uint32_t aux; uint8_t tries; unsigned long next; };
struct EcKey { psa_key_id_t id; uint8_t pub[65]; };  // pub = titik tidak terkompresi 0x04||X||Y

Pend pend[8];
Preferences prefs;
uint8_t BROADCAST[] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
uint8_t rxMac[6], newMac[6], sessKey[32];
bool paired = false, hasKey = false;
volatile bool pairing = false, gotRsp = false, gotFin = false;
PairRsp rspMsg;
PairTag finMsg;
uint8_t pairNonceC[8];
uint16_t session = 1;
uint32_t epoch = 0, txSeq = 0;  // epoch = penghitung boot di flash; txSeq = nomor pesan v2
volatile uint32_t hbSeq = 0;      // nomor detak terakhir yang dikirim
uint32_t pressCount = 0, pressFailed = 0, retryCount = 0;
volatile uint32_t pressAcked = 0;
bool lastRaw[6], stable[6];
unsigned long lastChange[6];
unsigned long lastHb = 0, lastStat = 0, flashUntil = 0;
volatile unsigned long lastAck = 0;
bool wasConnected = false;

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

bool ecSelfOk = false;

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
  ecSelfOk = ok;
}

bool connected() { return lastAck && millis() - lastAck < 2500; }

// ----- baterai: pembagi tegangan 2 x 100k ke pin 0, LED hijau (pin 20) dan merah (pin 21) -----
const int PIN_BAT = 0;
const int PIN_LED_G = 20, PIN_LED_R = 21;
const float BAT_CAL = 1.04;  // koreksi: tegangan multimeter dibagi tegangan [baterai] di Serial Monitor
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
  return esp_now_is_peer_exist(mac) || esp_now_add_peer(&peer) == ESP_OK;
}

void rawSend(uint8_t action, uint32_t seq, uint32_t aux) {
  if (!hasKey) {  // pairing lama (tanpa kunci): pesan v1, seq = nomor tekanan
    Msg m = { (uint8_t)(action == 255 ? batPct : 0), action, session, seq };  // detak membawa persen baterai
    esp_now_send(rxMac, (uint8_t *)&m, sizeof(m));
    return;
  }
  DMsg m = { 2, action, (uint8_t)(action == 255 ? batPct : 0), 0, epoch, seq, aux, {0} };  // aux = jumlah/nomor tekanan
  dataTag(sessKey, 'D', (const uint8_t *)&m, 16, m.tag);
  esp_now_send(rxMac, (uint8_t *)&m, sizeof(m));
}

void onRecv(const esp_now_recv_info_t *info, const uint8_t *data, int len) {
  if (pairing) {
    if (!gotRsp && len == (int)sizeof(PairRsp)) {  // jawaban receiver
      PairRsp r;
      memcpy(&r, data, sizeof(r));
      if (memcmp(r.magic, "DSSP", 4) != 0 || r.version != 2 || r.type != 2 || memcmp(r.nonceC, pairNonceC, 8) != 0) return;
      memcpy(&rspMsg, &r, sizeof(r));
      memcpy(newMac, info->src_addr, 6);
      gotRsp = true;
    } else if (gotRsp && !gotFin && len == (int)sizeof(PairTag)) {  // penutup receiver
      PairTag f;
      memcpy(&f, data, sizeof(f));
      if (memcmp(f.magic, "DSSP", 4) != 0 || f.version != 2 || f.type != 4 || memcmp(f.nonceC, pairNonceC, 8) != 0) return;
      if (memcmp(info->src_addr, newMac, 6) != 0) return;
      memcpy(&finMsg, &f, sizeof(f));
      gotFin = true;
    }
    return;
  }
  if (!paired || memcmp(info->src_addr, rxMac, 6) != 0) return;
  uint8_t action;
  uint32_t seq;
  if (hasKey && len == (int)sizeof(DAck)) {  // balasan v2 bertanda tangan
    DAck d;
    memcpy(&d, data, sizeof(d));
    uint8_t want[8];
    dataTag(sessKey, 'A', data, 12, want);
    if (d.ver != 2 || d.epoch != epoch || !ctEqual(want, d.tag, 8)) return;
    action = d.action;
    seq = d.seq;
    if (action == 255) {  // balasan detak hanya sah untuk detak terakhir (balasan rekaman tidak menghidupkan status)
      if (seq == hbSeq) lastAck = millis();
      return;
    }
    for (int i = 0; i < 8; i++) {
      if (pend[i].used && pend[i].seq == seq) { pend[i].used = false; pressAcked++; lastAck = millis(); }
    }
    return;
  }
  if (hasKey || len != (int)sizeof(Ack)) return;  // joystick berkunci tidak menerima balasan v1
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
  EcKey k;
  if (!ecGen(k)) { Serial.println("[pair] gagal membuat kunci"); return; }
  PairReq q = { {'D', 'S', 'S', 'P'}, 2, 1, {0}, {0} };
  esp_fill_random(pairNonceC, 8);
  memcpy(q.nonceC, pairNonceC, 8);
  memcpy(q.pubC, k.pub, 65);
  gotRsp = false;
  gotFin = false;
  pairing = true;
  unsigned long start = millis(), lastReq = 0;
  while (!gotRsp && millis() - start < 30000) {  // 1) siarkan permintaan sampai receiver menjawab
    if (millis() - lastReq >= 300) {
      lastReq = millis();
      esp_now_send(BROADCAST, (uint8_t *)&q, sizeof(q));
    }
    digitalWrite(PIN_LED, (millis() / 100) % 2);  // kedip cepat
    delay(5);
  }
  bool ok = false;
  uint8_t key[32] = {0};
  if (gotRsp) {
    uint8_t secret[32], own[6];
    esp_read_mac(own, ESP_MAC_WIFI_STA);
    ok = ecShared(k, rspMsg.pubR, secret) && deriveKey(secret, pairNonceC, rspMsg.nonceR, own, newMac, key);
    memset(secret, 0, sizeof(secret));
    if (ok) ok = addPeer(newMac);
    if (ok) {  // 2) kirim konfirmasi sampai penutup receiver diterima (maksimal 5 detik)
      PairTag c = { {'D', 'S', 'S', 'P'}, 2, 3, {0}, {0} };
      memcpy(c.nonceC, pairNonceC, 8);
      pairTag(key, 'C', pairNonceC, rspMsg.nonceR, c.tag);
      unsigned long t1 = millis(), lastC = 0;
      while (!gotFin && millis() - t1 < 5000) {
        if (millis() - lastC >= 200) {
          lastC = millis();
          esp_now_send(newMac, (uint8_t *)&c, sizeof(c));
        }
        digitalWrite(PIN_LED, (millis() / 100) % 2);
        delay(5);
      }
      ok = false;
      if (gotFin) {  // 3) periksa bukti dari receiver
        uint8_t want[8];
        pairTag(key, 'F', pairNonceC, rspMsg.nonceR, want);
        ok = ctEqual(want, finMsg.tag, 8);
      }
    }
  }
  pairing = false;
  ecFree(k);
  digitalWrite(PIN_LED, LOW);
  if (ok) {
    memcpy(rxMac, newMac, 6);
    memcpy(sessKey, key, 32);
    paired = true;
    hasKey = true;
    prefs.putBytes("rx", rxMac, 6);
    prefs.putBytes("key", sessKey, 32);
    Serial.printf("[pair] berhasil, controller ini Juri %u\n", (unsigned)rspMsg.judge);
  } else {
    Serial.println("[pair] gagal, pairing lama tidak diubah");
  }
  memset(key, 0, sizeof(key));
}

void sendPress(uint8_t action) {
  uint32_t n = ++pressCount;
  uint32_t s = hasKey ? ++txSeq : n;  // v2: nomor pesan; v1: nomor tekanan
  Serial.printf("tekan #%lu %s\n", (unsigned long)n, BTN_NAME[action]);
  rawSend(action, s, n);
  for (int i = 0; i < 8; i++) {
    if (!pend[i].used) {
      pend[i].action = action;
      pend[i].seq = s;
      pend[i].aux = n;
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

  cryptoSelfTest();

  // Chung +3 dan Hong +3 ditahan saat dinyalakan = mode update firmware
  if (digitalRead(BTN_PIN[2]) == LOW && digitalRead(BTN_PIN[5]) == LOW) runOta();

  ecdhSelfTest();
  if (ecSelfOk) {  // OK = LED kuning kedip cepat 3 kali; GAGAL = LED merah menyala 3 detik
    for (int i = 0; i < 3; i++) { digitalWrite(PIN_LED, HIGH); delay(150); digitalWrite(PIN_LED, LOW); delay(150); }
    delay(700);
  } else {
    digitalWrite(PIN_LED_R, HIGH); delay(3000); digitalWrite(PIN_LED_R, LOW);
  }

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
  hasKey = prefs.isKey("key") && prefs.getBytes("key", sessKey, 32) == 32;
  epoch = prefs.getUInt("epoch", 0) + 1;  // penghitung boot: pesan lama dari boot sebelumnya ditolak receiver
  prefs.putUInt("epoch", epoch);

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
        Serial.printf("GAGAL #%lu %s (tidak ada balasan)\n", (unsigned long)pend[i].aux, BTN_NAME[pend[i].action]);
      } else {
        rawSend(pend[i].action, pend[i].seq, pend[i].aux);
        pend[i].tries++;
        retryCount++;
        pend[i].next = millis() + RETRY_MS + random(0, 10);
      }
    }
  }

  if (millis() - lastHb >= 1000) {  // detak: berisi jumlah tekanan
    lastHb = millis();
    hbSeq = hasKey ? ++txSeq : pressCount;
    rawSend(255, hbSeq, pressCount);
  }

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