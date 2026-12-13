# ESP32 WiFi Repeater

Firmware buatan sendiri untuk ESP32 (DevKit/WROOM) yang menjadikan ESP32 sebagai **repeater WiFi dengan NAT**:
ESP32 tersambung ke WiFi sumber, memancarkan hotspot sendiri, lalu meneruskan internet lewat NAPT.
Bisa dirantai (unit 1 → unit 2 → …) dan diupdate lewat jaringan dari server di Raspberry Pi.

## Fitur

- **Mode AP+STA dengan NAPT**, hingga 10 klien per unit, subnet hotspot otomatis bergeser kalau bentrok dengan sumber.
- **3 WiFi sumber berurutan** dengan pindah otomatis, pencegahan loop rantai, dan watchdog internet bertahap
  (sambung ulang → pindah sumber → restart dengan jeda berlipat).
- **Panel web** (Basic Auth + token CSRF, paksa ganti password bawaan), tampilan HP dengan 5 tab bawah:
  - 🏠 Dashboard: jam digital 7 segmen, tanggal, sinyal, status koneksi, jumlah klien, penanda tugas aktif
  - 📊 Pantau: status jaringan, daftar klien, grafik realtime
  - 🧮 Alat: log realtime berwarna, tugas (simulasi mining edukasi, latensi, tes kecepatan), riwayat hasil
  - ⚙️ Pengaturan: WiFi sumber, hotspot, watchdog, server update, keamanan, tampilan (tema terang/gelap)
  - 🛠️ Sistem: informasi unit, update dari server, unggah firmware manual, restart/reset
- **OTA aman**: cek chip/ukuran/SHA-256, auto-rollback kalau firmware baru tidak sehat dalam 3 kali boot,
  versi otomatis `BASE_VERSION+hash git`.
- **Pull OTA dari Pi**: unit menemukan server update lewat mDNS (`_esp32ota._tcp`), unit di belakang rantai
  menanyakan ke unit di depannya; URL manual sebagai cadangan.
- Hostname unik + mDNS (`repeater-xxxxxx.local`), jam NTP (WITA, format 12 jam), log lewat web tanpa kabel.

## Struktur

| Path | Isi |
|---|---|
| `src/main.cpp` | Seluruh firmware (satu file) |
| `platformio.ini` | Env `esp32`, `esp32s3`, `esp32c3` (pioarduino, Arduino core 3.x) |
| `scripts/versioning.py` | Versi firmware otomatis dari `BASE_VERSION` + hash git |
| `tools/ota_server.py` | Server update + penerima hasil tugas (port 8070, diumumkan lewat avahi) |
| `tools/esp32-ota.service` | systemd user service untuk server update |
| `tools/ota_publish.sh` | Build lalu terbitkan firmware ke server update |
| `tools/update_app.sh`, `tools/ota_update.sh` | Flash lewat USB / unggah OTA manual |
| `ATURAN_PENGEMBANGAN.md` | Aturan pengembangan proyek ini |

## Build dan flash

```bash
pio run -e esp32                 # build
pio run -e esp32 -t upload       # flash pertama lewat USB
bash tools/ota_publish.sh esp32  # terbitkan ke server update di Pi
```

Setelah firmware pertama terpasang lewat USB, update berikutnya cukup dari panel:
**Sistem → Update dari server (Pi) → Pasang dari server**. Uji dulu di satu unit sebelum semua unit.

## Bawaan

Hotspot `ESP32_Repeater` / `12345678`, panel `http://10.10.10.1` user `admin` / `admin12345`
(wajib diganti saat login pertama). Reset pabrik: tahan tombol BOOT 5 detik.
