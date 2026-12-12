// ESP32 WiFi Repeater (NAT) dengan panel web
// - Mode AP+STA: terhubung ke WiFi sumber, memancarkan hotspot sendiri, internet diteruskan via NAPT
// - Panel web: http://10.10.N.1 (dari hotspot) — IP hotspot bisa diatur di panel, bawaan 10.10.10.1;
//   kalau bentrok dengan WiFi sumber, oktet ke-3 otomatis dinaikkan
// - Login panel: user "admin", password default "admin12345" (wajib diganti saat login pertama)
// - Reset pabrik: tahan tombol BOOT 5 detik, atau lewat panel web
//
// Versi 2:
// - Batas klien hotspot bisa diatur 1-10 (bawaan 8)
// - Update firmware lewat web (OTA) dengan rollback otomatis kalau firmware baru tidak sehat
//     panel -> "Update firmware", atau skrip ~/esp32-tools/ota_update.sh di Pi
// - Sampai 3 WiFi sumber berurutan prioritas, pindah otomatis, kembali ke sumber utama kalau muncul lagi
// - Cegah loop: unit tidak mau tersambung ke unit yang (lewat rantai) tersambung ke dirinya sendiri
// - Pemindaian WiFi async (panel tidak membeku)
// - Hotspot tidak dikonfigurasi ulang setiap tersambung, hanya kalau DNS sumber berubah
// - Versi otomatis (versi dasar + hash git + tanggal build), file firmware dicek chip & ukurannya
// - Hostname unik (repeater-xxxxxx dari MAC) atau nama unit dari panel, plus mDNS: http://<nama>.local
// - Watchdog: loop macet -> restart; internet putus -> sambung ulang, pindah sumber, restart (bisa diatur)
// - Status lengkap: daftar klien, internet, RAM, suhu chip, daya pancar (bisa diatur), info firmware
// - Keamanan: token CSRF untuk semua POST, wajib ganti password admin bawaan,
//   opsi "panel hanya dari sisi hotspot"

#include <Arduino.h>
#include <WiFi.h>
#include <WebServer.h>
#include <Preferences.h>
#include <HTTPClient.h>
#include <Update.h>
#include <esp_ota_ops.h>
#include <esp_partition.h>
#include <esp_mac.h>
#include <ESPmDNS.h>
#include <esp_wifi.h>
#include <esp_netif.h>

// FW_VERSION dan FW_BUILD diisi otomatis oleh scripts/versioning.py (versi + hash git + tanggal build)
#ifndef FW_VERSION
#define FW_VERSION "2.0.0+dev"
#endif
#ifndef FW_BUILD
#define FW_BUILD __DATE__ " " __TIME__
#endif

// ID chip di header image (esp_image_header_t.chip_id): ESP32=0, S2=2, C3=5, S3=9
#ifdef CONFIG_IDF_FIRMWARE_CHIP_ID
#define MY_CHIP_ID CONFIG_IDF_FIRMWARE_CHIP_ID
#elif CONFIG_IDF_TARGET_ESP32S3
#define MY_CHIP_ID 9
#elif CONFIG_IDF_TARGET_ESP32C3
#define MY_CHIP_ID 5
#elif CONFIG_IDF_TARGET_ESP32S2
#define MY_CHIP_ID 2
#else
#define MY_CHIP_ID 0
#endif

#if CONFIG_IDF_TARGET_ESP32C3
#define RESET_PIN 9
#else
#define RESET_PIN 0
#endif

#ifndef LED_PIN
#define LED_PIN 2  // LED biru onboard ESP32 DevKit
#endif
#define LED_ON HIGH
#define LED_OFF LOW

#define MAX_SRC 3                        // jumlah WiFi sumber (utama + cadangan)
#define MAX_CLI_LIMIT 10                 // batas atas klien hotspot
#define DEF_MAX_CLI 8                    // bawaan klien hotspot
#define CONNECT_TIMEOUT 15000UL          // lama mencoba satu sumber sebelum pindah ke berikutnya
#define LOOP_BLOCK_MS (10UL * 60000UL)   // sumber yang membentuk loop diblokir 10 menit
#define FAIL_BLOCK_MS (5UL * 60000UL)    // sumber yang gagal tidak dicoba lagi oleh "kembali ke utama" selama 5 menit
#define PRIMARY_CHECK_MS (5UL * 60000UL) // saat di sumber cadangan, cek sumber utama tiap 5 menit
#define CHAIN_REFRESH_MS 60000UL         // cek ulang rantai (deteksi loop) tiap 60 detik
#define OTA_MAX_TRIES 3                  // boot gagal berturut-turut sebelum rollback
#define OTA_CONFIRM_MS (3UL * 60000UL)   // firmware baru harus terbukti sehat dalam 3 menit
#define OTA_HEALTHY_UPTIME 90000UL       // atau hidup stabil 90 detik dengan hotspot + loop berjalan
#define LOOP_STALL_MS 60000UL            // loop() macet lebih dari 60 detik -> restart
#define WD_STABLE_MS (10UL * 60000UL)    // internet stabil 10 menit -> hitungan restart watchdog direset

static const IPAddress AP_MASK(255, 255, 255, 0);
static const char *DEF_AP_SSID = "ESP32_Repeater";
static const char *DEF_AP_PASS = "12345678";
static const char *DEF_ADMIN_PASS = "admin12345";

struct Config {
  String srcSsid[MAX_SRC], srcPass[MAX_SRC];
  String apSsid, apPass, adminPass;
  uint32_t apIpU;  // IP hotspot/gateway (subnet /24)
  uint8_t maxCli;
  bool apOnly;     // panel hanya bisa dibuka dari sisi hotspot
  String unitName; // hostname + nama mDNS (kosong = repeater-xxxxxx dari MAC)
  uint8_t txPow;   // daya pancar, satuan 0,25 dBm (nilai wifi_power_t), bawaan 78 = 19,5 dBm
  // Watchdog internet (0 = tahap dimatikan)
  uint16_t wdInt;  // interval cek internet, detik
  uint16_t wdRc;   // putus sekian menit -> sambung ulang sumber
  uint16_t wdSw;   // putus sekian menit -> pindah ke sumber cadangan
  uint16_t wdRs;   // putus sekian menit -> restart (dengan jeda yang makin panjang)
} cfg;

Preferences prefs;
WebServer server(80);
String myId;       // MAC STA tanpa titik dua, identitas unit di rantai
String csrfToken;  // acak tiap boot, wajib ada di setiap POST

volatile bool gotIp = false;
volatile bool staLostEvt = false;
volatile bool staUp = false;
bool naptOn = false;
unsigned long restartAt = 0;
volatile unsigned long loopBeat = 0;

// Watchdog internet
volatile bool inetOk = false;
volatile unsigned long inetLastCheck = 0;  // millis() cek terakhir (0 = belum pernah)
volatile unsigned long inetLastOk = 0;     // millis() terakhir internet terbukti jalan
uint8_t wdStage = 0;                       // tahap pemulihan yang sudah dijalankan sejak internet putus
String wdLastAction = "-";
unsigned long wdLastActionAt = 0;
// Bertahan saat restart lunak: jumlah restart oleh watchdog internet, untuk jeda yang makin panjang
RTC_NOINIT_ATTR uint32_t wdRestartMagic;
RTC_NOINIT_ATTR uint32_t wdRestartCount;
RTC_NOINIT_ATTR uint32_t lastResetWasWd;

// Status pengelola koneksi sumber
int8_t curSrc = -1;
unsigned long attemptAt = 0;
unsigned long loopUntil[MAX_SRC] = {0};
unsigned long failUntil[MAX_SRC] = {0};
unsigned long lastPrimaryCheck = 0;
unsigned long lastChainCheck = 0;
String upChain;  // rantai unit di atas kita (dari gateway), dipisah koma

// Pemindaian
enum ScanOwner { SCAN_IDLE, SCAN_USER, SCAN_BG };
ScanOwner scanOwner = SCAN_IDLE;

// OTA
bool otaAuthed = false;
bool otaFirstChunk = false;
String otaErr;
volatile bool otaPending = false;  // firmware ini baru dipasang lewat OTA dan belum terbukti sehat
bool otaRolledBack = false;        // firmware terakhir gagal dan sudah dikembalikan

// ---------- Util ----------
bool timeBefore(unsigned long until) { return until && (long)(until - millis()) > 0; }

String htmlEsc(const String &s) {
  String o;
  o.reserve(s.length() + 8);
  for (char c : s) {
    switch (c) {
      case '&': o += "&amp;"; break;
      case '<': o += "&lt;"; break;
      case '>': o += "&gt;"; break;
      case '"': o += "&quot;"; break;
      case '\'': o += "&#39;"; break;
      default: o += c;
    }
  }
  return o;
}

String jsonEsc(const String &s) {
  String o;
  o.reserve(s.length() + 8);
  for (char c : s) {
    if (c == '"' || c == '\\') { o += '\\'; o += c; }
    else if ((uint8_t)c < 0x20) { char b[7]; snprintf(b, sizeof(b), "\\u%04x", c); o += b; }
    else o += c;
  }
  return o;
}

String randomHex(int bytes) {
  String s;
  for (int i = 0; i < bytes; i++) {
    char b[3];
    snprintf(b, sizeof(b), "%02x", (unsigned)(esp_random() & 0xff));
    s += b;
  }
  return s;
}

// ---------- Konfigurasi ----------
String keyS(int i) { return i == 0 ? String("sta_ssid") : "sta_ssid" + String(i + 1); }
String keyP(int i) { return i == 0 ? String("sta_pass") : "sta_pass" + String(i + 1); }

void loadConfig() {
  prefs.begin("rep", false);  // rw: buat namespace kalau belum ada
  for (int i = 0; i < MAX_SRC; i++) {
    cfg.srcSsid[i] = prefs.getString(keyS(i).c_str(), "");
    cfg.srcPass[i] = prefs.getString(keyP(i).c_str(), "");
  }
  cfg.apSsid = prefs.getString("ap_ssid", DEF_AP_SSID);
  cfg.apPass = prefs.getString("ap_pass", DEF_AP_PASS);
  if (prefs.isKey("ap_ip")) cfg.apIpU = prefs.getUInt("ap_ip");
  else cfg.apIpU = (uint32_t)IPAddress(10, 10, prefs.isKey("ap_net") ? prefs.getUChar("ap_net", 10) : 10, 1);
  cfg.adminPass = prefs.getString("admin_pass", DEF_ADMIN_PASS);
  cfg.maxCli = prefs.getUChar("max_cli", DEF_MAX_CLI);
  if (cfg.maxCli < 1 || cfg.maxCli > MAX_CLI_LIMIT) cfg.maxCli = DEF_MAX_CLI;
  cfg.apOnly = prefs.getBool("ap_only", false);
  cfg.unitName = prefs.getString("unit_name", "");
  cfg.txPow = prefs.getUChar("tx_pow", 78);
  cfg.wdInt = prefs.getUShort("wd_int", 30);
  cfg.wdRc = prefs.getUShort("wd_rc", 2);
  cfg.wdSw = prefs.getUShort("wd_sw", 5);
  cfg.wdRs = prefs.getUShort("wd_rs", 15);
  prefs.end();
}

void saveConfig() {
  prefs.begin("rep", false);
  for (int i = 0; i < MAX_SRC; i++) {
    prefs.putString(keyS(i).c_str(), cfg.srcSsid[i]);
    prefs.putString(keyP(i).c_str(), cfg.srcPass[i]);
  }
  prefs.putString("ap_ssid", cfg.apSsid);
  prefs.putString("ap_pass", cfg.apPass);
  prefs.putString("admin_pass", cfg.adminPass);
  prefs.putUInt("ap_ip", cfg.apIpU);
  prefs.putUChar("max_cli", cfg.maxCli);
  prefs.putBool("ap_only", cfg.apOnly);
  prefs.putString("unit_name", cfg.unitName);
  prefs.putUChar("tx_pow", cfg.txPow);
  prefs.putUShort("wd_int", cfg.wdInt);
  prefs.putUShort("wd_rc", cfg.wdRc);
  prefs.putUShort("wd_sw", cfg.wdSw);
  prefs.putUShort("wd_rs", cfg.wdRs);
  prefs.end();
}

void factoryReset() {
  Serial.println("[RESET] Menghapus semua pengaturan...");
  prefs.begin("rep", false);
  prefs.clear();
  prefs.end();
  delay(300);
  ESP.restart();
}

bool hasSrc() {
  for (int i = 0; i < MAX_SRC; i++)
    if (cfg.srcSsid[i].length()) return true;
  return false;
}

// Nama unit: huruf kecil, angka, tanda minus; 1-32 karakter; tidak diawali/diakhiri minus
bool validUnitName(const String &n) {
  if (!n.length() || n.length() > 32 || n[0] == '-' || n[n.length() - 1] == '-') return false;
  for (char c : n)
    if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-')) return false;
  return true;
}
String defaultUnitName() {
  uint8_t m[6];
  esp_read_mac(m, ESP_MAC_WIFI_STA);
  char b[20];
  snprintf(b, sizeof(b), "repeater-%02x%02x%02x", m[3], m[4], m[5]);
  return b;
}
String hostName() { return cfg.unitName.length() ? cfg.unitName : defaultUnitName(); }

bool defaultAdminPass() { return cfg.adminPass == DEF_ADMIN_PASS; }

// ---------- Jaringan ----------
IPAddress apIp() { return IPAddress(cfg.apIpU); }
IPAddress dhcpStart() {
  IPAddress a = apIp();
  return IPAddress(a[0], a[1], a[2], a[3] <= 150 ? a[3] + 1 : 2);
}
bool isPrivateIp(const IPAddress &a) {
  return a[0] == 10 || (a[0] == 172 && a[1] >= 16 && a[1] <= 31) || (a[0] == 192 && a[1] == 168);
}
bool inApSubnet(const IPAddress &ip) {
  IPAddress a = apIp();
  return ip[0] == a[0] && ip[1] == a[1] && ip[2] == a[2];
}
String panelUrl() { return "http://" + apIp().toString(); }

// Kalau WiFi sumber memakai subnet yang sama dengan hotspot kita (mis. ESP dirantai ke ESP lain),
// routing bentrok -> pindah ke subnet berikutnya, simpan, lalu restart.
bool fixSubnetConflict() {
  IPAddress ip = WiFi.localIP();
  if (!inApSubnet(ip)) return false;
  IPAddress a = apIp();
  IPAddress n(a[0], a[1], a[2] == 255 ? 0 : a[2] + 1, a[3]);
  cfg.apIpU = (uint32_t)n;
  prefs.begin("rep", false);
  prefs.putUInt("ap_ip", cfg.apIpU);
  prefs.end();
  Serial.printf("[AP] Subnet bentrok dengan WiFi sumber (%s) -> hotspot pindah ke %s, restart\n", ip.toString().c_str(),
                n.toString().c_str());
  restartAt = millis() + 500;
  return true;
}

// Konfigurasi IP/DHCP hotspot. Hanya dijalankan ulang kalau DNS berubah (atau dipaksa),
// supaya klien yang sudah tersambung tidak terputus setiap ESP32 tersambung ulang ke sumber.
void applyApNetwork(bool force) {
  static uint32_t curDns = 0;
  IPAddress dns = WiFi.dnsIP(0);
  if (dns == IPAddress(0, 0, 0, 0)) {
    if (!force) return;  // belum dapat DNS dari sumber, pertahankan yang lama
    dns = IPAddress(8, 8, 8, 8);
  }
  if (!force && (uint32_t)dns == curDns) return;
  curDns = (uint32_t)dns;
  WiFi.softAPConfig(apIp(), apIp(), AP_MASK, dhcpStart(), dns);
  naptOn = false;  // diaktifkan (ulang) oleh ensureNapt() setelah AP benar-benar jalan
  Serial.printf("[AP] DNS klien -> %s\n", dns.toString().c_str());
}

void ensureNapt() {
  static unsigned long lastTry = 0;
  if (naptOn || millis() - lastTry < 1000) return;
  lastTry = millis();
  if (!WiFi.AP.started()) return;
  naptOn = WiFi.AP.enableNAPT(true);
  if (naptOn) Serial.println("[AP] NAPT aktif");
}

void onWiFiEvent(arduino_event_id_t event, arduino_event_info_t info) {
  switch (event) {
    case ARDUINO_EVENT_WIFI_STA_GOT_IP:
      gotIp = true;
      break;
    case ARDUINO_EVENT_WIFI_STA_DISCONNECTED:
      staLostEvt = true;
      Serial.printf("[STA] Terputus (alasan %d)\n", info.wifi_sta_disconnected.reason);
      break;
    case ARDUINO_EVENT_WIFI_AP_STACONNECTED:
      Serial.println("[AP] Klien masuk");
      break;
    case ARDUINO_EVENT_WIFI_AP_STADISCONNECTED:
      Serial.println("[AP] Klien keluar");
      break;
    default:
      break;
  }
}

// ---------- OTA: pemeriksaan kesehatan dan rollback ----------
// Setelah OTA berhasil, NVS "ota" menyimpan: prev = partisi lama, new = partisi baru, try = jumlah boot.
// Setiap boot dari partisi baru menaikkan "try". Kalau firmware baru terbukti sehat (hotspot jalan,
// loop berjalan, panel menjawab), kunci dihapus. Kalau sudah boot OTA_MAX_TRIES kali tanpa pernah sehat
// (crash, boot loop, macet), unit kembali ke partisi lama.
void otaBootCheck() {
  const esp_partition_t *run = esp_ota_get_running_partition();
  Preferences p;
  p.begin("ota", false);
  otaRolledBack = p.getBool("rb", false);
  String newL = p.getString("new", "");
  String prevL = p.getString("prev", "");
  if (newL.length()) {
    if (run && newL == run->label) {
      uint8_t t = p.getUChar("try", 0) + 1;
      p.putUChar("try", t);
      Serial.printf("[OTA] Firmware baru belum terbukti sehat, boot ke-%d dari %d\n", t, OTA_MAX_TRIES);
      if (t > OTA_MAX_TRIES) {
        const esp_partition_t *old =
            esp_partition_find_first(ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_ANY, prevL.c_str());
        p.remove("new");
        p.remove("try");
        p.putBool("rb", true);
        p.end();
        if (old && esp_ota_set_boot_partition(old) == ESP_OK) {
          Serial.printf("[OTA] ROLLBACK ke firmware sebelumnya (%s)\n", prevL.c_str());
          delay(200);
          ESP.restart();
        }
        Serial.println("[OTA] Rollback gagal: partisi lama tidak ditemukan");
        return;
      }
      otaPending = true;
    } else {
      // Berjalan dari partisi lain (bootloader sudah rollback, atau di-flash lewat USB)
      p.remove("new");
      p.remove("try");
    }
  }
  p.end();
}

void otaConfirm() {
  Preferences p;
  p.begin("ota", false);
  p.remove("new");
  p.remove("try");
  p.remove("prev");
  p.putBool("rb", false);
  p.end();
  otaPending = false;
  otaRolledBack = false;
  Serial.println("[OTA] Firmware baru sehat, dikonfirmasi");
}

// Tugas sistem, terpisah dari loop(): (1) restart kalau loop() macet, (2) uji kesehatan firmware OTA baru.
// Catatan: internet putus TIDAK dihitung sebagai firmware tidak sehat.
void systemTask(void *) {
  unsigned long t0 = millis();
  for (;;) {
    vTaskDelay(pdMS_TO_TICKS(2000));
    if (millis() - loopBeat > LOOP_STALL_MS) {
      Serial.println("[WD] loop() macet lebih dari 60 detik, restart");
      delay(100);
      ESP.restart();
    }
    if (!otaPending || millis() - t0 < 15000) continue;
    bool loopAlive = millis() - loopBeat < 5000;
    if (loopAlive && WiFi.AP.started()) {
      bool ok = millis() - t0 > OTA_HEALTHY_UPTIME;
      if (!ok) {  // uji panel sendiri lewat IP hotspot
        HTTPClient http;
        http.setConnectTimeout(2000);
        http.setTimeout(3000);
        if (http.begin("http://" + apIp().toString() + "/chain")) {
          ok = http.GET() == 200;
          http.end();
        }
      }
      if (ok) otaConfirm();
    }
    if (otaPending && millis() - t0 > OTA_CONFIRM_MS) {
      Serial.println("[OTA] Firmware baru tidak sehat dalam 3 menit, restart");
      delay(100);
      ESP.restart();
    }
  }
}

// Tugas cek internet: sambungan TCP ke DNS publik (1.1.1.1 lalu 8.8.8.8, port 53).
// Jalan di tugas sendiri supaya loop() dan panel tidak ikut tertahan.
void inetTask(void *) {
  for (;;) {
    uint16_t iv = cfg.wdInt ? cfg.wdInt : 30;
    if (cfg.wdInt && staUp && WiFi.status() == WL_CONNECTED) {
      bool ok = false;
      const IPAddress targets[] = {IPAddress(1, 1, 1, 1), IPAddress(8, 8, 8, 8)};
      for (const IPAddress &t : targets) {
        WiFiClient c;
        if (c.connect(t, 53, 3000)) {
          ok = true;
          c.stop();
          break;
        }
      }
      inetOk = ok;
      inetLastCheck = millis();
      if (ok) inetLastOk = millis();
    } else if (!staUp) {
      inetOk = false;
    }
    vTaskDelay(pdMS_TO_TICKS((uint32_t)iv * 1000));
  }
}

// ---------- Pengelola WiFi sumber ----------
bool scanRunning() { return WiFi.scanComplete() == WIFI_SCAN_RUNNING; }

void connectSrc(int i) {
  attemptAt = millis();
  staUp = false;
  if (i < 0) {
    curSrc = -1;
    return;
  }
  curSrc = i;
  WiFi.disconnect(false, false);
  delay(20);
  WiFi.begin(cfg.srcSsid[i].c_str(), cfg.srcPass[i].c_str());
  Serial.printf("[STA] Menghubungkan ke sumber %d \"%s\"...\n", i + 1, cfg.srcSsid[i].c_str());
}

// Sumber berikutnya setelah 'from' (berputar), yang diatur dan tidak sedang diblokir karena loop.
int nextSrc(int from) {
  for (int k = 1; k <= MAX_SRC; k++) {
    int j = ((from < 0 ? -1 : from) + k + MAX_SRC) % MAX_SRC;
    if (cfg.srcSsid[j].length() && !timeBefore(loopUntil[j])) return j;
  }
  return -1;
}
int firstSrc() { return nextSrc(MAX_SRC - 1); }  // mulai dari sumber 1

// Rantai: tanya gateway (kalau gateway juga repeater ini) daftar unit di atasnya.
// Kalau ID kita ada di situ, berarti kita tersambung ke unit di belakang kita sendiri = loop.
bool checkChainLoop() {
  lastChainCheck = millis();
  HTTPClient http;
  http.setConnectTimeout(1500);
  http.setTimeout(1500);
  String chain;
  if (http.begin("http://" + WiFi.gatewayIP().toString() + "/chain")) {
    int code = http.GET();
    if (code == 200) chain = http.getString();
    http.end();
  }
  chain.trim();
  if (chain.length() > 200 || chain.indexOf('<') >= 0) chain = "";  // bukan jawaban repeater
  upChain = chain;
  if (chain.length() && (("," + chain + ",").indexOf("," + myId + ",") >= 0)) {
    Serial.printf("[STA] LOOP: sumber \"%s\" ada di belakang unit ini (rantai %s). Diblokir 10 menit.\n",
                  cfg.srcSsid[curSrc].c_str(), chain.c_str());
    return true;
  }
  return false;
}

void manageSta() {
  if (!hasSrc()) return;

  if (gotIp) {
    gotIp = false;
    staLostEvt = false;
    staUp = true;
    Serial.printf("[STA] Terhubung ke sumber %d \"%s\", IP %s, kanal %d, RSSI %d\n", curSrc + 1,
                  curSrc >= 0 ? cfg.srcSsid[curSrc].c_str() : "?", WiFi.localIP().toString().c_str(), WiFi.channel(),
                  WiFi.RSSI());
    if (curSrc >= 0 && checkChainLoop()) {
      loopUntil[curSrc] = millis() + LOOP_BLOCK_MS;
      connectSrc(nextSrc(curSrc));
      return;
    }
    if (fixSubnetConflict()) return;
    applyApNetwork(false);
    lastPrimaryCheck = millis();
    return;
  }

  if (staLostEvt) {
    staLostEvt = false;
    if (staUp && WiFi.status() != WL_CONNECTED) {
      Serial.println("[STA] Sumber hilang, mulai lagi dari sumber utama");
      connectSrc(firstSrc());
      return;
    }
  }

  if (staUp) {
    // Cek loop berkala (rantai bisa berubah setelah kita tersambung)
    if (millis() - lastChainCheck > CHAIN_REFRESH_MS && curSrc >= 0 && checkChainLoop()) {
      loopUntil[curSrc] = millis() + LOOP_BLOCK_MS;
      connectSrc(nextSrc(curSrc));
      return;
    }
    // Di sumber cadangan: pindai sesekali, kembali ke sumber yang lebih utama kalau terlihat
    if (curSrc > 0 && scanOwner == SCAN_IDLE && millis() - lastPrimaryCheck > PRIMARY_CHECK_MS) {
      lastPrimaryCheck = millis();
      WiFi.scanDelete();
      if (WiFi.scanNetworks(true, false) == WIFI_SCAN_RUNNING) scanOwner = SCAN_BG;
    }
    return;
  }

  // Belum tersambung: tunggu kalau sedang memindai, lalu coba sumber berikutnya kalau waktu habis
  if (scanRunning()) {
    attemptAt = millis() - CONNECT_TIMEOUT + 1000;  // segera lanjut mencoba setelah pindai selesai
    return;
  }
  if (millis() - attemptAt > CONNECT_TIMEOUT) {
    if (curSrc >= 0) failUntil[curSrc] = millis() + FAIL_BLOCK_MS;
    connectSrc(nextSrc(curSrc));
  }
}

// Hasil pindai latar belakang: kalau sumber berprioritas lebih tinggi terlihat, pindah ke sana.
void handleBgScan() {
  if (scanOwner != SCAN_BG) return;
  int n = WiFi.scanComplete();
  if (n == WIFI_SCAN_RUNNING) return;
  int best = -1;
  for (int j = 0; j < curSrc && best < 0; j++) {
    if (!cfg.srcSsid[j].length() || timeBefore(loopUntil[j]) || timeBefore(failUntil[j])) continue;
    for (int i = 0; i < n; i++)
      if (WiFi.SSID(i) == cfg.srcSsid[j] && WiFi.RSSI(i) > -80) { best = j; break; }
  }
  WiFi.scanDelete();
  scanOwner = SCAN_IDLE;
  if (best >= 0 && staUp) {
    Serial.printf("[STA] Sumber %d \"%s\" terlihat lagi, pindah ke sana\n", best + 1, cfg.srcSsid[best].c_str());
    connectSrc(best);
  }
}

// Pemulihan bertahap kalau internet putus (dihitung dari terakhir internet terbukti jalan).
void wdAction(const String &a) {
  wdLastAction = a;
  wdLastActionAt = millis();
  Serial.printf("[WD] %s\n", a.c_str());
}

void recoverInternet() {
  if (!cfg.wdInt || !hasSrc()) return;
  if (inetOk) {
    wdStage = 0;
    if (wdRestartCount && millis() - inetLastOk < 5000 && millis() > WD_STABLE_MS) wdRestartCount = 0;
    return;
  }
  if (!inetLastCheck && staUp) return;  // belum pernah dicek setelah tersambung
  unsigned long off = millis() - inetLastOk;  // inetLastOk = waktu boot kalau belum pernah jalan
  if (cfg.wdRc && wdStage < 1 && off > cfg.wdRc * 60000UL) {
    wdStage = 1;
    if (curSrc >= 0) {
      wdAction("Internet putus " + String(off / 60000) + " mnt: sambung ulang ke " + cfg.srcSsid[curSrc]);
      connectSrc(curSrc);
    }
    return;
  }
  if (cfg.wdSw && wdStage < 2 && off > cfg.wdSw * 60000UL) {
    wdStage = 2;
    int n = nextSrc(curSrc);
    if (n >= 0 && n != curSrc) {
      if (curSrc >= 0) failUntil[curSrc] = millis() + FAIL_BLOCK_MS;
      wdAction("Internet putus " + String(off / 60000) + " mnt: pindah ke sumber " + String(n + 1) + " " + cfg.srcSsid[n]);
      connectSrc(n);
    } else {
      wdAction("Internet putus " + String(off / 60000) + " mnt: tidak ada sumber cadangan");
    }
    return;
  }
  if (cfg.wdRs && wdStage < 3) {
    // Jeda restart makin panjang: x1, x2, x4, x8 (kalau sumber utama memang tidak ada internet,
    // kelima unit tidak restart terus-menerus)
    uint32_t mult = 1UL << (wdRestartCount > 3 ? 3 : wdRestartCount);
    if (off > cfg.wdRs * 60000UL * mult) {
      wdStage = 3;
      wdRestartCount++;
      lastResetWasWd = 0xA5A5A5A5;
      Serial.printf("[WD] Internet putus %lu mnt, restart (ke-%u)\n", off / 60000, (unsigned)wdRestartCount);
      delay(200);
      ESP.restart();
    }
  }
}

void startWiFi() {
  WiFi.persistent(false);
  WiFi.setHostname(hostName().c_str());
  WiFi.onEvent(onWiFiEvent);
  WiFi.mode(WIFI_AP_STA);
  WiFi.setSleep(false);
  WiFi.setTxPower((wifi_power_t)cfg.txPow);
  WiFi.setAutoReconnect(false);  // sambung ulang diatur manageSta()
  myId = WiFi.macAddress();
  myId.replace(":", "");

  const char *apPass = cfg.apPass.length() >= 8 ? cfg.apPass.c_str() : nullptr;
  WiFi.softAP(cfg.apSsid.c_str(), apPass, 1, 0, cfg.maxCli);
  applyApNetwork(true);
  Serial.printf("[AP] Hotspot \"%s\" di %s, maks %d klien\n", cfg.apSsid.c_str(), WiFi.softAPIP().toString().c_str(),
                cfg.maxCli);

  if (MDNS.begin(hostName().c_str())) {
    MDNS.addService("http", "tcp", 80);
    Serial.printf("[mDNS] http://%s.local\n", hostName().c_str());
  }

  if (hasSrc()) connectSrc(firstSrc());
  else Serial.println("[STA] Belum ada WiFi sumber, atur lewat panel web");
}

// ---------- LED status ----------
// Kedip pelan (1 dtk)     : WiFi sumber belum diatur
// Kedip cepat (0,1 dtk)   : sedang mencoba konek ke WiFi sumber
// Nyala terus             : terhubung + NAT jalan, belum ada klien
// Nyala + mati 2x tiap 2 dtk : terhubung + ada klien di hotspot
// Kedip sangat cepat      : tombol BOOT ditahan (reset pabrik)
volatile bool resetHolding = false;

void updateLed() {
  unsigned long t = millis();
  bool on;
  if (resetHolding) {
    on = (t / 50) % 2;
  } else if (!hasSrc()) {
    on = (t / 1000) % 2;
  } else if (!staUp || !naptOn) {
    on = (t / 100) % 2;
  } else if (WiFi.softAPgetStationNum() > 0) {
    unsigned long ph = t % 2000;  // mati 0-100, nyala 100-200, mati 200-300, lalu nyala
    on = !(ph < 100 || (ph >= 200 && ph < 300));
  } else {
    on = true;
  }
  digitalWrite(LED_PIN, on ? LED_ON : LED_OFF);
}

// ---------- Halaman web ----------
#define PAGE_STYLE \
  "body{font-family:system-ui,sans-serif;margin:0;background:#0f172a;color:#e2e8f0}" \
  "main{max-width:520px;margin:auto;padding:16px}h1{font-size:1.3em}h2{font-size:1.05em;margin:0 0 10px}" \
  "h3{font-size:.95em;margin:16px 0 0;color:#cbd5e1}" \
  ".card{background:#1e293b;border-radius:10px;padding:14px;margin-bottom:14px}" \
  "table{width:100%;border-collapse:collapse}td{padding:4px 0;font-size:.92em;vertical-align:top}" \
  "td:first-child{color:#94a3b8;width:42%}" \
  "label{display:block;font-size:.85em;color:#94a3b8;margin-top:10px}" \
  "input{width:100%;box-sizing:border-box;padding:9px;border-radius:6px;border:1px solid #334155;background:#0f172a;color:#e2e8f0;font-size:1em}" \
  "input[type=checkbox]{width:auto;margin-right:8px}" \
  "select{width:100%;padding:9px;border-radius:6px;border:1px solid #334155;background:#0f172a;color:#e2e8f0;font-size:1em}" \
  ".cl td{font-size:.85em;font-family:monospace}" \
  "input.tg{border-color:#2563eb}" \
  "button{margin-top:12px;padding:10px 14px;border:0;border-radius:6px;background:#2563eb;color:#fff;font-size:1em}" \
  "button.sec{background:#475569}button.dng{background:#b91c1c}button:disabled{opacity:.6}" \
  ".ok{color:#4ade80}.bad{color:#f87171}.warn{color:#fbbf24}small{color:#94a3b8}" \
  ".net{padding:7px 0;cursor:pointer;border-bottom:1px solid #334155}" \
  "progress{width:100%;margin-top:10px}"

const char PAGE[] PROGMEM = R"HTML(<!DOCTYPE html><html lang="id"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1"><title>ESP32 Repeater</title><style>%STYLE%</style></head><body><main>
<h1>ESP32 WiFi Repeater <small>v%FW%</small></h1><small>Build %BUILD%</small>
<div class="card"><h2>Status</h2><table id="st"><tr><td>Memuat...</td></tr></table></div>
<div class="card"><h2>Klien hotspot</h2><table id="cl" class="cl"><tr><td>Memuat...</td></tr></table></div>
<div class="card"><form method="post" action="/save"><input type="hidden" name="csrf" value="%CSRF%">
<h2>WiFi sumber (yang diperkuat)</h2>
<small>Dicoba berurutan. Kalau sumber 1 hilang, pindah ke sumber 2, lalu 3. Kembali ke sumber 1 otomatis kalau muncul lagi.
Kosongkan SSID untuk menghapus sumber.</small>
<h3>Sumber 1 (utama)</h3>
<label>SSID</label><input name="s1" id="s1" value="%S1%" maxlength="32" autocomplete="off" onfocus="tg(this)">
<label>Password <small>(kosongkan = tetap, kalau SSID tidak diganti)</small></label>
<input name="p1" type="password" maxlength="64" autocomplete="new-password">
<h3>Sumber 2 (cadangan)</h3>
<label>SSID</label><input name="s2" id="s2" value="%S2%" maxlength="32" autocomplete="off" onfocus="tg(this)">
<label>Password</label><input name="p2" type="password" maxlength="64" autocomplete="new-password">
<h3>Sumber 3 (cadangan)</h3>
<label>SSID</label><input name="s3" id="s3" value="%S3%" maxlength="32" autocomplete="off" onfocus="tg(this)">
<label>Password</label><input name="p3" type="password" maxlength="64" autocomplete="new-password">
<button type="button" class="sec" id="sb" onclick="scan()">Pindai jaringan</button>
<div><small>Klik nama jaringan untuk mengisi kolom SSID yang terakhir dipilih (bergaris biru).</small></div><div id="sl"></div>
<h2 style="margin-top:20px">Hotspot repeater</h2>
<label>Nama hotspot</label><input name="ap_ssid" value="%AP_SSID%" maxlength="32" required>
<label>Password hotspot <small>(min. 8 karakter, kosongkan = tetap)</small></label>
<input name="ap_pass" type="password" maxlength="63" autocomplete="new-password">
<label>IP hotspot / gateway <small>(mis. 192.168.100.100, subnet /24)</small></label>
<input name="ap_ip" value="%AP_IP%" maxlength="15" inputmode="decimal" required>
<label>Maksimal klien <small>(1-10)</small></label>
<input name="max_cli" type="number" min="1" max="10" value="%MAX_CLI%" required>
<label>Nama unit <small>(hostname &amp; mDNS, mis. repeater1 -&gt; http://repeater1.local; huruf kecil, angka, minus; kosong = %DEF_NAME%)</small></label>
<input name="unit_name" value="%UNIT_NAME%" maxlength="32" pattern="[a-z0-9]([a-z0-9\-]*[a-z0-9])?" autocomplete="off">
<label>Daya pancar (TX power)</label>
<select name="tx_pow" id="tx_pow">%TX_OPTS%</select>
<h2 style="margin-top:20px">Watchdog internet</h2>
<small>Internet dicek dengan menyambung ke 1.1.1.1 / 8.8.8.8. Kalau putus, pemulihan bertahap. Isi 0 untuk mematikan satu tahap.
Jeda restart berlipat (x2, x4, x8) kalau internet tetap putus, supaya unit tidak restart terus saat sumber utama memang mati.</small>
<label>Interval cek (detik, 0 = watchdog mati)</label><input name="wd_int" type="number" min="0" max="3600" value="%WD_INT%" required>
<label>Sambung ulang sumber setelah putus (menit)</label><input name="wd_rc" type="number" min="0" max="1440" value="%WD_RC%" required>
<label>Pindah ke sumber cadangan setelah (menit)</label><input name="wd_sw" type="number" min="0" max="1440" value="%WD_SW%" required>
<label>Restart setelah (menit)</label><input name="wd_rs" type="number" min="0" max="1440" value="%WD_RS%" required>
<h2 style="margin-top:20px">Panel admin</h2>
<label>Password admin baru <small>(user: admin, min. 8 karakter, kosongkan = tetap)</small></label>
<input name="admin_pass" type="password" maxlength="63" autocomplete="new-password">
<label><input type="checkbox" name="ap_only" value="1" %AP_ONLY%>Panel hanya bisa dibuka dari sisi hotspot
<small>(dari jaringan sumber ditolak; unit di belakang rantai tetap bisa diatur lewat hotspot unit berikutnya)</small></label>
<button type="submit">Simpan &amp; restart</button></form></div>
<div class="card"><h2>Update firmware</h2>
<small>Pilih file <b>firmware.bin</b> (bukan firmware.factory.bin) dari folder .pio/build/&lt;env&gt;/. Pengaturan tidak hilang.
Kalau firmware baru tidak sehat dalam 3 kali boot, unit otomatis kembali ke firmware lama.</small>
<input type="file" id="fw" accept=".bin" style="margin-top:10px">
<button type="button" id="ub" onclick="upd()">Unggah &amp; pasang</button>
<progress id="pg" max="100" value="0" hidden></progress><div id="um"></div></div>
<div class="card"><h2>Perangkat</h2>
<form method="post" action="/reboot" style="display:inline"><input type="hidden" name="csrf" value="%CSRF%"><button class="sec">Restart</button></form>
<form method="post" action="/reset" style="display:inline" onsubmit="return confirm('Hapus semua pengaturan dan kembali ke bawaan?')"><input type="hidden" name="csrf" value="%CSRF%"><button class="dng">Reset pabrik</button></form>
</div></main><script>
const CSRF='%CSRF%';const $=id=>document.getElementById(id);
function e(s){return String(s).replace(/[&<>"']/g,c=>({'&':'&amp;','<':'&lt;','>':'&gt;','"':'&quot;',"'":'&#39;'}[c]))}
function bars(r){return r>-55?'sangat kuat':r>-67?'kuat':r>-78?'sedang':'lemah'}
function fmt(s){const d=Math.floor(s/86400),h=Math.floor(s%86400/3600),m=Math.floor(s%3600/60);return (d?d+' hari ':'')+h+' jam '+m+' mnt'}
let tgt=$('s1');function tg(el){tgt.classList.remove('tg');tgt=el;el.classList.add('tg')}tg(tgt);
async function st(){try{const j=await(await fetch('/status')).json();
const r=[['WiFi sumber',j.sta?'<span class=ok>Terhubung</span> ke '+e(j.sta_ssid)+' (sumber '+j.src+')':'<span class=bad>Belum terhubung</span>'+(j.sta_ssid?' (mencoba '+e(j.sta_ssid)+')':' (belum diatur)')]];
if(j.sta)r.push(['Sinyal',j.rssi+' dBm ('+bars(j.rssi)+')'],['IP di jaringan sumber',j.sta_ip],['Gateway / DNS',j.gw+' / '+j.dns],['Kanal',j.ch]);
if(j.chain)r.push(['Rantai di atas',e(j.chain)]);
r.push(['Hotspot',e(j.ap_ssid)+' ('+j.ap_ip+')'],['Klien terhubung',j.clients+' / '+j.max_cli],['NAT',j.napt&&j.sta?'<span class=ok>Jalan</span>':'<span class=bad>Belum jalan</span>']);
r.push(['Internet',j.wd_int==0?'<small>watchdog mati</small>':j.inet?'<span class=ok>Tersambung</span>'+(j.inet_chk>=0?' <small>(cek '+j.inet_chk+' dtk lalu)</small>':''):'<span class=bad>Putus</span>'+(j.inet_ok>=0?' <small>(terakhir jalan '+fmt(j.inet_ok)+' lalu)</small>':' <small>(belum pernah jalan sejak boot)</small>')]);
r.push(['Tindakan watchdog terakhir',e(j.wd_act)+(j.wd_age>=0?' <small>('+fmt(j.wd_age)+' lalu)</small>':'')]);
r.push(['Uptime',fmt(j.up)+' <small>(reset: '+e(j.reset)+')</small>'],['RAM bebas',Math.round(j.heap/1024)+' KB <small>(terendah '+Math.round(j.heap_min/1024)+' KB)</small>'],['Suhu chip',j.temp.toFixed(1)+' &deg;C'+(j.temp_approx?' <small>(perkiraan, sensor ESP32 klasik tidak akurat)</small>':'')],['Daya pancar',(j.tx/4)+' dBm'],['Firmware','v'+e(j.fw)+'<br><small>build '+e(j.build)+', slot '+e(j.part)+'</small>'],['Chip',e(j.chip)],['Nama unit',e(j.host)+'.local'],['ID unit',j.id]);
if(j.ota=='pending')r.push(['Firmware','<span class=warn>Baru dipasang, sedang diuji</span>']);
if(j.ota=='rollback')r.push(['Firmware','<span class=bad>Update terakhir gagal, sudah kembali ke firmware lama</span>']);
$('st').innerHTML=r.map(x=>'<tr><td>'+x[0]+'</td><td>'+x[1]+'</td></tr>').join('');
$('cl').innerHTML=j.cl.length?'<tr><td>MAC</td><td>IP</td><td>Sinyal</td></tr>'+j.cl.map(c=>'<tr><td>'+c.m+'</td><td>'+(c.i||'-')+'</td><td>'+c.r+' dBm</td></tr>').join(''):'<tr><td>Belum ada klien</td></tr>'}catch(x){}}
const sleep=ms=>new Promise(r=>setTimeout(r,ms));
async function scan(){const b=$('sb');b.disabled=true;b.textContent='Memindai...';$('sl').innerHTML='';
try{let j=await(await fetch('/scan?start=1')).json();
for(let i=0;i<30&&j.st=='busy';i++){await sleep(1000);j=await(await fetch('/scan')).json()}
if(j.st!='done')throw 0;const l=j.n;
$('sl').innerHTML=l.length?l.map(n=>'<div class=net data-s="'+e(n.s)+'" onclick="pick(this)">'+e(n.s)+' <small>'+n.r+' dBm, ch '+n.c+(n.o?', terbuka':', terkunci')+'</small></div>').join(''):'<small>Tidak ada jaringan</small>'}
catch(x){$('sl').innerHTML='<small class=bad>Gagal memindai, coba lagi.</small>'}b.disabled=false;b.textContent='Pindai jaringan'}
function pick(el){tgt.value=el.dataset.s;const p=document.querySelector('[name=p'+tgt.id.slice(1)+']');if(p)p.focus()}
function upd(){const f=$('fw').files[0];if(!f){alert('Pilih file firmware.bin dulu');return}
if(!confirm('Pasang firmware '+f.name+' ('+Math.round(f.size/1024)+' KB)?'))return;
const fd=new FormData();fd.append('firmware',f,f.name);const x=new XMLHttpRequest();
$('ub').disabled=true;$('pg').hidden=false;$('um').textContent='Mengunggah...';
x.upload.onprogress=v=>{if(v.lengthComputable)$('pg').value=v.loaded*100/v.total};
x.onload=()=>{if(x.status==200){$('um').innerHTML='<span class=ok>Berhasil.</span> ESP32 restart, halaman dimuat ulang dalam 20 detik.';setTimeout(()=>location.reload(),20000)}
else{$('um').innerHTML='<span class=bad>Gagal:</span> '+e(x.responseText.replace(/<[^>]*>/g,' '));$('ub').disabled=false}};
x.onerror=()=>{$('um').innerHTML='<span class=bad>Koneksi terputus saat mengunggah.</span>';$('ub').disabled=false};
x.open('POST','/update');x.setRequestHeader('X-CSRF-Token',CSRF);x.setRequestHeader('X-FW-Size',f.size);x.send(fd)}
st();setInterval(st,5000);
</script></body></html>)HTML";

const char PASS_PAGE[] PROGMEM = R"HTML(<!DOCTYPE html><html lang="id"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1"><title>Ganti password</title><style>%STYLE%</style></head><body><main>
<h1>Ganti password admin</h1>
<div class="card"><p>Unit ini masih memakai password admin bawaan. Ganti dulu sebelum memakai panel.</p>
<form method="post" action="/setpass"><input type="hidden" name="csrf" value="%CSRF%">
<label>Password baru <small>(min. 8 karakter)</small></label><input name="p1" type="password" minlength="8" maxlength="63" required autocomplete="new-password">
<label>Ulangi password baru</label><input name="p2" type="password" minlength="8" maxlength="63" required autocomplete="new-password">
<button type="submit">Simpan</button></form></div></main></body></html>)HTML";

// Akses panel: (1) opsi "hanya dari hotspot", (2) Basic Auth.
bool checkAuth() {
  if (cfg.apOnly && !inApSubnet(server.client().remoteIP())) {
    server.send(403, "text/plain; charset=utf-8", "Panel hanya bisa dibuka dari hotspot repeater ini.");
    return false;
  }
  if (!server.authenticate("admin", cfg.adminPass.c_str())) {
    server.requestAuthentication(BASIC_AUTH, "ESP32 Repeater", "Login dibutuhkan");
    return false;
  }
  return true;
}

// Untuk rute selain halaman utama dan ganti password: tolak selama password masih bawaan.
bool checkReady() {
  if (!checkAuth()) return false;
  if (defaultAdminPass()) {
    server.send(403, "text/plain; charset=utf-8", "Ganti password admin bawaan dulu lewat panel.");
    return false;
  }
  return true;
}

bool checkCsrf() {
  String t = server.hasArg("csrf") ? server.arg("csrf") : server.header("X-CSRF-Token");
  if (t.length() && t == csrfToken) return true;
  server.send(403, "text/plain; charset=utf-8", "Token keamanan tidak cocok. Muat ulang halaman panel lalu coba lagi.");
  return false;
}

void sendMsg(const String &title, const String &text, int redirectSec, int code = 200) {
  String h = "<!DOCTYPE html><html lang=id><head><meta charset=utf-8>"
             "<meta name=viewport content='width=device-width,initial-scale=1'>";
  if (redirectSec > 0) h += "<meta http-equiv=refresh content='" + String(redirectSec) + ";url=/'>";
  h += "<style>body{font-family:system-ui,sans-serif;background:#0f172a;color:#e2e8f0;padding:24px;max-width:520px;margin:auto}"
       "a{color:#60a5fa}</style></head><body><h2>" + title + "</h2><p>" + text + "</p><p><a href='/'>Kembali</a></p></body></html>";
  server.send(code, "text/html; charset=utf-8", h);
}

void sendPage(const char *page) {
  String p = FPSTR(page);
  p.replace("%STYLE%", PAGE_STYLE);
  p.replace("%CSRF%", csrfToken);
  p.replace("%FW%", FW_VERSION);
  p.replace("%BUILD%", FW_BUILD);
  p.replace("%S1%", htmlEsc(cfg.srcSsid[0]));
  p.replace("%S2%", htmlEsc(cfg.srcSsid[1]));
  p.replace("%S3%", htmlEsc(cfg.srcSsid[2]));
  p.replace("%AP_SSID%", htmlEsc(cfg.apSsid));
  p.replace("%AP_IP%", apIp().toString());
  p.replace("%MAX_CLI%", String(cfg.maxCli));
  p.replace("%AP_ONLY%", cfg.apOnly ? "checked" : "");
  p.replace("%UNIT_NAME%", htmlEsc(cfg.unitName));
  p.replace("%DEF_NAME%", defaultUnitName());
  p.replace("%WD_INT%", String(cfg.wdInt));
  p.replace("%WD_RC%", String(cfg.wdRc));
  p.replace("%WD_SW%", String(cfg.wdSw));
  p.replace("%WD_RS%", String(cfg.wdRs));
  {
    static const uint8_t lv[] = {78, 76, 74, 68, 60, 52, 44, 34, 28, 20, 8};
    String o;
    for (uint8_t v : lv) {
      o += "<option value=\"" + String(v) + "\"" + (v == cfg.txPow ? " selected" : "") + ">" + String(v / 4.0, 2) +
           " dBm" + (v == 78 ? " (maks, bawaan)" : "") + "</option>";
    }
    p.replace("%TX_OPTS%", o);
  }
  server.sendHeader("Cache-Control", "no-store");
  server.send(200, "text/html; charset=utf-8", p);
}

void handleRoot() {
  if (!checkAuth()) return;
  sendPage(defaultAdminPass() ? PASS_PAGE : PAGE);
}

void handleSetPass() {
  if (!checkAuth() || !checkCsrf()) return;
  String p1 = server.arg("p1"), p2 = server.arg("p2");
  if (p1.length() < 8 || p1.length() > 63) return sendMsg("Gagal", "Password harus 8-63 karakter.", 0, 400);
  if (p1 != p2) return sendMsg("Gagal", "Kedua password tidak sama.", 0, 400);
  if (p1 == DEF_ADMIN_PASS) return sendMsg("Gagal", "Jangan pakai password bawaan lagi.", 0, 400);
  cfg.adminPass = p1;
  prefs.begin("rep", false);
  prefs.putString("admin_pass", cfg.adminPass);
  prefs.end();
  sendMsg("Password diganti", "Browser akan meminta login lagi dengan password baru.", 3);
}

String resetReasonStr() {
  switch (esp_reset_reason()) {
    case ESP_RST_POWERON: return "listrik nyala";
    case ESP_RST_SW: return "restart program";
    case ESP_RST_PANIC: return "crash";
    case ESP_RST_INT_WDT:
    case ESP_RST_TASK_WDT:
    case ESP_RST_WDT: return "watchdog";
    case ESP_RST_BROWNOUT: return "tegangan drop";
    case ESP_RST_EXT: return "tombol reset";
    default: return "lain";
  }
}

// Daftar klien hotspot: MAC, IP (dari DHCP), RSSI
String clientsJson() {
  wifi_sta_list_t list;
  String j = "[";
  if (esp_wifi_ap_get_sta_list(&list) != ESP_OK) return "[]";
  esp_netif_pair_mac_ip_t pairs[ESP_WIFI_MAX_CONN_NUM];
  int n = list.num > ESP_WIFI_MAX_CONN_NUM ? ESP_WIFI_MAX_CONN_NUM : list.num;
  for (int i = 0; i < n; i++) {
    memcpy(pairs[i].mac, list.sta[i].mac, 6);
    pairs[i].ip.addr = 0;
  }
  esp_netif_t *ap = esp_netif_get_handle_from_ifkey("WIFI_AP_DEF");
  if (ap && n) esp_netif_dhcps_get_clients_by_mac(ap, n, pairs);
  for (int i = 0; i < n; i++) {
    char mac[18];
    const uint8_t *m = list.sta[i].mac;
    snprintf(mac, sizeof(mac), "%02X:%02X:%02X:%02X:%02X:%02X", m[0], m[1], m[2], m[3], m[4], m[5]);
    if (i) j += ",";
    j += "{\"m\":\"" + String(mac) + "\",\"i\":\"" +
         (pairs[i].ip.addr ? IPAddress(pairs[i].ip.addr).toString() : String("")) +
         "\",\"r\":" + String(list.sta[i].rssi) + "}";
  }
  return j + "]";
}

void handleStatus() {
  if (!checkReady()) return;
  bool sta = staUp && WiFi.status() == WL_CONNECTED;
  String curSsid = curSrc >= 0 ? cfg.srcSsid[curSrc] : String("");
  const esp_partition_t *run = esp_ota_get_running_partition();
  String j = "{";
  j += "\"sta\":" + String(sta ? "true" : "false");
  j += ",\"sta_ssid\":\"" + jsonEsc(curSsid) + "\"";
  j += ",\"src\":" + String(curSrc + 1);
  j += ",\"rssi\":" + String(sta ? WiFi.RSSI() : 0);
  j += ",\"sta_ip\":\"" + WiFi.localIP().toString() + "\"";
  j += ",\"gw\":\"" + WiFi.gatewayIP().toString() + "\"";
  j += ",\"dns\":\"" + WiFi.dnsIP(0).toString() + "\"";
  j += ",\"ch\":" + String(WiFi.channel());
  j += ",\"chain\":\"" + jsonEsc(upChain) + "\"";
  j += ",\"ap_ssid\":\"" + jsonEsc(cfg.apSsid) + "\"";
  j += ",\"ap_ip\":\"" + WiFi.softAPIP().toString() + "\"";
  j += ",\"clients\":" + String(WiFi.softAPgetStationNum());
  j += ",\"max_cli\":" + String(cfg.maxCli);
  j += ",\"napt\":" + String(naptOn ? "true" : "false");
  j += ",\"up\":" + String(millis() / 1000);
  j += ",\"heap\":" + String(ESP.getFreeHeap());
  j += ",\"heap_min\":" + String(ESP.getMinFreeHeap());
  j += ",\"temp\":" + String(temperatureRead(), 1);
#if CONFIG_IDF_TARGET_ESP32
  j += ",\"temp_approx\":true";
#else
  j += ",\"temp_approx\":false";
#endif
  j += ",\"tx\":" + String(cfg.txPow);
  j += ",\"wd_int\":" + String(cfg.wdInt);
  j += ",\"inet\":" + String(inetOk ? "true" : "false");
  j += ",\"inet_chk\":" + String(inetLastCheck ? (long)((millis() - inetLastCheck) / 1000) : -1L);
  j += ",\"inet_ok\":" + String(inetLastOk ? (long)((millis() - inetLastOk) / 1000) : -1L);
  j += ",\"wd_act\":\"" + jsonEsc(wdLastAction) + "\"";
  j += ",\"wd_age\":" + String(wdLastActionAt ? (long)((millis() - wdLastActionAt) / 1000) : -1L);
  j += ",\"reset\":\"" + resetReasonStr() + "\"";
  j += ",\"cl\":" + clientsJson();
  j += ",\"fw\":\"" FW_VERSION "\"";
  j += ",\"build\":\"" FW_BUILD "\"";
  j += ",\"chip\":\"" + String(ESP.getChipModel()) + "\"";
  j += ",\"part\":\"" + String(run ? run->label : "?") + "\"";
  j += ",\"ota\":\"" + String(otaPending ? "pending" : otaRolledBack ? "rollback" : "ok") + "\"";
  j += ",\"id\":\"" + myId + "\"";
  j += ",\"host\":\"" + hostName() + "\"";
  j += ",\"csrf\":\"" + csrfToken + "\"";  // untuk skrip (butuh login, tidak bisa dibaca situs lain)
  j += "}";
  server.sendHeader("Cache-Control", "no-store");
  server.send(200, "application/json", j);
}

// GET /scan?start=1 memulai pindai async; GET /scan mengambil hasil.
// Jawaban: {"st":"busy"} | {"st":"done","n":[...]} | {"st":"err"}
void handleScan() {
  if (!checkReady()) return;
  if (server.hasArg("start")) {
    if (scanOwner == SCAN_BG && scanRunning()) {
      scanOwner = SCAN_USER;  // ambil alih pindai latar belakang yang sedang jalan
    } else {
      WiFi.scanDelete();
      if (!staUp) WiFi.disconnect(false, false);  // pindai gagal kalau STA sedang mencoba konek
      int r = WiFi.scanNetworks(true, false);
      if (r != WIFI_SCAN_RUNNING && r < 0) {
        scanOwner = SCAN_IDLE;
        return server.send(200, "application/json", "{\"st\":\"err\"}");
      }
      scanOwner = SCAN_USER;
    }
    return server.send(200, "application/json", "{\"st\":\"busy\"}");
  }
  if (scanOwner != SCAN_USER) return server.send(200, "application/json", "{\"st\":\"err\"}");
  int n = WiFi.scanComplete();
  if (n == WIFI_SCAN_RUNNING) return server.send(200, "application/json", "{\"st\":\"busy\"}");
  if (n < 0) {
    scanOwner = SCAN_IDLE;
    return server.send(200, "application/json", "{\"st\":\"err\"}");
  }
  String j = "{\"st\":\"done\",\"n\":[";
  bool first = true;
  for (int i = 0; i < n; i++) {
    String s = WiFi.SSID(i);
    if (!s.length() || s == cfg.apSsid) continue;  // hotspot sendiri tidak ditampilkan
    bool dup = false;  // hasil scan sudah urut RSSI terkuat, ambil yang pertama saja
    for (int k = 0; k < i; k++) if (WiFi.SSID(k) == s) { dup = true; break; }
    if (dup) continue;
    if (!first) j += ",";
    first = false;
    j += "{\"s\":\"" + jsonEsc(s) + "\",\"r\":" + String(WiFi.RSSI(i)) + ",\"c\":" + String(WiFi.channel(i)) +
         ",\"o\":" + String(WiFi.encryptionType(i) == WIFI_AUTH_OPEN ? "true" : "false") + "}";
  }
  j += "]}";
  WiFi.scanDelete();
  scanOwner = SCAN_IDLE;
  server.send(200, "application/json", j);
}

// Dipakai unit di belakang kita untuk deteksi loop (dan uji kesehatan sendiri). Hanya dijawab dari sisi hotspot.
void handleChain() {
  if (!inApSubnet(server.client().remoteIP())) return server.send(403, "text/plain", "");
  String c = upChain.length() ? upChain + "," + myId : myId;
  server.send(200, "text/plain", c);
}

void handleSave() {
  if (!checkReady() || !checkCsrf()) return;
  String ss[MAX_SRC], sp[MAX_SRC];
  for (int i = 0; i < MAX_SRC; i++) {
    ss[i] = server.arg("s" + String(i + 1));
    sp[i] = server.arg("p" + String(i + 1));
    ss[i].trim();
  }
  String apSsid = server.arg("ap_ssid");
  String apPass = server.arg("ap_pass");
  String adminPass = server.arg("admin_pass");
  String apIpS = server.arg("ap_ip");
  long maxCli = server.arg("max_cli").toInt();
  bool apOnly = server.arg("ap_only") == "1";
  long txPow = server.arg("tx_pow").toInt();
  long wdInt = server.arg("wd_int").toInt(), wdRc = server.arg("wd_rc").toInt();
  long wdSw = server.arg("wd_sw").toInt(), wdRs = server.arg("wd_rs").toInt();
  String unitName = server.arg("unit_name");
  unitName.trim();
  unitName.toLowerCase();
  apIpS.trim();
  apSsid.trim();

  if (!apSsid.length() || apSsid.length() > 32) return sendMsg("Gagal", "Nama hotspot harus 1-32 karakter.", 0);
  if (apPass.length() && (apPass.length() < 8 || apPass.length() > 63))
    return sendMsg("Gagal", "Password hotspot harus 8-63 karakter.", 0);
  if (adminPass.length() && (adminPass.length() < 8 || adminPass == DEF_ADMIN_PASS))
    return sendMsg("Gagal", "Password admin minimal 8 karakter dan bukan password bawaan.", 0);
  if (maxCli < 1 || maxCli > MAX_CLI_LIMIT) return sendMsg("Gagal", "Maksimal klien harus 1-10.", 0);
  if (txPow < 8 || txPow > 84) return sendMsg("Gagal", "Daya pancar tidak valid.", 0);
  if (wdInt < 0 || wdInt > 3600 || (wdInt > 0 && wdInt < 10))
    return sendMsg("Gagal", "Interval cek internet 10-3600 detik, atau 0 untuk mematikan.", 0);
  if (wdRc < 0 || wdRc > 1440 || wdSw < 0 || wdSw > 1440 || wdRs < 0 || wdRs > 1440)
    return sendMsg("Gagal", "Waktu tahap watchdog harus 0-1440 menit.", 0);
  if (unitName.length() && !validUnitName(unitName))
    return sendMsg("Gagal", "Nama unit hanya boleh huruf kecil, angka, dan minus (1-32 karakter, tidak diawali/diakhiri minus).", 0);
  for (int i = 0; i < MAX_SRC; i++) {
    if (ss[i].length() > 32) return sendMsg("Gagal", "SSID sumber " + String(i + 1) + " maksimal 32 karakter.", 0);
    if (sp[i].length() && sp[i].length() < 8)
      return sendMsg("Gagal", "Password WiFi sumber " + String(i + 1) + " minimal 8 karakter.", 0);
    if (ss[i].length() && ss[i] == apSsid)
      return sendMsg("Gagal", "Sumber " + String(i + 1) + " sama dengan nama hotspot unit ini sendiri.", 0);
    for (int k = 0; k < i; k++)
      if (ss[i].length() && ss[i] == ss[k])
        return sendMsg("Gagal", "SSID \"" + htmlEsc(ss[i]) + "\" diisi lebih dari sekali.", 0);
  }
  IPAddress newAp = apIp();
  if (apIpS.length()) {
    if (!newAp.fromString(apIpS) || !isPrivateIp(newAp) || newAp[3] == 0 || newAp[3] == 255)
      return sendMsg("Gagal",
                     "IP hotspot tidak valid. Pakai IP privat (10.x.x.x, 172.16-31.x.x, atau 192.168.x.x) "
                     "dengan angka terakhir 1-254.",
                     0);
  }

  // Password: SSID baru -> pakai yang diisi (kosong = jaringan terbuka); SSID sama -> kosong = tetap
  String newS[MAX_SRC], newP[MAX_SRC];
  int n = 0;
  for (int i = 0; i < MAX_SRC; i++) {
    if (!ss[i].length()) continue;
    String pass = sp[i];
    if (!pass.length()) {
      for (int k = 0; k < MAX_SRC; k++)
        if (cfg.srcSsid[k] == ss[i]) { pass = cfg.srcPass[k]; break; }
    }
    newS[n] = ss[i];
    newP[n] = pass;
    n++;  // dirapatkan: sumber kosong di tengah dilewati
  }
  for (int i = 0; i < MAX_SRC; i++) {
    cfg.srcSsid[i] = newS[i];
    cfg.srcPass[i] = newP[i];
  }
  cfg.apSsid = apSsid;
  if (apPass.length()) cfg.apPass = apPass;
  if (adminPass.length()) cfg.adminPass = adminPass;
  cfg.apIpU = (uint32_t)newAp;
  cfg.maxCli = (uint8_t)maxCli;
  cfg.apOnly = apOnly;
  cfg.unitName = unitName;
  cfg.txPow = (uint8_t)txPow;
  cfg.wdInt = wdInt;
  cfg.wdRc = wdRc;
  cfg.wdSw = wdSw;
  cfg.wdRs = wdRs;
  saveConfig();

  sendMsg("Tersimpan", "ESP32 akan restart. Sambungkan lagi ke hotspot <b>" + htmlEsc(cfg.apSsid) +
                           "</b>, lalu buka <b>" + panelUrl() + "</b>.", 15);
  restartAt = millis() + 1500;
}

// ---------- OTA: unggah ----------
// Token CSRF dikirim lewat header X-CSRF-Token (header sudah terbaca sebelum isi file mulai diterima).
void handleUpdateUpload() {
  HTTPUpload &u = server.upload();
  loopBeat = millis();  // unggahan panjang tidak dianggap loop macet
  if (u.status == UPLOAD_FILE_START) {
    otaErr = "";
    otaAuthed = (!cfg.apOnly || inApSubnet(server.client().remoteIP())) &&
                server.authenticate("admin", cfg.adminPass.c_str()) && !defaultAdminPass() &&
                server.header("X-CSRF-Token") == csrfToken;
    if (!otaAuthed) return;
    Serial.printf("[OTA] Mulai: %s\n", u.filename.c_str());
    // Cek ukuran sebelum menulis (header X-FW-Size dikirim panel dan skrip Pi)
    const esp_partition_t *slot = esp_ota_get_next_update_partition(NULL);
    long fwSize = server.header("X-FW-Size").toInt();
    if (!slot) { otaErr = "Tidak ada slot OTA di tabel partisi"; return; }
    if (fwSize > 0 && (uint32_t)fwSize > slot->size) {
      otaErr = "File terlalu besar (" + String(fwSize) + " byte), slot OTA hanya " + String(slot->size) + " byte";
      return;
    }
    if (scanRunning()) WiFi.scanDelete();
    otaFirstChunk = true;
    if (!Update.begin(UPDATE_SIZE_UNKNOWN, U_FLASH)) otaErr = Update.errorString();
  } else if (u.status == UPLOAD_FILE_WRITE) {
    if (!otaAuthed || otaErr.length()) return;
    if (otaFirstChunk) {
      // Cek header image: magic 0xE9 dan ID chip harus sama dengan chip ini
      otaFirstChunk = false;
      if (u.currentSize < 16 || u.buf[0] != 0xE9) {
        otaErr = "Bukan file firmware aplikasi ESP (pakai firmware.bin, bukan factory/bootloader)";
      } else {
        uint16_t chip = u.buf[12] | (u.buf[13] << 8);
        if (chip != MY_CHIP_ID)
          otaErr = "Firmware untuk chip lain (ID " + String(chip) + "), unit ini " + String(ESP.getChipModel()) +
                   " (ID " + String(MY_CHIP_ID) + ")";
      }
      if (otaErr.length()) { Update.abort(); return; }
    }
    if (Update.write(u.buf, u.currentSize) != u.currentSize) {
      otaErr = Update.errorString();
      Update.abort();
    }
  } else if (u.status == UPLOAD_FILE_END) {
    if (!otaAuthed || otaErr.length()) return;
    if (!Update.end(true)) otaErr = Update.errorString();
    else Serial.printf("[OTA] Selesai, %u byte\n", (unsigned)u.totalSize);
  } else if (u.status == UPLOAD_FILE_ABORTED) {
    if (otaAuthed && Update.isRunning()) Update.abort();
    otaErr = "Unggahan terputus";
  }
}

void handleUpdateDone() {
  if (!checkReady()) return;
  if (server.header("X-CSRF-Token") != csrfToken)
    return sendMsg("Gagal", "Token keamanan tidak cocok. Muat ulang halaman panel lalu coba lagi.", 0, 403);
  if (!otaAuthed) return sendMsg("Gagal", "Tidak ada file yang diterima.", 0, 400);
  if (otaErr.length()) {
    Serial.printf("[OTA] Gagal: %s\n", otaErr.c_str());
    return sendMsg("Update gagal", htmlEsc(otaErr) + ". Firmware lama tetap dipakai.", 0, 500);
  }
  if (!Update.isFinished()) return sendMsg("Update gagal", "File firmware tidak lengkap.", 0, 500);

  // Catat partisi lama dan baru untuk rollback otomatis
  const esp_partition_t *run = esp_ota_get_running_partition();
  const esp_partition_t *nxt = esp_ota_get_boot_partition();
  if (run && nxt && run != nxt) {
    Preferences p;
    p.begin("ota", false);
    p.putString("prev", run->label);
    p.putString("new", nxt->label);
    p.putUChar("try", 0);
    p.end();
  }
  sendMsg("Update berhasil", "ESP32 restart dengan firmware baru...", 20);
  restartAt = millis() + 1500;
}

void handleReboot() {
  if (!checkReady() || !checkCsrf()) return;
  sendMsg("Restart", "ESP32 sedang restart...", 15);
  restartAt = millis() + 1500;
}

void handleReset() {
  if (!checkReady() || !checkCsrf()) return;
  sendMsg("Reset pabrik", "Pengaturan dihapus. Hotspot kembali ke <b>" + String(DEF_AP_SSID) + "</b> / " + DEF_AP_PASS +
                              ", login admin / " + DEF_ADMIN_PASS + " (wajib diganti saat login).", 0);
  prefs.begin("rep", false);
  prefs.clear();
  prefs.end();
  restartAt = millis() + 1500;
}

void startWeb() {
  static const char *hdrs[] = {"X-CSRF-Token", "X-FW-Size"};
  server.collectHeaders(hdrs, 2);
  server.on("/", HTTP_GET, handleRoot);
  server.on("/setpass", HTTP_POST, handleSetPass);
  server.on("/status", HTTP_GET, handleStatus);
  server.on("/scan", HTTP_GET, handleScan);
  server.on("/chain", HTTP_GET, handleChain);
  server.on("/save", HTTP_POST, handleSave);
  server.on("/update", HTTP_POST, handleUpdateDone, handleUpdateUpload);
  server.on("/reboot", HTTP_POST, handleReboot);
  server.on("/reset", HTTP_POST, handleReset);
  server.onNotFound([]() {
    server.sendHeader("Location", panelUrl() + "/");
    server.send(302, "text/plain", "");
  });
  server.begin();
}

// ---------- Main ----------
void setup() {
  Serial.begin(115200);
  delay(300);
  Serial.printf("\n=== ESP32 WiFi Repeater v%s ===\n", FW_VERSION);
  otaBootCheck();  // paling awal: hitung boot firmware baru, rollback kalau perlu
  if (wdRestartMagic != 0x57445243 || esp_reset_reason() == ESP_RST_POWERON) {
    wdRestartMagic = 0x57445243;
    wdRestartCount = 0;
    lastResetWasWd = 0;
  }
  if (lastResetWasWd == 0xA5A5A5A5) {
    wdLastAction = "Restart oleh watchdog internet (ke-" + String(wdRestartCount) + ")";
    lastResetWasWd = 0;
  }
  pinMode(RESET_PIN, INPUT_PULLUP);
  pinMode(LED_PIN, OUTPUT);
  digitalWrite(LED_PIN, LED_ON);
  csrfToken = randomHex(16);
  loadConfig();
  startWiFi();
  startWeb();
  loopBeat = millis();
  xTaskCreate(systemTask, "sys_wd", 6144, nullptr, 1, nullptr);
  xTaskCreate(inetTask, "inet_chk", 4096, nullptr, 1, nullptr);
  Serial.printf("[WEB] Panel: %s  (user admin), ID unit %s\n", panelUrl().c_str(), myId.c_str());
}

void loop() {
  loopBeat = millis();
  server.handleClient();
  ensureNapt();
  manageSta();
  handleBgScan();
  recoverInternet();

  if (restartAt && millis() > restartAt) ESP.restart();

  // Tahan tombol BOOT 5 detik = reset pabrik
  static unsigned long pressed = 0;
  if (digitalRead(RESET_PIN) == LOW) {
    if (!pressed) pressed = millis();
    else if (millis() - pressed > 5000) factoryReset();
    resetHolding = millis() - pressed > 1000;
  } else {
    pressed = 0;
    resetHolding = false;
  }
  updateLed();
  delay(2);
}
