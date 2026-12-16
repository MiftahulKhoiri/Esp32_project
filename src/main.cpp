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
//   (atau mode "sinyal terkuat": pakai sumber terdaftar dengan RSSI terbaik, pindah hanya kalau jauh lebih kuat)
// - Cegah loop: unit tidak mau tersambung ke unit yang (lewat rantai) tersambung ke dirinya sendiri
// - Pemindaian WiFi async (panel tidak membeku)
// - Hotspot tidak dikonfigurasi ulang setiap tersambung, hanya kalau DNS sumber berubah
// - Versi otomatis (versi dasar + hash git + tanggal build), file firmware dicek chip & ukurannya
// - Hostname unik (repeater-xxxxxx dari MAC) atau nama unit dari panel, plus mDNS: http://<nama>.local
// - Watchdog: loop macet -> restart; internet putus -> sambung ulang, pindah sumber, restart (bisa diatur)
// - Status lengkap: daftar klien, internet, RAM, suhu chip, daya pancar (bisa diatur), info firmware
// - Update tarik dari server di Pi, alamat dicari otomatis (mDNS + diteruskan lewat rantai) atau manual (URL di panel, tombol "Cek update", cek berkala opsional, verifikasi sha256)
// - Keamanan: token CSRF untuk semua POST, wajib ganti password admin bawaan,
//   opsi "panel hanya dari sisi hotspot"
// - Panel realtime: grafik live (sinyal, lalu lintas, klien, RAM, suhu), log live (salinan Serial),
//   dan tugas yang dijalankan dari web dengan progres langsung (benchmark matriks, latensi internet).
//   Setiap bagian panel bisa dilipat; data hanya diambil untuk bagian yang sedang terbuka.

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
#include <mdns.h>
#include <esp_wifi.h>
#include <esp_netif.h>
#include <SHA2Builder.h>
#include <psa/crypto.h>
#if defined(CONFIG_IDF_TARGET_ESP32)
#include <sha/sha_parallel_engine.h>
#else
#include <sha/sha_core.h>
#endif
#include <esp_netif_net_stack.h>
#include <esp_timer.h>
#include <lwip/netif.h>
#include <lwip/pbuf.h>
#include <lwip/etharp.h>
#include <lwip/tcpip.h>
#include <stdarg.h>
#include <nvs.h>
#include <time.h>

// Zona waktu jam nyata (POSIX TZ): WITA = UTC+8
#define TZ_POSIX "WITA-8"

// ---------- Log ke Serial + buffer untuk panel (log realtime) ----------
// Semua pesan firmware ditulis lewat Log.print*/Log.printf: keluar di Serial (USB) dan disimpan
// di buffer cincin 4 KB yang dibaca panel lewat GET /log?from=<posisi>.
#define LOG_BUF 4096
class LogTee : public Print {
 public:
  size_t write(uint8_t c) override { return write(&c, 1); }
  size_t write(const uint8_t *b, size_t n) override {
    size_t i = 0;
    while (i < n) {
      if (bol) {
        char p[24];
        stamp(p, sizeof(p));
        raw((const uint8_t *)p, strlen(p));
        bol = false;
      }
      size_t j = i;
      while (j < n && b[j] != '\n') j++;
      if (j < n) {
        j++;
        bol = true;
      }
      raw(b + i, j - i);
      i = j;
    }
    return n;
  }
  // [13:05:22] setelah jam tersinkron NTP, [+12.3s] (uptime) sebelumnya
  static void stamp(char *p, size_t len) {
    time_t t = time(nullptr);
    if (t > 1700000000) {
      struct tm tm;
      localtime_r(&t, &tm);
      strftime(p, len, "[%I:%M:%S %p] ", &tm);
    } else {
      unsigned long ms = millis();
      snprintf(p, len, "[+%lu.%lus] ", ms / 1000, (ms / 100) % 10);
    }
  }
  void raw(const uint8_t *b, size_t n) {
    Serial.write(b, n);
    portENTER_CRITICAL(&mux);
    for (size_t i = 0; i < n; i++) buf[(seq + i) % LOG_BUF] = (char)b[i];
    seq += n;
    portEXIT_CRITICAL(&mux);
  }
  // Salin teks sejak posisi 'from'. cut = true kalau sebagian sudah tertimpa. Mengembalikan posisi berikutnya.
  uint32_t readFrom(uint32_t from, String &out, bool &cut) {
    portENTER_CRITICAL(&mux);
    uint32_t end = seq;
    portEXIT_CRITICAL(&mux);
    uint32_t oldest = end > LOG_BUF ? end - LOG_BUF : 0;
    cut = false;
    if (from > end || from < oldest) {  // posisi lama (ESP32 restart) atau sudah tertimpa
      cut = from != 0 || oldest != 0;
      from = oldest;
    }
    uint32_t n = end - from;
    if (!n) return end;
    char *tmp = (char *)malloc(n + 1);
    if (!tmp) return from;
    portENTER_CRITICAL(&mux);
    uint32_t old2 = seq > LOG_BUF ? seq - LOG_BUF : 0;  // bisa bergeser sejak 'end' dibaca
    if (from < old2) {
      uint32_t d = old2 - from;
      from = old2;
      n = n > d ? n - d : 0;
      cut = true;
    }
    for (uint32_t i = 0; i < n; i++) tmp[i] = buf[(from + i) % LOG_BUF];
    portEXIT_CRITICAL(&mux);
    tmp[n] = 0;
    out = tmp;
    free(tmp);
    return from + n;
  }

 private:
  char buf[LOG_BUF];
  uint32_t seq = 0;
  volatile bool bol = true;  // posisi di awal baris
  portMUX_TYPE mux = portMUX_INITIALIZER_UNLOCKED;
};
LogTee Log;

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

// Nama env PlatformIO untuk chip ini (folder firmware di server update)
#if CONFIG_IDF_TARGET_ESP32S3
#define FW_ENV "esp32s3"
#elif CONFIG_IDF_TARGET_ESP32C3
#define FW_ENV "esp32c3"
#elif CONFIG_IDF_TARGET_ESP32S2
#define FW_ENV "esp32s2"
#else
#define FW_ENV "esp32"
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
#define STRONG_CHECK_MS (3UL * 60000UL)  // mode sinyal terkuat: bandingkan sinyal sumber tiap 3 menit
#define STRONG_SWITCH_DB 8               // mode sinyal terkuat: pindah hanya kalau sumber lain lebih kuat >= 8 dB
#define STRONG_HITS 2                    // ... dan itu terlihat pada 2 cek berturut-turut (cegah pindah bolak-balik)
#define STRONG_MIN_RSSI -80              // sumber lebih lemah dari ini tidak dijadikan tujuan pindah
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
  uint8_t srcMode; // 0 = urutan prioritas, 1 = sinyal terkuat
  bool apOnly;     // panel hanya bisa dibuka dari sisi hotspot
  bool mineOnly;   // mode khusus mining: hotspot dimatikan, panel lewat jaringan sumber
  String unitName; // hostname + nama mDNS (kosong = repeater-xxxxxx dari MAC)
  uint8_t txPow;   // daya pancar, satuan 0,25 dBm (nilai wifi_power_t), bawaan 78 = 19,5 dBm
  // Watchdog internet (0 = tahap dimatikan)
  uint16_t wdInt;  // interval cek internet, detik
  uint16_t wdRc;   // putus sekian menit -> sambung ulang sumber
  uint16_t wdSw;   // putus sekian menit -> pindah ke sumber cadangan
  uint16_t wdRs;   // putus sekian menit -> restart (dengan jeda yang makin panjang)
  // Update tarik dari server di Pi
  String updUrl;   // mis. http://192.168.43.10:8070 (kosong = mati)
  uint16_t updAuto; // cek & pasang otomatis tiap sekian jam (0 = hanya manual)
} cfg;

Preferences prefs;
WebServer server(80);
String myId;       // MAC STA tanpa titik dua, identitas unit di rantai
String csrfToken;  // acak tiap boot, wajib ada di setiap POST

volatile bool gotIp = false;
volatile bool staLostEvt = false;
volatile bool staUp = false;
bool naptOn = false;
bool apOn = false;  // hotspot sedang dipancarkan (false di mode khusus mining)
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
bool pickPending = false;   // mode sinyal terkuat: pindai sedang berjalan untuk memilih sumber
int8_t strongCand = -1;     // mode sinyal terkuat: kandidat sumber yang lebih kuat
uint8_t strongHits = 0;     // berapa kali berturut-turut kandidat itu lebih kuat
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
String otaBadVer;                  // versi yang pernah di-rollback (tidak dipasang ulang otomatis)

// Update tarik (pull) dari server di Pi
enum PullState { PULL_IDLE, PULL_CHECKING, PULL_DOWNLOADING, PULL_DONE, PULL_ERROR };
volatile PullState pullState = PULL_IDLE;
volatile bool pullInstall = false;   // true = pasang kalau ada versi baru, false = cek saja
volatile int pullProgress = 0;       // persen unduhan
// Ditulis dari tugas pull dan dibaca dari loop(): pakai buffer tetap (bukan String) supaya aman antar-tugas
char pullMsg[160] = "-";             // hasil cek/pasang terakhir (untuk panel)
char pullNewVer[48] = "";            // versi di server pada cek terakhir
unsigned long pullLastAt = 0;
// URL server update hasil pencarian otomatis (mDNS atau dari unit di atas lewat /updsrv)
char updFound[104] = "";
char updFoundVia[24] = "-";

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
// Baca string NVS tanpa log error kalau kuncinya belum ada
String nvsStr(Preferences &p, const char *k, const char *def = "") {
  return p.isKey(k) ? p.getString(k, def) : String(def);
}

String keyS(int i) { return i == 0 ? String("sta_ssid") : "sta_ssid" + String(i + 1); }
String keyP(int i) { return i == 0 ? String("sta_pass") : "sta_pass" + String(i + 1); }

void loadConfig() {
  prefs.begin("rep", false);  // rw: buat namespace kalau belum ada
  for (int i = 0; i < MAX_SRC; i++) {
    cfg.srcSsid[i] = nvsStr(prefs, keyS(i).c_str(), "");
    cfg.srcPass[i] = nvsStr(prefs, keyP(i).c_str(), "");
  }
  cfg.apSsid = nvsStr(prefs, "ap_ssid", DEF_AP_SSID);
  cfg.apPass = nvsStr(prefs, "ap_pass", DEF_AP_PASS);
  if (prefs.isKey("ap_ip")) cfg.apIpU = prefs.getUInt("ap_ip");
  else cfg.apIpU = (uint32_t)IPAddress(10, 10, prefs.isKey("ap_net") ? prefs.getUChar("ap_net", 10) : 10, 1);
  cfg.adminPass = nvsStr(prefs, "admin_pass", DEF_ADMIN_PASS);
  cfg.maxCli = prefs.getUChar("max_cli", DEF_MAX_CLI);
  cfg.srcMode = prefs.getUChar("src_mode", 0);
  if (cfg.srcMode > 1) cfg.srcMode = 0;
  if (cfg.maxCli < 1 || cfg.maxCli > MAX_CLI_LIMIT) cfg.maxCli = DEF_MAX_CLI;
  cfg.apOnly = prefs.getBool("ap_only", false);
  cfg.mineOnly = prefs.getBool("mine_only", false);
  cfg.unitName = nvsStr(prefs, "unit_name", "");
  cfg.txPow = prefs.getUChar("tx_pow", 78);
  cfg.wdInt = prefs.getUShort("wd_int", 30);
  cfg.wdRc = prefs.getUShort("wd_rc", 2);
  cfg.wdSw = prefs.getUShort("wd_sw", 5);
  cfg.wdRs = prefs.getUShort("wd_rs", 15);
  cfg.updUrl = nvsStr(prefs, "upd_url", "");
  cfg.updAuto = prefs.getUShort("upd_auto", 0);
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
  prefs.putUChar("src_mode", cfg.srcMode);
  prefs.putBool("ap_only", cfg.apOnly);
  prefs.putBool("mine_only", cfg.mineOnly);
  prefs.putString("unit_name", cfg.unitName);
  prefs.putUChar("tx_pow", cfg.txPow);
  prefs.putUShort("wd_int", cfg.wdInt);
  prefs.putUShort("wd_rc", cfg.wdRc);
  prefs.putUShort("wd_sw", cfg.wdSw);
  prefs.putUShort("wd_rs", cfg.wdRs);
  prefs.putString("upd_url", cfg.updUrl);
  prefs.putUShort("upd_auto", cfg.updAuto);
  prefs.end();
}

void factoryReset() {
  Log.println("[RESET] Menghapus semua pengaturan...");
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
String panelUrl() { return "http://" + (apOn ? apIp().toString() : WiFi.localIP().toString()); }

// Kalau WiFi sumber memakai subnet yang sama dengan hotspot kita (mis. ESP dirantai ke ESP lain),
// routing bentrok -> pindah ke subnet berikutnya, simpan, lalu restart.
bool fixSubnetConflict() {
  if (!apOn) return false;
  IPAddress ip = WiFi.localIP();
  if (!inApSubnet(ip)) return false;
  IPAddress a = apIp();
  IPAddress n(a[0], a[1], a[2] == 255 ? 0 : a[2] + 1, a[3]);
  cfg.apIpU = (uint32_t)n;
  prefs.begin("rep", false);
  prefs.putUInt("ap_ip", cfg.apIpU);
  prefs.end();
  Log.printf("[AP] Subnet bentrok dengan WiFi sumber (%s) -> hotspot pindah ke %s, restart\n", ip.toString().c_str(),
                n.toString().c_str());
  restartAt = millis() + 500;
  return true;
}

// Konfigurasi IP/DHCP hotspot. Hanya dijalankan ulang kalau DNS berubah (atau dipaksa),
// supaya klien yang sudah tersambung tidak terputus setiap ESP32 tersambung ulang ke sumber.
void applyApNetwork(bool force) {
  static uint32_t curDns = 0;
  if (!apOn) return;
  IPAddress dns = WiFi.dnsIP(0);
  if (dns == IPAddress(0, 0, 0, 0)) {
    if (!force) return;  // belum dapat DNS dari sumber, pertahankan yang lama
    dns = IPAddress(8, 8, 8, 8);
  }
  if (!force && (uint32_t)dns == curDns) return;
  curDns = (uint32_t)dns;
  // Hanya DNS yang berubah: perbarui DNS di server DHCP yang sedang jalan, JANGAN softAPConfig().
  // softAPConfig() menyalakan ulang server DHCP dan daftar sewanya hilang, lalu klien baru bisa diberi
  // IP yang masih dipakai klien lama (IP bentrok, mis. Pi dan HP sama-sama 192.168.x.101).
  esp_netif_t *apn = esp_netif_get_handle_from_ifkey("WIFI_AP_DEF");
  if (!force && apn) {
    esp_netif_dns_info_t di = {};
    di.ip.type = ESP_IPADDR_TYPE_V4;
    di.ip.u_addr.ip4.addr = (uint32_t)dns;
    if (esp_netif_set_dns_info(apn, ESP_NETIF_DNS_MAIN, &di) == ESP_OK) {
      Log.printf("[AP] DNS klien -> %s (tanpa restart DHCP)\n", dns.toString().c_str());
      return;
    }
  }
  WiFi.softAPConfig(apIp(), apIp(), AP_MASK, dhcpStart(), dns);
  naptOn = false;  // diaktifkan (ulang) oleh ensureNapt() setelah AP benar-benar jalan
  Log.printf("[AP] DNS klien -> %s\n", dns.toString().c_str());
}

void ensureNapt() {
  static unsigned long lastTry = 0;
  if (naptOn || millis() - lastTry < 1000) return;
  lastTry = millis();
  if (!WiFi.AP.started()) return;
  naptOn = WiFi.AP.enableNAPT(true);
  if (naptOn) Log.println("[AP] NAPT aktif");
}

// ---------- Penghitung lalu lintas sumber (untuk grafik realtime) ----------
// Membungkus fungsi input/linkoutput netif STA di lwIP: setiap paket yang masuk/keluar lewat WiFi sumber
// (termasuk yang diteruskan NAT dari klien hotspot) dihitung bytenya.
volatile uint32_t staRxBytes = 0, staTxBytes = 0;
volatile bool cntHooked = false;
static netif_input_fn origStaIn = nullptr;
static netif_linkoutput_fn origStaOut = nullptr;
static err_t cntStaIn(struct pbuf *p, struct netif *n) {
  if (p) staRxBytes += p->tot_len;
  return origStaIn(p, n);
}
static err_t cntStaOut(struct netif *n, struct pbuf *p) {
  if (p) staTxBytes += p->tot_len;
  return origStaOut(n, p);
}
void hookStaCounters() {
  esp_netif_t *en = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
  if (!en) return;
  struct netif *n = (struct netif *)esp_netif_get_netif_impl(en);
  if (!n || n->input == cntStaIn || !n->input || !n->linkoutput) return;
  origStaIn = n->input;
  origStaOut = n->linkoutput;
  n->linkoutput = cntStaOut;
  n->input = cntStaIn;
  cntHooked = true;
}

// ---------- Klien hotspot: IP, hostname DHCP, nama buatan pengguna ----------
// esp_netif_dhcps_get_clients_by_mac() hanya tahu sewa DHCP yang dibuat sejak server DHCP terakhir dinyalakan.
// softAPConfig() (mis. saat DNS berubah karena pindah ke WiFi sumber lain) menyalakan ulang server DHCP,
// daftar sewanya kosong, padahal klien tetap memakai IP lama -> IP tampil "-". Karena itu IP juga dicatat
// dari event "IP diberikan ke klien" (sekalian hostname dari DHCP option 12) dan dicari di tabel ARP lwIP.
#define CLI_CACHE 12
#define CLI_NAME_MAX 24
struct CliInfo {
  uint8_t mac[6];
  uint32_t ip;
  char host[33];
};
static CliInfo cliCache[CLI_CACHE];
static uint8_t cliNext = 0;
static portMUX_TYPE cliMux = portMUX_INITIALIZER_UNLOCKED;

static void cliRemember(const uint8_t *mac, uint32_t ip, const char *host) {
  portENTER_CRITICAL(&cliMux);
  int k = -1;
  for (int i = 0; i < CLI_CACHE; i++)
    if (!memcmp(cliCache[i].mac, mac, 6)) { k = i; break; }
  if (k < 0) {
    k = cliNext;
    cliNext = (cliNext + 1) % CLI_CACHE;
    memcpy(cliCache[k].mac, mac, 6);
    cliCache[k].ip = 0;
    cliCache[k].host[0] = 0;
  }
  if (ip) cliCache[k].ip = ip;
  if (host && host[0]) strlcpy(cliCache[k].host, host, sizeof(cliCache[k].host));
  portEXIT_CRITICAL(&cliMux);
}

static uint32_t cliLookup(const uint8_t *mac, char *host, size_t hostLen) {
  uint32_t ip = 0;
  host[0] = 0;
  portENTER_CRITICAL(&cliMux);
  for (int i = 0; i < CLI_CACHE; i++)
    if (!memcmp(cliCache[i].mac, mac, 6)) {
      ip = cliCache[i].ip;
      strlcpy(host, cliCache[i].host, hostLen);
      break;
    }
  portEXIT_CRITICAL(&cliMux);
  return ip;
}

// Cari IP klien di tabel ARP lwIP (hanya entri milik antarmuka hotspot)
static uint32_t arpLookup(struct netif *apn, const uint8_t *mac) {
  uint32_t found = 0;
  if (!apn) return 0;
#if LWIP_TCPIP_CORE_LOCKING
  LOCK_TCPIP_CORE();
#endif
  for (size_t i = 0; i < ARP_TABLE_SIZE && !found; i++) {
    ip4_addr_t *ip;
    struct netif *nf;
    struct eth_addr *ea;
    if (etharp_get_entry(i, &ip, &nf, &ea) && nf == apn && ea && ip && !memcmp(ea->addr, mac, 6)) found = ip->addr;
  }
#if LWIP_TCPIP_CORE_LOCKING
  UNLOCK_TCPIP_CORE();
#endif
  return found;
}

String cliKey(const uint8_t *m) {
  char k[13];
  snprintf(k, sizeof(k), "%02x%02x%02x%02x%02x%02x", m[0], m[1], m[2], m[3], m[4], m[5]);
  return String(k);
}

void onWiFiEvent(arduino_event_id_t event, arduino_event_info_t info) {
  switch (event) {
    case ARDUINO_EVENT_WIFI_STA_GOT_IP:
      gotIp = true;
      hookStaCounters();
      break;
    case ARDUINO_EVENT_WIFI_STA_DISCONNECTED:
      staLostEvt = true;
      Log.printf("[STA] Terputus (alasan %d)\n", info.wifi_sta_disconnected.reason);
      break;
    case ARDUINO_EVENT_WIFI_AP_STACONNECTED:
      Log.println("[AP] Klien masuk");
      break;
    case ARDUINO_EVENT_WIFI_AP_STADISCONNECTED:
      Log.println("[AP] Klien keluar");
      break;
    case ARDUINO_EVENT_WIFI_AP_STAIPASSIGNED: {
      const auto &a = info.wifi_ap_staipassigned;
      cliRemember(a.mac, a.ip.addr, a.hostname);
      Log.printf("[AP] Klien %s dapat IP %s%s%s\n", cliKey(a.mac).c_str(), IPAddress(a.ip.addr).toString().c_str(),
                 a.hostname[0] ? " - " : "", a.hostname);
      break;
    }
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
  otaBadVer = nvsStr(p, "badver", "");
  String newL = nvsStr(p, "new", "");
  String prevL = nvsStr(p, "prev", "");
  if (newL.length()) {
    if (run && newL == run->label) {
      uint8_t t = p.getUChar("try", 0) + 1;
      p.putUChar("try", t);
      Log.printf("[OTA] Firmware baru belum terbukti sehat, boot ke-%d dari %d\n", t, OTA_MAX_TRIES);
      if (t > OTA_MAX_TRIES) {
        const esp_partition_t *old =
            esp_partition_find_first(ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_ANY, prevL.c_str());
        p.putString("badver", nvsStr(p, "newver", ""));
        p.remove("new");
        p.remove("try");
        p.putBool("rb", true);
        p.end();
        if (old && esp_ota_set_boot_partition(old) == ESP_OK) {
          Log.printf("[OTA] ROLLBACK ke firmware sebelumnya (%s)\n", prevL.c_str());
          delay(200);
          ESP.restart();
        }
        Log.println("[OTA] Rollback gagal: partisi lama tidak ditemukan");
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

// Dipanggil setelah Update.end() berhasil: catat partisi lama/baru untuk rollback otomatis.
void otaMarkPending(const String &newVer) {
  const esp_partition_t *run = esp_ota_get_running_partition();
  const esp_partition_t *nxt = esp_ota_get_boot_partition();
  if (!run || !nxt || run == nxt) return;
  Preferences p;
  p.begin("ota", false);
  p.putString("prev", run->label);
  p.putString("new", nxt->label);
  p.putString("newver", newVer);
  p.putUChar("try", 0);
  p.end();
}

void otaConfirm() {
  Preferences p;
  p.begin("ota", false);
  p.remove("new");
  p.remove("try");
  p.remove("prev");
  p.remove("newver");
  p.putBool("rb", false);
  p.end();
  otaPending = false;
  otaRolledBack = false;
  Log.println("[OTA] Firmware baru sehat, dikonfirmasi");
}

// Tugas sistem, terpisah dari loop(): (1) restart kalau loop() macet, (2) uji kesehatan firmware OTA baru.
// Catatan: internet putus TIDAK dihitung sebagai firmware tidak sehat.
void systemTask(void *) {
  unsigned long t0 = millis();
  for (;;) {
    vTaskDelay(pdMS_TO_TICKS(2000));
    if (millis() - loopBeat > LOOP_STALL_MS) {
      Log.println("[WD] loop() macet lebih dari 60 detik, restart");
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
      Log.println("[OTA] Firmware baru tidak sehat dalam 3 menit, restart");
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

// ---------- Update tarik (pull) dari server di Pi ----------
// Server menyajikan <url>/<env>/manifest.txt (baris key=value: version, size, sha256, chip_id)
// dan <url>/<env>/firmware.bin. ESP32 yang menyambung keluar, jadi bekerja juga di unit yang di belakang NAT.
// URL yang dipakai: isian manual di panel kalau ada, kalau tidak hasil pencarian otomatis.
String updBase() {
  String u = cfg.updUrl.length() ? cfg.updUrl : String(updFound);
  u.trim();
  while (u.endsWith("/")) u.remove(u.length() - 1);
  return u;
}

String kvGet(const String &body, const char *key) {
  String k = String(key) + "=";
  int i = 0;
  while (i < (int)body.length()) {
    int e = body.indexOf('\n', i);
    if (e < 0) e = body.length();
    String line = body.substring(i, e);
    line.trim();
    if (line.startsWith(k)) return line.substring(k.length());
    i = e + 1;
  }
  return "";
}

// ---------- Pencarian otomatis server update ----------
// 1) mDNS di sisi WiFi sumber: layanan _esp32ota._tcp (dipasang ota_server.py di Pi),
//    lalu nama host raspberrypi.local port 8070. Ini berhasil di unit yang langsung tersambung ke "Ap".
// 2) Kalau gagal: tanya unit di atas (gateway) lewat GET /updsrv. Unit di belakang NAT tidak bisa
//    melihat mDNS jaringan "Ap", jadi URL diteruskan turun lewat rantai.
#define OTA_MDNS_HOST "raspberrypi"
#define OTA_PORT 8070

bool validUrl(const String &u) { return u.startsWith("http://") && u.length() < sizeof(updFound) && u.indexOf(' ') < 0 && u.indexOf('<') < 0; }

void setFound(const String &u, const char *via) {
  strlcpy(updFound, u.c_str(), sizeof(updFound));
  strlcpy(updFoundVia, via, sizeof(updFoundVia));
}

bool discoverUpdateServer() {
  int n = MDNS.queryService("esp32ota", "tcp");
  for (int i = 0; i < n; i++) {
    IPAddress ip = MDNS.address(i);
    if (ip == IPAddress(0, 0, 0, 0) || inApSubnet(ip)) continue;
    setFound("http://" + ip.toString() + ":" + String(MDNS.port(i)), "mDNS layanan");
    return true;
  }
  IPAddress h = MDNS.queryHost(OTA_MDNS_HOST, 2000);
  if (h != IPAddress(0, 0, 0, 0) && !inApSubnet(h)) {
    setFound("http://" + h.toString() + ":" + String(OTA_PORT), "mDNS " OTA_MDNS_HOST ".local");
    return true;
  }
  HTTPClient http;
  http.setConnectTimeout(2000);
  http.setTimeout(2000);
  if (http.begin("http://" + WiFi.gatewayIP().toString() + "/updsrv")) {
    if (http.GET() == 200) {
      String u = http.getString();
      u.trim();
      if (validUrl(u)) {
        http.end();
        setFound(u, "unit di atas");
        return true;
      }
    }
    http.end();
  }
  return false;
}

void discoverTask(void *) {
  vTaskDelay(pdMS_TO_TICKS(20000));
  for (;;) {
    bool ok = false;
    if (staUp && WiFi.status() == WL_CONNECTED) ok = discoverUpdateServer();
    // Ketemu: segarkan tiap 10 menit (IP Pi bisa berubah). Belum: coba lagi tiap 1 menit.
    vTaskDelay(pdMS_TO_TICKS(ok ? 600000 : 60000));
  }
}

void setPullMsg(const String &m) { strlcpy(pullMsg, m.c_str(), sizeof(pullMsg)); }

void pullFinish(PullState st, const String &msg) {
  setPullMsg(msg);
  pullLastAt = millis();
  pullState = st;
  Log.printf("[PULL] %s\n", pullMsg);
}

void doPull() {
  String base = updBase();
  bool install = pullInstall;
  HTTPClient http;
  http.setConnectTimeout(5000);
  http.setTimeout(8000);
  // 1) Manifest
  if (!http.begin(base + "/" FW_ENV "/manifest.txt")) { pullFinish(PULL_ERROR, "URL server update tidak valid"); return; }
  int code = http.GET();
  if (code != 200) {
    http.end();
    if (!cfg.updUrl.length()) setFound("", "-");  // hasil pencarian kedaluwarsa, cari ulang
    pullFinish(PULL_ERROR, "Server update tidak menjawab (" + (code < 0 ? HTTPClient::errorToString(code) : String("HTTP " + String(code))) + ")");
    return;
  }
  String man = http.getString();
  http.end();
  String ver = kvGet(man, "version"), sha = kvGet(man, "sha256");
  long size = kvGet(man, "size").toInt();
  long chip = kvGet(man, "chip_id").length() ? kvGet(man, "chip_id").toInt() : -1;
  sha.toLowerCase();
  strlcpy(pullNewVer, ver.c_str(), sizeof(pullNewVer));
  if (!ver.length() || size <= 0 || sha.length() != 64) { pullFinish(PULL_ERROR, "Manifest tidak lengkap"); return; }
  if (chip >= 0 && chip != MY_CHIP_ID) { pullFinish(PULL_ERROR, "Manifest untuk chip lain (ID " + String(chip) + ")"); return; }
  if (ver == FW_VERSION) { pullFinish(PULL_DONE, "Sudah versi terbaru (v" + ver + ")"); return; }
  if (!install) { pullFinish(PULL_DONE, "Versi baru tersedia: v" + ver); return; }
  const esp_partition_t *slot = esp_ota_get_next_update_partition(NULL);
  if (!slot || (uint32_t)size > slot->size) { pullFinish(PULL_ERROR, "Firmware terlalu besar untuk slot OTA"); return; }

  // 2) Unduh + tulis ke slot lain, hitung sha256 sambil jalan
  pullState = PULL_DOWNLOADING;
  pullProgress = 0;
  if (!http.begin(base + "/" FW_ENV "/firmware.bin")) { pullFinish(PULL_ERROR, "URL firmware tidak valid"); return; }
  code = http.GET();
  if (code != 200 || http.getSize() != size) {
    http.end();
    pullFinish(PULL_ERROR, "Unduh firmware gagal (HTTP " + String(code) + ", ukuran " + String(http.getSize()) + ")");
    return;
  }
  if (!Update.begin(size, U_FLASH)) {
    http.end();
    pullFinish(PULL_ERROR, String("Update.begin gagal: ") + Update.errorString());
    return;
  }
  SHA256Builder sh;
  sh.begin();
  WiFiClient *s = http.getStreamPtr();
  static uint8_t buf[2048];
  long got = 0;
  String err;
  unsigned long lastData = millis();
  while (got < size && http.connected()) {
    size_t avail = s->available();
    if (!avail) {
      if (millis() - lastData > 15000) { err = "Unduhan berhenti (timeout)"; break; }
      vTaskDelay(pdMS_TO_TICKS(5));
      continue;
    }
    int n = s->readBytes(buf, avail > sizeof(buf) ? sizeof(buf) : avail);
    if (n <= 0) continue;
    lastData = millis();
    if (got == 0) {  // cek header image sebelum menulis apa pun
      if (n < 16 || buf[0] != 0xE9) { err = "File di server bukan firmware aplikasi ESP"; break; }
      uint16_t c = buf[12] | (buf[13] << 8);
      if (c != MY_CHIP_ID) { err = "Firmware di server untuk chip lain (ID " + String(c) + ")"; break; }
    }
    sh.add(buf, n);
    if (Update.write(buf, n) != (size_t)n) { err = String("Tulis flash gagal: ") + Update.errorString(); break; }
    got += n;
    pullProgress = got * 100 / size;
  }
  http.end();
  uint8_t dig[32];
  sh.calculate();
  sh.getBytes(dig);
  if (!err.length() && got != size) err = "Unduhan tidak lengkap (" + String(got) + " dari " + String(size) + " byte)";
  if (!err.length()) {
    char hex[65];
    for (int i = 0; i < 32; i++) snprintf(hex + i * 2, 3, "%02x", dig[i]);
    if (sha != hex) err = "SHA256 tidak cocok, file rusak atau berubah";
  }
  if (err.length()) {
    Update.abort();
    pullFinish(PULL_ERROR, err + ". Firmware lama tetap dipakai.");
    return;
  }
  if (!Update.end(true)) { pullFinish(PULL_ERROR, String("Update.end gagal: ") + Update.errorString()); return; }
  otaMarkPending(ver);
  pullFinish(PULL_DONE, "v" + ver + " terpasang, restart...");
  restartAt = millis() + 1500;
}

void pullTask(void *) {
  doPull();  // fungsi terpisah supaya objek lokal (HTTPClient, String) dibersihkan sebelum tugas dihapus
  vTaskDelete(NULL);
}

// Mulai cek/pasang di tugas terpisah. Kembalikan false kalau tidak bisa dimulai.
bool startPull(bool install) {
  if (pullState == PULL_CHECKING || pullState == PULL_DOWNLOADING) return false;
  if (!updBase().startsWith("http://")) {
    pullFinish(PULL_ERROR, "Server update belum ditemukan. Pastikan server di Pi jalan, tunggu 1 menit, atau isi URL manual.");
    return false;
  }
  if (!staUp) {
    pullFinish(PULL_ERROR, "Belum tersambung ke WiFi sumber");
    return false;
  }
  pullInstall = install;
  pullState = PULL_CHECKING;
  setPullMsg(install ? "Memeriksa dan memasang..." : "Memeriksa...");
  return xTaskCreate(pullTask, "ota_pull", 8192, nullptr, 1, nullptr) == pdPASS;
}

// Cek otomatis berkala (kalau diatur). Versi yang pernah gagal (rollback) tidak dipasang ulang.
void autoPull() {
  static unsigned long last = 0;
  static bool checking = false;
  if (!cfg.updAuto || otaPending) return;
  unsigned long iv = (unsigned long)cfg.updAuto * 3600000UL;
  if (checking) {
    String nv = pullNewVer;
    if (pullState == PULL_DONE && nv.length() && nv != FW_VERSION && nv != otaBadVer &&
        String(pullMsg).startsWith("Versi baru")) {
      checking = false;
      startPull(true);
    } else if (pullState == PULL_DONE || pullState == PULL_ERROR) {
      checking = false;
    }
    return;
  }
  if (!staUp || !inetOk || millis() - last < iv || millis() < 5UL * 60000UL) return;
  last = millis();
  if (startPull(false)) checking = true;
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
  pickPending = false;
  strongCand = -1;
  strongHits = 0;
  WiFi.disconnect(false, false);
  delay(20);
  WiFi.begin(cfg.srcSsid[i].c_str(), cfg.srcPass[i].c_str());
  Log.printf("[STA] Menghubungkan ke sumber %d \"%s\"...\n", i + 1, cfg.srcSsid[i].c_str());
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

int srcCount() {
  int n = 0;
  for (int i = 0; i < MAX_SRC; i++)
    if (cfg.srcSsid[i].length()) n++;
  return n;
}
bool strongestMode() { return cfg.srcMode == 1 && srcCount() > 1; }

// Mulai mencari sumber dari awal. Mode prioritas: langsung sumber 1. Mode sinyal terkuat: pindai dulu,
// lalu handleBgScan() menyambung ke sumber dengan sinyal terbaik (kalau pindai gagal: berurutan seperti biasa).
void startSrcSearch() {
  if (!strongestMode() || scanOwner != SCAN_IDLE) {
    connectSrc(firstSrc());
    return;
  }
  WiFi.disconnect(false, false);  // pindai gagal kalau STA sedang mencoba konek
  delay(20);
  staUp = false;
  curSrc = -1;
  attemptAt = millis();
  WiFi.scanDelete();
  if (WiFi.scanNetworks(true, false) == WIFI_SCAN_RUNNING) {
    scanOwner = SCAN_BG;
    pickPending = true;
    Log.println("[STA] Memindai untuk memilih sumber dengan sinyal terkuat...");
  } else {
    connectSrc(firstSrc());
  }
}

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
    Log.printf("[STA] LOOP: sumber \"%s\" ada di belakang unit ini (rantai %s). Diblokir 10 menit.\n",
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
    Log.printf("[STA] Terhubung ke sumber %d \"%s\", IP %s, kanal %d, RSSI %d\n", curSrc + 1,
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
      Log.println(strongestMode() ? "[STA] Sumber hilang, cari sumber dengan sinyal terkuat"
                                  : "[STA] Sumber hilang, mulai lagi dari sumber utama");
      startSrcSearch();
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
    // Mode prioritas, di sumber cadangan: pindai sesekali, kembali ke sumber yang lebih utama kalau terlihat.
    // Mode sinyal terkuat: pindai sesekali, bandingkan sinyal semua sumber terdaftar.
    bool strong = strongestMode();
    if ((strong || curSrc > 0) && scanOwner == SCAN_IDLE &&
        millis() - lastPrimaryCheck > (strong ? STRONG_CHECK_MS : PRIMARY_CHECK_MS)) {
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

// Hasil pindai latar belakang:
// - memilih sumber saat mulai mencari (mode sinyal terkuat),
// - mode sinyal terkuat: pindah kalau sumber lain jauh lebih kuat (>= STRONG_SWITCH_DB, STRONG_HITS kali berturut-turut),
// - mode prioritas: kalau sumber berprioritas lebih tinggi terlihat, pindah ke sana.
void handleBgScan() {
  if (scanOwner != SCAN_BG) return;
  int n = WiFi.scanComplete();
  if (n == WIFI_SCAN_RUNNING) return;
  int rs[MAX_SRC];  // RSSI terbaik tiap sumber terdaftar (-127 = tidak terlihat)
  for (int j = 0; j < MAX_SRC; j++) rs[j] = -127;
  for (int i = 0; i < n; i++) {
    String s = WiFi.SSID(i);
    int r = WiFi.RSSI(i);
    for (int j = 0; j < MAX_SRC; j++)
      if (cfg.srcSsid[j].length() && s == cfg.srcSsid[j] && r > rs[j]) rs[j] = r;
  }
  WiFi.scanDelete();
  scanOwner = SCAN_IDLE;

  if (pickPending) {
    pickPending = false;
    if (staUp) return;
    // Sumber terkuat yang tidak diblokir karena loop; sumber yang baru gagal hanya dipakai kalau tidak ada pilihan lain
    int best = -1;
    for (int pass = 0; pass < 2 && best < 0; pass++)
      for (int j = 0; j < MAX_SRC; j++) {
        if (!cfg.srcSsid[j].length() || rs[j] <= -127 || timeBefore(loopUntil[j])) continue;
        if (pass == 0 && timeBefore(failUntil[j])) continue;
        if (best < 0 || rs[j] > rs[best]) best = j;
      }
    if (best >= 0) {
      Log.printf("[STA] Sinyal terkuat: sumber %d \"%s\" (%d dBm)\n", best + 1, cfg.srcSsid[best].c_str(), rs[best]);
      connectSrc(best);
    } else {
      Log.println("[STA] Tidak ada sumber terdaftar yang terlihat, coba berurutan");
      connectSrc(firstSrc());
    }
    return;
  }
  if (!staUp || curSrc < 0) return;

  if (strongestMode()) {
    int cur = WiFi.RSSI();
    int best = -1;
    for (int j = 0; j < MAX_SRC; j++) {
      if (j == curSrc || !cfg.srcSsid[j].length() || timeBefore(loopUntil[j]) || timeBefore(failUntil[j])) continue;
      if (rs[j] < STRONG_MIN_RSSI || rs[j] < cur + STRONG_SWITCH_DB) continue;
      if (best < 0 || rs[j] > rs[best]) best = j;
    }
    if (best < 0) {
      strongCand = -1;
      strongHits = 0;
      return;
    }
    if (best == strongCand) strongHits++;
    else {
      strongCand = best;
      strongHits = 1;
    }
    if (strongHits >= STRONG_HITS) {
      Log.printf("[STA] Sumber %d \"%s\" lebih kuat (%d vs %d dBm), pindah ke sana\n", best + 1,
                 cfg.srcSsid[best].c_str(), rs[best], cur);
      connectSrc(best);
    } else {
      Log.printf("[STA] Sumber %d \"%s\" lebih kuat (%d vs %d dBm), dicek sekali lagi sebelum pindah\n", best + 1,
                 cfg.srcSsid[best].c_str(), rs[best], cur);
    }
    return;
  }

  int best = -1;
  for (int j = 0; j < curSrc && best < 0; j++) {
    if (!cfg.srcSsid[j].length() || timeBefore(loopUntil[j]) || timeBefore(failUntil[j])) continue;
    if (rs[j] > -80) best = j;
  }
  if (best >= 0 && staUp) {
    Log.printf("[STA] Sumber %d \"%s\" terlihat lagi, pindah ke sana\n", best + 1, cfg.srcSsid[best].c_str());
    connectSrc(best);
  }
}

// Pemulihan bertahap kalau internet putus (dihitung dari terakhir internet terbukti jalan).
void wdAction(const String &a) {
  wdLastAction = a;
  wdLastActionAt = millis();
  Log.printf("[WD] %s\n", a.c_str());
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
      Log.printf("[WD] Internet putus %lu mnt, restart (ke-%u)\n", off / 60000, (unsigned)wdRestartCount);
      delay(200);
      ESP.restart();
    }
  }
}

void startAp() {
  if (apOn) return;
  if (WiFi.getMode() != WIFI_AP_STA) WiFi.mode(WIFI_AP_STA);
  apOn = true;
  const char *apPass = cfg.apPass.length() >= 8 ? cfg.apPass.c_str() : nullptr;
  WiFi.softAP(cfg.apSsid.c_str(), apPass, 1, 0, cfg.maxCli);
  applyApNetwork(true);
  Log.printf("[AP] Hotspot \"%s\" di %s, maks %d klien\n", cfg.apSsid.c_str(), WiFi.softAPIP().toString().c_str(),
             cfg.maxCli);
}

// Mode khusus mining: kalau WiFi sumber tidak tersambung 3 menit, nyalakan hotspot darurat supaya panel
// tetap bisa dibuka (reset pabrik dengan tombol BOOT 5 detik juga mengembalikan hotspot).
void mineOnlyFallback() {
  static unsigned long okAt = 0;
  if (apOn || !cfg.mineOnly) return;
  if (staUp || !okAt) {
    okAt = millis() ? millis() : 1;
    return;
  }
  if (millis() - okAt > 180000UL) {
    Log.println("[AP] Mode khusus mining: WiFi sumber putus 3 menit, hotspot darurat dinyalakan");
    startAp();
  }
}

void startWiFi() {
  WiFi.persistent(false);
  WiFi.setHostname(hostName().c_str());
  WiFi.onEvent(onWiFiEvent);
  bool mineOnly = cfg.mineOnly && hasSrc();
  WiFi.mode(mineOnly ? WIFI_STA : WIFI_AP_STA);
  WiFi.setSleep(false);
  WiFi.setTxPower((wifi_power_t)cfg.txPow);
  WiFi.setAutoReconnect(false);  // sambung ulang diatur manageSta()
  {
    // WiFi.macAddress() bisa 00:00:.. sebelum driver siap; baca langsung dari eFuse
    uint8_t m[6];
    esp_read_mac(m, ESP_MAC_WIFI_STA);
    char b[13];
    snprintf(b, sizeof(b), "%02X%02X%02X%02X%02X%02X", m[0], m[1], m[2], m[3], m[4], m[5]);
    myId = b;
  }

  if (mineOnly) Log.println("[AP] Mode khusus mining: hotspot dimatikan, panel dibuka lewat jaringan sumber");
  else startAp();

  if (MDNS.begin(hostName().c_str())) {
    MDNS.addService("http", "tcp", 80);
    Log.printf("[mDNS] http://%s.local\n", hostName().c_str());
  }

  if (hasSrc()) startSrcSearch();
  else Log.println("[STA] Belum ada WiFi sumber, atur lewat panel web");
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
  ".cl td{font-size:.85em;font-family:monospace}.cl a.cn{color:inherit;text-decoration:none;font-family:system-ui,sans-serif}.cl small{opacity:.7}" \
  "input.tg{border-color:#2563eb}" \
  "button{margin-top:12px;padding:10px 14px;border:0;border-radius:6px;background:#2563eb;color:#fff;font-size:1em}" \
  "button.sec{background:#475569}button.dng{background:#b91c1c}button:disabled{opacity:.6}" \
  ".ok{color:#4ade80}.bad{color:#f87171}.warn{color:#fbbf24}small{color:#94a3b8}" \
  ".net{padding:7px 0;cursor:pointer;border-bottom:1px solid #334155}" \
  "progress{width:100%;margin-top:10px}" \
  "summary{font-weight:600;font-size:1.05em;cursor:pointer;padding:2px 0}details[open]>summary{margin-bottom:10px}" \
  "details.sub{border-top:1px solid #334155;padding:8px 0}details.sub>summary{font-size:.95em;color:#cbd5e1}" \
  "canvas{display:block;width:100%;height:110px;background:#0f172a;border-radius:6px;margin-top:8px}" \
  "pre{background:#020617;color:#a7f3d0;font-size:.75em;height:280px;overflow:auto;padding:8px;border-radius:6px;" \
  "white-space:pre-wrap;word-break:break-all;margin:8px 0 0}" \
  "body{padding-bottom:72px}details.card{scroll-margin-top:64px}" \
  ".hd{display:flex;justify-content:space-between;align-items:center;gap:8px}.thm{margin:0;padding:6px 10px;background:#334155}" \
  "#sumbar{position:sticky;top:0;z-index:5;display:flex;flex-wrap:wrap;gap:6px;padding:8px 0;background:#0f172a}" \
  "#sumbar span{background:#1e293b;border-radius:14px;padding:4px 10px;font-size:.85em;white-space:nowrap}" \
  ".dot{display:inline-block;width:9px;height:9px;border-radius:50%;margin-right:5px;vertical-align:middle}" \
  ".g{background:#22c55e}.y{background:#eab308}.r{background:#ef4444}" \
  "nav{position:fixed;bottom:0;left:0;right:0;display:flex;background:#0b1222;border-top:1px solid #334155;padding:6px 0 8px;z-index:9}" \
  "nav a{flex:1;color:#cbd5e1;text-decoration:none;font-size:.7em;text-align:center}nav a b{display:block;font-size:1.6em;font-weight:normal}" \
  "#toast{position:fixed;left:50%;bottom:84px;transform:translateX(-50%);background:#16a34a;color:#fff;padding:10px 16px;" \
  "border-radius:8px;opacity:0;transition:opacity .3s;z-index:10;pointer-events:none;max-width:90%;text-align:center}" \
  "#toast.on{opacity:1}#toast.err{background:#b91c1c}" \
  "body.lt{background:#f1f5f9;color:#0f172a}.lt #sumbar{background:#f1f5f9}.lt .card,.lt #sumbar span{background:#fff;box-shadow:0 1px 3px #0002}" \
  ".lt input,.lt select{background:#f8fafc;color:#0f172a;border-color:#cbd5e1}.lt td:first-child,.lt label,.lt small,.lt h3{color:#475569}" \
  ".lt details.sub,.lt .net{border-color:#e2e8f0}.lt nav{background:#fff;border-color:#e2e8f0}.lt nav a{color:#334155}" \
  ".lt .ok{color:#15803d}.lt .bad{color:#b91c1c}.lt .warn{color:#a16207}.lt .thm{background:#e2e8f0}" \
  "h1{font-size:1.15em;margin:8px 0 2px}.sub1{font-size:.8em;color:#94a3b8;margin-top:2px}.lt .sub1{color:#475569}" \
  "#sumbar{display:grid;grid-template-columns:1.35fr 1fr .9fr 1fr;gap:4px;margin-top:6px}" \
  "#sumbar span{font-size:.75em;padding:6px 3px;text-align:center;overflow:hidden;text-overflow:ellipsis;border-radius:10px}" \
  "#sumbar .dot{width:8px;height:8px;margin-right:4px}" \
  ".tabt{font-size:1.1em;margin:10px 0 10px}" \
  "nav a{padding:2px 0;font-size:.75em}nav a.on{color:#60a5fa;font-weight:600}.lt nav a.on{color:#2563eb}" \
  "nav a.on b{transform:scale(1.15)}nav a b{transition:transform .15s}" \
  "#dash{display:none;position:relative;min-height:calc(100vh - 120px)}" \
  ".dsb{position:absolute;top:8px;left:0;display:flex;gap:14px;align-items:center;font-size:.9em;color:#cbd5e1}" \
  ".bars{display:inline-flex;align-items:flex-end;gap:2px;height:15px}.bars i{width:4px;background:#334155;border-radius:1px}" \
  ".bars i:nth-child(1){height:30%}.bars i:nth-child(2){height:55%}.bars i:nth-child(3){height:80%}.bars i:nth-child(4){height:100%}" \
  ".bars.g i.on{background:#22c55e}.bars.y i.on{background:#eab308}.bars.r i.on{background:#ef4444}" \
  ".dthm{position:absolute;top:0;right:0}" \
  ".dclk{position:absolute;top:42%;left:0;right:0;transform:translateY(-50%);text-align:center}" \
  ".dt{font-size:5em;font-weight:200;line-height:1;letter-spacing:1px}.dt small{font-size:.28em;margin-left:8px;color:#94a3b8;font-weight:400}" \
  ".dd{font-size:.95em;color:#94a3b8;margin-top:12px}" \
  ".lt .dsb{color:#334155}.lt .dd,.lt .dt small{color:#475569}" \
  ".dt svg{height:1em;width:auto;vertical-align:bottom;transform:skewX(-6deg)}.dt{font-size:3.6em}" \
  ".ib{float:right;display:inline-block;width:22px;height:22px;line-height:20px;box-sizing:border-box;border:1.5px solid #64748b;border-radius:50%;" \
  "text-align:center;font-size:.75em;font-weight:700;color:#94a3b8;cursor:pointer;margin-left:6px}.shi .ib{background:#2563eb;border-color:#2563eb;color:#fff}" \
  ".card:not(.shi) .hint{display:none!important}" \
  ".plk{display:block;padding:10px 12px;margin:6px 0;border-radius:8px;background:#0f172a;border:1px solid #334155;text-decoration:none;color:inherit}" \
  ".lt .plk{background:#f8fafc;border-color:#cbd5e1}" \
  ".wbal b{font-size:1.6em;display:block;margin:2px 0}#wad{display:block;overflow-wrap:anywhere;cursor:pointer;margin-bottom:6px}" \
  ".wtx{padding:6px 0;border-bottom:1px solid #334155}.wp{color:#22c55e}.wm{color:#f87171}#wtoa{margin-top:6px}" \
  ".card>small.hint,.card>div>small.hint{display:block;background:#0f172a;border-left:3px solid #2563eb;padding:8px 10px;border-radius:6px;margin:8px 0}" \
  ".lt .card>small.hint,.lt .card>div>small.hint{background:#f1f5f9}" \
  ".tsel button{margin-right:8px}.tsel button.on{outline:2px solid #60a5fa}" \
  ".dt .off{opacity:.07}.lt .dt .off{opacity:.025}" \
  ".hi1{background:#0f172a;border-radius:10px;padding:10px 12px;margin-top:10px;font-size:.95em;line-height:1.45;overflow-wrap:anywhere}" \
  ".hi1 .hw{font-size:.82em;color:#94a3b8}.hi1 .hn{font-weight:600;margin:2px 0 4px}.hi1 .hn small{font-weight:400}" \
  ".hi1 .hm{white-space:pre-line}.lt .hi1{background:#f1f5f9}" \
  ".tko{margin-top:12px;overflow-wrap:anywhere}.tkl{font-size:.8em;color:#94a3b8;margin-top:8px}.card,td{overflow-wrap:anywhere}" \
  "#lg{background:#020617;color:#e2e8f0;font-size:.8em;height:300px;overflow:auto;padding:6px 8px;border-radius:8px;margin:8px 0 0;line-height:1.4}" \
  ".ll{padding:3px 0;border-bottom:1px solid #ffffff0f;overflow-wrap:anywhere}.ll i{font-style:normal;color:#64748b;font-size:.85em;margin-right:6px}" \
  ".lb{display:inline-block;font-size:.75em;font-weight:700;padding:0 5px;border-radius:4px;margin-right:6px;background:#334155;color:#e2e8f0}" \
  ".lb.MINING{background:#92400e;color:#fde68a}.lb.STA{background:#075985;color:#bae6fd}.lb.AP{background:#5b21b6;color:#ddd6fe}" \
  ".lb.OTA,.lb.UPD{background:#9d174d;color:#fbcfe8}.lb.NTP{background:#115e59;color:#99f6e4}.lb.WEB{background:#1e40af;color:#bfdbfe}" \
  ".lb.WD{background:#991b1b;color:#fecaca}.lb.TASK,.lb.SPEED,.lb.LAT{background:#3f6212;color:#d9f99d}" \
  ".ll.ok{color:#4ade80;font-weight:700}.ll.hi{color:#fde68a}.ll.hx{font-family:monospace;color:#94a3b8;font-size:.9em}" \
  "#lgst{display:none;background:#78350f33;border:1px solid #b45309;border-radius:8px;padding:8px 10px;margin-top:8px;font-size:.85em}" \
  "#lgst.on{display:block}#lgst b{color:#fbbf24}#lgst table td{padding:1px 0;font-size:.95em}.lt #lgst b{color:#b45309}" \
  ".djob{display:none;margin:22px auto 0;width:max-content;max-width:90%;padding:7px 14px;border-radius:20px;background:#78350f55;" \
  "border:1px solid #b45309;color:#fde68a;font-size:.9em;cursor:pointer}.djob.on{display:block}.lt .djob{background:#fef3c7;color:#92400e}" \
  ".pdot{display:inline-block;width:9px;height:9px;border-radius:50%;background:#f59e0b;margin-right:7px;animation:pls 1.2s infinite}" \
  "@keyframes pls{0%{box-shadow:0 0 0 0 #f59e0bcc}70%{box-shadow:0 0 0 8px #f59e0b00}100%{box-shadow:0 0 0 0 #f59e0b00}}" \
  "#mdl{position:fixed;inset:0;z-index:50;background:#020617b3;display:none;align-items:center;justify-content:center;padding:20px}" \
  "#mdl.on{display:flex}.mb{background:#1e293b;border-radius:16px;padding:22px 20px 18px;width:100%;max-width:340px;text-align:center;" \
  "box-shadow:0 10px 40px #0008;animation:mpop .16s ease-out}@keyframes mpop{from{transform:scale(.9);opacity:0}}" \
  ".mi{font-size:2.4em;line-height:1}.mb h3{margin:10px 0 6px;font-size:1.1em;color:inherit}.mb p{margin:0;font-size:.92em;color:#cbd5e1;line-height:1.45}" \
  ".mbt{display:flex;gap:10px;margin-top:18px}.mbt button{flex:1;margin:0}" \
  ".lt .mb{background:#fff}.lt .mb p{color:#334155}.lt #mdl{background:#0f172a80}"

const char PAGE[] PROGMEM = R"HTML(<!DOCTYPE html><html lang="id"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1"><title>ESP32 Repeater</title><style>%STYLE%</style></head><body><main>
<div id="top"><div class="hd"><h2 id="tabt" class="tabt"></h2></div></div>
<div id="dash"><div class="dsb"><svg id="dbars" viewBox="0 0 22 16" width="22" height="16"><rect x="0" y="12" width="4" height="4" rx="1"/><rect x="6" y="8" width="4" height="8" rx="1"/><rect x="12" y="4" width="4" height="12" rx="1"/><rect x="18" y="0" width="4" height="16" rx="1"/></svg><span id="dnet"><i class="dot r"></i>...</span><span id="dcl">&#128101; -</span></div>
<div class="dclk"><div class="dt" id="dtime">--:--</div><div class="dd" id="ddate">Menunggu jam...</div><div class="djob" id="djob" onclick="tab('alat')"></div></div></div>
<details class="card" id="d_st"><summary>🩺 Status</summary><table id="st"><tr><td>Memuat...</td></tr></table></details>
<details class="card" id="d_cl"><summary>📱 Klien hotspot</summary><table id="cl" class="cl"><tr><td>Memuat...</td></tr></table></details>
<details class="card" id="d_lv"><summary>📈 Grafik realtime</summary>
<small>Diperbarui tiap detik selama bagian ini terbuka, menampilkan 2 menit terakhir. Lalu lintas = data lewat WiFi sumber
(termasuk semua klien hotspot).</small>
<canvas id="c_net"></canvas><canvas id="c_rssi"></canvas><canvas id="c_cl"></canvas><canvas id="c_heap"></canvas><canvas id="c_temp"></canvas>
</details>
<details class="card" id="d_log"><summary>📜 Log realtime</summary>
<small>Pesan yang sama dengan Serial monitor (USB), tanpa kabel. ESP32 menyimpan sekitar 4 KB pesan terakhir.</small>
<div id="lgst"></div><div id="lg"></div>
<label><input type="checkbox" id="las" checked>Gulir otomatis ke pesan terbaru</label>
<button type="button" class="sec" onclick="$('lg').textContent='';toast('Tampilan log dibersihkan')">Bersihkan tampilan</button></details>
<details class="card" id="d_tk"><summary>🧮 Tugas</summary>
<small>Jalankan program kecil di ESP32 dan lihat progres serta hasilnya langsung. Satu tugas pada satu waktu;
hotspot tetap berjalan selama tugas dikerjakan.</small>
<label>Tugas</label><select id="tk" onchange="tkInfo()"></select>
<div id="tkd"></div>
<label>Parameter</label><input id="ta" maxlength="40" autocomplete="off">
<button type="button" id="tb" onclick="tkRun()">Jalankan</button>
<button type="button" class="sec" id="tsb" onclick="tkStop()" disabled>Hentikan</button>
<progress id="tp" max="100" value="0"></progress>
<div class="tko"><div class="tkl">Status</div><div id="ts">-</div><div class="tkl">Hasil</div><div id="tr">-</div></div></details>
<details class="card" id="d_th"><summary>📋 Riwayat tugas</summary>
<small>10 hasil terakhir, tersimpan di ESP32 sampai restart. Kirim ke Pi untuk menyimpan permanen.</small>
<div id="th"><small>Belum ada</small></div>
<button type="button" onclick="tkPost('send=1')">&#128228; Kirim ke Pi</button>
<button type="button" class="sec" onclick="tkCsv()">&#128190; Unduh CSV</button>
<button type="button" class="dng" onclick="ask('&#128465;','Hapus riwayat?','Semua hasil tugas yang tersimpan di ESP32 akan dihapus.','Hapus',1).then(o=>o&&tkPost('clear=1'))">&#128465; Hapus riwayat</button>
<div id="tks" style="margin-top:8px"></div></details>
<details class="card" id="d_pool"><summary>⛓️ Hasil mining di Pi</summary>
<small>Rantai blok dan statistik "Mining bersama" disimpan di server Pi. Buka halamannya atau unduh hasilnya
(JSON bisa diverifikasi ulang, CSV untuk spreadsheet). Ponsel harus bisa menjangkau Pi lewat rantai repeater.</small>
<label><input type="checkbox" id="pauto" onchange="poolAuto(this)">Ikut mining bersama otomatis setelah restart/update</label>
<div id="pl">Mencari alamat Pi...</div></details>
<details class="card" id="d_wal"><summary>👛 Dompet koin</summary>
<small>Koin mainan untuk belajar, tidak bernilai uang. Dompet pemilik ada di Pi (Dompet utama, terpisah dari node):
hadiah mining semua unit masuk ke sana, jadi koin tidak hilang kalau unit rusak. Dompet unit ini dipakai sebagai identitas
penanda tangan kiriman blok dan bisa menerima/mengirim koin. Kunci pribadi dibuat dan disimpan di unit ini (tidak pernah dikirim
keluar, tidak terhapus oleh reset pabrik). Hadiah 50 koin per blok yang ditemukan unit ini. Transfer ditandatangani unit,
lalu Pi memeriksa tanda tangan, saldo, dan nonce (anti transfer ganda) sebelum memasukkannya ke blok berikutnya.</small>
<div class="wbal"><div class="tkl">Saldo</div><b id="wsal">-</b><span id="wav"></span></div>
<div class="tkl">Alamat</div><code id="wad" onclick="navigator.clipboard&&navigator.clipboard.writeText(this.textContent).then(()=>toast('Alamat disalin'))">-</code>
<label>Alamat penerima hadiah mining <small>(kosong = dompet utama di Pi, kalau sudah dibuat; isi alamat lain hanya
kalau hadiah unit ini mau dikirim ke dompet tertentu)</small></label><input id="wpay" maxlength="44" placeholder="esp1..." autocomplete="off">
<button type="button" class="sec" onclick="wPay()">Simpan penerima hadiah</button>
<label>Kirim ke</label><select id="wto"></select>
<input id="wtoa" placeholder="atau tempel alamat esp1..." maxlength="44" autocomplete="off">
<label>Jumlah koin</label><input id="wj" type="number" min="1" value="1">
<label>Catatan <small>(opsional, maks 60 huruf, tanpa |)</small></label><input id="wc" maxlength="60" autocomplete="off">
<button type="button" onclick="wSend('')">&#128228; Kirim</button>
<div id="wst" style="margin-top:8px"></div>
<div class="tkl" style="margin-top:10px">Riwayat</div><div id="whi"><small>-</small></div>
<div class="tkl" style="margin-top:10px">&#129514; Uji celah (harus ditolak Pi)</div>
<button type="button" class="sec" onclick="wSend('ganda')">Transfer ganda</button>
<button type="button" class="sec" onclick="wSend('saldo')">Saldo kurang</button>
<button type="button" class="sec" onclick="wSend('palsu')">Tanda tangan palsu</button>
<div class="tkl" style="margin-top:10px">&#128273; Cadangan kunci</div>
<button type="button" class="sec" onclick="wKeyEx()">Tampilkan kunci pribadi</button>
<button type="button" class="dng" onclick="wKeyIm()">Pulihkan dari cadangan</button>
<code id="wkey" style="display:none;overflow-wrap:anywhere;margin-top:6px"></code>
<input id="wkin" maxlength="64" placeholder="tempel 64 karakter hex kunci cadangan" autocomplete="off" style="margin-top:6px">
<small>Transfer ganda mengirim 1 koin sungguhan, lalu transfer kedua dengan nonce yang sama (harus ditolak).
Hasil uji tampil di sini, di Log realtime, dan di halaman /wallet di Pi.
Kunci pribadi = pemilik dompet. Reset pabrik TIDAK menghapusnya, tapi kalau chip rusak/diganti koin hilang tanpa cadangan.
Simpan cadangan di tempat aman dan jangan dibagikan.</small></details>
<form id="fset" method="post" action="/save"><input type="hidden" name="csrf" value="%CSRF%"></form>
<details class="card" id="d_wifi"><summary>📶 WiFi sumber</summary>
<small>Urutan prioritas: kalau sumber 1 hilang, pindah ke sumber 2, lalu 3, dan kembali ke sumber 1 otomatis kalau muncul lagi.
Sinyal terkuat: pakai sumber terdaftar yang sinyalnya paling kuat. Sinyal dibandingkan tiap 3 menit, dan unit pindah hanya kalau
sumber lain lebih kuat minimal 8 dB pada dua cek berturut-turut, supaya klien tidak sering terputus. Kosongkan SSID untuk menghapus sumber.</small>
<label>Cara memilih sumber</label><select form="fset" name="src_mode" id="src_mode">
<option value="0" %SM0%>Urutan prioritas (1, lalu 2, lalu 3)</option><option value="1" %SM1%>Sinyal terkuat</option></select>
<h3>Sumber 1 (utama)</h3>
<label>SSID</label><input form="fset" name="s1" id="s1" value="%S1%" maxlength="32" autocomplete="off" onfocus="tg(this)">
<label>Password <small>(kosongkan = tetap, kalau SSID tidak diganti)</small></label>
<input form="fset" name="p1" type="password" maxlength="64" autocomplete="new-password">
<h3>Sumber 2 (cadangan)</h3>
<label>SSID</label><input form="fset" name="s2" id="s2" value="%S2%" maxlength="32" autocomplete="off" onfocus="tg(this)">
<label>Password</label><input form="fset" name="p2" type="password" maxlength="64" autocomplete="new-password">
<h3>Sumber 3 (cadangan)</h3>
<label>SSID</label><input form="fset" name="s3" id="s3" value="%S3%" maxlength="32" autocomplete="off" onfocus="tg(this)">
<label>Password</label><input form="fset" name="p3" type="password" maxlength="64" autocomplete="new-password">
<button type="button" class="sec" id="sb" onclick="scan()">Pindai jaringan</button>
<div><small>Klik nama jaringan untuk mengisi kolom SSID yang terakhir dipilih (bergaris biru).</small></div><div id="sl"></div>
<button type="submit" form="fset">&#128190; Simpan</button></details>
<details class="card" id="d_hs"><summary>📡 Hotspot</summary>
<label>Nama hotspot</label><input form="fset" name="ap_ssid" value="%AP_SSID%" maxlength="32" required>
<label>Password hotspot <small>(min. 8 karakter, kosongkan = tetap)</small></label>
<input form="fset" name="ap_pass" type="password" maxlength="63" autocomplete="new-password">
<label>IP hotspot / gateway <small>(mis. 192.168.100.100, subnet /24)</small></label>
<input form="fset" name="ap_ip" value="%AP_IP%" maxlength="15" inputmode="decimal" required>
<label>Maksimal klien <small>(1-10)</small></label>
<input form="fset" name="max_cli" type="number" min="1" max="10" value="%MAX_CLI%" required>
<label>Nama unit <small>(hostname &amp; mDNS, mis. repeater1 -&gt; http://repeater1.local; huruf kecil, angka, minus; kosong = %DEF_NAME%)</small></label>
<input form="fset" name="unit_name" value="%UNIT_NAME%" maxlength="32" pattern="[a-z0-9]([a-z0-9\-]*[a-z0-9])?" autocomplete="off">
<label>Daya pancar (TX power)</label>
<select form="fset" name="tx_pow" id="tx_pow">%TX_OPTS%</select>
<label><input form="fset" type="checkbox" name="mine_only" id="mo" value="1" %MINE_ONLY% onchange="moWarn(this)">&#9935;&#65039; Mode khusus mining (hotspot mati)
<small>Unit hanya tersambung ke WiFi sumber untuk mining. Klien dan unit di belakangnya putus. Panel dibuka dari jaringan
sumber (alamat ditampilkan saat dicentang). Kalau sumber putus 3 menit, hotspot darurat menyala; tombol BOOT 5 detik
mengembalikan pengaturan pabrik.</small></label>
<small>&#128260; Nama, password, IP hotspot, maksimal klien, dan mode khusus mining baru berlaku setelah unit restart (otomatis saat disimpan). Pengaturan lain langsung berlaku.</small>
<button type="submit" form="fset">&#128190; Simpan</button></details>
<details class="card" id="d_wd"><summary>🛡️ Watchdog internet</summary>
<small>Internet dicek dengan menyambung ke 1.1.1.1 / 8.8.8.8. Kalau putus, pemulihan bertahap. Isi 0 untuk mematikan satu tahap.
Jeda restart berlipat (x2, x4, x8) kalau internet tetap putus, supaya unit tidak restart terus saat sumber utama memang mati.</small>
<label>Interval cek (detik, 0 = watchdog mati)</label><input form="fset" name="wd_int" type="number" min="0" max="3600" value="%WD_INT%" required>
<label>Sambung ulang sumber setelah putus (menit)</label><input form="fset" name="wd_rc" type="number" min="0" max="1440" value="%WD_RC%" required>
<label>Pindah ke sumber cadangan setelah (menit)</label><input form="fset" name="wd_sw" type="number" min="0" max="1440" value="%WD_SW%" required>
<label>Restart setelah (menit)</label><input form="fset" name="wd_rs" type="number" min="0" max="1440" value="%WD_RS%" required>
<button type="submit" form="fset">&#128190; Simpan</button></details>
<details class="card" id="d_us"><summary>🖥️ Server update</summary>
<label>URL server update manual <small>(kosongkan = cari otomatis lewat mDNS / unit di atas; isi mis. http://192.168.43.10:8070 kalau pencarian gagal)</small></label>
<input form="fset" name="upd_url" value="%UPD_URL%" maxlength="100" autocomplete="off" inputmode="url">
<label>Cek &amp; pasang otomatis tiap (jam, 0 = hanya manual)</label>
<input form="fset" name="upd_auto" type="number" min="0" max="720" value="%UPD_AUTO%" required>
<button type="submit" form="fset">&#128190; Simpan</button></details>
<details class="card" id="d_sec"><summary>🔐 Keamanan</summary>
<label>Password admin baru <small>(user: admin, min. 8 karakter, kosongkan = tetap)</small></label>
<input form="fset" name="admin_pass" type="password" maxlength="63" autocomplete="new-password">
<label><input form="fset" type="checkbox" name="ap_only" value="1" %AP_ONLY%>Panel hanya bisa dibuka dari sisi hotspot
<small>(dari jaringan sumber ditolak; unit di belakang rantai tetap bisa diatur lewat hotspot unit berikutnya)</small></label>
<button type="submit" form="fset">&#128190; Simpan</button></details>
<details class="card" id="d_tp"><summary>🎨 Tampilan</summary>
<label>Tema</label><div class="tsel"><button type="button" class="sec" id="th_l" onclick="theme('l')">&#9728;&#65039; Terang</button><button type="button" class="sec" id="th_d" onclick="theme('d')">&#127769; Gelap</button></div>
<small>Pilihan tema disimpan di browser HP ini saja.</small></details>
<details class="card" id="d_inf"><summary>ℹ️ Informasi</summary><div id="clk" class="sub1">&#128197; ...</div><table id="inf"><tr><td>Memuat...</td></tr></table></details>
<details class="card" id="d_up"><summary>🔄 Update dari server (Pi)</summary>
<small>ESP32 mengunduh firmware dari server update di Pi. Alamat Pi dicari otomatis (mDNS di jaringan "Ap",
lalu diteruskan ke unit-unit di belakang rantai). Bekerja juga untuk unit di belakang NAT.
Versi yang pernah gagal (rollback) tidak dipasang ulang otomatis.</small>
<table style="margin-top:8px"><tr><td>Server</td><td id="uu">-</td></tr><tr><td>Hasil terakhir</td><td id="ur">-</td></tr></table>
<button type="button" class="sec" onclick="pull(0)">Cek update</button>
<button type="button" onclick="pull(1)">Pasang dari server</button></details>
<details class="card" id="d_fw"><summary>📤 Unggah firmware manual</summary>
<small>Pilih file <b>firmware.bin</b> (bukan firmware.factory.bin) dari folder .pio/build/&lt;env&gt;/. Pengaturan tidak hilang.
Kalau firmware baru tidak sehat dalam 3 kali boot, unit otomatis kembali ke firmware lama.</small>
<input type="file" id="fw" accept=".bin" style="margin-top:10px">
<button type="button" id="ub" onclick="upd()">Unggah &amp; pasang</button>
<progress id="pg" max="100" value="0" hidden></progress><div id="um"></div></details>
<details class="card" id="d_dev"><summary>🔌 Perangkat</summary>
<form method="post" action="/reboot" style="display:inline" onsubmit="event.preventDefault();ask('&#128260;','Restart unit?','Hotspot mati sebentar (sekitar 15 detik). Klien akan tersambung lagi otomatis.','Restart').then(o=>o&&this.submit())"><input type="hidden" name="csrf" value="%CSRF%"><button class="sec">Restart</button></form>
<form method="post" action="/reset" style="display:inline" onsubmit="event.preventDefault();ask('&#9888;&#65039;','Reset pabrik?','Semua pengaturan (WiFi sumber, hotspot, password admin) dihapus dan kembali ke bawaan. Tindakan ini tidak bisa dibatalkan.','Reset',1).then(o=>o&&this.submit())"><input type="hidden" name="csrf" value="%CSRF%"><button class="dng">Reset pabrik</button></form>
</details></main><nav><a href="#" id="t_home" onclick="tab('home');return false"><b>🏠</b>Dashboard</a><a href="#" id="t_pantau" onclick="tab('pantau');return false"><b>📊</b>Pantau</a><a href="#" id="t_alat" onclick="tab('alat');return false"><b>🧮</b>Alat</a><a href="#" id="t_atur" onclick="tab('atur');return false"><b>⚙️</b>Pengaturan</a><a href="#" id="t_sistem" onclick="tab('sistem');return false"><b>🛠️</b>Sistem</a></nav><div id="toast"></div><div id="mdl" onclick="if(event.target==this)mdlEnd(false)"><div class="mb"><div class="mi" id="m_i"></div><h3 id="m_t"></h3><p id="m_m"></p><input id="m_v" maxlength="24" style="display:none;margin-top:12px" onkeydown="if(event.key=='Enter')mdlEnd(true)">
<div class="mbt"><button type="button" class="sec" id="m_n" onclick="mdlEnd(false)">Batal</button><button type="button" id="m_y" onclick="mdlEnd(true)">Oke</button></div></div></div><script>
const CSRF='%CSRF%';const $=id=>document.getElementById(id);
function e(s){return String(s).replace(/[&<>"']/g,c=>({'&':'&amp;','<':'&lt;','>':'&gt;','"':'&quot;',"'":'&#39;'}[c]))}
function bars(r){return r>-55?'sangat kuat':r>-67?'kuat':r>-78?'sedang':'lemah'}
function fmt(s){const d=Math.floor(s/86400),h=Math.floor(s%86400/3600),m=Math.floor(s%3600/60);return (d?d+' hari ':'')+h+' jam '+m+' mnt'}
let tgt=$('s1');function tg(el){tgt.classList.remove('tg');tgt=el;el.classList.add('tg')}tg(tgt);
async function st(){try{const j=await(await fetch('/status')).json();
const r=[['WiFi sumber',j.sta?'<span class=ok>Terhubung</span> ke '+e(j.sta_ssid)+' (sumber '+j.src+(j.smode==1?', sinyal terkuat':'')+')':'<span class=bad>Belum terhubung</span>'+(j.sta_ssid?' (mencoba '+e(j.sta_ssid)+')':' (belum diatur)')]];
if(j.sta)r.push(['Sinyal','<i class="dot '+sigC(j.rssi)+'"></i>'+j.rssi+' dBm ('+bars(j.rssi)+')'],['IP di jaringan sumber',j.sta_ip],['Gateway / DNS',j.gw+' / '+j.dns],['Kanal',j.ch]);
if(j.chain)r.push(['Rantai di atas',e(j.chain)]);
r.push(['Hotspot',e(j.ap_ssid)+' ('+j.ap_ip+')'],['Klien terhubung',j.clients+' / '+j.max_cli],['NAT',j.napt&&j.sta?'<span class=ok>Jalan</span>':'<span class=bad>Belum jalan</span>']);
r.push(['Internet',j.wd_int==0?'<small>watchdog mati</small>':j.inet?'<span class=ok>Tersambung</span>'+(j.inet_chk>=0?' <small>(cek '+j.inet_chk+' dtk lalu)</small>':''):'<span class=bad>Putus</span>'+(j.inet_ok>=0?' <small>(terakhir jalan '+fmt(j.inet_ok)+' lalu)</small>':' <small>(belum pernah jalan sejak boot)</small>')]);
r.push(['Daya pancar',(j.tx/4)+' dBm']);
r.push(['Tindakan watchdog terakhir',e(j.wd_act)+(j.wd_age>=0?' <small>('+fmt(j.wd_age)+' lalu)</small>':'')]);
$('st').innerHTML=r.map(x=>'<tr><td>'+x[0]+'</td><td>'+x[1]+'</td></tr>').join('');r.length=0;
r.push(['Uptime',fmt(j.up)+' <small>(reset: '+e(j.reset)+')</small>'],['RAM bebas',Math.round(j.heap/1024)+' KB <small>(terendah '+Math.round(j.heap_min/1024)+' KB)</small>'],['Suhu chip',j.temp.toFixed(1)+' &deg;C'+(j.temp_approx?' <small>(perkiraan, sensor ESP32 klasik tidak akurat)</small>':'')],['Firmware','v'+e(j.fw)+'<br><small>build '+e(j.build)+', slot '+e(j.part)+'</small>'],['Chip',e(j.chip)],['Nama unit',e(j.host)+'.local'],['ID unit',j.id]);;if(j.slot){const pc=Math.round(j.fw_size*100/j.slot);r.push(['Penyimpanan firmware',Math.round(j.fw_size/1024)+' KB dari '+Math.round(j.slot/1024)+' KB ('+pc+'%), sisa '+Math.round((j.slot-j.fw_size)/1024)+' KB untuk update<br><progress max=100 value='+pc+'></progress>'],['Penyimpanan pengaturan (NVS)',j.nvs_used+' dari '+j.nvs_total+' entri terpakai'],['Flash total',(j.fl_total/1048576).toFixed(0)+' MB'])}
if(j.ota=='pending')r.push(['Firmware','<span class=warn>Baru dipasang, sedang diuji</span>']);
if(j.ota=='rollback')r.push(['Firmware','<span class=bad>Update terakhir gagal, sudah kembali ke firmware lama</span>']);
r.push(['IP di jaringan sumber',j.sta?j.sta_ip:'-'],['IP hotspot (panel)',j.ap_ip]);
$('inf').innerHTML=r.map(x=>'<tr><td>'+x[0]+'</td><td>'+x[1]+'</td></tr>').join('');
$('uu').innerHTML=j.upd_url?e(j.upd_url)+' <small>('+e(j.upd_via)+')</small>':'<small>belum ditemukan</small>';
$('ur').innerHTML=e(j.pull_msg)+(j.pull_st=='dl'?' '+j.pull_pct+'%':'')+(j.pull_age>=0?' <small>('+fmt(j.pull_age)+' lalu)</small>':'');
$('cl').innerHTML=j.cl.length?'<tr><td>Perangkat</td><td>IP</td><td>Sinyal</td></tr>'+j.cl.map(c=>'<tr><td><a href="#" class="cn" data-m="'+c.m+'" data-n="'+e(c.n||'')+'" onclick="clName(this);return false">'+(c.n?'<b>'+e(c.n)+'</b>':c.h?e(c.h):'<i>beri nama</i>')+' &#9999;&#65039;</a><br><small>'+c.m+'</small></td><td>'+(c.i||'-')+(c.d?'<br><small class=bad>'+(c.a?'bentrok':'bentrok?')+'</small>':'')+'</td><td>'+c.r+' dBm</td></tr>').join(''):'<tr><td>Belum ada klien</td></tr>'}catch(x){}}
async function clName(a){const m=a.dataset.m;if(!await ask('&#9999;&#65039;','Nama perangkat',m+' - kosongkan lalu Simpan untuk menghapus nama.','Simpan',0,a.dataset.n))return;
try{const r=await fetch('/clname',{method:'POST',headers:{'X-CSRF-Token':CSRF,'Content-Type':'application/x-www-form-urlencoded'},body:'mac='+encodeURIComponent(m)+'&nama='+encodeURIComponent($('m_v').value.trim())});const t=await r.text();if(!r.ok)throw t;toast('Nama disimpan');st()}catch(x){toast(typeof x=='string'?x:'Gagal menyimpan',1)}}
const sleep=ms=>new Promise(r=>setTimeout(r,ms));
async function scan(){const b=$('sb');b.disabled=true;b.textContent='Memindai...';$('sl').innerHTML='';
try{let j=await(await fetch('/scan?start=1')).json();
for(let i=0;i<30&&j.st=='busy';i++){await sleep(1000);j=await(await fetch('/scan')).json()}
if(j.st!='done')throw 0;const l=j.n;
$('sl').innerHTML=l.length?l.map(n=>'<div class=net data-s="'+e(n.s)+'" onclick="pick(this)">'+e(n.s)+' <small>'+n.r+' dBm, ch '+n.c+(n.o?', terbuka':', terkunci')+'</small></div>').join(''):'<small>Tidak ada jaringan</small>'}
catch(x){$('sl').innerHTML='<small class=bad>Gagal memindai, coba lagi.</small>'}b.disabled=false;b.textContent='Pindai jaringan'}
function pick(el){tgt.value=el.dataset.s;const p=document.querySelector('[name=p'+tgt.id.slice(1)+']');if(p)p.focus()}
async function upd(){const f=$('fw').files[0];if(!f){toast('Pilih file firmware.bin dulu',1);return}
if(!await ask('\u{1F4E4}','Pasang firmware?',f.name+' ('+Math.round(f.size/1024)+' KB). Pengaturan tetap aman, unit restart setelah selesai.','Pasang'))return;
const fd=new FormData();fd.append('firmware',f,f.name);const x=new XMLHttpRequest();
$('ub').disabled=true;$('pg').hidden=false;$('um').textContent='Mengunggah...';
x.upload.onprogress=v=>{if(v.lengthComputable)$('pg').value=v.loaded*100/v.total};
x.onload=()=>{if(x.status==200){toast('Firmware terpasang \u2713 Unit restart');$('um').innerHTML='<span class=ok>Berhasil.</span> ESP32 restart, halaman dimuat ulang dalam 20 detik.';setTimeout(()=>location.reload(),20000)}
else{$('um').innerHTML='<span class=bad>Gagal:</span> '+e(x.responseText.replace(/<[^>]*>/g,' '));$('ub').disabled=false}};
x.onerror=()=>{$('um').innerHTML='<span class=bad>Koneksi terputus saat mengunggah.</span>';$('ub').disabled=false};
x.open('POST','/update');x.setRequestHeader('X-CSRF-Token',CSRF);x.setRequestHeader('X-FW-Size',f.size);x.send(fd)}
async function pull(i){if(i&&!await ask('\u{1F504}','Pasang dari server?','Firmware terbaru diunduh dari server update di Pi lalu dipasang. Unit akan restart.','Pasang'))return;
$('ur').textContent='Memulai...';try{const r=await fetch('/pull',{method:'POST',headers:{'X-CSRF-Token':CSRF,'Content-Type':'application/x-www-form-urlencoded'},body:'install='+i});
const t=await r.text();$('ur').textContent=t;r.ok?toast(t):toast(t,1);setTimeout(st,1500)}catch(x){$('ur').textContent='Gagal menghubungi unit';toast('Gagal menghubungi unit',1)}}
const D=id=>$(id).open&&$(id).style.display!='none';
// Jam nyata: ambil waktu ESP32 tiap menit, jalan sendiri tiap detik di browser
let tOff=null;
// Waktu WITA format 12 jam (AM/PM). full: 0 = jam saja, 1 = tanggal pendek + jam, 2 = hari & tanggal lengkap + jam
function ts12(ms,full){const d=new Date(ms+8*3600e3),p=n=>String(n).padStart(2,'0');let h=d.getUTCHours();const ap=h<12?'AM':'PM';h=h%12||12;
const t=p(h)+':'+p(d.getUTCMinutes())+':'+p(d.getUTCSeconds())+' '+ap;if(!full)return t;
return d.toLocaleDateString('id-ID',full==2?{timeZone:'UTC',weekday:'long',day:'numeric',month:'long',year:'numeric'}:{timeZone:'UTC',day:'numeric',month:'short',year:'numeric'})+' '+t}
const sigC=r=>r>-67?'g':r>-78?'y':'r';
// Bar ringkasan: selalu tampil, diperbarui tiap 5 detik
const sbTick=once(async()=>{const j=await(await fetch('/live')).json();tOff=j.now?j.now*1000-Date.now():null;
const nb=!j.sta?0:j.rssi>-55?4:j.rssi>-67?3:j.rssi>-78?2:1;const bc={g:'#22c55e',y:'#eab308',r:'#ef4444'}[j.sta?sigC(j.rssi):'r'];
[...$('dbars').children].forEach((b,k)=>b.setAttribute('fill',k<nb?bc:'#64748b55'));const up=j.sta&&(j.inet||!j.wd);
$('dnet').innerHTML='<i class="dot '+(up?'g':'r')+'"></i>'+(up?'Aktif':'Putus');$('dcl').innerHTML='&#128101; '+j.cl+' klien';const jb=$('djob');jb.classList.toggle('on',!!j.job);
if(j.job)jb.innerHTML='<span class="pdot"></span>'+(/mining/i.test(j.job)?'\u26CF\uFE0F ':'\u2699\uFE0F ')+e(j.job)+' berjalan &rsaquo;'});
// Jam digital 7 segmen: digambar sebagai SVG, tidak butuh font dari internet
const SG=[0x3f,6,0x5b,0x4f,0x66,0x6d,0x7d,7,0x7f,0x6f];
function seg7(t){const H=(x,y)=>(x+7)+','+y+' '+(x+12)+','+(y-5)+' '+(x+48)+','+(y-5)+' '+(x+53)+','+y+' '+(x+48)+','+(y+5)+' '+(x+12)+','+(y+5),
V=(x,y)=>x+','+(y+2)+' '+(x+5)+','+(y+7)+' '+(x+5)+','+(y+40)+' '+x+','+(y+45)+' '+(x-5)+','+(y+40)+' '+(x-5)+','+(y+7);
let o='',x=0;for(const c of t){if(c==':'){o+='<circle cx="'+(x+8)+'" cy="32" r="5"/><circle cx="'+(x+8)+'" cy="68" r="5"/>';x+=18;continue}
const m=c=='-'?64:SG[+c]||0,P=[H(x,5),V(x+55,3),V(x+55,48),H(x,95),V(x+5,48),V(x+5,3),H(x,50)];
P.forEach((q,i)=>o+='<polygon points="'+q+'"'+(m>>i&1?'':' class="off"')+'/>');x+=72}
return '<svg viewBox="-2 -2 '+(x-8)+' 104" fill="currentColor">'+o+'</svg>'}
function clkDraw(){const n=tOff==null?null:Date.now()+tOff;
$('clk').textContent='\u{1F4C5} '+(n==null?'Jam belum sinkron (menunggu internet)':ts12(n,2)+' WITA');
if(n==null){$('dtime').innerHTML=seg7('--:--:--');$('ddate').textContent='Jam belum sinkron (menunggu internet)'}
else{const t=ts12(n);$('dtime').innerHTML=seg7(t.slice(0,8))+'<small>'+t.slice(9)+'</small>';
$('ddate').textContent=new Date(n+8*3600e3).toLocaleDateString('id-ID',{timeZone:'UTC',weekday:'long',day:'numeric',month:'long',year:'numeric'})}}
sbTick();setInterval(sbTick,5000);setInterval(clkDraw,1000);
// Kotak konfirmasi di dalam panel (pengganti confirm() bawaan browser)
let mRes=null;function ask(ic,t,m,ok,dng,inp){$('m_i').innerHTML=ic;$('m_t').textContent=t;$('m_m').textContent=m;
const mv=$('m_v');mv.style.display=inp===undefined?'none':'block';if(inp!==undefined){mv.value=inp;setTimeout(()=>mv.focus(),60)}
$('m_y').textContent=ok||'Oke';$('m_y').className=dng?'dng':'';$('mdl').classList.add('on');
return new Promise(r=>mRes=r)}
function mdlEnd(v){$('mdl').classList.remove('on');if(mRes){const r=mRes;mRes=null;r(v)}}
document.addEventListener('keydown',v=>{if(v.key=='Escape'&&mRes)mdlEnd(false)});
// Pesan singkat
let tT;function toast(m,err){const t=$('toast');t.textContent=m;t.className='on'+(err?' err':'');clearTimeout(tT);tT=setTimeout(()=>t.className='',2800)}
// Tema terang/gelap (diingat di browser)
function theme(t){if(t===undefined)t=document.body.classList.contains('lt')?'d':'l';document.body.classList.toggle('lt',t=='l');
$('th_l').classList.toggle('on',t=='l');$('th_d').classList.toggle('on',t!='l');try{localStorage.setItem('esp_thm',t)}catch(x){}}
try{theme(localStorage.getItem('esp_thm')||'d')}catch(x){theme('d')}
// Penjelasan: disembunyikan, tampil lewat ikon (!) di judul kartu
document.querySelectorAll('details.card').forEach(d=>{const h=d.querySelectorAll(':scope>small,:scope>div>small,:scope label>small,:scope h3>small');
if(!h.length)return;h.forEach(x=>x.classList.add('hint'));const b=document.createElement('span');b.className='ib';b.textContent='!';b.title='Info';
b.onclick=v=>{v.preventDefault();v.stopPropagation();d.classList.toggle('shi');d.open=true};d.querySelector('summary').appendChild(b)});
// Navigasi bawah
function go(id){const d=$(id);if(!d)return;d.open=true;setTimeout(()=>d.scrollIntoView({behavior:'smooth',block:'start'}),50)}
function once(f){let b=0;return async()=>{if(b)return;b=1;try{await f()}catch(x){}b=0}}
const stTick=()=>{if(D('d_st')||D('d_cl')||D('d_up')||D('d_inf'))st()};
setInterval(stTick,5000);
// Grafik realtime
const LN=120,LV={rssi:[],cl:[],rx:[],tx:[],heap:[],temp:[]};let lvPrev=null;
function push(a,v){a.push(v);if(a.length>LN)a.shift()}
function chart(id,title,u,ser,dec,zero){const c=$(id),w=c.clientWidth,h=c.clientHeight,r=window.devicePixelRatio||1;
c.width=w*r;c.height=h*r;const g=c.getContext('2d');g.scale(r,r);
let mn=Infinity,mx=-Infinity;ser.forEach(s=>s.v.forEach(v=>{if(v!=null){mn=Math.min(mn,v);mx=Math.max(mx,v)}}));
if(mn==Infinity){mn=0;mx=1}if(zero)mn=0;if(mx-mn<1){mx=mn+1}const pd=(mx-mn)*0.1;mx+=pd;if(!zero)mn-=pd;
const top=20,bh=h-top-6;g.strokeStyle='#1e293b';g.beginPath();g.moveTo(0,top+bh/2);g.lineTo(w,top+bh/2);g.stroke();
ser.forEach(s=>{g.strokeStyle=s.c;g.lineWidth=1.6;g.beginPath();let on=false;const L=s.v.length;
s.v.forEach((v,i)=>{if(v==null){on=false;return}const x=w-1-(L-1-i)*(w-1)/(LN-1),y=top+bh-(v-mn)/(mx-mn)*bh;on?g.lineTo(x,y):g.moveTo(x,y);on=true});g.stroke()});
g.font='12px system-ui,sans-serif';g.textAlign='left';let x=6;g.fillStyle='#cbd5e1';g.fillText(title,x,14);x+=g.measureText(title).width+10;
ser.forEach(s=>{const v=s.v.length?s.v[s.v.length-1]:null;const t=s.n+' '+(v==null?'-':v.toFixed(dec))+(u?' '+u:'');g.fillStyle=s.c;g.fillText(t,x,14);x+=g.measureText(t).width+10});
g.fillStyle='#64748b';g.textAlign='right';g.font='10px system-ui,sans-serif';g.fillText(mx.toFixed(dec),w-4,top+10);g.fillText(mn.toFixed(dec),w-4,h-8)}
const lvTick=once(async()=>{if(!D('d_lv'))return;const j=await(await fetch('/live')).json();
let rx=null,tx=null;if(j.cnt&&lvPrev&&j.t>lvPrev.t){const dt=(j.t-lvPrev.t)/1000;rx=((j.rx-lvPrev.rx)>>>0)/1024/dt;tx=((j.tx-lvPrev.tx)>>>0)/1024/dt}
lvPrev=j;push(LV.rx,rx);push(LV.tx,tx);push(LV.rssi,j.sta?j.rssi:null);push(LV.cl,j.cl);push(LV.heap,j.heap/1024);push(LV.temp,j.temp);
chart('c_net',j.cnt?'Lalu lintas':'Lalu lintas (tidak tersedia)','KB/s',[{v:LV.rx,c:'#4ade80',n:'Unduh'},{v:LV.tx,c:'#f472b6',n:'Unggah'}],1,1);
chart('c_rssi','Sinyal sumber','dBm',[{v:LV.rssi,c:'#60a5fa',n:''}],0);
chart('c_cl','Klien hotspot','',[{v:LV.cl,c:'#fbbf24',n:''}],0,1);
chart('c_heap','RAM bebas','KB',[{v:LV.heap,c:'#a78bfa',n:''}],0);
chart('c_temp','Suhu chip','°C',[{v:LV.temp,c:'#fb923c',n:''}],1)});
setInterval(lvTick,1000);
// Log realtime
let lgPos=0;
// Log: tiap baris dipecah jadi jam (redup), label berwarna, dan pesan
let lgRest='';function lgLine(l){if(!l.trim())return null;const d=document.createElement('div');d.className='ll';
const m=l.match(/^\[([^\]]*(?:AM|PM|s))\] ?(?:\[([A-Z]+)\] ?)?(.*)$/);let tm='',tag='',msg=l;if(m){tm=m[1];tag=m[2]||'';msg=m[3]}
if(/DITEMUKAN/.test(msg))d.classList.add('ok');else if(/terbaik baru/.test(msg))d.classList.add('hi');else if(/^ +[0-9a-f]{64}$/.test(msg))d.classList.add('hx');
d.innerHTML=(tm?'<i>'+e(tm)+'</i>':'')+(tag?'<span class="lb '+tag+'">'+tag+'</span>':'')+e(msg.trim());return d}
const lgTick=once(async()=>{if(!D('d_log'))return;const r=await fetch('/log?from='+lgPos);let t=await r.text();
lgPos=+r.headers.get('X-Next')||0;const p=$('lg');if(r.headers.get('X-Cut')=='1'&&p.childElementCount)t='\n[... sebagian log terlewat ...]\n'+t;
if(!t)return;const L=(lgRest+t).split('\n');lgRest=L.pop();L.forEach(l=>{const d=lgLine(l);if(d)p.appendChild(d)});
while(p.childElementCount>400)p.firstChild.remove();if($('las').checked)p.scrollTop=p.scrollHeight});
setInterval(lgTick,1000);
// Tugas
let TK=[],TH=[];
function tkInfo(){const t=TK.find(t=>t.id==$('tk').value);if(!t)return;$('tkd').innerHTML='<small class="hint">'+e(t.desc)+'</small>';$('ta').value=t.def}
function tkShow(j){if(!TK.length&&j.list){TK=j.list;$('tk').innerHTML=TK.map(t=>'<option value="'+e(t.id)+'">'+e(t.label)+'</option>').join('');tkInfo()}
$('ts').innerHTML=j.run?'<span class=warn>Berjalan: '+e(j.name)+'</span> <small>'+(j.ms/1000).toFixed(1)+' dtk</small>':j.name?'Selesai: '+e(j.name)+' <small>('+(j.ms/1000).toFixed(1)+' dtk)</small>':'Belum ada tugas';
$('tp').value=j.pct;$('tr').textContent=j.msg||'-';const g=$('lgst');g.classList.toggle('on',!!j.run);
if(j.run)g.innerHTML='<b>\u23F3 '+e(j.name)+'</b> &middot; '+(j.ms/1000).toFixed(0)+' dtk &middot; '+j.pct+'%<table>'+(j.msg||'').split('\n').filter(x=>x).map(x=>{const k=x.indexOf(': ');
return k>0?'<tr><td>'+e(x.slice(0,k))+'</td><td>'+e(x.slice(k+2))+'</td></tr>':'<tr><td colspan=2>'+e(x)+'</td></tr>'}).join('')+'</table>';$('tr').style.whiteSpace='pre-line';$('tb').disabled=j.run;$('tsb').disabled=!j.run;
TH=j.hist||[];const tt=h=>h.t?ts12(h.t*1000,1):'-';
$('th').innerHTML=TH.length?TH.map(h=>'<div class="hi1"><div class="hw">\u{1F552} '+tt(h)+'</div><div class="hn">'+e(h.name)+' <small>(parameter: '+e(h.arg)+')</small></div><div class="hm">'+e(h.msg)+'</div></div>').join(''):'<small>Belum ada</small>';
$('tks').innerHTML=(j.send?'<small>'+e(j.send)+'</small>':'')+(j.pi?'<br><small>Semua hasil di Pi: <a style="color:#93c5fd" href="'+e(j.pi)+'/results" target="_blank">'+e(j.pi)+'/results</a></small>':'')}
function tkCsv(){if(!TH.length){toast('Riwayat kosong',1);return}const q=v=>'"'+String(v).replace(/"/g,'""')+'"';
const rows=[['waktu','tugas','parameter','hasil']].concat(TH.map(h=>[h.t?ts12(h.t*1000,1):'-',h.name,h.arg,h.msg]));
const b=new Blob(['﻿'+rows.map(r=>r.map(q).join(',')).join('\r\n')],{type:'text/csv'});const a=document.createElement('a');
a.href=URL.createObjectURL(b);a.download='hasil-tugas-'+location.hostname+'.csv';document.body.appendChild(a);a.click();a.remove();toast('CSV diunduh \u2713')}
const tkTick=once(async()=>{if(!D('d_tk')&&!D('d_th')&&!D('d_log'))return;tkShow(await(await fetch('/task')).json())});
setInterval(tkTick,1000);
async function tkPost(b){try{const r=await fetch('/task',{method:'POST',headers:{'X-CSRF-Token':CSRF,'Content-Type':'application/x-www-form-urlencoded'},body:b});
const t=await r.text();r.status==200?toast(t+' \u2713'):toast(t,1)}catch(x){toast('Gagal menghubungi unit',1)}tkTick()}
function tkRun(){$('d_log').open=true;lgTick();tkPost('id='+encodeURIComponent($('tk').value)+'&arg='+encodeURIComponent($('ta').value))}
function tkStop(){tkPost('stop=1')}
function saveOpen(){try{localStorage.setItem('esp_open',JSON.stringify([...document.querySelectorAll('details.card')].filter(d=>d.open).map(d=>d.id)))}catch(x){}}
$('fset').addEventListener('submit',async e=>{e.preventDefault();const f=e.target,bs=document.querySelectorAll('button[form=fset]');
const b=new URLSearchParams(new FormData(f));b.set('ajax','1');bs.forEach(x=>x.disabled=true);toast('Menyimpan...');
try{const r=await fetch('/save',{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},body:b});
const ct=r.headers.get('Content-Type')||'';if(!ct.includes('json')){const h=await r.text();document.open();document.write(h);document.close();return}
const j=await r.json();if(!j.ok){toast(j.msg||'Gagal menyimpan',1);return}
document.querySelectorAll('input[form=fset][type=password]').forEach(x=>x.value='');
if(j.relogin){await ask('&#128272;','Password admin diganti','Tersimpan ✓ Panel dimuat ulang. Masuk lagi dengan user admin dan password yang baru.','OK');location.reload();return}
toast(j.src?'Tersimpan ✓ WiFi sumber disambung ulang':'Tersimpan ✓');if(typeof st=='function')st()}
catch(x){toast('Gagal menghubungi unit',1)}finally{bs.forEach(x=>x.disabled=false)}});
document.querySelectorAll('details.card').forEach(d=>d.addEventListener('toggle',()=>{saveOpen();if(!d.open)return;
if(d.id=='d_st'||d.id=='d_cl'||d.id=='d_up'||d.id=='d_inf')st();if(d.id=='d_lv')lvTick();if(d.id=='d_log')lgTick();if(d.id=='d_tk'||d.id=='d_th')tkTick();if(d.id=='d_pool')poolLinks();if(d.id=='d_wal')wLoad()}));
let WAL=null;
async function wInfo(){WAL=await(await fetch('/wallet')).json();$('pauto').checked=WAL.auto;if(document.activeElement!=$('wpay'))$('wpay').value=WAL.payto&&WAL.payto!=WAL.addr?WAL.payto:'';return WAL}
async function wKeyCall(b){const r=await fetch('/wallet/key',{method:'POST',headers:{'X-CSRF-Token':CSRF,'Content-Type':'application/x-www-form-urlencoded'},body:b});const t=await r.text();if(!r.ok)throw t;return t}
async function wKeyEx(){if(!(await ask('&#128273;','Tampilkan kunci pribadi?','Siapa pun yang tahu kunci ini bisa memakai koin dompet unit ini. Pastikan tidak ada yang melihat layar.','Tampilkan',1)))return;
try{const k=await wKeyCall('aksi=ekspor');const e=$('wkey');e.textContent=k;e.style.display='block';toast('Salin dan simpan di tempat aman')}catch(x){toast('Gagal: '+x)}}
async function wKeyIm(){const k=$('wkin').value.trim();if(!/^[0-9a-fA-F]{64}$/.test(k)){toast('Tempel 64 karakter hex dulu');return}
if(!(await ask('&#128273;','Ganti kunci dompet?','Kunci sekarang diganti dengan kunci cadangan. Kalau kunci sekarang belum dicadangkan, koinnya tidak bisa dipakai lagi.','Ganti',1)))return;
try{const a=await wKeyCall('aksi=impor&sk='+k);$('wkin').value='';toast('Dompet dipulihkan');wLoad()}catch(x){toast('Gagal: '+x)}}
async function wPay(){const a=$('wpay').value.trim().toLowerCase();const r=await fetch('/pool/auto',{method:'POST',headers:{'X-CSRF-Token':CSRF,'Content-Type':'application/x-www-form-urlencoded'},body:'payto='+encodeURIComponent(a)});toast(r.ok?(a?'Hadiah ke '+a.slice(0,12)+'...':'Hadiah ke dompet unit ini'):await r.text())}
async function poolAuto(c){try{const r=await fetch('/pool/auto',{method:'POST',headers:{'X-CSRF-Token':CSRF,'Content-Type':'application/x-www-form-urlencoded'},body:'auto='+(c.checked?1:0)});toast(c.checked?'Ikut otomatis setelah restart':'Tidak ikut otomatis');if(!r.ok)throw 0}catch(x){c.checked=!c.checked;toast('Gagal menyimpan')}}
function wEsc(t){return String(t).replace(/[&<>"]/g,c=>({'&':'&amp;','<':'&lt;','>':'&gt;','"':'&quot;'}[c]))}
async function wLoad(){try{const w=await wInfo();if(w.err){$('wst').textContent='Dompet: '+w.err;return}$('wad').textContent=w.addr;
if(!w.pool){$('wsal').textContent='?';$('wst').innerHTML='Alamat Pi belum ditemukan. Isi URL manual di Pengaturan &rarr; Server update.';return}
const [i,ws]=await Promise.all([fetch(w.pool+'/wallet/'+w.addr+'.json').then(r=>r.json()),fetch(w.pool+'/wallets.json').then(r=>r.json())]);
$('wsal').textContent=i.saldo.toLocaleString('id-ID')+' koin';$('wav').textContent=i.tersedia!=i.saldo?' (tersedia '+i.tersedia.toLocaleString('id-ID')+')':'';
const sel=$('wto'),cur=sel.value;sel.innerHTML=ws.filter(x=>x.alamat!=w.addr).map(x=>'<option value="'+x.alamat+'">'+wEsc(x.nama||x.alamat.slice(0,14))+' ('+x.saldo+')</option>').join('')||'<option value="">Belum ada dompet lain</option>';if(cur)sel.value=cur;
$('whi').innerHTML=(i.riwayat.map(e=>'<div class="wtx"><b class="'+(e.jumlah>0?'wp':'wm')+'">'+(e.jumlah>0?'+':'')+e.jumlah+'</b> '+
(e.jenis=='hadiah'?'&#127942; hadiah blok':e.jenis=='blok offline'?'&#128225; hadiah blok offline':e.jenis=='bagi hadiah'?'&#9935;&#65039; bagian hadiah':e.jenis=='temuan'?'&#127942; temuan blok':(e.jenis=='kirim'?'ke ':'dari ')+wEsc(e.nama_lawan||e.lawan.slice(0,14)))+
(e.catatan&&e.jenis!='hadiah'&&e.jenis!='blok offline'?' &middot; '+wEsc(e.catatan):'')+'<br><small>'+wEsc(e.status)+(e.waktu_teks?' &middot; '+e.waktu_teks:'')+'</small></div>').join('')||'<small>Belum ada</small>')+
(i.ditolak.length?'<div class="tkl" style="margin-top:8px">&#128683; Ditolak</div>'+i.ditolak.map(e=>'<div class="wtx"><small>'+wEsc(e.waktu)+'</small><br>'+wEsc(e.alasan)+'</div>').join(''):'')}
catch(x){$('wst').textContent='Gagal menghubungi Pi: '+x}}
async function wSign(ke,j,n,c){const r=await fetch('/wallet/sign',{method:'POST',headers:{'X-CSRF-Token':CSRF,'Content-Type':'application/x-www-form-urlencoded'},
body:'ke='+encodeURIComponent(ke)+'&jumlah='+j+'&nonce='+n+'&catatan='+encodeURIComponent(c)});const t=await r.text();if(!r.ok)throw t;return t}
async function wPost(tx){const t=await(await fetch(WAL.pool+'/tx',{method:'POST',body:tx})).text();const o={};t.split('\n').forEach(l=>{const k=l.indexOf('=');if(k>0)o[l.slice(0,k)]=l.slice(k+1)});return o}
async function wSend(test){const st=$('wst');try{const w=WAL||await wInfo();if(!w.pool)throw 'alamat Pi belum ditemukan';
const ke=($('wtoa').value.trim()||$('wto').value).toLowerCase();if(!ke)throw 'pilih penerima';
const i=await(await fetch(w.pool+'/wallet/'+w.addr+'.json')).json();let j=Math.floor(+$('wj').value),c=$('wc').value;
if(test=='saldo')j=i.tersedia+1000;if(test=='ganda')j=1;if(test=='palsu')j=1;
if(!test&&!(await ask('&#128228;','Kirim '+j+' koin?','Ke '+ke+(c?'\nCatatan: '+c:''),'Kirim')))return;
st.textContent='Menandatangani...';let tx=await wSign(ke,j,i.nonce_berikut,test?'uji '+test:c);
if(test=='palsu')tx=tx.replace(/jumlah=1\n/,'jumlah=999\n');
let r=await wPost(tx),m=(r.status=='diterima'?'\u2705 Diterima Pi, menunggu blok berikutnya':'\u{1F6AB} Ditolak: '+(r.msg||r.status));
if(test=='ganda'&&r.status=='diterima'){const tx2=await wSign(ke,1,i.nonce_berikut,'uji ganda kedua');const r2=await wPost(tx2);
m='Transfer pertama diterima. Transfer kedua (nonce '+i.nonce_berikut+' sama): '+(r2.status=='tolak'?'\u2705 ditolak: '+r2.msg:'\u26A0\uFE0F '+r2.status+' (celah!)')}
else if(test)m=(r.status=='tolak'?'\u2705 Uji lulus, Pi menolak: '+r.msg:'\u26A0\uFE0F Pi menerima, celah ditemukan!');
st.textContent=m;toast(r.status=='diterima'&&!test?'Transfer terkirim':'Selesai');wLoad()}catch(x){st.textContent='Gagal: '+x}}
async function moWarn(c){if(!c.checked)return;let s={};try{s=await(await fetch('/status')).json()}catch(x){}
const srcs=[...document.querySelectorAll('input[form=fset][name^=s][name$=_ssid],input[form=fset][name=s1],input[form=fset][name=s2],input[form=fset][name=s3]')].map(x=>x.value).filter(x=>x);
const bad=/^esp32/i.test(s.sta_ssid||'')||!!s.chain||srcs.some(x=>/^esp32/i.test(x));
const host=(s.host||'nama-unit')+'.local';
let m='Setelah disimpan, hotspot mati: klien dan unit di belakang unit ini putus. Unit tersambung langsung ke akses point utama (WiFi sumber), lalu panel dibuka dari ponsel yang tersambung ke akses point itu di http://'+(s.sta_ip||'(IP sumber)')+' atau http://'+host+'. Opsi panel hanya dari hotspot ikut dimatikan.';
if(bad)m='⚠️ WiFi sumber unit ini sekarang hotspot ESP32 lain ('+(s.sta_ssid||srcs.join(', '))+'). Di mode khusus mining, panel di belakang NAT ESP32 tidak bisa dibuka dari ponsel di akses point utama. Atur dulu WiFi sumber 1 ke akses point utama (mis. hotspot ponsel), simpan, lalu nyalakan mode ini. '+m;
if(!(await ask('&#9935;&#65039;','Matikan hotspot?',m,bad?'Tetap centang':'Ya, centang',1)))c.checked=false}
async function poolLinks(){try{const u=(await(await fetch('/status')).json()).upd_url;if(!u){$('pl').innerHTML='Alamat Pi belum ditemukan. Isi URL manual di Pengaturan &rarr; Server update.';return}
const L=[['/dompet','\u{1F45B} Dompet utama (pemilik)'],['/pool','\u26CF\uFE0F Halaman mining'],['/chain','\u26D3\uFE0F Rantai blok + cek keaslian'],['/chain.json','\u{1F4BE} Unduh rantai (JSON)'],['/chain.csv','\u{1F4CA} Unduh rantai (CSV)'],['/pool/units.csv','\u{1F4C8} Unduh statistik unit (CSV)']];
$('pl').innerHTML=L.map(x=>'<a class="plk" target="_blank" rel="noopener" href="'+u+x[0]+'">'+x[1]+'</a>').join('')}catch(x){$('pl').textContent='Gagal membaca status'}}
// Menu utama di bawah: hanya bagian dari kelompok terpilih yang tampil
const TABS={home:['',[]],pantau:['\u{1F4CA} Pantau',['d_st','d_cl','d_lv']],alat:['\u{1F9EE} Alat',['d_log','d_tk','d_th','d_pool','d_wal']],
atur:['\u2699\uFE0F Pengaturan',['d_wifi','d_hs','d_wd','d_us','d_sec','d_tp']],sistem:['\u{1F6E0}\uFE0F Sistem',['d_inf','d_up','d_fw','d_dev']]};
function tab(g){if(!TABS[g])g='home';const ids=TABS[g][1];const h=g=='home';
$('dash').style.display=h?'block':'none';$('top').style.display=h?'none':'';
document.querySelectorAll('details.card').forEach(d=>d.style.display=ids.includes(d.id)?'':'none');
document.querySelectorAll('nav a').forEach(a=>a.classList.toggle('on',a.id=='t_'+g));$('tabt').textContent=TABS[g][0];
if(g=='alat'){$('d_tk').open=true;$('d_log').open=true}try{localStorage.setItem('esp_tab',g)}catch(x){}window.scrollTo(0,0);
if(['d_st','d_cl','d_up','d_inf'].some(i=>D(i)))st();lvTick();lgTick();tkTick()}
{let o=null;try{o=localStorage.getItem('esp_open')}catch(x){}
(o?(()=>{try{return JSON.parse(o)}catch(x){return[]}})():['d_st']).forEach(id=>{const d=$(id);if(d)d.open=true});
let t=null;try{t=localStorage.getItem('esp_tab')}catch(x){}tab(t||'home')}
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
  if (cfg.apOnly && apOn && !inApSubnet(server.client().remoteIP())) {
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

// Isi placeholder %..% pada satu potongan halaman
static void fillPage(String &p, const String &txOpts) {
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
  p.replace("%MINE_ONLY%", cfg.mineOnly ? "checked" : "");
  p.replace("%UNIT_NAME%", htmlEsc(cfg.unitName));
  p.replace("%DEF_NAME%", defaultUnitName());
  p.replace("%WD_INT%", String(cfg.wdInt));
  p.replace("%WD_RC%", String(cfg.wdRc));
  p.replace("%WD_SW%", String(cfg.wdSw));
  p.replace("%SM0%", cfg.srcMode == 0 ? "selected" : "");
  p.replace("%SM1%", cfg.srcMode == 1 ? "selected" : "");
  p.replace("%WD_RS%", String(cfg.wdRs));
  p.replace("%UPD_URL%", htmlEsc(cfg.updUrl));
  p.replace("%UPD_AUTO%", String(cfg.updAuto));
  p.replace("%TX_OPTS%", txOpts);
}

// Halaman dikirim per potongan (~2 KB, dipotong di akhir baris) dengan chunked transfer. Sebelumnya seluruh
// halaman (~50 KB) disusun dalam satu String; saat heap terfragmentasi String.replace("%STYLE%") gagal diam-diam,
// sehingga CSS tidak terkirim dan panel tampil polos (v2.6.1).
void sendPage(const char *page) {
  String txOpts;
  {
    static const uint8_t lv[] = {78, 76, 74, 68, 60, 52, 44, 34, 28, 20, 8};
    for (uint8_t v : lv) {
      txOpts += "<option value=\"" + String(v) + "\"" + (v == cfg.txPow ? " selected" : "") + ">" + String(v / 4.0, 2) +
                " dBm" + (v == 78 ? " (maks, bawaan)" : "") + "</option>";
    }
  }
  server.sendHeader("Cache-Control", "no-store");
  server.setContentLength(CONTENT_LENGTH_UNKNOWN);
  server.send(200, "text/html; charset=utf-8", "");
  size_t n = strlen(page), i = 0;
  while (i < n) {
    size_t e = i + 2048;
    if (e >= n) e = n;
    else {
      while (e < n && page[e] != '\n') e++;
      if (e < n) e++;
    }
    String c;
    if (!c.reserve(e - i + 256)) {
      Log.println("[WEB] Memori tidak cukup untuk mengirim halaman");
      break;
    }
    c.concat(page + i, e - i);
    int st = c.indexOf("%STYLE%");
    if (st >= 0) {
      String a = c.substring(0, st);
      fillPage(a, txOpts);
      server.sendContent(a);
      server.sendContent(PAGE_STYLE);
      c = c.substring(st + 7);
    }
    fillPage(c, txOpts);
    server.sendContent(c);
    i = e;
  }
  server.sendContent("");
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

// Daftar klien hotspot: MAC, IP, RSSI, hostname DHCP (h), nama buatan pengguna (n).
// IP dicari berurutan: sewa DHCP aktif -> catatan event IP -> tabel ARP.
String clientsJson() {
  wifi_sta_list_t list;
  if (esp_wifi_ap_get_sta_list(&list) != ESP_OK) return "[]";
  esp_netif_pair_mac_ip_t pairs[ESP_WIFI_MAX_CONN_NUM];
  int n = list.num > ESP_WIFI_MAX_CONN_NUM ? ESP_WIFI_MAX_CONN_NUM : list.num;
  for (int i = 0; i < n; i++) {
    memcpy(pairs[i].mac, list.sta[i].mac, 6);
    pairs[i].ip.addr = 0;
  }
  esp_netif_t *ap = esp_netif_get_handle_from_ifkey("WIFI_AP_DEF");
  if (ap && n) esp_netif_dhcps_get_clients_by_mac(ap, n, pairs);
  struct netif *apn = ap ? (struct netif *)esp_netif_get_netif_impl(ap) : nullptr;
  // Urutan sumber IP: tabel ARP (IP yang benar-benar dipakai perangkat, satu IP hanya untuk satu MAC)
  // -> sewa DHCP aktif -> catatan event IP. Hasil dari ARP ditandai "pasti" (a).
  uint32_t ips[ESP_WIFI_MAX_CONN_NUM];
  bool sure[ESP_WIFI_MAX_CONN_NUM];
  char hosts[ESP_WIFI_MAX_CONN_NUM][33];
  for (int i = 0; i < n; i++) {
    const uint8_t *m = list.sta[i].mac;
    uint32_t cached = cliLookup(m, hosts[i], sizeof(hosts[i]));
    uint32_t ip = arpLookup(apn, m);
    sure[i] = ip != 0;
    if (!ip) ip = pairs[i].ip.addr;
    if (!ip) ip = cached;
    if (ip && ip != cached) cliRemember(m, ip, nullptr);
    ips[i] = ip;
  }
  Preferences np;
  bool npOk = n && np.begin("cln", false);
  String j = "[";
  for (int i = 0; i < n; i++) {
    char mac[18];
    const uint8_t *m = list.sta[i].mac;
    snprintf(mac, sizeof(mac), "%02X:%02X:%02X:%02X:%02X:%02X", m[0], m[1], m[2], m[3], m[4], m[5]);
    bool dup = false;  // IP sama dengan klien lain -> ditandai bentrok di panel
    for (int k = 0; k < n && ips[i]; k++)
      if (k != i && ips[k] == ips[i]) dup = true;
    String nm = npOk ? np.getString(cliKey(m).c_str(), "") : String("");
    if (i) j += ",";
    j += "{\"m\":\"" + String(mac) + "\",\"i\":\"" + (ips[i] ? IPAddress(ips[i]).toString() : String("")) +
         "\",\"r\":" + String(list.sta[i].rssi) + ",\"h\":\"" + String(hosts[i]) + "\",\"n\":\"" + nm +
         "\",\"d\":" + String(dup ? 1 : 0) + ",\"a\":" + String(sure[i] ? 1 : 0) + "}";
  }
  if (npOk) np.end();
  return j + "]";
}

// Simpan/hapus nama klien (per MAC) di NVS namespace "cln". Nama kosong = hapus.
void handleClientName() {
  if (!checkReady() || !checkCsrf()) return;
  String mac = server.arg("mac");
  mac.replace(":", "");
  mac.toLowerCase();
  bool ok = mac.length() == 12;
  for (unsigned i = 0; ok && i < mac.length(); i++) ok = isxdigit((unsigned char)mac[i]);
  if (!ok) return server.send(400, "text/plain; charset=utf-8", "MAC tidak valid");
  String nm = server.arg("nama");
  nm.trim();
  if (nm.length() > CLI_NAME_MAX)
    return server.send(400, "text/plain; charset=utf-8", "Nama maksimal " + String(CLI_NAME_MAX) + " karakter");
  for (unsigned i = 0; i < nm.length(); i++) {
    unsigned char c = nm[i];
    if (c < 32 || c == 127 || c == '"' || c == '\\' || c == '<' || c == '>')
      return server.send(400, "text/plain; charset=utf-8", "Nama tidak boleh memuat tanda \" \\ < >");
  }
  Preferences np;
  if (!np.begin("cln", false)) return server.send(500, "text/plain; charset=utf-8", "Gagal membuka penyimpanan");
  bool done = nm.length() ? np.putString(mac.c_str(), nm) > 0 : (np.remove(mac.c_str()), true);
  np.end();
  if (!done) return server.send(500, "text/plain; charset=utf-8", "Gagal menyimpan (penyimpanan penuh?)");
  Log.printf("[AP] Nama klien %s -> %s\n", mac.c_str(), nm.length() ? nm.c_str() : "(dihapus)");
  server.send(200, "text/plain; charset=utf-8", "OK");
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
  j += ",\"smode\":" + String(cfg.srcMode);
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
  // Penyimpanan: ukuran firmware dihitung sekali (membaca header image butuh waktu)
  static uint32_t fwSize = 0;
  if (!fwSize) fwSize = ESP.getSketchSize();
  nvs_stats_t ns = {};
  nvs_get_stats(NULL, &ns);
  j += ",\"fl_total\":" + String((unsigned long)ESP.getFlashChipSize());
  j += ",\"fw_size\":" + String((unsigned long)fwSize);
  j += ",\"slot\":" + String((unsigned long)(run ? run->size : 0));
  j += ",\"nvs_used\":" + String((unsigned long)ns.used_entries);
  j += ",\"nvs_total\":" + String((unsigned long)ns.total_entries);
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
  j += ",\"pull_msg\":\"" + jsonEsc(String(pullMsg)) + "\"";
  j += ",\"pull_st\":\"" + String(pullState == PULL_DOWNLOADING ? "dl" : pullState == PULL_CHECKING ? "chk" : "idle") + "\"";
  j += ",\"pull_pct\":" + String(pullProgress);
  j += ",\"pull_age\":" + String(pullLastAt ? (long)((millis() - pullLastAt) / 1000) : -1L);
  j += ",\"env\":\"" FW_ENV "\"";
  j += ",\"upd_url\":\"" + jsonEsc(updBase()) + "\"";
  j += ",\"upd_via\":\"" + String(cfg.updUrl.length() ? "manual" : updFoundVia) + "\"";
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

// URL server update yang diketahui unit ini, untuk unit di belakangnya. Tanpa login, hanya dari sisi hotspot,
// isinya hanya alamat server firmware (tidak ada data rahasia).
void handleUpdSrv() {
  if (!inApSubnet(server.client().remoteIP())) return server.send(403, "text/plain", "");
  String u = updBase();
  if (!u.length()) return server.send(404, "text/plain", "");
  server.send(200, "text/plain", u);
}

// Kegagalan validasi Simpan: JSON untuk panel (fetch), halaman pesan untuk form biasa
void saveFail(const String &m) {
  if (server.hasArg("ajax")) server.send(400, "application/json", "{\"ok\":0,\"msg\":\"" + jsonEsc(m) + "\"}");
  else sendMsg("Gagal", m, 0);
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
  long srcMode = server.hasArg("src_mode") ? server.arg("src_mode").toInt() : cfg.srcMode;
  bool apOnly = server.arg("ap_only") == "1";
  bool mineOnly = server.arg("mine_only") == "1";
  if (mineOnly) apOnly = false;  // tanpa hotspot, panel hanya bisa dibuka dari sisi sumber
  long txPow = server.arg("tx_pow").toInt();
  long wdInt = server.arg("wd_int").toInt(), wdRc = server.arg("wd_rc").toInt();
  long wdSw = server.arg("wd_sw").toInt(), wdRs = server.arg("wd_rs").toInt();
  String updUrl = server.arg("upd_url");
  long updAuto = server.arg("upd_auto").toInt();
  updUrl.trim();
  String unitName = server.arg("unit_name");
  unitName.trim();
  unitName.toLowerCase();
  apIpS.trim();
  apSsid.trim();

  if (!apSsid.length() || apSsid.length() > 32) return saveFail("Nama hotspot harus 1-32 karakter.");
  if (apPass.length() && (apPass.length() < 8 || apPass.length() > 63))
    return saveFail("Password hotspot harus 8-63 karakter.");
  if (adminPass.length() && (adminPass.length() < 8 || adminPass == DEF_ADMIN_PASS))
    return saveFail("Password admin minimal 8 karakter dan bukan password bawaan.");
  if (maxCli < 1 || maxCli > MAX_CLI_LIMIT) return saveFail("Maksimal klien harus 1-10.");
  if (srcMode < 0 || srcMode > 1) return saveFail("Cara memilih sumber tidak valid.");
  if (txPow < 8 || txPow > 84) return saveFail("Daya pancar tidak valid.");
  if (wdInt < 0 || wdInt > 3600 || (wdInt > 0 && wdInt < 10))
    return saveFail("Interval cek internet 10-3600 detik, atau 0 untuk mematikan.");
  if (wdRc < 0 || wdRc > 1440 || wdSw < 0 || wdSw > 1440 || wdRs < 0 || wdRs > 1440)
    return saveFail("Waktu tahap watchdog harus 0-1440 menit.");
  if (updUrl.length() && (!updUrl.startsWith("http://") || updUrl.length() > 100 || updUrl.indexOf(' ') >= 0))
    return saveFail("URL server update harus diawali http:// (mis. http://192.168.43.10:8070).");
  if (updAuto < 0 || updAuto > 720) return saveFail("Interval update otomatis 0-720 jam.");
  if (unitName.length() && !validUnitName(unitName))
    return saveFail("Nama unit hanya boleh huruf kecil, angka, dan minus (1-32 karakter, tidak diawali/diakhiri minus).");
  for (int i = 0; i < MAX_SRC; i++) {
    if (ss[i].length() > 32) return saveFail("SSID sumber " + String(i + 1) + " maksimal 32 karakter.");
    if (sp[i].length() && sp[i].length() < 8)
      return saveFail("Password WiFi sumber " + String(i + 1) + " minimal 8 karakter.");
    if (ss[i].length() && ss[i] == apSsid)
      return saveFail("Sumber " + String(i + 1) + " sama dengan nama hotspot unit ini sendiri.");
    for (int k = 0; k < i; k++)
      if (ss[i].length() && ss[i] == ss[k])
        return saveFail("SSID \"" + ss[i] + "\" diisi lebih dari sekali.");
  }
  IPAddress newAp = apIp();
  if (apIpS.length()) {
    if (!newAp.fromString(apIpS) || !isPrivateIp(newAp) || newAp[3] == 0 || newAp[3] == 255)
      return saveFail("IP hotspot tidak valid. Pakai IP privat (10.x.x.x, 172.16-31.x.x, atau 192.168.x.x) "
                     "dengan angka terakhir 1-254.");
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
  // Bandingkan dengan pengaturan lama: hanya restart kalau memang perlu
  bool srcChanged = false;
  for (int i = 0; i < MAX_SRC; i++)
    if (cfg.srcSsid[i] != newS[i] || cfg.srcPass[i] != newP[i]) srcChanged = true;
  bool oldMine = cfg.mineOnly && hasSrc();
  bool newMine = mineOnly && n > 0;
  bool needRestart = apSsid != cfg.apSsid || (apPass.length() && apPass != cfg.apPass) ||
                     (uint32_t)newAp != cfg.apIpU || (uint8_t)maxCli != cfg.maxCli || oldMine != newMine;
  bool nameChanged = unitName != cfg.unitName;
  bool txChanged = (uint8_t)txPow != cfg.txPow;
  bool passChanged = adminPass.length() && adminPass != cfg.adminPass;
  bool modeChanged = (uint8_t)srcMode != cfg.srcMode;
  bool wdChanged = wdInt != (long)cfg.wdInt || wdRc != (long)cfg.wdRc || wdSw != (long)cfg.wdSw || wdRs != (long)cfg.wdRs;

  for (int i = 0; i < MAX_SRC; i++) {
    cfg.srcSsid[i] = newS[i];
    cfg.srcPass[i] = newP[i];
  }
  cfg.apSsid = apSsid;
  if (apPass.length()) cfg.apPass = apPass;
  if (adminPass.length()) cfg.adminPass = adminPass;
  cfg.apIpU = (uint32_t)newAp;
  cfg.maxCli = (uint8_t)maxCli;
  cfg.srcMode = (uint8_t)srcMode;
  cfg.apOnly = apOnly;
  cfg.mineOnly = mineOnly;
  cfg.unitName = unitName;
  cfg.txPow = (uint8_t)txPow;
  cfg.wdInt = wdInt;
  cfg.wdRc = wdRc;
  cfg.wdSw = wdSw;
  cfg.wdRs = wdRs;
  cfg.updUrl = updUrl;
  cfg.updAuto = updAuto;
  saveConfig();

  if (needRestart) {
    Log.println("[CFG] Pengaturan disimpan, perlu restart (hotspot/mode berubah)");
    if (cfg.mineOnly && hasSrc())
      sendMsg("Tersimpan", "ESP32 akan restart dalam mode khusus mining (hotspot mati). Buka panel dari jaringan sumber: <b>http://" +
                               WiFi.localIP().toString() + "</b> atau <b>http://" + htmlEsc(hostName()) +
                               ".local</b>. Kalau sumber putus 3 menit, hotspot darurat menyala.", 0);
    else
      sendMsg("Tersimpan", "ESP32 akan restart. Sambungkan lagi ke hotspot <b>" + htmlEsc(cfg.apSsid) +
                               "</b>, lalu buka <b>" + panelUrl() + "</b>.", 15);
    restartAt = millis() + 1500;
    return;
  }

  // Langsung berlaku tanpa restart
  String done;
  if (txChanged) {
    WiFi.setTxPower((wifi_power_t)cfg.txPow);
    done += ", daya pancar";
  }
  if (nameChanged) {
    WiFi.setHostname(hostName().c_str());      // dipakai saat sambung berikutnya
    WiFi.STA.setHostname(hostName().c_str());  // hostname DHCP di sisi sumber (perpanjangan sewa berikutnya)
    mdns_hostname_set(hostName().c_str());     // aman dipanggil saat task lain sedang query mDNS
    Log.printf("[mDNS] Nama baru: http://%s.local\n", hostName().c_str());
    done += ", nama unit";
  }
  if (wdChanged) {
    wdStage = 0;
    done += ", watchdog";
  }
  bool reconnect = false;
  if (srcChanged) {
    for (int i = 0; i < MAX_SRC; i++) loopUntil[i] = failUntil[i] = 0;
    // Tetap di sumber yang sedang dipakai kalau masih ada di daftar dengan password sama
    int keep = -1;
    if (staUp && curSrc >= 0 && WiFi.status() == WL_CONNECTED) {
      String curS = WiFi.SSID();
      for (int i = 0; i < n; i++)
        if (cfg.srcSsid[i] == curS && cfg.srcPass[i] == WiFi.psk()) { keep = i; break; }
    }
    if (keep >= 0) {
      curSrc = keep;
      lastPrimaryCheck = millis() - (strongestMode() ? STRONG_CHECK_MS : PRIMARY_CHECK_MS) + 5000;  // segera cek
      Log.printf("[STA] Daftar sumber diubah, tetap di \"%s\" (sumber %d)\n", cfg.srcSsid[keep].c_str(), keep + 1);
    } else if (n > 0) {
      Log.println("[STA] Daftar sumber diubah, sambung ulang");
      startSrcSearch();
      reconnect = true;
    } else {
      WiFi.disconnect(false, false);
      connectSrc(-1);
      Log.println("[STA] Semua WiFi sumber dihapus");
    }
    done += ", WiFi sumber";
  }
  if (modeChanged) {
    strongCand = -1;
    strongHits = 0;
    if (!srcChanged && staUp)  // segera bandingkan sumber dengan cara yang baru (tanpa memutus klien sekarang)
      lastPrimaryCheck = millis() - (strongestMode() ? STRONG_CHECK_MS : PRIMARY_CHECK_MS) + 5000;
    Log.printf("[STA] Cara memilih sumber: %s\n", cfg.srcMode == 1 ? "sinyal terkuat" : "urutan prioritas");
    done += ", cara memilih sumber";
  }
  if (passChanged) done += ", password admin";
  Log.printf("[CFG] Pengaturan disimpan tanpa restart%s\n", done.c_str());

  server.send(200, "application/json",
              String("{\"ok\":1,\"restart\":0,\"relogin\":") + (passChanged ? "1" : "0") + ",\"src\":" +
                  (reconnect ? "1" : "0") + "}");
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
    if (pullState == PULL_CHECKING || pullState == PULL_DOWNLOADING) {
      otaErr = "Sedang mengunduh update dari server, coba lagi nanti";
      return;
    }
    Log.printf("[OTA] Mulai: %s\n", u.filename.c_str());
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
    else Log.printf("[OTA] Selesai, %u byte\n", (unsigned)u.totalSize);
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
    Log.printf("[OTA] Gagal: %s\n", otaErr.c_str());
    return sendMsg("Update gagal", htmlEsc(otaErr) + ". Firmware lama tetap dipakai.", 0, 500);
  }
  if (!Update.isFinished()) return sendMsg("Update gagal", "File firmware tidak lengkap.", 0, 500);

  otaMarkPending("");  // catat partisi lama dan baru untuk rollback otomatis
  sendMsg("Update berhasil", "ESP32 restart dengan firmware baru...", 20);
  restartAt = millis() + 1500;
}

// POST /pull  (install=0 cek saja, install=1 pasang kalau ada versi baru)
void handlePull() {
  if (!checkReady() || !checkCsrf()) return;
  bool install = server.arg("install") == "1";
  if (startPull(install)) server.send(200, "text/plain; charset=utf-8", install ? "Memeriksa dan memasang..." : "Memeriksa...");
  else server.send(409, "text/plain; charset=utf-8", String(pullMsg));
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

// ---------- Panel realtime ----------
// GET /live: angka mentah untuk grafik (laju dihitung di browser dari selisih penghitung byte)
extern volatile bool jobRun;  // didefinisikan di bagian tugas (di bawah)
extern char jobName[48];
void handleLive() {
  if (!checkReady()) return;
  bool sta = staUp && WiFi.status() == WL_CONNECTED;
  String j = "{\"t\":" + String((unsigned long)millis());
  j += ",\"sta\":" + String(sta ? "true" : "false");
  j += ",\"rssi\":" + String(sta ? WiFi.RSSI() : 0);
  j += ",\"cl\":" + String(WiFi.softAPgetStationNum());
  j += ",\"cnt\":" + String(cntHooked ? "true" : "false");
  j += ",\"rx\":" + String((unsigned long)staRxBytes);
  j += ",\"tx\":" + String((unsigned long)staTxBytes);
  j += ",\"heap\":" + String((unsigned long)ESP.getFreeHeap());
  time_t now = time(nullptr);
  j += ",\"now\":" + String((unsigned long)(now > 1700000000 ? now : 0));
  j += ",\"inet\":" + String(inetOk ? "true" : "false");
  j += ",\"wd\":" + String(cfg.wdInt ? "true" : "false");
  j += ",\"mx\":" + String(cfg.maxCli);
  j += ",\"job\":\"" + (jobRun ? jsonEsc(jobName) : String("")) + "\"";
  j += ",\"temp\":" + String(temperatureRead(), 1) + "}";
  server.sendHeader("Cache-Control", "no-store");
  server.send(200, "application/json", j);
}

// GET /log?from=<posisi>: teks log baru sejak posisi itu; header X-Next = posisi berikutnya
void handleLog() {
  if (!checkReady()) return;
  uint32_t from = strtoul(server.arg("from").c_str(), nullptr, 10);
  String out;
  bool cut = false;
  uint32_t next = Log.readFrom(from, out, cut);
  server.sendHeader("X-Next", String((unsigned long)next));
  server.sendHeader("X-Cut", cut ? "1" : "0");
  server.sendHeader("Cache-Control", "no-store");
  server.send(200, "text/plain; charset=utf-8", out);
}

// ---------- Tugas yang dijalankan dari panel ----------
// Pelari tugas umum: setiap tugas = fungsi yang menerima satu string parameter, melaporkan progres lewat
// jobPct/jobSetMsg dan memeriksa jobCancel. Tugas baru cukup ditambah ke daftar JOBS.
struct JobDef {
  const char *id, *label, *desc, *def;
  void (*fn)(const String &arg);
};
portMUX_TYPE jobMux = portMUX_INITIALIZER_UNLOCKED;
volatile bool jobRun = false, jobCancel = false;
volatile int jobPct = 0;
volatile uint32_t jobStart = 0, jobEnd = 0, jobSeq = 0;
char jobName[48] = "";
char jobMsg[600] = "";
String jobArg;
const JobDef *jobCur = nullptr;

void jobSetMsg(const char *fmt, ...) {
  char b[600];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(b, sizeof(b), fmt, ap);
  va_end(ap);
  portENTER_CRITICAL(&jobMux);
  memcpy(jobMsg, b, sizeof(jobMsg));
  portEXIT_CRITICAL(&jobMux);
}

String jobGetMsg() {
  char b[600];
  portENTER_CRITICAL(&jobMux);
  memcpy(b, jobMsg, sizeof(b));
  portEXIT_CRITICAL(&jobMux);
  b[sizeof(b) - 1] = 0;
  return String(b);
}

// Latensi internet: waktu sambung TCP ke 1.1.1.1:53
void jobLatency(const String &arg) {
  int cnt = arg.toInt();
  if (cnt < 1 || cnt > 20) cnt = 5;
  if (!staUp) {
    jobSetMsg("WiFi sumber belum terhubung");
    return;
  }
  unsigned mn = 0xFFFFFFFF, mx = 0, sum = 0;
  int ok = 0, i = 0;
  for (; i < cnt && !jobCancel; i++) {
    WiFiClient c;
    unsigned long t0 = millis();
    bool good = c.connect(IPAddress(1, 1, 1, 1), 53, 3000);
    unsigned dt = (unsigned)(millis() - t0);
    c.stop();
    if (good) {
      ok++;
      sum += dt;
      if (dt < mn) mn = dt;
      if (dt > mx) mx = dt;
      jobSetMsg("Percobaan %d/%d: %u ms", i + 1, cnt, dt);
    } else {
      jobSetMsg("Percobaan %d/%d: gagal", i + 1, cnt);
    }
    jobPct = (i + 1) * 100 / cnt;
    vTaskDelay(pdMS_TO_TICKS(300));
  }
  if (!ok) jobSetMsg("Semua percobaan gagal (internet putus?)");
  else jobSetMsg("Ke 1.1.1.1: %d/%d berhasil, min %u ms, rata-rata %u ms, maks %u ms%s", ok, i, mn, sum / ok, mx,
                 jobCancel ? " (dihentikan)" : "");
}

// Tes kecepatan unduh: "pi" = firmware.bin dari server update di Pi (jaringan lokal),
// "internet" = file uji 1 MB dari internet, atau URL http:// sendiri. Data dibuang, hanya dihitung.
void jobSpeed(const String &arg) {
  String a = arg;
  a.trim();
  String url;
  if (a == "" || a == "pi") {
    String b = updBase();
    if (!b.startsWith("http://")) {
      jobSetMsg("Server update di Pi belum ditemukan. Isi URL manual di Pengaturan atau pakai parameter: internet");
      return;
    }
    url = b + "/" FW_ENV "/firmware.bin";
  } else if (a == "internet") {
    url = "http://speedtest.tele2.net/1MB.zip";
  } else if (a.startsWith("http://")) {
    url = a;
  } else {
    jobSetMsg("Parameter: pi, internet, atau URL http://...");
    return;
  }
  if (!staUp) {
    jobSetMsg("WiFi sumber belum terhubung");
    return;
  }
  HTTPClient http;
  http.setTimeout(10000);
  http.setConnectTimeout(5000);
  if (!http.begin(url)) {
    jobSetMsg("URL tidak valid");
    return;
  }
  jobSetMsg("Menghubungi %s ...", url.c_str());
  int code = http.GET();
  if (code != 200) {
    jobSetMsg("Gagal: HTTP %d dari %s", code, url.c_str());
    http.end();
    return;
  }
  int total = http.getSize();  // -1 kalau tidak diketahui
  WiFiClient *st = http.getStreamPtr();
  static uint8_t buf[2048];
  uint32_t got = 0;
  const uint32_t LIMIT = 20UL * 1024 * 1024;  // batas 20 MB
  unsigned long t0 = millis(), last = millis(), lastMsg = 0;
  while (!jobCancel && (http.connected() || st->available()) && (total < 0 || got < (uint32_t)total) && got < LIMIT) {
    size_t av = st->available();
    if (!av) {
      if (millis() - last > 10000) break;  // macet 10 detik
      vTaskDelay(1);
      continue;
    }
    int n = st->readBytes(buf, av > sizeof(buf) ? sizeof(buf) : av);
    if (n <= 0) continue;
    got += n;
    last = millis();
    if (millis() - lastMsg > 300) {
      lastMsg = millis();
      float sec = (millis() - t0) / 1000.0f;
      if (total > 0) jobPct = (int)((uint64_t)got * 100 / total);
      jobSetMsg("%u KB diunduh, %.0f KB/s (%.2f Mbps)", (unsigned)(got / 1024), sec > 0 ? got / 1024.0f / sec : 0,
                sec > 0 ? got * 8 / 1e6f / sec : 0);
    }
  }
  http.end();
  float sec = (millis() - t0) / 1000.0f;
  if (sec < 0.001f) sec = 0.001f;
  jobPct = 100;
  bool part = jobCancel || (total > 0 && got < (uint32_t)total);
  jobSetMsg("%s: %u KB dalam %.1f dtk = %.0f KB/s (%.2f Mbps)%s", a == "internet" ? "Internet" : (a == "" || a == "pi") ? "Pi" : "URL",
            (unsigned)(got / 1024), sec, got / 1024.0f / sec, got * 8 / 1e6f / sec, part ? " (tidak lengkap)" : "");
}

// ---------- Mining demo (latihan lokal, hasil tidak masuk rantai/dompet) ----------
// Meniru cara kerja proof-of-work Bitcoin: header blok 80 byte (versi, hash blok sebelumnya, merkle root,
// waktu, bits, nonce) di-hash SHA-256 dua kali; nonce dinaikkan sampai hash < target. TIDAK tersambung
// ke jaringan Bitcoin atau pool mana pun; target = jumlah digit hex nol di depan hash (diatur manual).
static void sha256d(const uint8_t *d, size_t n, uint8_t *out, SHA256Builder &sh) {
  uint8_t t[32];
  sh.begin();
  sh.add(d, n);
  sh.calculate();
  sh.getBytes(t);
  sh.begin();
  sh.add(t, 32);
  sh.calculate();
  sh.getBytes(out);
}

// Hash ditampilkan terbalik seperti di Bitcoin (byte terakhir di depan)
static void hashHex(const uint8_t *h, char *out) {
  static const char *hx = "0123456789abcdef";
  for (int i = 0; i < 32; i++) {
    out[i * 2] = hx[h[31 - i] >> 4];
    out[i * 2 + 1] = hx[h[31 - i] & 15];
  }
  out[64] = 0;
}

static int leadingZeros(const uint8_t *h) {
  int z = 0;
  for (int i = 31; i >= 0; i--) {
    if (h[i] == 0) {
      z += 2;
      continue;
    }
    if ((h[i] >> 4) == 0) z++;
    break;
  }
  return z;
}

// 1234567 -> "1.234.567"
static String fmtNum(uint64_t v) {
  char b[32];
  snprintf(b, sizeof(b), "%llu", (unsigned long long)v);
  String r;
  int n = strlen(b);
  for (int i = 0; i < n; i++) {
    if (i && (n - i) % 3 == 0) r += '.';
    r += b[i];
  }
  return r;
}

// 83.4 -> "01:23 (83,4 dtk)", 12.3 -> "12,3 dtk"
static String fmtDur(double sec) {
  char b[40];
  if (sec < 60) snprintf(b, sizeof(b), "%.1f dtk", sec);
  else {
    unsigned long t = (unsigned long)sec;
    if (t >= 3600) snprintf(b, sizeof(b), "%lu:%02lu:%02lu (%.0f dtk)", t / 3600, t / 60 % 60, t % 60, sec);
    else snprintf(b, sizeof(b), "%02lu:%02lu (%.0f dtk)", t / 60, t % 60, sec);
  }
  String r = b;
  r.replace(".", ",");
  return r;
}

static void put32(uint8_t *p, uint32_t v) {
  p[0] = v;
  p[1] = v >> 8;
  p[2] = v >> 16;
  p[3] = v >> 24;
}

// Angka dengan pemisah ribuan: 1003520 -> "1.003.520"
static String grp(uint64_t v) {
  char b[24];
  snprintf(b, sizeof(b), "%llu", (unsigned long long)v);
  String o;
  int n = strlen(b);
  for (int i = 0; i < n; i++) {
    if (i && (n - i) % 3 == 0) o += '.';
    o += b[i];
  }
  return o;
}

// Parameter: nol[,terus][,detik]  mis. "5", "5,terus", "6,terus,600"
void jobMining(const String &arg) {
  int zeros = 5, maxSec = 0;
  bool cont = false;
  {
    String a = arg + ",";
    int idx = 0, start = 0;
    for (int i = 0; i < (int)a.length(); i++) {
      if (a[i] != ',') continue;
      String t = a.substring(start, i);
      t.trim();
      t.toLowerCase();
      start = i + 1;
      if (!t.length()) continue;
      if (t == "terus") cont = true;
      else if (idx == 0) {
        zeros = t.toInt();
        idx++;
      } else maxSec = t.toInt();
    }
  }
  if (zeros < 1 || zeros > 15 || maxSec < 0 || maxSec > 86400) {
    jobSetMsg("Parameter: nol[,terus][,detik], nol 1-15 (mis. 5 atau 5,terus,600)");
    return;
  }
  SHA256Builder sh;
  uint8_t hdr[80], h[32], best[32];
  char hex[65];
  uint8_t prev[32] = {0};
  uint32_t height = 1, blocks = 0;
  uint64_t totalTries = 0;
  int64_t tStart = esp_timer_get_time();
  double expect = 1;
  for (int i = 0; i < zeros; i++) expect *= 16;
  Log.printf("[MINING] Mining demo mulai (hasil tidak masuk dompet): target %d digit nol (rata-rata %.0f percobaan per blok)%s%s\n", zeros, expect,
             cont ? ", mode terus" : "", maxSec ? (", batas " + String(maxSec) + " dtk").c_str() : "");
  {
    // Perkiraan waktu kasar pada ~10 kH/s (ESP32 klasik)
    double es = expect / 10000.0;
    char eb[40];
    if (es < 120) snprintf(eb, sizeof(eb), "%.0f detik", es);
    else if (es < 7200) snprintf(eb, sizeof(eb), "%.0f menit", es / 60);
    else if (es < 172800) snprintf(eb, sizeof(eb), "%.1f jam", es / 3600);
    else if (es < 63072000) snprintf(eb, sizeof(eb), "%.0f hari", es / 86400);
    else snprintf(eb, sizeof(eb), "%.0f tahun", es / 31536000);
    Log.printf("[MINING] Perkiraan waktu per blok: sekitar %s (pada 10 kH/s)%s\n", eb,
               zeros >= 8 ? ". Kemungkinan besar tidak selesai, hentikan kapan saja" : "");
  }
  Log.printf("[MINING] Target: %.*s%.*s\n", zeros, "0000000000000000", 64 - zeros,
             "ffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff");
  char lastHash[65] = "";
  uint32_t lastNonce = 0;
  int lastBestZ = -1;
  struct BlkRec {
    uint32_t height, nonce;
    uint64_t tries;
    double sec;
  } recs[4];  // 4 blok terakhir (mode terus)
  int recN = 0;
  bool timeUp = false;
  while (!jobCancel && !timeUp) {
    // Susun header blok baru
    char data[96];
    snprintf(data, sizeof(data), "Blok demo #%u dari %s", (unsigned)height, hostName().c_str());
    uint8_t merkle[32];
    sha256d((const uint8_t *)data, strlen(data), merkle, sh);
    put32(hdr, 0x20000000);  // versi
    memcpy(hdr + 4, prev, 32);
    memcpy(hdr + 36, merkle, 32);
    time_t now = time(nullptr);
    put32(hdr + 68, (uint32_t)(now > 1700000000 ? now : millis() / 1000));
    put32(hdr + 72, 0x1d00ffff);  // bits (hanya hiasan; target sebenarnya = jumlah nol)
    int bestZ = -1;
    memset(best, 0xff, 32);
    uint32_t nonce = 0;
    uint64_t tries = 0;
    int64_t t0 = esp_timer_get_time(), lastLog = t0, lastPrint = t0;
    uint64_t triesAtLog = 0;
    hashHex(merkle, hex);
    Log.printf("[MINING] Blok #%u: merkle %.16s..., mulai mencari nonce\n", (unsigned)height, hex);
    bool found = false;
    while (!jobCancel) {
      put32(hdr + 76, nonce);
      sha256d(hdr, 80, h, sh);
      tries++;
      int z = leadingZeros(h);
      if (z > bestZ) {
        bestZ = z;
        memcpy(best, h, 32);
        if (z >= 3) {
          hashHex(h, hex);
          Log.printf("[MINING] Hash terbaik baru: %d nol (nonce %s)\n[MINING]   %s\n", z, grp(nonce).c_str(), hex);
        }
      }
      if (z >= zeros) {
        found = true;
        break;
      }
      nonce++;
      if (nonce == 0) put32(hdr + 68, (uint32_t)(time(nullptr)) + 1);  // nonce habis: ubah waktu
      if ((tries & 1023) == 0) {
        int64_t tn = esp_timer_get_time();
        if (maxSec && (tn - tStart) / 1000000 >= maxSec) {
          timeUp = true;
          break;
        }
        if (tn - lastLog >= 2000000) {  // status tiap 2 detik, baris log tiap 10 detik
          double hs = (tries - triesAtLog) / ((tn - lastLog) / 1e6);
          lastLog = tn;
          triesAtLog = tries;
          hashHex(best, hex);
          int pct = (int)(tries * 100.0 / expect);
          jobPct = pct > 99 ? 99 : pct;
          String tr = grp(tries);
          jobSetMsg("Demo: hasil tidak masuk dompet\nBlok demo: #%u\nPercobaan: %s (perkiraan %s)\nKecepatan: %.1f kH/s\nHash terbaik: %.12s... (%d dari %d nol)",
                    (unsigned)height, tr.c_str(), grp((uint64_t)expect).c_str(), hs / 1000, hex, bestZ < 0 ? 0 : bestZ, zeros);
          if (tn - lastPrint >= 10000000) {
            lastPrint = tn;
            Log.printf("[MINING] Blok #%u: %s percobaan, %.1f kH/s, terbaik %d/%d nol\n", (unsigned)height, tr.c_str(),
                       hs / 1000, bestZ < 0 ? 0 : bestZ, zeros);
          }
        }
        vTaskDelay(1);  // beri giliran ke repeater
      }
    }
    totalTries += tries;
    lastBestZ = bestZ;
    if (!found) break;
    blocks++;
    double sec = (esp_timer_get_time() - t0) / 1e6;
    hashHex(h, lastHash);
    lastNonce = nonce;
    Log.printf("[MINING] *** BLOK #%u DITEMUKAN *** nonce %s, %s percobaan, %.1f dtk\n", (unsigned)height,
               grp(nonce).c_str(), grp(tries).c_str(), sec);
    Log.printf("[MINING]   %s\n", lastHash);
    if (recN == 4) {
      memmove(recs, recs + 1, sizeof(BlkRec) * 3);
      recN = 3;
    }
    recs[recN++] = {height, nonce, tries, sec};
    memcpy(prev, h, 32);
    height++;
    jobPct = 100;
    if (!cont) break;
  }
  double sec = (esp_timer_get_time() - tStart) / 1e6;
  if (sec < 0.001) sec = 0.001;
  double khs = totalTries / sec / 1000;
  char tgt[80];
  snprintf(tgt, sizeof(tgt), "%d digit nol (%.*s%.*s...)", zeros, zeros, "0000000000000000", 6, "ffffff");
  String m;
  String spd = String(khs, 1);
  spd.replace(".", ",");
  if (!blocks) {
    hashHex(best, hex);
    m = String("\u23F9 Belum ketemu (") + (timeUp ? "waktu habis" : "dihentikan") + ")\n";
    m += "Target: " + String(tgt) + "\n";
    m += "Jumlah percobaan: " + fmtNum(totalTries) + "\n";
    m += "Waktu dibutuhkan: " + fmtDur(sec) + "\n";
    m += "Hash terbaik: " + String(hex) + " (" + String(lastBestZ < 0 ? 0 : lastBestZ) + " nol)\n";
    m += "Kecepatan rata-rata: " + spd + " kH/s";
  } else if (!cont) {
    m = "\u2705 Blok ditemukan\n";
    m += "Target: " + String(tgt) + "\n";
    m += "Jumlah percobaan: " + fmtNum(totalTries) + "\n";
    m += "Waktu dibutuhkan: " + fmtDur(sec) + "\n";
    m += "Nonce ditemukan: " + fmtNum(lastNonce) + "\n";
    m += "Hash hasil: " + String(lastHash) + "\n";
    m += "Kecepatan rata-rata: " + spd + " kH/s";
  } else {
    m = "\u2705 " + String(blocks) + " blok demo ditemukan" + (jobCancel ? " (dihentikan)" : timeUp ? " (waktu habis)" : "") + "\n";
    m += "Target: " + String(tgt) + "\n";
    m += "Total percobaan: " + fmtNum(totalTries) + "\n";
    m += "Total waktu: " + fmtDur(sec) + " (rata-rata " + fmtDur(sec / blocks) + " per blok)\n";
    m += "Kecepatan rata-rata: " + spd + " kH/s\n";
    m += String(blocks > 4 ? "4 blok terakhir:" : "Per blok:") + "\n";
    for (int k = 0; k < recN; k++)
      m += "  #" + String(recs[k].height) + " nonce " + fmtNum(recs[k].nonce) + ", " + fmtNum(recs[k].tries) +
           " percobaan, " + fmtDur(recs[k].sec) + "\n";
    m += "Hash terakhir: " + String(lastHash);
  }
  m += "\nDemo: hasil tidak masuk dompet";
  jobSetMsg("%s", m.c_str());
  Log.printf("[MINING] Hasil:\n%s\n", m.c_str());
  Log.printf("[MINING] Selesai: %u blok, %llu percobaan, %.1f kH/s\n", (unsigned)blocks, (unsigned long long)totalTries, khs);
}

// ---------- Mining bersama (pool di Pi) + blockchain mini ----------
// Pi (tools/pool_chain.py di ota_server.py) membagikan header blok rantai bersama: tiap unit mendapat
// header sendiri (data blok diawali catatan hadiah atas nama unit) dan rentang nonce sendiri lewat
// GET /pool/work, lalu melapor lewat POST /pool/submit. ESP32 yang menyambung keluar, jadi bekerja juga
// di belakang NAT. Potongan kerja ~5 detik, jadi begitu satu unit menemukan blok, unit lain cepat pindah
// ke blok berikutnya (kiriman telat untuk blok yang sudah ditutup dihitung "basi" oleh Pi).
// Kalau Pi tidak bisa dihubungi, unit menambang sendiri (mode offline). Blok yang ditemukan disimpan di
// NVS (maks 5, tahan restart) lalu dikirim ke Pi (POST /pool/offline) begitu Pi aktif lagi. Fungsi
// repeater tidak terpengaruh sama sekali.
#define POOLQ_MAX 5

struct PoolSt {
  uint64_t tries, rateTries;
  uint32_t accepted, stale, offFound, offSent, height, sharesSent;
  int zeros, bestZ, wBestZ, qn, shareZ;
  uint8_t nShares;
  uint32_t shares[32];  // nonce dengan hash >= target share di potongan kerja ini (bukti ikut bekerja)
  uint8_t best[32], wBest[32], prev[32];
  float khs;
  bool online, kicked, light;
  int64_t t0, lastMsg, lastLog, rateT, endUs;
};
static PoolSt *ps = nullptr;
static bool poolHw = false;  // pakai akselerator SHA hardware (dipilih lewat uji cepat di awal tugas)

static inline void poolHash(const uint8_t *hdr, uint8_t *out, SHA256Builder &sh) {
  if (poolHw) {
    uint8_t t[32];
    esp_sha(SHA2_256, hdr, 80, t);
    esp_sha(SHA2_256, t, 32, out);
  } else {
    sha256d(hdr, 80, out, sh);
  }
}

// Bandingkan SHA software vs hardware (hasil harus sama), pilih yang lebih cepat
static void poolBench(SHA256Builder &sh) {
  uint8_t hdr[80], a[32], b[32];
  for (int i = 0; i < 80; i++) hdr[i] = i * 7;
  poolHw = true;
  poolHash(hdr, a, sh);
  poolHw = false;
  poolHash(hdr, b, sh);
  if (memcmp(a, b, 32)) {
    Log.println("[POOL] SHA hardware memberi hasil berbeda, pakai software");
    return;
  }
  double r[2];
  for (int m = 0; m < 2; m++) {
    poolHw = m == 1;
    int64_t t0 = esp_timer_get_time();
    for (uint32_t i = 0; i < 3000; i++) {
      put32(hdr + 76, i);
      poolHash(hdr, a, sh);
    }
    r[m] = 3000.0 / ((esp_timer_get_time() - t0) / 1e6) / 1000;
  }
  poolHw = r[1] > r[0] * 1.05;
  Log.printf("[POOL] Uji SHA: software %.1f kH/s, hardware %.1f kH/s -> pakai %s\n", r[0], r[1], poolHw ? "hardware" : "software");
}
void histAdd(const char *name, const char *arg, const String &msg);
extern char walAddr[48];
uint8_t walPub[33];
bool walletInit();
String walletSignHex(const String &msg);
String payAddr();

struct PoolWork {
  String job;
  uint32_t ext, start, count, height;
  int zeros;
  uint8_t hdr[80];
};

static String toHex(const uint8_t *b, size_t n) {
  static const char *hx = "0123456789abcdef";
  String s;
  s.reserve(n * 2);
  for (size_t i = 0; i < n; i++) {
    s += hx[b[i] >> 4];
    s += hx[b[i] & 15];
  }
  return s;
}

static bool fromHex(const String &s, uint8_t *out, size_t n) {
  if (s.length() != n * 2) return false;
  for (size_t i = 0; i < n; i++) {
    int v = 0;
    for (int k = 0; k < 2; k++) {
      char c = s[i * 2 + k];
      int d = (c >= '0' && c <= '9') ? c - '0' : (c >= 'a' && c <= 'f') ? c - 'a' + 10 : (c >= 'A' && c <= 'F') ? c - 'A' + 10 : -1;
      if (d < 0) return false;
      v = v * 16 + d;
    }
    out[i] = v;
  }
  return true;
}

static String urlEnc(const String &s) {
  static const char *hx = "0123456789ABCDEF";
  String o;
  for (size_t i = 0; i < s.length(); i++) {
    uint8_t c = s[i];
    if (isalnum(c) || c == '-' || c == '_' || c == '.') o += (char)c;
    else {
      o += '%';
      o += hx[c >> 4];
      o += hx[c & 15];
    }
  }
  return o;
}

static int poolQCount() {
  Preferences p;
  if (!p.begin("pool", true)) return 0;
  int n = p.getUChar("n", 0);
  p.end();
  return n;
}

static void poolQAdd(const String &rec) {
  Preferences p;
  if (!p.begin("pool", false)) return;
  int n = p.getUChar("n", 0);
  if (n >= POOLQ_MAX) {  // penuh: buang yang paling lama
    for (int i = 0; i < n - 1; i++) p.putString(("q" + String(i)).c_str(), p.getString(("q" + String(i + 1)).c_str(), ""));
    n = POOLQ_MAX - 1;
  }
  p.putString(("q" + String(n)).c_str(), rec);
  p.putUChar("n", n + 1);
  p.end();
}

// Kirim antrean blok offline ke Pi. Yang sudah dijawab Pi (diterima/duplikat/tolak) dihapus dari antrean.
static void poolQFlush(const String &base) {
  Preferences p;
  if (!p.begin("pool", false)) return;
  int n = p.getUChar("n", 0), i = 0;
  if (n) Log.printf("[POOL] Mengirim %d blok offline ke Pi\n", n);
  for (; i < n; i++) {
    String rec = p.getString(("q" + String(i)).c_str(), "");
    if (!rec.length()) continue;
    HTTPClient http;
    http.setConnectTimeout(3000);
    http.setTimeout(5000);
    if (!http.begin(base + "/pool/offline")) break;
    http.addHeader("Content-Type", "text/plain");
    String pay = payAddr();
    String sig = walletSignHex("OFFLINE|" + myId + "|" + kvGet(rec, "hdr") + "|" + pay);
    String extra = sig.length() ? "pub=" + toHex(walPub, 33) + "\nsig=" + sig + "\n" : String("");
    int code = http.POST("id=" + myId + "\nname=" + hostName() + "\naddr=" + pay + "\n" + extra + rec);
    String r = code > 0 ? http.getString() : "";
    http.end();
    if (code <= 0 || code >= 500) break;
    String st = kvGet(r, "status");
    if (st == "diterima") ps->offSent++;
    Log.printf("[POOL] Blok offline %d/%d: %s\n", i + 1, n, st.length() ? st.c_str() : ("HTTP " + String(code)).c_str());
  }
  int k = 0;  // geser yang belum terkirim ke depan
  for (int j = i; j < n; j++, k++)
    if (j != k) p.putString(("q" + String(k)).c_str(), p.getString(("q" + String(j)).c_str(), ""));
  for (int j = k; j < n; j++) p.remove(("q" + String(j)).c_str());
  p.putUChar("n", k);
  p.end();
  ps->qn = k;
}

static void poolProgress(bool force) {
  int64_t tn = esp_timer_get_time();
  if (!force && tn - ps->lastMsg < 2000000) return;
  double dt = (tn - ps->rateT) / 1e6;
  if (dt >= 1) {
    ps->khs = (ps->tries - ps->rateTries) / dt / 1000;
    ps->rateT = tn;
    ps->rateTries = ps->tries;
  }
  ps->lastMsg = tn;
  if (ps->endUs) {
    int pct = (int)((tn - ps->t0) * 100 / (ps->endUs - ps->t0));
    jobPct = pct > 99 ? 99 : pct;
  }
  char hex[65];
  hashHex(ps->best, hex);
  String tr = grp(ps->tries);
  jobSetMsg("Mode: %s\nBlok rantai: #%u, target %d nol\nKecepatan: %.1f kH/s\nPercobaan: %s\n"
            "Blok diterima Pi: %u (basi %u)\nShare terkirim: %u\nBlok offline: %u ditemukan, %u terkirim, %d antre\nHash terbaik: %.12s... (%d nol)",
            ps->online ? "Bersama (Pi aktif)" : "Sendiri (Pi tidak aktif)", (unsigned)ps->height, ps->zeros, ps->khs,
            tr.c_str(), (unsigned)ps->accepted, (unsigned)ps->stale, (unsigned)ps->sharesSent, (unsigned)ps->offFound, (unsigned)ps->offSent, ps->qn,
            hex, ps->bestZ < 0 ? 0 : ps->bestZ);
  if (tn - ps->lastLog >= 10000000) {
    ps->lastLog = tn;
    Log.printf("[POOL] %s: %s percobaan, %.1f kH/s, terbaik %d nol, blok diterima %u\n", ps->online ? "Bersama" : "Sendiri",
               tr.c_str(), ps->khs, ps->bestZ < 0 ? 0 : ps->bestZ, (unsigned)ps->accepted);
  }
}

// 1 = ketemu, 0 = rentang selesai, 2 = batas potongan waktu, -1 = dihentikan / waktu tugas habis
static int poolScan(uint8_t *hdr, uint32_t start, uint32_t count, int zeros, int64_t chunkEnd, SHA256Builder &sh,
                    uint32_t &nonceOut, uint32_t &done, uint8_t *hOut) {
  uint8_t h[32];
  done = 0;
  for (uint32_t i = 0; i < count; i++) {
    uint32_t n = start + i;
    put32(hdr + 76, n);
    poolHash(hdr, h, sh);
    done++;
    ps->tries++;
    int z = leadingZeros(h);
    if (z > ps->wBestZ) {
      ps->wBestZ = z;
      memcpy(ps->wBest, h, 32);
    }
    if (z > ps->bestZ) {
      ps->bestZ = z;
      memcpy(ps->best, h, 32);
      if (z >= 3) {
        char hex[65];
        hashHex(h, hex);
        Log.printf("[POOL] Hash terbaik baru: %d nol\n[POOL]   %s\n", z, hex);
      }
    }
    if (z >= zeros) {
      nonceOut = n;
      memcpy(hOut, h, 32);
      return 1;
    }
    if (ps->shareZ && z >= ps->shareZ && ps->nShares < 32) ps->shares[ps->nShares++] = n;
    if ((done & 1023) == 0) {
      if (jobCancel) return -1;
      int64_t tn = esp_timer_get_time();
      if (ps->endUs && tn >= ps->endUs) return -1;
      if (chunkEnd && tn >= chunkEnd) return 2;
      poolProgress(false);
      vTaskDelay(ps->light ? pdMS_TO_TICKS(50) : 1);  // beri giliran ke repeater (mode ringan: jeda lebih lama)
    }
  }
  return 0;
}

static bool poolGetWork(const String &base, PoolWork &w) {
  HTTPClient http;
  http.setConnectTimeout(3000);
  http.setTimeout(5000);
  String url = base + "/pool/work?id=" + myId + "&name=" + urlEnc(hostName()) + "&hs=" + String((uint32_t)(ps->khs * 1000)) +
               "&ssid=" + urlEnc(cfg.apSsid) + "&fw=" + urlEnc(FW_VERSION) + "&addr=" + payAddr() + "&own=" + String(walAddr) +
               "&sta=" + WiFi.localIP().toString() + "&mo=" + String(apOn ? 0 : 1);
  if (!http.begin(url)) return false;
  int code = http.GET();
  String b = code == 200 ? http.getString() : "";
  http.end();
  if (code != 200) return false;
  if (kvGet(b, "stop") == "1") {  // node dikeluarkan dari pool oleh Pi
    w.job = "";
    w.count = 0;
    ps->kicked = true;
    Log.printf("[POOL] Pi: %s\n", kvGet(b, "msg").c_str());
    return true;
  }
  w.job = kvGet(b, "job");
  if (!w.job.length() || !fromHex(kvGet(b, "hdr"), w.hdr, 76)) return false;
  w.ext = strtoul(kvGet(b, "ext").c_str(), nullptr, 10);
  w.start = strtoul(kvGet(b, "start").c_str(), nullptr, 10);
  w.count = strtoul(kvGet(b, "count").c_str(), nullptr, 10);
  w.height = strtoul(kvGet(b, "height").c_str(), nullptr, 10);
  w.zeros = kvGet(b, "zeros").toInt();
  ps->shareZ = kvGet(b, "share").toInt();  // 0 = Pi lama / tanpa share
  ps->nShares = 0;
  return w.count > 0 && w.zeros >= 1 && w.zeros <= 15;
}

static String poolSubmit(const String &base, const PoolWork &w, uint32_t tries, uint32_t ms, bool found, uint32_t nonce) {
  char hex[65];
  hashHex(ps->wBest, hex);
  String body = "id=" + myId + "\nname=" + hostName() + "\njob=" + w.job + "\next=" + String(w.ext) + "\nstart=" +
                String(w.start) + "\ntries=" + String(tries) + "\nms=" + String(ms) + "\nbestz=" +
                String(ps->wBestZ < 0 ? 0 : ps->wBestZ) + "\nbest=" + hex;
  if (ps->nShares) {  // share: Pi memeriksa ulang setiap nonce, lalu membagi hadiah blok sesuai kerja
    body += "\nshares=";
    for (int i = 0; i < ps->nShares; i++) {
      if (i) body += ",";
      body += String(ps->shares[i]);
    }
    ps->sharesSent += ps->nShares;
  }
  if (found) {
    // Tanda tangan dompet unit: Pi memastikan kiriman benar dari unit ini (ID tidak bisa dipalsukan orang lain)
    String pay = payAddr();
    String sig = walletSignHex("POOL|" + myId + "|" + w.job + "|" + String(w.ext) + "|" + String(nonce) + "|" + pay);
    body += "\nnonce=" + String(nonce);
    if (sig.length()) body += "\npayto=" + pay + "\npub=" + toHex(walPub, 33) + "\nsig=" + sig;
  }
  for (int attempt = 0; attempt < (found ? 3 : 1); attempt++) {  // blok yang ketemu dicoba kirim 3x
    HTTPClient http;
    http.setConnectTimeout(3000);
    http.setTimeout(5000);
    if (!http.begin(base + "/pool/submit")) return "";
    http.addHeader("Content-Type", "text/plain");
    int code = http.POST(body);
    String r = code > 0 ? http.getString() : "";
    http.end();
    if (code > 0) return r.length() ? r : String("status=http") + code;
    vTaskDelay(pdMS_TO_TICKS(2000));
  }
  return "";
}

// Parameter: [ringan][,detik]  kosong = sampai dihentikan, mis. "600", "ringan", "ringan,600"
void jobPool(const String &arg) {
  String a = arg;
  a.trim();
  a.toLowerCase();
  bool light = a.startsWith("ringan");
  if (light) {
    a = a.substring(6);
    a.trim();
    if (a.startsWith(",")) a = a.substring(1);
    a.trim();
  }
  long maxSec = a.length() ? a.toInt() : 0;
  if (maxSec < 0 || maxSec > 86400 || (a.length() && maxSec == 0)) {
    jobSetMsg("Parameter: [ringan][,detik], kosong = sampai dihentikan. Mis. 600, ringan, ringan,600");
    return;
  }
  PoolSt st;
  memset(&st, 0, sizeof(st));
  st.light = light;
  st.zeros = 6;
  st.bestZ = st.wBestZ = -1;
  memset(st.best, 0xff, 32);
  st.t0 = st.rateT = st.lastMsg = st.lastLog = esp_timer_get_time();
  st.endUs = maxSec ? st.t0 + (int64_t)maxSec * 1000000 : 0;
  st.qn = poolQCount();
  ps = &st;
  SHA256Builder sh;
  walletInit();
  poolBench(sh);
  PoolWork w;
  uint8_t offHdr[80], h[32];
  char offData[100] = "";
  bool offActive = false, stop = false;
  uint32_t offNonce = 0, lastDisc = 0;
  int mode = -1;  // -1 belum, 0 sendiri, 1 bersama
  String won;     // tinggi blok yang ditemukan unit ini
  Log.printf("[POOL] Mining bersama mulai: unit %s (%s)%s\n", hostName().c_str(), myId.c_str(),
             maxSec ? (", batas " + String(maxSec) + " dtk").c_str() : "");
  if (st.qn) Log.printf("[POOL] %d blok offline menunggu dikirim ke Pi\n", st.qn);
  while (!jobCancel && !stop) {
    String base = updBase();
    bool net = staUp && WiFi.status() == WL_CONNECTED;
    bool got = false;
    if (net && base.length()) {
      if (st.qn > 0) poolQFlush(base);
      got = poolGetWork(base, w);
    }
    if (got && st.kicked) {
      jobSetMsg("Unit ini dikeluarkan dari mining bersama oleh Pi. Minta dipulihkan di halaman /pool di Pi.");
      break;
    }
    if (got) {
      // ---- Pi aktif: ikut rantai bersama ----
      if (mode != 1) {
        Log.printf("[POOL] Pi aktif di %s: ikut rantai bersama, blok #%u, target %d nol\n", base.c_str(), (unsigned)w.height, w.zeros);
        mode = 1;
      } else if (w.height != st.height) {
        Log.printf("[POOL] Pindah ke blok #%u\n", (unsigned)w.height);
      }
      st.online = true;
      st.height = w.height;
      st.zeros = w.zeros;
      memcpy(st.prev, w.hdr + 4, 32);
      st.wBestZ = -1;
      memset(st.wBest, 0xff, 32);
      uint32_t nonce = 0, done = 0;
      int64_t ts = esp_timer_get_time();
      int r = poolScan(w.hdr, w.start, w.count, w.zeros, 0, sh, nonce, done, h);
      uint32_t ms = (esp_timer_get_time() - ts) / 1000;
      if (r == 1) {
        char hex[65];
        hashHex(h, hex);
        Log.printf("[POOL] Nonce %s menghasilkan %d nol, dikirim ke Pi\n[POOL]   %s\n", grp(nonce).c_str(), leadingZeros(h), hex);
      }
      String resp = poolSubmit(base, w, done, ms ? ms : 1, r == 1, nonce);
      if (r == 1) {
        String s2 = kvGet(resp, "status");
        if (s2 == "blok") {
          st.accepted++;
          String hgt = kvGet(resp, "height"), bh = kvGet(resp, "hash");
          Log.printf("[POOL] *** BLOK #%s DITERIMA PI *** masuk rantai atas nama %s (ID %s)\n", hgt.c_str(), hostName().c_str(), myId.c_str());
          // Catat di Riwayat tugas: identitas penemu juga tersimpan di dalam blok (catatan hadiah) di Pi
          histAdd("Mining bersama (Pi)", "",
                  "\U0001F3C6 Blok #" + hgt + " ditemukan oleh unit ini\nPenemu: " + hostName() + " (ID " + myId + ")\nHotspot: " +
                      cfg.apSsid + "\nFirmware: " + FW_VERSION + "\nNonce: " + fmtNum(nonce) + "\nHash: " + bh);
          if (st.accepted <= 8) {
            if (won.length()) won += ", ";
            won += "#" + hgt;
          }
        } else if (s2 == "basi") {
          st.stale++;
          Log.printf("[POOL] Blok basi: %s\n", kvGet(resp, "msg").c_str());
        } else if (!resp.length()) {
          Log.printf("[POOL] Pi tidak menjawab saat blok dikirim, blok ini hilang\n");
        } else {
          Log.printf("[POOL] Pi menolak: %s\n", kvGet(resp, "msg").c_str());
        }
      }
      if (r == -1) stop = true;
      poolProgress(true);
      continue;
    }
    // ---- Pi tidak aktif: menambang sendiri, blok disimpan di unit ----
    if (mode != 0) {
      Log.printf("[POOL] Pi tidak aktif (%s): mode sendiri. Blok yang ditemukan disimpan di unit (maks %d) dan dikirim saat Pi aktif lagi\n",
                 !net ? "WiFi sumber putus" : base.length() ? base.c_str() : "alamat belum ditemukan", POOLQ_MAX);
      mode = 0;
    }
    st.online = false;
    if (net && !cfg.updUrl.length() && millis() - lastDisc > 60000) {  // cari ulang Pi (IP bisa berubah)
      lastDisc = millis();
      if (discoverUpdateServer()) continue;
    }
    if (!offActive) {
      time_t now = time(nullptr);
      uint32_t ep = now > 1700000000 ? (uint32_t)now : millis() / 1000;
      snprintf(offData, sizeof(offData), "Blok offline dari %s (%s) %lu", hostName().c_str(), myId.c_str(), (unsigned long)ep);
      uint8_t merkle[32];
      sha256d((const uint8_t *)offData, strlen(offData), merkle, sh);
      put32(offHdr, 0x20000000);
      memcpy(offHdr + 4, st.prev, 32);  // ujung rantai terakhir yang diketahui
      memcpy(offHdr + 36, merkle, 32);
      put32(offHdr + 68, ep);
      put32(offHdr + 72, 0x1d00ffff);
      offNonce = 0;
      offActive = true;
      Log.printf("[POOL] Blok offline baru, target %d nol\n", st.zeros);
    }
    uint32_t nonce = 0, done = 0;
    st.shareZ = 0;  // mode sendiri: tidak ada share
    int r = poolScan(offHdr, offNonce, 0xffffffffu - offNonce, st.zeros, esp_timer_get_time() + 30000000, sh, nonce, done, h);
    offNonce += done;
    if (r == 1) {
      st.offFound++;
      char hex[65];
      hashHex(h, hex);
      time_t now = time(nullptr);
      poolQAdd("hdr=" + toHex(offHdr, 80) + "\nzeros=" + String(st.zeros) + "\nt=" +
               String((uint32_t)(now > 1700000000 ? now : 0)) + "\ndata=" + offData);
      st.qn = poolQCount();
      Log.printf("[POOL] *** BLOK OFFLINE DITEMUKAN *** %d nol, disimpan di unit (%d antre)\n[POOL]   %s\n", leadingZeros(h), st.qn, hex);
      offActive = false;
    } else if (r == 0) offActive = false;
    if (r == -1) stop = true;
    poolProgress(true);
  }
  double sec = (esp_timer_get_time() - st.t0) / 1e6;
  if (sec < 0.001) sec = 0.001;
  String spd = String(st.tries / sec / 1000, 1);
  spd.replace(".", ",");
  char hex[65];
  hashHex(st.best, hex);
  jobPct = 100;
  String m = String("⏹ Mining bersama selesai (") + (st.kicked ? "dikeluarkan oleh Pi" : jobCancel ? "dihentikan" : "waktu habis") + ")\n";
  m += "Waktu: " + fmtDur(sec) + "\n";
  m += "Total percobaan: " + fmtNum(st.tries) + "\n";
  m += "Kecepatan rata-rata: " + spd + " kH/s (SHA " + (poolHw ? "hardware" : "software") + (st.light ? ", mode ringan" : "") + ")\n";
  m += "Blok diterima Pi: " + String(st.accepted) + " (basi " + String(st.stale) + ")\n";
  if (won.length()) m += "\U0001F3C6 Ditemukan unit ini: " + won + (st.accepted > 8 ? ", ..." : "") + "\n";
  m += "Blok offline: " + String(st.offFound) + " ditemukan, " + String(st.offSent) + " terkirim, " + String(st.qn) + " antre\n";
  m += "Hash terbaik: " + String(hex) + " (" + String(st.bestZ < 0 ? 0 : st.bestZ) + " nol)";
  jobSetMsg("%s", m.c_str());
  Log.printf("[POOL] Hasil:\n%s\n", m.c_str());
  ps = nullptr;
}

const JobDef JOBS[] = {
    {"mining", "Mining demo",
     "Demo / latihan di unit ini saja: hasil TIDAK masuk rantai Pi dan TIDAK masuk dompet (tidak ada koin). "
     "Untuk mining yang menghasilkan koin pakai Mining bersama (Pi). Meniru proof-of-work Bitcoin: header 80 byte di-hash SHA-256 dua kali, nonce dinaikkan sampai hash diawali "
     "sejumlah digit nol (target manual). Tidak tersambung ke jaringan Bitcoin. Parameter: nol[,terus][,detik], "
     "mis. 5 (satu blok), 5,terus (blok demi blok), 6,terus,600 (berhenti setelah 600 detik). Nol 1-15. Perkiraan waktu "
     "per blok pada ~10 kH/s: 5 nol 2 menit, 6 nol 28 menit, 7 nol 7,5 jam, 8 nol 5 hari, 9 nol 2,5 bulan, 10 nol 3,5 tahun, "
     "15 nol jutaan tahun. Prosesnya tampil di Log realtime.",
     "5", jobMining},
    {"pool", "Mining bersama (Pi)",
     "Semua unit menambang rantai blok yang sama, dikoordinasi server di Pi: Pi membagi rentang nonce, unit pertama yang "
     "menemukan hash dengan cukup nol menutup blok itu dan semua unit pindah ke blok berikutnya (kiriman telat = basi). "
     "Blok berisi data nyata (hasil tugas yang dikirim ke Pi, catatan) dan disimpan permanen di Pi. Kalau Pi mati, unit "
     "menambang sendiri dan menyimpan blok yang ditemukan (maks 5, tahan restart), lalu mengirimnya saat Pi aktif lagi. "
     "Hadiah 50 koin per blok dibagi ke semua unit sesuai kerja (share) yang dikirim selama blok itu dicari; penemu "
     "mendapat bagian terbesar (25 koin untuk blok offline). Target nol diatur otomatis atau di halaman /pool di Pi. "
     "Parameter: [ringan][,detik], kosong = sampai dihentikan; ringan = beri jeda lebih banyak untuk repeater. Mis. 600, ringan, ringan,600.",
     "", jobPool},
    {"latency", "Latensi internet",
     "Mengukur waktu sambung ke 1.1.1.1 beberapa kali lewat WiFi sumber. Parameter: jumlah percobaan (1-20).", "5",
     jobLatency},
    {"speed", "Tes kecepatan unduh",
     "Mengunduh file dan mengukur kecepatan. Parameter: pi (firmware dari server update di Pi, uji jaringan lokal/rantai), "
     "internet (file uji 1 MB dari speedtest.tele2.net), atau URL http:// sendiri.",
     "pi", jobSpeed},
};

// Riwayat hasil tugas (10 terakhir, di RAM)
#define HIST_N 10
struct JobHist {
  uint32_t t;  // epoch (0 = jam belum sinkron)
  char name[48];
  char arg[41];
  char msg[600];
};
JobHist jobHist[HIST_N];
volatile int histCount = 0, histHead = 0;  // histHead = slot berikutnya
char sendStat[120] = "";
volatile bool sendRun = false;

void histAdd(const char *name, const char *arg, const String &msg) {
  time_t now = time(nullptr);
  JobHist h;
  h.t = now > 1700000000 ? (uint32_t)now : 0;
  strlcpy(h.name, name, sizeof(h.name));
  strlcpy(h.arg, arg, sizeof(h.arg));
  strlcpy(h.msg, msg.c_str(), sizeof(h.msg));
  portENTER_CRITICAL(&jobMux);
  jobHist[histHead] = h;
  histHead = (histHead + 1) % HIST_N;
  if (histCount < HIST_N) histCount = histCount + 1;
  portEXIT_CRITICAL(&jobMux);
}

// Salin riwayat, terbaru dulu
int histCopy(JobHist *out) {
  portENTER_CRITICAL(&jobMux);
  int n = histCount;
  for (int i = 0; i < n; i++) out[i] = jobHist[(histHead - 1 - i + HIST_N) % HIST_N];
  portEXIT_CRITICAL(&jobMux);
  return n;
}

void setSendMsg(const String &m) {
  portENTER_CRITICAL(&jobMux);
  strlcpy(sendStat, m.c_str(), sizeof(sendStat));
  portEXIT_CRITICAL(&jobMux);
}

String csvQ(const String &v) {
  String r = v;
  r.replace("\"", "\"\"");
  r.replace("\n", " | ");
  return "\"" + r + "\"";
}

// Kirim riwayat ke server di Pi: POST <server>/results (CSV: unit,id,firmware,waktu,tugas,parameter,hasil)
void sendTask(void *) {
  static JobHist h[HIST_N];
  int n = histCopy(h);
  String base = updBase();
  if (!n) setSendMsg("Riwayat kosong, tidak ada yang dikirim");
  else if (!base.startsWith("http://")) setSendMsg("Server di Pi belum ditemukan (isi URL manual di Pengaturan)");
  else if (!staUp) setSendMsg("WiFi sumber belum terhubung");
  else {
    String body;
    for (int i = n - 1; i >= 0; i--) {  // urut waktu
      char tb[24] = "-";
      if (h[i].t) {
        time_t t = h[i].t;
        struct tm tm;
        localtime_r(&t, &tm);
        strftime(tb, sizeof(tb), "%Y-%m-%d %I:%M:%S %p", &tm);
      }
      body += csvQ(hostName()) + "," + csvQ(myId) + "," + csvQ(FW_VERSION) + "," + csvQ(tb) + "," + csvQ(h[i].name) + "," +
              csvQ(h[i].arg) + "," + csvQ(h[i].msg) + "\n";
    }
    HTTPClient http;
    http.setTimeout(8000);
    http.setConnectTimeout(5000);
    if (!http.begin(base + "/results")) setSendMsg("URL server tidak valid");
    else {
      http.addHeader("Content-Type", "text/csv; charset=utf-8");
      int code = http.POST(body);
      if (code == 200) setSendMsg(String(n) + " hasil terkirim ke Pi");
      else setSendMsg("Gagal kirim ke Pi (HTTP " + String(code) + "). Server di Pi mungkin versi lama.");
      http.end();
      Log.printf("[TUGAS] Kirim %d hasil ke %s/results: HTTP %d\n", n, base.c_str(), code);
    }
  }
  sendRun = false;
  vTaskDelete(nullptr);
}

void jobTask(void *) {
  const JobDef *d = jobCur;
  Log.printf("[TUGAS] Mulai: %s (%s)\n", d->label, jobArg.c_str());
  d->fn(jobArg);
  jobEnd = millis();
  Log.printf("[TUGAS] Selesai: %s\n", jobGetMsg().c_str());
  histAdd(d->label, jobArg.c_str(), jobGetMsg());
  jobSeq = jobSeq + 1;
  jobRun = false;
  vTaskDelete(nullptr);
}

bool startJob(const String &id, const String &arg, String &err) {
  if (jobRun) {
    err = "Masih ada tugas yang berjalan";
    return false;
  }
  for (const JobDef &d : JOBS) {
    if (id != d.id) continue;
    jobCur = &d;
    jobArg = arg.length() ? arg.substring(0, 40) : String(d.def);
    jobCancel = false;
    jobPct = 0;
    strlcpy(jobName, d.label, sizeof(jobName));
    jobSetMsg("Memulai...");
    jobStart = millis();
    jobEnd = 0;
    jobRun = true;
    if (xTaskCreatePinnedToCore(jobTask, "job", 8192, nullptr, 1, nullptr, ARDUINO_RUNNING_CORE) != pdPASS) {
      jobRun = false;
      err = "Gagal membuat task";
      return false;
    }
    return true;
  }
  err = "Tugas tidak dikenal";
  return false;
}

// GET /task: status tugas + daftar tugas;  POST /task: id=..&arg=.. (mulai) atau stop=1
void handleTask() {
  if (!checkReady()) return;
  if (server.method() == HTTP_POST) {
    if (!checkCsrf()) return;
    if (server.arg("clear") == "1") {
      portENTER_CRITICAL(&jobMux);
      histCount = 0;
      histHead = 0;
      portEXIT_CRITICAL(&jobMux);
      setSendMsg("");
      Log.println("[TUGAS] Riwayat dihapus");
      server.send(200, "text/plain; charset=utf-8", "Riwayat dihapus");
      return;
    }
    if (server.arg("send") == "1") {
      if (sendRun) {
        server.send(409, "text/plain; charset=utf-8", "Masih mengirim, tunggu sebentar");
        return;
      }
      sendRun = true;
      setSendMsg("Mengirim ke Pi...");
      if (xTaskCreate(sendTask, "send_res", 8192, nullptr, 1, nullptr) != pdPASS) {
        sendRun = false;
        setSendMsg("Gagal membuat task kirim");
      }
      server.send(200, "text/plain; charset=utf-8", "Mengirim...");
      return;
    }
    if (server.arg("stop") == "1") {
      jobCancel = true;
      server.send(200, "text/plain; charset=utf-8", "Menghentikan...");
      return;
    }
    String err;
    if (startJob(server.arg("id"), server.arg("arg"), err)) server.send(200, "text/plain; charset=utf-8", "Dimulai");
    else server.send(409, "text/plain; charset=utf-8", err);
    return;
  }
  unsigned long ms = jobStart ? ((jobRun ? millis() : jobEnd) - jobStart) : 0;
  String j = "{\"run\":" + String(jobRun ? "true" : "false");
  j += ",\"name\":\"" + jsonEsc(jobName) + "\"";
  j += ",\"pct\":" + String((int)jobPct);
  j += ",\"msg\":\"" + jsonEsc(jobGetMsg()) + "\"";
  j += ",\"ms\":" + String(ms);
  j += ",\"seq\":" + String((unsigned long)jobSeq);
  {
    static JobHist h[HIST_N];
    int n = histCopy(h);
    j += ",\"hist\":[";
    for (int i = 0; i < n; i++) {
      if (i) j += ",";
      j += "{\"t\":" + String((unsigned long)h[i].t) + ",\"name\":\"" + jsonEsc(h[i].name) + "\",\"arg\":\"" +
           jsonEsc(h[i].arg) + "\",\"msg\":\"" + jsonEsc(h[i].msg) + "\"}";
    }
    j += "]";
    char sm[120];
    portENTER_CRITICAL(&jobMux);
    memcpy(sm, sendStat, sizeof(sm));
    portEXIT_CRITICAL(&jobMux);
    sm[sizeof(sm) - 1] = 0;
    j += ",\"send\":\"" + jsonEsc(sm) + "\"";
    String b = updBase();
    j += ",\"pi\":\"" + jsonEsc(b.startsWith("http://") ? b : String("")) + "\"";
  }
  j += ",\"list\":[";
  for (size_t i = 0; i < sizeof(JOBS) / sizeof(JOBS[0]); i++) {
    if (i) j += ",";
    j += "{\"id\":\"" + String(JOBS[i].id) + "\",\"label\":\"" + jsonEsc(JOBS[i].label) + "\",\"desc\":\"" +
         jsonEsc(JOBS[i].desc) + "\",\"def\":\"" + jsonEsc(JOBS[i].def) + "\"}";
  }
  j += "]}";
  server.sendHeader("Cache-Control", "no-store");
  server.send(200, "application/json", j);
}

// ---------- Dompet koin (edukasi, tidak bernilai uang) ----------
// Kunci ECDSA secp256k1 dibuat sekali di unit ini (PSA Crypto / mbedTLS) dan disimpan di NVS namespace
// "wallet" (tidak ikut terhapus oleh reset pabrik, tidak pernah dikirim keluar). Alamat = "esp1" + 40 hex
// pertama SHA-256(kunci publik terkompresi). Transfer ditandatangani di sini; browser panel mengirimnya
// ke Pi (POST /tx), Pi memeriksa tanda tangan, nonce (anti transfer ganda), dan saldo.
static psa_key_id_t walKey = 0;
char walAddr[48] = "";
static String walErr;

static void sha256one(const uint8_t *d, size_t n, uint8_t *out) {
  SHA256Builder sh;
  sh.begin();
  sh.add(d, n);
  sh.calculate();
  sh.getBytes(out);
}

bool walletInit() {
  if (walKey) return true;
  psa_status_t s = psa_crypto_init();
  if (s != PSA_SUCCESS) {
    walErr = "psa_crypto_init gagal (" + String((int)s) + ")";
    return false;
  }
  psa_key_attributes_t at = PSA_KEY_ATTRIBUTES_INIT;
  psa_set_key_type(&at, PSA_KEY_TYPE_ECC_KEY_PAIR(PSA_ECC_FAMILY_SECP_K1));
  psa_set_key_bits(&at, 256);
  psa_set_key_usage_flags(&at, PSA_KEY_USAGE_SIGN_HASH | PSA_KEY_USAGE_EXPORT);
  psa_set_key_algorithm(&at, PSA_ALG_ECDSA(PSA_ALG_SHA_256));
  uint8_t sk[32];
  bool fresh = false;
  Preferences p;
  p.begin("wallet", false);
  if (p.isKey("sk") && p.getBytesLength("sk") == 32 && p.getBytes("sk", sk, 32) == 32) {
    s = psa_import_key(&at, sk, 32, &walKey);
  } else {
    s = psa_generate_key(&at, &walKey);
    size_t ol = 0;
    if (s == PSA_SUCCESS) s = psa_export_key(walKey, sk, sizeof(sk), &ol);
    if (s == PSA_SUCCESS && ol == 32) {
      p.putBytes("sk", sk, 32);
      fresh = true;
    }
  }
  p.end();
  memset(sk, 0, sizeof(sk));
  uint8_t pub[65];
  size_t pl = 0;
  if (s == PSA_SUCCESS) s = psa_export_public_key(walKey, pub, sizeof(pub), &pl);
  if (s != PSA_SUCCESS || pl != 65) {
    walErr = "kunci dompet gagal dibuat/dibaca (" + String((int)s) + ")";
    if (walKey) psa_destroy_key(walKey);
    walKey = 0;
    Log.printf("[DOMPET] %s\n", walErr.c_str());
    return false;
  }
  walPub[0] = (pub[64] & 1) ? 0x03 : 0x02;  // kunci publik terkompresi
  memcpy(walPub + 1, pub + 1, 32);
  uint8_t h[32];
  sha256one(walPub, 33, h);
  static const char *hx = "0123456789abcdef";
  strcpy(walAddr, "esp1");
  for (int i = 0; i < 20; i++) {
    walAddr[4 + i * 2] = hx[h[i] >> 4];
    walAddr[5 + i * 2] = hx[h[i] & 15];
  }
  walAddr[44] = 0;
  walErr = "";
  Log.printf("[DOMPET] %s alamat %s\n", fresh ? "Kunci baru dibuat," : "Kunci dimuat,", walAddr);
  return true;
}

// Tanda tangan ECDSA (r||s hex) atas SHA-256 pesan; kosong kalau dompet tidak siap
String walletSignHex(const String &msg) {
  if (!walletInit()) return "";
  uint8_t h[32], sig[64];
  size_t sl = 0;
  sha256one((const uint8_t *)msg.c_str(), msg.length(), h);
  if (psa_sign_hash(walKey, PSA_ALG_ECDSA(PSA_ALG_SHA_256), h, 32, sig, sizeof(sig), &sl) != PSA_SUCCESS || sl != 64) return "";
  return toHex(sig, 64);
}

static bool validAddr(const String &a);
// Alamat penerima hadiah mining: isian di panel (mis. dompet pemilik), kosong = dompet unit ini
String payAddr() {
  Preferences p;
  String a;
  if (p.begin("pool", true)) {
    a = p.getString("payto", "");
    p.end();
  }
  return validAddr(a) ? a : String(walAddr);
}

static String cleanNote(const String &s) {
  String o;
  for (size_t i = 0; i < s.length() && o.length() < 60; i++) {
    char c = s[i];
    if (c >= 32 && c <= 126 && c != '|') o += c;
  }
  return o;
}

static bool validAddr(const String &a) {
  if (a.length() != 44 || !a.startsWith("esp1")) return false;
  for (int i = 4; i < 44; i++)
    if (!isxdigit(a[i]) || isupper(a[i])) return false;
  return true;
}

// GET /wallet: alamat + server Pi
void handleWallet() {
  if (!checkReady()) return;
  walletInit();
  Preferences p;
  bool aut = false;
  if (p.begin("pool", true)) {
    aut = p.getBool("auto", false);
    p.end();
  }
  String j = "{\"addr\":\"" + String(walAddr) + "\",\"pub\":\"" + (walKey ? toHex(walPub, 33) : String("")) + "\",\"pool\":\"" +
             jsonEsc(updBase()) + "\",\"payto\":\"" + payAddr() + "\",\"auto\":" + (aut ? "true" : "false") + ",\"err\":\"" + jsonEsc(walErr) + "\"}";
  server.sendHeader("Cache-Control", "no-store");
  server.send(200, "application/json", j);
}

// POST /wallet/sign: ke, jumlah, nonce, catatan -> transfer bertanda tangan (baris key=value) untuk dikirim ke Pi
void handleWalletSign() {
  if (!checkReady() || !checkCsrf()) return;
  if (!walletInit()) return server.send(500, "text/plain; charset=utf-8", "Dompet tidak siap: " + walErr);
  String ke = server.arg("ke");
  ke.trim();
  ke.toLowerCase();
  long jumlah = server.arg("jumlah").toInt(), nonce = server.arg("nonce").toInt();
  String cat = cleanNote(server.arg("catatan"));
  if (!validAddr(ke)) return server.send(400, "text/plain; charset=utf-8", "Alamat penerima tidak valid");
  if (jumlah < 1 || jumlah > 1000000000L) return server.send(400, "text/plain; charset=utf-8", "Jumlah 1 sampai 1.000.000.000");
  if (nonce < 1) return server.send(400, "text/plain; charset=utf-8", "Nonce tidak valid");
  time_t now = time(nullptr);
  uint32_t waktu = now > 1700000000 ? (uint32_t)now : 0;
  String msg = "KOIN-ESP32|1|" + String(walAddr) + "|" + ke + "|" + String(jumlah) + "|" + String(nonce) + "|" + String(waktu) + "|" + cat;
  uint8_t h[32], sig[64];
  size_t sl = 0;
  sha256one((const uint8_t *)msg.c_str(), msg.length(), h);
  psa_status_t s = psa_sign_hash(walKey, PSA_ALG_ECDSA(PSA_ALG_SHA_256), h, 32, sig, sizeof(sig), &sl);
  if (s != PSA_SUCCESS || sl != 64) return server.send(500, "text/plain; charset=utf-8", "Gagal menandatangani (" + String((int)s) + ")");
  Log.printf("[DOMPET] Transfer %ld koin ke %.12s... ditandatangani (nonce %ld)\n", jumlah, ke.c_str(), nonce);
  String o = "dari=" + String(walAddr) + "\npub=" + toHex(walPub, 33) + "\nke=" + ke + "\njumlah=" + String(jumlah) +
             "\nnonce=" + String(nonce) + "\nwaktu=" + String(waktu) + "\ncatatan=" + cat + "\nsig=" + toHex(sig, 64) + "\n";
  server.sendHeader("Cache-Control", "no-store");
  server.send(200, "text/plain; charset=utf-8", o);
}

// POST /wallet/key: aksi=ekspor (tampilkan kunci pribadi untuk cadangan) atau aksi=impor&sk=<64 hex> (pulihkan)
void handleWalletKey() {
  if (!checkReady() || !checkCsrf()) return;
  String act = server.arg("aksi");
  if (act == "ekspor") {
    if (!walletInit()) return server.send(500, "text/plain; charset=utf-8", walErr);
    uint8_t sk[32];
    size_t ol = 0;
    if (psa_export_key(walKey, sk, sizeof(sk), &ol) != PSA_SUCCESS || ol != 32)
      return server.send(500, "text/plain; charset=utf-8", "Gagal membaca kunci");
    String h = toHex(sk, 32);
    memset(sk, 0, sizeof(sk));
    Log.println("[DOMPET] Kunci pribadi diekspor lewat panel (cadangan)");
    server.sendHeader("Cache-Control", "no-store");
    return server.send(200, "text/plain; charset=utf-8", h);
  }
  if (act == "impor") {
    String h = server.arg("sk");
    h.trim();
    h.toLowerCase();
    uint8_t sk[32];
    if (!fromHex(h, sk, 32)) return server.send(400, "text/plain; charset=utf-8", "Kunci harus 64 karakter hex");
    psa_crypto_init();
    psa_key_attributes_t at = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_type(&at, PSA_KEY_TYPE_ECC_KEY_PAIR(PSA_ECC_FAMILY_SECP_K1));
    psa_set_key_bits(&at, 256);
    psa_set_key_usage_flags(&at, PSA_KEY_USAGE_SIGN_HASH | PSA_KEY_USAGE_EXPORT);
    psa_set_key_algorithm(&at, PSA_ALG_ECDSA(PSA_ALG_SHA_256));
    psa_key_id_t k = 0;
    if (psa_import_key(&at, sk, 32, &k) != PSA_SUCCESS) {
      memset(sk, 0, sizeof(sk));
      return server.send(400, "text/plain; charset=utf-8", "Kunci tidak valid untuk secp256k1");
    }
    psa_destroy_key(k);
    Preferences p;
    p.begin("wallet", false);
    p.putBytes("sk", sk, 32);
    p.end();
    memset(sk, 0, sizeof(sk));
    if (walKey) psa_destroy_key(walKey);
    walKey = 0;
    walletInit();
    Log.printf("[DOMPET] Kunci dipulihkan dari cadangan, alamat %s\n", walAddr);
    return server.send(200, "text/plain; charset=utf-8", walAddr);
  }
  server.send(400, "text/plain; charset=utf-8", "aksi tidak dikenal");
}

// POST /pool/auto: auto=1|0 -> ikut mining bersama otomatis setelah restart/OTA
void handlePoolAuto() {
  if (!checkReady() || !checkCsrf()) return;
  if (server.hasArg("payto")) {
    String a = server.arg("payto");
    a.trim();
    a.toLowerCase();
    if (a.length() && !validAddr(a)) return server.send(400, "text/plain; charset=utf-8", "Alamat tidak valid (esp1 + 40 hex)");
    Preferences p;
    p.begin("pool", false);
    p.putString("payto", a);
    p.end();
    Log.printf("[POOL] Hadiah mining dikirim ke %s\n", a.length() ? a.c_str() : "dompet unit ini");
    return server.send(200, "text/plain; charset=utf-8", "Tersimpan");
  }
  bool on = server.arg("auto") == "1";
  Preferences p;
  p.begin("pool", false);
  p.putBool("auto", on);
  p.end();
  Log.printf("[POOL] Ikut mining bersama otomatis: %s\n", on ? "ya" : "tidak");
  server.send(200, "text/plain; charset=utf-8", on ? "Aktif" : "Mati");
}

// Ikut mining bersama otomatis sekali setelah boot (kalau dihentikan manual, tidak dimulai ulang sampai boot berikutnya)
void poolAutoTask(void *) {
  vTaskDelay(pdMS_TO_TICKS(90000));
  Preferences p;
  bool on = false;
  if (p.begin("pool", true)) {
    on = p.getBool("auto", false);
    p.end();
  }
  for (int i = 0; on && i < 30; i++) {
    if (!jobRun && staUp) {
      String err;
      if (startJob("pool", "", err)) Log.println("[POOL] Ikut mining bersama otomatis (setelah boot)");
      else Log.printf("[POOL] Gagal mulai otomatis: %s\n", err.c_str());
      break;
    }
    vTaskDelay(pdMS_TO_TICKS(60000));
  }
  vTaskDelete(nullptr);
}

void startWeb() {
  static const char *hdrs[] = {"X-CSRF-Token", "X-FW-Size"};
  server.collectHeaders(hdrs, 2);
  server.on("/", HTTP_GET, handleRoot);
  server.on("/setpass", HTTP_POST, handleSetPass);
  server.on("/status", HTTP_GET, handleStatus);
  server.on("/clname", HTTP_POST, handleClientName);
  server.on("/scan", HTTP_GET, handleScan);
  server.on("/chain", HTTP_GET, handleChain);
  server.on("/save", HTTP_POST, handleSave);
  server.on("/update", HTTP_POST, handleUpdateDone, handleUpdateUpload);
  server.on("/pull", HTTP_POST, handlePull);
  server.on("/updsrv", HTTP_GET, handleUpdSrv);
  server.on("/reboot", HTTP_POST, handleReboot);
  server.on("/reset", HTTP_POST, handleReset);
  server.on("/live", HTTP_GET, handleLive);
  server.on("/log", HTTP_GET, handleLog);
  server.on("/task", handleTask);
  server.on("/wallet", HTTP_GET, handleWallet);
  server.on("/wallet/sign", HTTP_POST, handleWalletSign);
  server.on("/pool/auto", HTTP_POST, handlePoolAuto);
  server.on("/wallet/key", HTTP_POST, handleWalletKey);
  server.onNotFound([]() {
    server.sendHeader("Location", "/");
    server.send(302, "text/plain", "");
  });
  server.begin();
}

// ---------- Main ----------
void setup() {
  // Zona waktu dipasang paling awal: jam RTC tetap jalan saat restart lunak (OTA),
  // jadi cap waktu log sebelum NTP tersinkron sudah benar (bukan UTC).
  setenv("TZ", TZ_POSIX, 1);
  tzset();
  Serial.begin(115200);
  delay(300);
  Log.printf("\n=== ESP32 WiFi Repeater v%s ===\n", FW_VERSION);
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
  configTzTime(TZ_POSIX, "pool.ntp.org", "time.google.com", "time.cloudflare.com");  // jam nyata lewat NTP
  startWeb();
  loopBeat = millis();
  xTaskCreate(systemTask, "sys_wd", 6144, nullptr, 1, nullptr);
  xTaskCreate(inetTask, "inet_chk", 4096, nullptr, 1, nullptr);
  xTaskCreate(discoverTask, "ota_find", 6144, nullptr, 1, nullptr);
  xTaskCreate(poolAutoTask, "pool_auto", 4096, nullptr, 1, nullptr);
  Log.printf("[WEB] Panel: %s  (user admin), ID unit %s\n", panelUrl().c_str(), myId.c_str());
}

void loop() {
  loopBeat = millis();
  server.handleClient();
  ensureNapt();
  mineOnlyFallback();
  manageSta();
  handleBgScan();
  recoverInternet();
  autoPull();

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
  static bool timeSynced = false;
  if (!timeSynced && time(nullptr) > 1700000000) {
    timeSynced = true;
    Log.println("[NTP] Jam tersinkron");
  }
  updateLed();
  delay(2);
}
