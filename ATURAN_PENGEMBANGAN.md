# Aturan Pengembangan ESP32 WiFi Repeater

Dokumen ini berisi aturan yang sudah disepakati pemilik proyek. Siapa pun yang membuat atau mengubah
file di proyek ini (manusia maupun AI) wajib mengikutinya. Kalau ada aturan yang ingin diubah,
ubah dulu dokumen ini dan commit, baru kerjakan.

Terakhir diperbarui: 12 Desember 2026 (firmware v2.0.0).

## 1. Repositori dan alur kerja

- Proyek dikerjakan **lokal di Raspberry Pi 5** (`~/esp32_repeater`) dengan **git lokal** saja.
  Baru dihubungkan ke GitHub setelah pemilik menyatakan pekerjaan selesai.
- Setiap perubahan di-commit dengan pesan berbahasa Indonesia yang menjelaskan apa yang berubah.
- Jangan commit hasil build (`.pio/`), password, atau file rahasia.
- Bahasa: komentar kode, pesan panel, pesan serial, dan dokumentasi memakai **Bahasa Indonesia**.

## 2. Cara menyerahkan perubahan

- Perubahan kode diserahkan sebagai **isi file lengkap** yang siap timpa, bukan potongan.
- Konten panjang (kode, catatan) diberikan sebagai **file yang bisa diunduh**.
- Firmware harus **lolos build** di Pi untuk env `esp32` sebelum diserahkan
  (`~/.platformio/penv/bin/pio run -e esp32`). Kalau menyentuh kode khusus chip, build juga `esp32s3` dan `esp32c3`.

## 3. Versi firmware

- Versi dibuat otomatis oleh `scripts/versioning.py`: `FW_VERSION = <BASE_VERSION>+<hash git>` dan
  `FW_BUILD = tanggal build`. Akhiran `-dirty` berarti ada perubahan yang belum di-commit.
- Naikkan `BASE_VERSION` (format semver MAYOR.MINOR.PATCH) setiap rilis:
  PATCH untuk perbaikan, MINOR untuk fitur baru, MAYOR untuk perubahan yang tidak kompatibel
  (misalnya kunci NVS diganti atau tabel partisi berubah).
- Versi tampil di panel dan di `/status` (`fw`, `build`). Skrip OTA melewati unit yang versinya sudah sama.
- Firmware untuk dipasang ke unit harus dibuild dari kondisi yang **sudah di-commit** (tanpa `-dirty`).

## 4. Aturan OTA (tidak boleh dihapus atau dilemahkan)

- Tabel partisi tetap punya **dua slot aplikasi** (`min_spiffs.csv` atau yang setara).
- **Rollback otomatis** wajib ada: firmware baru harus terbukti sehat (hotspot jalan, loop berjalan,
  panel menjawab) dalam 3 menit; kalau gagal 3 kali boot, unit kembali ke firmware sebelumnya.
- File yang diunggah **dicek sebelum ditulis**: magic byte 0xE9, **ID chip** harus sama dengan chip unit,
  dan **ukuran** tidak boleh melebihi slot OTA.
- Unggah OTA wajib lolos **Basic Auth + token CSRF** (header `X-CSRF-Token`) dan tunduk pada opsi
  "panel hanya dari sisi hotspot".
- **Cara update utama: tarik (pull) dari server di Pi.** Pi tetap tersambung ke hotspot HP "Ap" dan
  **tidak boleh** pindah ke hotspot ESP32 (pemilik bisa kehilangan akses ke Pi). Pi menjalankan
  `tools/ota_server.py` (layanan user `esp32-ota.service`, port 8070) yang menyajikan
  `<env>/manifest.txt` + `<env>/firmware.bin` dan mengumumkan mDNS `_esp32ota._tcp`.
  ESP32 menyambung keluar ke Pi, jadi unit di belakang NAT rantai juga bisa update.
- **Alamat server dicari otomatis**, tanpa IP tetap: unit yang langsung tersambung ke "Ap" memakai mDNS
  (layanan `_esp32ota._tcp`, lalu `raspberrypi.local:8070`); unit di belakangnya bertanya ke unit di atas
  lewat `GET /updsrv` (tanpa login, hanya dari sisi hotspot, isinya hanya URL server). Kolom URL manual di panel
  tetap ada sebagai cadangan. Jangan memasang IP statis di Pi: subnet hotspot Android bisa berubah.
- Firmware dari server diverifikasi: ID chip di manifest dan di header image, ukuran slot, dan **SHA256**.
  Versi yang pernah di-rollback tidak dipasang ulang oleh cek otomatis.
- Halaman unggah manual di panel tetap dipertahankan (untuk update dari HP).
- Unit dengan firmware lama (v1, tanpa OTA) harus di-flash **sekali lewat USB** dulu
  (`pio run -e esp32 -t upload`). Setelah itu update lewat jaringan.
- Kalau unit pernah di-update lewat OTA lalu ingin di-flash lewat USB, gunakan flash penuh
  (`pio run -e <env> -t upload`) atau `update_app.sh` versi baru yang juga menulis `boot_app0.bin`,
  supaya unit boot dari slot pertama.

## 5. Uji sebelum menyebar

- Firmware baru **diuji dulu di satu unit** (sebaiknya unit paling dekat dengan Pi atau unit cadangan),
  dibiarkan berjalan minimal 10 menit dan dicek: internet lewat hotspot jalan, panel bisa dibuka,
  status `ota` = `ok`. Baru setelah itu dipasang ke kelima unit.
- Alur rilis: commit -> `bash tools/ota_publish.sh esp32` -> di panel SATU unit tekan "Pasang dari server" ->
  tunggu status `ota` = `ok` dan uji 10 menit -> baru unit lain (manual dari panel masing-masing, atau aktifkan
  cek otomatis berkala).
- Cek otomatis berkala bawaannya **mati** (0 jam). Kalau diaktifkan, ingat semua unit bisa update tanpa
  ditunggui; hanya terbitkan firmware yang sudah lolos uji di satu unit.

## 6. Keamanan panel

- Semua rute panel memakai **Basic Auth** (user `admin`).
- Semua POST wajib membawa **token CSRF** (field `csrf` di form, atau header `X-CSRF-Token`).
  Token diacak setiap boot.
- Password admin bawaan (`admin12345`) **wajib diganti** saat login pertama; rute lain ditolak sampai diganti.
  Password admin minimal 8 karakter.
- Opsi **"panel hanya dari sisi hotspot"** (bawaan mati) menolak akses dari jaringan sumber. Unit di rantai
  tetap bisa diatur dari hotspot unit di belakangnya, karena permintaan itu datang dari subnet hotspot.
- Rute `/chain` (deteksi loop) tidak memakai login tapi hanya menjawab permintaan dari subnet hotspot.

## 7. Jaringan dan perilaku yang harus dipertahankan

- Maksimal klien hotspot bisa diatur 1–10 (bawaan 8).
- Sampai 3 WiFi sumber berurutan prioritas, dengan pencegahan loop berdasarkan rantai ID unit.
- Pemindaian WiFi harus **async**; jangan ada operasi yang memblokir `loop()` lebih dari ~2 detik.
- Hotspot hanya dikonfigurasi ulang kalau DNS sumber berubah (klien tidak boleh putus setiap reconnect).
- Hostname unik: `repeater-xxxxxx` (dari MAC) atau nama unit dari panel; mDNS `http://<nama>.local`.
  mDNS hanya bekerja dalam satu segmen jaringan (tidak menembus NAT rantai); akses lewat IP tetap tersedia.
- **Watchdog**: `loop()` macet lebih dari 60 detik membuat unit restart. Watchdog internet (cek TCP ke
  1.1.1.1 / 8.8.8.8) memulihkan bertahap: sambung ulang sumber, pindah ke sumber cadangan, lalu restart
  dengan jeda berlipat (x2, x4, x8). Semua waktu bisa diatur di panel dan disimpan di NVS.
  Internet putus **tidak boleh** dihitung sebagai kegagalan kesehatan firmware untuk rollback OTA.
- **Status** di panel dan `/status` harus tetap memuat: daftar klien (MAC, IP, sinyal), status internet
  dan tindakan watchdog terakhir, RAM bebas dan terendah, suhu chip (di ESP32 klasik ditandai perkiraan),
  daya pancar, versi/tanggal build/slot firmware, dan status rollback.
- **Panel realtime** (sejak v2.1.0): setiap bagian panel berupa lipatan (tertutup bawaan) dan data hanya
  diambil untuk bagian yang terbuka. Grafik (`GET /live`), log (`GET /log`, salinan semua pesan Serial lewat
  objek `Log`, buffer 4 KB), dan tugas (`GET/POST /task`). Pesan firmware baru wajib ditulis lewat `Log.printf`,
  bukan `Serial.printf`, supaya tampil di log web.
- **Tugas** dijalankan di task FreeRTOS terpisah (satu tugas pada satu waktu), wajib melaporkan progres,
  memeriksa `jobCancel`, dan mengecek RAM sebelum mengalokasikan memori besar. Tugas baru cukup ditambah ke
  daftar `JOBS`. Benchmark matriks adalah dasar demo matriks terdistribusi (Pi master, ESP32 pekerja).
- Kunci NVS yang sudah ada tidak boleh diganti nama tanpa kode migrasi (pengaturan unit tidak boleh hilang
  saat update).

## 8. Perkakas di Pi

- Sumber skrip ada di folder `tools/` di repo ini (ikut git). Salinan yang dijalankan ada di `~/esp32-tools/`.
  Kalau skrip diubah, ubah yang di `tools/`, commit, lalu salin ke `~/esp32-tools/`.
- `~/esp32-tools/update_app.sh`: flash aplikasi lewat USB (pengaturan aman).
- `tools/ota_publish.sh [env...]`: build lalu terbitkan firmware ke `~/esp32-ota` (menolak build `-dirty`
  kecuali `-f`).
- `tools/ota_server.py` + `tools/esp32-ota.service`: server update (layanan user, tanpa sudo).
  Pasang: salin service ke `~/.config/systemd/user/`, lalu `systemctl --user enable --now esp32-ota.service`.
- `~/esp32-tools/ota_update.sh`: dorong (push) firmware ke unit yang bisa dijangkau langsung dari Pi
  (biasanya hanya unit 1 lewat IP-nya di jaringan "Ap"). Cadangan saja; cara utama adalah pull.
- **Dibatalkan:** `~/Claude/skrip/esp32_wifi_pi5.sh` (profil WiFi ESP32 di Pi). Pi tidak boleh pindah dari "Ap".
- Skrip yang butuh `sudo` hanya dijalankan setelah pemilik setuju.
