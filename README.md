# ESP32 WiFi Repeater

Firmware buatan sendiri untuk ESP32 (DevKit/WROOM) yang menjadikan ESP32 sebagai **repeater WiFi dengan NAT**.
ESP32 tersambung ke WiFi sumber, memancarkan hotspot sendiri, lalu meneruskan internet lewat NAPT.
Unit bisa dirantai (unit 1 → unit 2 → …) dan diupdate lewat jaringan dari server update di Raspberry Pi.

## Tampilan panel

Panel dibuka dari browser HP (tanpa aplikasi). Contoh tampilan firmware v2.6.0 dan halaman server Pi:

<table>
<tr>
<td align="center"><img src="docs/screenshots/1_dashboard_gelap.jpg" width="200"><br>🏠 Dashboard (tugas berjalan)</td>
<td align="center"><img src="docs/screenshots/2_dashboard_terang.jpg" width="200"><br>🏠 Dashboard, tema terang</td>
<td align="center"><img src="docs/screenshots/3_pantau.jpg" width="200"><br>📊 Pantau: status jaringan</td>
<td align="center"><img src="docs/screenshots/4_alat_mining.jpg" width="200"><br>🧮 Alat: log realtime + mining demo</td>
</tr>
<tr>
<td align="center"><img src="docs/screenshots/5_riwayat.jpg" width="200"><br>📋 Riwayat hasil tugas</td>
<td align="center"><img src="docs/screenshots/6_pengaturan.jpg" width="200"><br>⚙️ Pengaturan: 3 WiFi sumber</td>
<td align="center"><img src="docs/screenshots/7_sistem.jpg" width="200"><br>🛠️ Sistem: informasi unit</td>
<td align="center"><img src="docs/screenshots/8_konfirmasi.jpg" width="200"><br>🔄 Update dari server Pi</td>
</tr>
<tr>
<td align="center"><img src="docs/screenshots/9_dompet.jpg" width="200"><br>👛 Dompet koin di panel</td>
<td align="center"><img src="docs/screenshots/10_pi_mining.jpg" width="200"><br>⛏️ Pi: mining bersama + papan skor</td>
<td align="center"><img src="docs/screenshots/11_pi_rantai.jpg" width="200"><br>⛓️ Pi: blockchain mini</td>
<td align="center"><img src="docs/screenshots/12_pi_uji_palsu.jpg" width="200"><br>🧪 Pi: simulasi pemalsuan blok</td>
</tr>
<tr>
<td align="center"><img src="docs/screenshots/14_pi_dompet_utama.jpg" width="200"><br>👛 Pi: dompet utama (daftar/masuk)</td>
<td align="center"><img src="docs/screenshots/13_pi_dompet.jpg" width="200"><br>💰 Pi: saldo semua dompet + transfer ditolak</td>
</tr>
</table>

## Fitur

- **Mode AP+STA dengan NAPT**: hingga 10 klien per unit. Subnet hotspot otomatis bergeser kalau bentrok dengan sumber.
- **3 WiFi sumber berurutan** dengan pindah otomatis dan pencegahan loop rantai.
- **Watchdog internet bertahap**: sambung ulang, lalu pindah sumber, lalu restart dengan jeda berlipat.
- **Panel web** dengan Basic Auth dan token CSRF. Password bawaan wajib diganti saat login pertama. Tampilan HP punya 5 tab bawah:
  - 🏠 **Dashboard**: jam digital 7 segmen, tanggal, sinyal, status koneksi, jumlah klien, dan penanda tugas aktif.
  - 📊 **Pantau**: status jaringan, daftar klien, dan grafik realtime.
  - 🧮 **Alat**: log realtime berwarna, tugas (mining demo — latihan, hasil tidak masuk dompet; mining bersama; latensi; tes kecepatan), dan riwayat hasil.
  - ⚙️ **Pengaturan**: WiFi sumber, hotspot, watchdog, server update, keamanan, dan tema terang/gelap.
  - 🛠️ **Sistem**: informasi unit, update dari server, unggah firmware manual, restart, dan reset pabrik.
- **OTA aman**:
  - Firmware dicek chip, ukuran, dan SHA-256-nya sebelum dipasang.
  - Auto-rollback kalau firmware baru tidak sehat dalam 3 kali boot.
  - Versi dibuat otomatis dengan format `BASE_VERSION+hash git`.
- **Pull OTA dari Pi**: unit menemukan server update lewat mDNS (`_esp32ota._tcp`). Unit di belakang rantai menanyakan alamatnya ke unit di depannya.
- **Mining bersama + blockchain mini + dompet koin** (edukasi, tidak tersambung ke Bitcoin, koin tidak bernilai uang):
  - Semua unit menambang rantai yang sama, dikoordinasi Pi. Identitas penemu ada di dalam blok, dan ada papan skor.
  - Kalau Pi mati, unit menambang sendiri dan mengirim blok offline saat Pi aktif lagi.
  - **Dompet utama** pemilik di Pi (terenkripsi sandi, cadangan wajib, bisa dipulihkan). Hadiah 50 koin per blok masuk ke sana, jadi koin aman walau node rusak.
  - **Hadiah dibagi sesuai kerja** (v2.7): unit mengirim share yang diperiksa Pi, 50 koin per blok dibagi ke semua unit sesuai share. **Kesulitan otomatis** menjaga satu blok kira-kira tiap 2 menit. Pemilik bisa mulai rantai baru (rantai lama diarsipkan).
  - Dompet ECDSA secp256k1 per unit untuk identitas dan tanda tangan, serta transfer bertanda tangan.
  - Pi menolak transfer ganda, saldo kurang, dan tanda tangan palsu.
  - Mode khusus mining (hotspot mati) dan ikut mining otomatis setelah restart.
  - Penjelasan lengkap ada di [docs/MINING_BLOCKCHAIN_DOMPET.md](docs/MINING_BLOCKCHAIN_DOMPET.md).
- **Lainnya**:
  - Hostname unik dengan mDNS, misalnya `repeater-xxxxxx.local`.
  - Jam NTP zona WITA dengan format 12 jam.
  - Log bisa dilihat lewat web tanpa kabel.
  - Hasil tugas bisa dikirim ke Pi.

## Isi repo

| Path | Isi |
|---|---|
| `src/main.cpp` | Seluruh firmware (satu file) |
| `platformio.ini` | Env `esp32`, `esp32s3`, `esp32c3` (pioarduino, Arduino core 3.x, partisi `min_spiffs.csv` dengan dua slot OTA) |
| `scripts/versioning.py` | Versi firmware otomatis: `BASE_VERSION` + hash git (+ `-dirty` kalau belum di-commit) |
| `tools/setup_pi.sh` | Menyiapkan Pi sekali jalan: cek paket, PlatformIO, esptool, skrip flash, dan server update |
| `tools/ota_server.py` | Server update. HTTP port 8070 menyajikan `~/esp32-ota`, diumumkan lewat avahi (mDNS). Juga menerima hasil tugas di `/results` |
| `tools/esp32-ota.service` | systemd **user** service untuk `ota_server.py` |
| `tools/ota_publish.sh` | Build lalu terbitkan firmware ke `~/esp32-ota/<env>/` (firmware.bin + manifest.txt), lalu memanggil `fw_archive.sh` |
| `tools/fw_archive.sh` | Simpan firmware ke `~/esp32-fw-archive` dan ke branch GitHub `firmware`, hanya 3 versi terbaru |
| `tools/update_app.sh` | Flash lewat USB tanpa menghapus pengaturan (aplikasi + otadata), coba ulang 3x |
| `tools/ota_update.sh` | Dorong firmware langsung ke unit lewat jaringan (cadangan kalau pull OTA tidak bisa) |
| `tools/pool_chain.py` | Mining bersama + blockchain mini (dipakai `ota_server.py`): `/pool`, `/pool/node`, `/chain`, unduhan |
| `tools/wallet.py` | Dompet koin: alamat, cek tanda tangan transfer, saldo dari rantai (`/wallet`, `/tx`) |
| `tools/pi_wallet.py` | Dompet utama di Pi: kunci terenkripsi (scrypt + AES-GCM), sesi, tanda tangan transfer |
| `tools/dompet_web.py` | Halaman `/dompet`: buat, masuk, kirim, cadangan, pulihkan, unduh cadangan data Pi |
| `tools/uji_dompet.py` | Uji celah dompet: 7 transfer nakal yang harus ditolak server |
| `tools/screenshots.py` | Membuat tangkapan layar panel tanpa ESP32 (data contoh + Chromium headless) ke `docs/screenshots/` |
| `ATURAN_PENGEMBANGAN.md` | Aturan pengembangan proyek ini (wajib dibaca sebelum mengubah kode) |
| `CHANGELOG.md` | Riwayat versi v2.0 sampai sekarang |
| `docs/CARA_KERJA_FIRMWARE_V2.md` | Cara kerja firmware: sumber cadangan, loop, OTA, rollback, watchdog, keamanan |
| `docs/MINING_BLOCKCHAIN_DOMPET.md` | Cara kerja mining bersama, blok, blok offline, tanda tangan, dompet, halaman Pi |
| `docs/JARINGAN.md` | Contoh susunan jaringan berantai, alamat panel, posisi Pi dan server update |

Folder di luar repo yang dibuat oleh setup:

| Folder | Isi |
|---|---|
| `~/esp32-ota/<env>/` | Firmware terbaru yang ditawarkan ke ESP32 (`firmware.bin`, `manifest.txt`) |
| `~/esp32-results/results.csv` | Hasil tugas yang dikirim dari panel ("Kirim ke Pi") |
| `~/esp32-chain/` | Rantai blok (`chain.jsonl`), statistik dan node (`pool.json`), data menunggu blok, log transfer ditolak |
| `~/esp32-tools/` | Salinan skrip flash + venv esptool |
| `~/esp32-fw-archive/<versi>/<env>/` | Arsip firmware 3 versi terbaru (sama dengan isi branch GitHub `firmware`) |

---

## Langkah lengkap dari nol

Contoh di bawah memakai Raspberry Pi OS (Debian) dengan user biasa. Pi dan ESP32 unit pertama harus berada di jaringan WiFi yang sama.

### 1. Ambil kode

```bash
cd ~
git clone https://github.com/MiftahulKhoiri/Esp32_project.git esp32_repeater
cd ~/esp32_repeater
```

Nama folder `esp32_repeater` dipakai oleh skrip (`ota_publish.sh`, `update_app.sh`), jadi sebaiknya jangan diganti.

### 2. Siapkan Pi (sekali saja)

```bash
bash tools/setup_pi.sh
```

Skrip ini mengecek dan memasang semua kebutuhan, dan aman dijalankan berulang. Skrip tidak memakai `sudo`. Kalau ada yang kurang, skrip menampilkan perintah `[PERLU]`, biasanya:

```bash
sudo apt update && sudo apt install -y git python3 python3-venv python3-dbus avahi-daemon curl
sudo usermod -aG dialout $USER        # akses port USB ESP32, lalu logout/login
sudo loginctl enable-linger $USER     # server update tetap jalan walau tidak ada yang login
```

Jalankan perintah itu, lalu ulangi `bash tools/setup_pi.sh`. Skrip ini melakukan:

1. Memasang **PlatformIO** ke `~/.platformio` (installer resmi `get-platformio.py`).
2. Membuat venv **esptool** di `~/esp32-tools/.venv` dan menyalin `update_app.sh` serta `ota_update.sh` ke `~/esp32-tools/`.
3. Membuat `~/esp32-ota` dan `~/esp32-results`, memasang `esp32-ota.service` ke `~/.config/systemd/user/`, lalu menyalakannya.

Cek server update:

```bash
systemctl --user status esp32-ota          # harus "active (running)"
journalctl --user -u esp32-ota -f          # log server
avahi-browse -rt _esp32ota._tcp            # (opsional, paket avahi-utils) cek pengumuman mDNS
```

<details><summary>Memasang server update secara manual (tanpa setup_pi.sh)</summary>

```bash
mkdir -p ~/esp32-ota ~/esp32-results ~/.config/systemd/user
cp tools/esp32-ota.service ~/.config/systemd/user/
systemctl --user daemon-reload
systemctl --user enable --now esp32-ota.service
```

Service menjalankan `python3 ~/esp32_repeater/tools/ota_server.py`. Server ini butuh `python3-dbus` dan `avahi-daemon` untuk mDNS. Tanpa keduanya, HTTP tetap jalan dan ESP32 cukup diberi URL manual.

Variabel lingkungan opsional: `ESP32_OTA_DIR` (bawaan `~/esp32-ota`), `ESP32_OTA_PORT` (bawaan `8070`), `ESP32_RESULTS` (bawaan `~/esp32-results/results.csv`).
</details>

### 3. Build firmware

```bash
~/.platformio/penv/bin/pio run -e esp32
```

Build pertama mengunduh toolchain (beberapa ratus MB). Kalau Pi kekurangan daya (`vcgencmd get_throttled` bukan `0x0`), build lebih ringan dengan `nice -n 10 ~/.platformio/penv/bin/pio run -e esp32 -j 2`.

### 4. Flash pertama lewat USB

Colok ESP32 ke Pi dengan kabel USB data.

```bash
~/.platformio/penv/bin/pio run -e esp32 -t upload     # unit baru: flash penuh (bootloader + partisi + aplikasi)
bash ~/esp32-tools/update_app.sh esp32                # unit yang sudah punya pengaturan: aplikasi saja, pengaturan aman
~/.platformio/penv/bin/pio device monitor             # lihat log serial (115200)
```

Flash pertama **wajib lewat USB**, karena partisi OTA dan firmware ber-OTA belum ada di unit. Setelah itu semua update bisa lewat jaringan.

### 5. Atur unit dari HP

1. Sambungkan HP ke hotspot `ESP32_Repeater` (password `12345678`).
2. Buka `http://10.10.10.1` dan login dengan user `admin`, password `admin12345`. Panel langsung meminta password baru.
3. Di ⚙️ **Pengaturan**:
   - Isi WiFi sumber 1 (dan cadangan kalau ada).
   - Ganti nama dan password hotspot.
   - Tekan **Simpan & restart**.
4. Unit berikutnya dalam rantai memakai hotspot unit sebelumnya sebagai sumber.

### 6. Terbitkan versi baru (rilis)

1. Ubah kode, lalu naikkan `BASE_VERSION` di `scripts/versioning.py` (aturan versi ada di `ATURAN_PENGEMBANGAN.md`).
2. Commit perubahannya:

   ```bash
   git add -A && git commit -m "v2.x.y: ..."
   ```

3. Terbitkan ke server update:

   ```bash
   bash tools/ota_publish.sh esp32
   ```

`ota_publish.sh` melakukan tiga hal:

1. Mem-build firmware. Kode yang belum di-commit ditolak (`-f` hanya untuk uji).
2. Menyalin hasilnya ke `~/esp32-ota/esp32/` beserta `manifest.txt` (versi, ukuran, SHA-256, chip). Server update hanya menyimpan versi terbaru.
3. Menjalankan `tools/fw_archive.sh`: firmware disimpan ke `~/esp32-fw-archive` dan di-push ke branch GitHub **`firmware`**. Hanya 3 versi terbaru yang disimpan. Branch itu selalu ditimpa (force push), jadi file `.bin` lama tidak menumpuk di riwayat git. Matikan dengan `ESP32_NO_GITHUB=1`.

File firmware siap pakai bisa diunduh dari branch `firmware`: https://github.com/MiftahulKhoiri/Esp32_project/tree/firmware

- `firmware.bin`: untuk update lewat panel atau `update_app.sh`. Pengaturan tetap aman.
- `firmware.factory.bin`: untuk flash penuh unit baru lewat USB di alamat `0x0`. Pengaturan terhapus.

### 7. Update unit lewat jaringan (OTA)

Di panel unit, buka 🛠️ **Sistem → Update dari server (Pi)**:

- **Cek update**: membandingkan versi unit dengan versi di server.
- **Pasang dari server**: mengunduh, mengecek SHA-256 dan chip, memasang, lalu restart.

Kalau firmware baru gagal boot 3 kali, unit otomatis kembali ke firmware lama.

- **Alamat server dicari otomatis.** Unit yang tersambung ke jaringan yang sama dengan Pi memakai mDNS. Unit di belakang rantai bertanya ke unit di depannya.
- **Kalau pencarian gagal**, isi URL manual di ⚙️ **Pengaturan → Server update**, misalnya `http://192.168.x.x:8070`.
- **Update otomatis berkala** bisa diatur di kartu yang sama, dengan isian "Cek & pasang otomatis tiap (jam)".

**Aturan: uji dulu di satu unit**, baru update unit lainnya.

Cadangan tanpa server, yaitu dorong langsung dari Pi ke unit yang bisa dijangkau. Tulis unit terjauh lebih dulu:

```bash
bash ~/esp32-tools/ota_update.sh -b -p PASSWORD_ADMIN 10.10.11.1 10.10.10.1
```

Unggah manual juga bisa dari panel: **Sistem → Unggah firmware manual** (`.pio/build/esp32/firmware.bin`).

### 8. Hasil tugas di Pi

Di tab 🧮 **Alat → Riwayat tugas**, tombol **Kirim ke Pi** mengirim hasil ke server update. Hasilnya bisa dilihat di:

- `http://<ip-pi>:8070/results`: tabel di browser.
- `http://<ip-pi>:8070/results.csv`: unduh CSV.
- File `~/esp32-results/results.csv` di Pi.

### 8b. Mining bersama dan dompet koin

1. Di panel tiap unit, buka 🧮 **Alat → Tugas** lalu jalankan **Mining bersama (Pi)**. Kalau ingin unit ikut lagi
   sendiri setelah restart, centang **Ikut mining bersama otomatis** di kartu ⛓️ **Hasil mining di Pi**.
2. Pantau di `http://<ip-pi>:8070/pool`. Ubah target nol di halaman itu, lalu kelola node di `/pool/node`.
3. Lihat rantai dan cek keasliannya di `/chain`. Saldo dan transfer ada di `/wallet`.
4. Buat **Dompet utama** di `http://<ip-pi>:8070/dompet`, lalu simpan kunci pemulihan atau file cadangannya. Hadiah mining semua node otomatis masuk ke sana.
5. Kirim koin dari dompet utama atau dari kartu 👛 **Dompet koin** di panel.
6. Uji celah keamanan dompet dengan `python3 tools/uji_dompet.py`.

Rincian ada di [docs/MINING_BLOCKCHAIN_DOMPET.md](docs/MINING_BLOCKCHAIN_DOMPET.md).

### 9. Simpan ke GitHub

```bash
git push                 # kode sumber (branch main), setelah setiap commit/rilis
git push --tags          # tag versi (v2.0.1 ... v2.4.7)
```

Firmware `.bin` tidak masuk branch `main` (lihat `.gitignore`). Firmware dikirim otomatis ke branch `firmware` oleh `ota_publish.sh`.

Remote `origin` memakai SSH (`git@github.com:MiftahulKhoiri/Esp32_project.git`). Pi harus punya kunci SSH yang terdaftar di akun GitHub (`ssh -T git@github.com` untuk mengecek).

---

## Bawaan dan reset

- Hotspot `ESP32_Repeater` / `12345678`, IP panel `10.10.10.1/24`.
- Admin panel `admin` / `admin12345` (wajib diganti saat login pertama).
- Reset pabrik: tahan tombol **BOOT** 5 detik (GPIO0; GPIO9 di ESP32-C3), atau lewat **Sistem → Perangkat → Reset pabrik**.
- LED (GPIO2):
  - kedip 1 detik: sumber belum diatur
  - kedip cepat: sedang menyambung
  - menyala: jalan
  - menyala dengan dua kedipan: ada klien
