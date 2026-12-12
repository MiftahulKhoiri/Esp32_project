// ESP32 WiFi Repeater (NAT) dengan panel web
// - Mode AP+STA: terhubung ke WiFi sumber, memancarkan hotspot sendiri, internet diteruskan via NAPT
// - Panel web: http://10.10.N.1 (dari hotspot) — IP hotspot bisa diatur di panel, bawaan 10.10.10.1;
//   kalau bentrok dengan WiFi sumber, oktet ke-3 otomatis dinaikkan atau IP ESP32 di jaringan sumber
// - Login panel: user "admin", password default "admin12345"
// - Reset pabrik: tahan tombol BOOT 5 detik, atau lewat panel web

#include <Arduino.h>
#include <WiFi.h>
#include <WebServer.h>
#include <Preferences.h>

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

static const IPAddress AP_MASK(255, 255, 255, 0);
static const char *DEF_AP_SSID = "ESP32_Repeater";
static const char *DEF_AP_PASS = "12345678";
static const char *DEF_ADMIN_PASS = "admin12345";

struct Config {
  String staSsid, staPass, apSsid, apPass, adminPass;
  uint32_t apIpU;  // IP hotspot/gateway (subnet /24)
} cfg;

Preferences prefs;
WebServer server(80);
volatile bool gotIp = false;
bool naptOn = false;
unsigned long restartAt = 0;

// ---------- Konfigurasi ----------
void loadConfig() {
  prefs.begin("rep", false);  // rw: buat namespace kalau belum ada
  cfg.staSsid = prefs.getString("sta_ssid", "");
  cfg.staPass = prefs.getString("sta_pass", "");
  cfg.apSsid = prefs.getString("ap_ssid", DEF_AP_SSID);
  cfg.apPass = prefs.getString("ap_pass", DEF_AP_PASS);
  if (prefs.isKey("ap_ip")) cfg.apIpU = prefs.getUInt("ap_ip");
  else cfg.apIpU = (uint32_t)IPAddress(10, 10, prefs.isKey("ap_net") ? prefs.getUChar("ap_net", 10) : 10, 1);
  cfg.adminPass = prefs.getString("admin_pass", DEF_ADMIN_PASS);
  prefs.end();
}

void saveConfig() {
  prefs.begin("rep", false);
  prefs.putString("sta_ssid", cfg.staSsid);
  prefs.putString("sta_pass", cfg.staPass);
  prefs.putString("ap_ssid", cfg.apSsid);
  prefs.putString("ap_pass", cfg.apPass);
  prefs.putString("admin_pass", cfg.adminPass);
  prefs.putUInt("ap_ip", cfg.apIpU);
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

// ---------- Util ----------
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

// ---------- Jaringan ----------
IPAddress apIp() { return IPAddress(cfg.apIpU); }
IPAddress dhcpStart() {
  IPAddress a = apIp();
  return IPAddress(a[0], a[1], a[2], a[3] <= 150 ? a[3] + 1 : 2);
}
bool isPrivateIp(const IPAddress &a) {
  return a[0] == 10 || (a[0] == 172 && a[1] >= 16 && a[1] <= 31) || (a[0] == 192 && a[1] == 168);
}
String panelUrl() { return "http://" + apIp().toString(); }

// Kalau WiFi sumber memakai subnet yang sama dengan hotspot kita (mis. ESP dirantai ke ESP lain),
// routing bentrok -> pindah ke subnet berikutnya, simpan, lalu restart.
bool fixSubnetConflict() {
  IPAddress ip = WiFi.localIP();
  IPAddress a = apIp();
  if (!(ip[0] == a[0] && ip[1] == a[1] && ip[2] == a[2])) return false;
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
void applyApNetwork() {
  IPAddress dns = WiFi.dnsIP(0);
  if (dns == IPAddress(0, 0, 0, 0)) dns = IPAddress(8, 8, 8, 8);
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

void startWiFi() {
  WiFi.persistent(false);
  WiFi.setHostname("esp32-repeater");
  WiFi.onEvent(onWiFiEvent);
  WiFi.mode(WIFI_AP_STA);
  WiFi.setSleep(false);

  const char *apPass = cfg.apPass.length() >= 8 ? cfg.apPass.c_str() : nullptr;
  WiFi.softAP(cfg.apSsid.c_str(), apPass);
  applyApNetwork();
  Serial.printf("[AP] Hotspot \"%s\" di %s\n", cfg.apSsid.c_str(), WiFi.softAPIP().toString().c_str());

  if (cfg.staSsid.length()) {
    WiFi.setAutoReconnect(true);
    WiFi.begin(cfg.staSsid.c_str(), cfg.staPass.c_str());
    Serial.printf("[STA] Menghubungkan ke \"%s\"...\n", cfg.staSsid.c_str());
  } else {
    Serial.println("[STA] Belum ada WiFi sumber, atur lewat panel web");
  }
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
  } else if (!cfg.staSsid.length()) {
    on = (t / 1000) % 2;
  } else if (WiFi.status() != WL_CONNECTED || !naptOn) {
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
const char PAGE[] PROGMEM = R"HTML(<!DOCTYPE html><html lang="id"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1"><title>ESP32 Repeater</title><style>
body{font-family:system-ui,sans-serif;margin:0;background:#0f172a;color:#e2e8f0}
main{max-width:520px;margin:auto;padding:16px}h1{font-size:1.3em}h2{font-size:1.05em;margin:0 0 10px}
.card{background:#1e293b;border-radius:10px;padding:14px;margin-bottom:14px}
table{width:100%;border-collapse:collapse}td{padding:4px 0;font-size:.92em;vertical-align:top}
td:first-child{color:#94a3b8;width:42%}
label{display:block;font-size:.85em;color:#94a3b8;margin-top:10px}
input{width:100%;box-sizing:border-box;padding:9px;border-radius:6px;border:1px solid #334155;background:#0f172a;color:#e2e8f0;font-size:1em}
button{margin-top:12px;padding:10px 14px;border:0;border-radius:6px;background:#2563eb;color:#fff;font-size:1em}
button.sec{background:#475569}button.dng{background:#b91c1c}button:disabled{opacity:.6}
.ok{color:#4ade80}.bad{color:#f87171}small{color:#94a3b8}
.net{padding:7px 0;cursor:pointer;border-bottom:1px solid #334155}
</style></head><body><main>
<h1>ESP32 WiFi Repeater</h1>
<div class="card"><h2>Status</h2><table id="st"><tr><td>Memuat...</td></tr></table></div>
<div class="card"><form method="post" action="/save">
<h2>WiFi sumber (yang diperkuat)</h2>
<label>SSID</label><input name="sta_ssid" id="sta_ssid" value="%STA_SSID%" maxlength="32" autocomplete="off">
<button type="button" class="sec" id="sb" onclick="scan()">Pindai jaringan</button><div id="sl"></div>
<label>Password <small>(kosongkan = tetap, kalau SSID tidak diganti)</small></label>
<input name="sta_pass" type="password" maxlength="64" autocomplete="new-password">
<h2 style="margin-top:20px">Hotspot repeater</h2>
<label>Nama hotspot</label><input name="ap_ssid" value="%AP_SSID%" maxlength="32" required>
<label>Password hotspot <small>(min. 8 karakter, kosongkan = tetap)</small></label>
<input name="ap_pass" type="password" maxlength="63" autocomplete="new-password">
<label>IP hotspot / gateway <small>(mis. 192.168.100.100, subnet /24)</small></label>
<input name="ap_ip" value="%AP_IP%" maxlength="15" inputmode="decimal" required>
<h2 style="margin-top:20px">Panel admin</h2>
<label>Password admin baru <small>(user: admin, min. 6 karakter, kosongkan = tetap)</small></label>
<input name="admin_pass" type="password" maxlength="63" autocomplete="new-password">
<button type="submit">Simpan &amp; restart</button></form></div>
<div class="card"><h2>Perangkat</h2>
<form method="post" action="/reboot" style="display:inline"><button class="sec">Restart</button></form>
<form method="post" action="/reset" style="display:inline" onsubmit="return confirm('Hapus semua pengaturan dan kembali ke bawaan?')"><button class="dng">Reset pabrik</button></form>
</div></main><script>
function e(s){return String(s).replace(/[&<>"']/g,c=>({'&':'&amp;','<':'&lt;','>':'&gt;','"':'&quot;',"'":'&#39;'}[c]))}
function bars(r){return r>-55?'sangat kuat':r>-67?'kuat':r>-78?'sedang':'lemah'}
function fmt(s){const d=Math.floor(s/86400),h=Math.floor(s%86400/3600),m=Math.floor(s%3600/60);return (d?d+' hari ':'')+h+' jam '+m+' mnt'}
async function st(){try{const j=await(await fetch('/status')).json();
const r=[['WiFi sumber',j.sta?'<span class=ok>Terhubung</span> ke '+e(j.sta_ssid):'<span class=bad>Belum terhubung</span>'+(j.sta_ssid?' ('+e(j.sta_ssid)+')':' (belum diatur)')]];
if(j.sta)r.push(['Sinyal',j.rssi+' dBm ('+bars(j.rssi)+')'],['IP di jaringan sumber',j.sta_ip],['Gateway / DNS',j.gw+' / '+j.dns],['Kanal',j.ch]);
r.push(['Hotspot',e(j.ap_ssid)+' ('+j.ap_ip+')'],['Klien terhubung',j.clients],['Internet (NAT)',j.napt&&j.sta?'<span class=ok>Jalan</span>':'<span class=bad>Belum jalan</span>'],['Uptime',fmt(j.up)],['RAM bebas',Math.round(j.heap/1024)+' KB']);
document.getElementById('st').innerHTML=r.map(x=>'<tr><td>'+x[0]+'</td><td>'+x[1]+'</td></tr>').join('')}catch(x){}}
async function scan(){const b=document.getElementById('sb');b.disabled=true;b.textContent='Memindai...';
try{const l=await(await fetch('/scan')).json();
document.getElementById('sl').innerHTML=l.length?l.map(n=>'<div class=net data-s="'+e(n.s)+'" onclick="pick(this)">'+e(n.s)+' <small>'+n.r+' dBm, ch '+n.c+(n.o?', terbuka':', terkunci')+'</small></div>').join(''):'<small>Tidak ada jaringan</small>'}
catch(x){alert('Gagal memindai')}b.disabled=false;b.textContent='Pindai jaringan'}
function pick(el){document.getElementById('sta_ssid').value=el.dataset.s;document.querySelector('[name=sta_pass]').focus()}
st();setInterval(st,5000);
</script></body></html>)HTML";

bool checkAuth() {
  if (!server.authenticate("admin", cfg.adminPass.c_str())) {
    server.requestAuthentication(BASIC_AUTH, "ESP32 Repeater", "Login dibutuhkan");
    return false;
  }
  return true;
}

void sendMsg(const String &title, const String &text, int redirectSec) {
  String h = "<!DOCTYPE html><html lang=id><head><meta charset=utf-8>"
             "<meta name=viewport content='width=device-width,initial-scale=1'>";
  if (redirectSec > 0) h += "<meta http-equiv=refresh content='" + String(redirectSec) + ";url=/'>";
  h += "<style>body{font-family:system-ui,sans-serif;background:#0f172a;color:#e2e8f0;padding:24px;max-width:520px;margin:auto}"
       "a{color:#60a5fa}</style></head><body><h2>" + title + "</h2><p>" + text + "</p><p><a href='/'>Kembali</a></p></body></html>";
  server.send(200, "text/html; charset=utf-8", h);
}

void handleRoot() {
  if (!checkAuth()) return;
  String p = FPSTR(PAGE);
  p.replace("%STA_SSID%", htmlEsc(cfg.staSsid));
  p.replace("%AP_SSID%", htmlEsc(cfg.apSsid));
  p.replace("%AP_IP%", apIp().toString());
  server.send(200, "text/html; charset=utf-8", p);
}

void handleStatus() {
  if (!checkAuth()) return;
  bool sta = WiFi.status() == WL_CONNECTED;
  String j = "{";
  j += "\"sta\":" + String(sta ? "true" : "false");
  j += ",\"sta_ssid\":\"" + jsonEsc(cfg.staSsid) + "\"";
  j += ",\"rssi\":" + String(sta ? WiFi.RSSI() : 0);
  j += ",\"sta_ip\":\"" + WiFi.localIP().toString() + "\"";
  j += ",\"gw\":\"" + WiFi.gatewayIP().toString() + "\"";
  j += ",\"dns\":\"" + WiFi.dnsIP(0).toString() + "\"";
  j += ",\"ch\":" + String(WiFi.channel());
  j += ",\"ap_ssid\":\"" + jsonEsc(cfg.apSsid) + "\"";
  j += ",\"ap_ip\":\"" + WiFi.softAPIP().toString() + "\"";
  j += ",\"clients\":" + String(WiFi.softAPgetStationNum());
  j += ",\"napt\":" + String(naptOn ? "true" : "false");
  j += ",\"up\":" + String(millis() / 1000);
  j += ",\"heap\":" + String(ESP.getFreeHeap());
  j += "}";
  server.send(200, "application/json", j);
}

void handleScan() {
  if (!checkAuth()) return;
  int n = WiFi.scanNetworks(false, false);
  String j = "[";
  bool first = true;
  for (int i = 0; i < n; i++) {
    String s = WiFi.SSID(i);
    if (!s.length()) continue;
    bool dup = false;  // hasil scan sudah urut RSSI terkuat, ambil yang pertama saja
    for (int k = 0; k < i; k++) if (WiFi.SSID(k) == s) { dup = true; break; }
    if (dup) continue;
    if (!first) j += ",";
    first = false;
    j += "{\"s\":\"" + jsonEsc(s) + "\",\"r\":" + String(WiFi.RSSI(i)) + ",\"c\":" + String(WiFi.channel(i)) +
         ",\"o\":" + String(WiFi.encryptionType(i) == WIFI_AUTH_OPEN ? "true" : "false") + "}";
  }
  j += "]";
  WiFi.scanDelete();
  server.send(200, "application/json", j);
}

void handleSave() {
  if (!checkAuth()) return;
  String staSsid = server.arg("sta_ssid");
  String staPass = server.arg("sta_pass");
  String apSsid = server.arg("ap_ssid");
  String apPass = server.arg("ap_pass");
  String adminPass = server.arg("admin_pass");
  String apIpS = server.arg("ap_ip");
  apIpS.trim();
  staSsid.trim();
  apSsid.trim();

  if (!apSsid.length() || apSsid.length() > 32) return sendMsg("Gagal", "Nama hotspot harus 1-32 karakter.", 0);
  if (apPass.length() && (apPass.length() < 8 || apPass.length() > 63))
    return sendMsg("Gagal", "Password hotspot harus 8-63 karakter.", 0);
  if (adminPass.length() && adminPass.length() < 6) return sendMsg("Gagal", "Password admin minimal 6 karakter.", 0);
  if (staPass.length() && staPass.length() < 8) return sendMsg("Gagal", "Password WiFi sumber minimal 8 karakter.", 0);
  IPAddress newAp = apIp();
  if (apIpS.length()) {
    if (!newAp.fromString(apIpS) || !isPrivateIp(newAp) || newAp[3] == 0 || newAp[3] == 255)
      return sendMsg("Gagal",
                     "IP hotspot tidak valid. Pakai IP privat (10.x.x.x, 172.16-31.x.x, atau 192.168.x.x) "
                     "dengan angka terakhir 1-254.",
                     0);
  }

  if (staSsid != cfg.staSsid) cfg.staPass = staPass;  // SSID baru: password kosong = jaringan terbuka
  else if (staPass.length()) cfg.staPass = staPass;
  cfg.staSsid = staSsid;
  cfg.apSsid = apSsid;
  if (apPass.length()) cfg.apPass = apPass;
  if (adminPass.length()) cfg.adminPass = adminPass;
  cfg.apIpU = (uint32_t)newAp;
  saveConfig();

  sendMsg("Tersimpan", "ESP32 akan restart. Sambungkan lagi ke hotspot <b>" + htmlEsc(cfg.apSsid) +
                           "</b>, lalu buka <b>" + panelUrl() + "</b>.", 15);
  restartAt = millis() + 1500;
}

void handleReboot() {
  if (!checkAuth()) return;
  sendMsg("Restart", "ESP32 sedang restart...", 15);
  restartAt = millis() + 1500;
}

void handleReset() {
  if (!checkAuth()) return;
  sendMsg("Reset pabrik", "Pengaturan dihapus. Hotspot kembali ke <b>" + String(DEF_AP_SSID) + "</b> / " + DEF_AP_PASS +
                              ", login admin / " + DEF_ADMIN_PASS + ".", 0);
  prefs.begin("rep", false);
  prefs.clear();
  prefs.end();
  restartAt = millis() + 1500;
}

void startWeb() {
  server.on("/", HTTP_GET, handleRoot);
  server.on("/status", HTTP_GET, handleStatus);
  server.on("/scan", HTTP_GET, handleScan);
  server.on("/save", HTTP_POST, handleSave);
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
  Serial.println("\n=== ESP32 WiFi Repeater ===");
  pinMode(RESET_PIN, INPUT_PULLUP);
  pinMode(LED_PIN, OUTPUT);
  digitalWrite(LED_PIN, LED_ON);
  loadConfig();
  startWiFi();
  startWeb();
  Serial.printf("[WEB] Panel: %s  (user admin)\n", panelUrl().c_str());
}

void loop() {
  server.handleClient();
  ensureNapt();

  if (gotIp) {
    gotIp = false;
    Serial.printf("[STA] Terhubung, IP %s, kanal %d, RSSI %d\n", WiFi.localIP().toString().c_str(), WiFi.channel(),
                  WiFi.RSSI());
    if (!fixSubnetConflict()) applyApNetwork();
  }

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
