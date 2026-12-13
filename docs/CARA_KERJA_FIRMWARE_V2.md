# Cara Kerja Firmware ESP32 Repeater v2

Firmware: `src/main.cpp` (dokumen ini ditulis untuk v2.0, commit `0ef013d`; perubahan sesudahnya ada di `CHANGELOG.md`).
Aturan pengembangan: `ATURAN_PENGEMBANGAN.md`.

## 1. Gambaran singkat

Setiap unit tetap bekerja seperti sebelumnya: tersambung ke WiFi sumber (STA), memancarkan hotspot sendiri (AP),
dan meneruskan internet lewat NAT. Versi 2 menambahkan:

| Fitur | Ringkasnya |
|---|---|
| Batas klien | 1–10 klien, bawaan 8 (dulu terkunci 4) |
| Sumber cadangan | Sampai 3 WiFi sumber berurutan prioritas |
| Cegah loop | Unit tidak mau tersambung ke unit yang ada di belakangnya sendiri |
| Pindai async | Panel tidak membeku saat memindai WiFi |
| Hotspot stabil | Klien tidak putus setiap ESP32 tersambung ulang ke sumber |
| Update OTA | Tarik dari server di Pi (utama) atau unggah manual dari HP |
| Rollback otomatis | Firmware baru yang tidak sehat dikembalikan ke versi lama |
| Watchdog | Program macet -> restart; internet putus -> pemulihan bertahap |
| Status lengkap | Klien (MAC/IP/sinyal), internet, RAM, suhu, daya pancar, info firmware |
| Keamanan | Wajib ganti password bawaan, token CSRF, opsi panel hanya dari hotspot |
| Nama unit | Hostname unik + mDNS `http://<nama>.local` |
| Versi otomatis | `2.0.0+<hash git>` + tanggal build |

## 2. WiFi sumber cadangan dan pencegahan loop

- Di panel ada **Sumber 1 (utama), 2, 3**. Saat boot, unit mencoba sumber 1 selama 15 detik, lalu sumber 2, lalu 3,
  berputar terus sampai salah satu tersambung.
- Kalau sumber hilang saat sedang tersambung, unit mulai lagi dari sumber 1.
- Kalau sedang memakai sumber cadangan, setiap 5 menit unit memindai di latar belakang. Kalau sumber yang lebih utama
  terlihat (sinyal lebih baik dari -80 dBm), unit pindah kembali ke sana.
- **Cegah loop:** setiap unit punya ID (MAC). Setelah tersambung, unit bertanya ke gatewaynya `GET /chain`,
  yang menjawab daftar ID unit di atasnya. Kalau ID unit ini ada di daftar itu, berarti ia tersambung ke unit di
  belakangnya sendiri (loop). Sumber itu diblokir 10 menit dan unit pindah ke sumber berikutnya. Cek ini diulang tiap 60 detik.
- SSID sumber tidak boleh sama dengan nama hotspot unit itu sendiri (ditolak saat simpan).

## 3. Hotspot dan klien

- **Maksimal klien** bisa diatur 1–10. Berlaku setelah simpan dan restart.
- **Daya pancar** bisa dipilih dari 2 sampai 19,5 dBm. Turunkan kalau unit berdekatan supaya tidak saling mengganggu.
- Hotspot hanya dikonfigurasi ulang kalau **DNS dari sumber berubah**. Jadi saat ESP32 tersambung ulang ke sumber yang
  sama, klien di hotspot tidak ikut putus.
- Bentrok subnet tetap ditangani seperti dulu: kalau IP dari sumber satu subnet dengan hotspot, oktet ke-3 naik lalu restart.

## 4. Update firmware

### 4a. Cara utama: tarik dari server di Pi

```
Pi (di hotspot HP "Ap")  --- server :8070 + mDNS _esp32ota._tcp
   ^
   |  ESP32 menyambung KELUAR ke Pi (lewat NAT juga bisa)
   |
Unit 1 (sumber "Ap")  -- menemukan Pi lewat mDNS
Unit 2..5             -- bertanya ke unit di atasnya: GET /updsrv -> "http://<ip-pi>:8070"
```

- Pi **tidak pernah** pindah ke hotspot ESP32. Pi cukup menjalankan server update.
- **Pencarian alamat otomatis:** 20 detik setelah boot lalu tiap 1 menit (sampai ketemu) atau tiap 10 menit (setelah ketemu):
  1. mDNS layanan `_esp32ota._tcp` (diumumkan `ota_server.py` lewat avahi),
  2. mDNS `raspberrypi.local` port 8070,
  3. bertanya ke gateway `GET /updsrv`.
  Jadi walau IP Pi berganti setiap HP menyalakan hotspot, unit tetap menemukannya. Kolom **URL manual** di panel ada
  sebagai cadangan kalau pencarian gagal.
- **Isi server** (`~/esp32-ota/<env>/`): `manifest.txt` (version, size, sha256, chip_id) dan `firmware.bin`.
- Di panel, kartu **"Update dari server (Pi)"**:
  - **Cek update**: hanya membandingkan versi.
  - **Pasang dari server**: unduh, verifikasi, tulis ke slot lain, restart.
- **Verifikasi sebelum dipasang:** ID chip di manifest dan di header file, ukuran tidak melebihi slot OTA,
  magic byte 0xE9, dan **SHA256** seluruh file harus sama dengan manifest. Kalau ada yang tidak cocok,
  firmware lama tetap dipakai.
- **Cek otomatis berkala** (jam, bawaan 0 = mati). Kalau diaktifkan, unit memasang versi baru sendiri,
  kecuali versi yang pernah gagal (rollback).

### 4b. Cadangan: unggah manual dari HP

Kartu **"Unggah firmware manual"** di panel: pilih `firmware.bin`, unggah. Pemeriksaan chip, ukuran, CSRF, dan
rollback sama seperti cara tarik.

### 4c. Rollback otomatis

1. Setelah firmware baru ditulis, NVS mencatat slot lama, slot baru, dan versi baru.
2. Setiap boot dari slot baru menaikkan hitungan. Firmware baru dianggap **sehat** kalau dalam 3 menit
   hotspot jalan, `loop()` berjalan, dan panel menjawab (uji ke dirinya sendiri), atau hidup stabil 90 detik.
3. Kalau sehat, catatan dihapus (status `ota` = `ok`).
4. Kalau 3 kali boot tidak pernah sehat (crash, boot loop, macet), unit kembali ke slot lama dan panel
   menampilkan "Update terakhir gagal, sudah kembali ke firmware lama".
5. **Internet putus tidak dihitung tidak sehat.** Kalau HP "Ap" mati, firmware baru tidak di-rollback.

## 5. Watchdog

- **Loop macet:** tugas terpisah memantau `loop()`. Kalau berhenti lebih dari 60 detik, unit restart.
- **Internet:** tiap 30 detik (bisa diatur) unit mencoba sambungan TCP ke 1.1.1.1 lalu 8.8.8.8 port 53.
  Kalau putus, pemulihan bertahap (semua bisa diatur di panel, 0 = tahap dimatikan):

| Lama putus (bawaan) | Tindakan |
|---|---|
| 2 menit | Sambung ulang ke sumber yang sama |
| 5 menit | Pindah ke sumber cadangan berikutnya |
| 15 menit | Restart, dengan jeda berlipat: 15, 30, 60, lalu 120 menit |

  Jeda berlipat penting karena kalau HP "Ap" kehilangan internet, kelima unit ikut putus bersamaan;
  unit tidak akan restart terus-menerus. Hitungan direset setelah internet stabil.
- Tindakan watchdog terakhir dan alasan reset terakhir tampil di panel.

## 6. Panel dan keamanan

- **Login pertama** dengan `admin` / `admin12345` langsung diarahkan ke halaman **ganti password**
  (min. 8 karakter). Semua fitur lain ditolak sampai password diganti.
- **Token CSRF:** setiap form dan permintaan POST membawa token acak yang dibuat ulang setiap boot.
  Situs lain yang Anda buka di browser tidak bisa menyuruh panel menyimpan, restart, reset, atau update.
- **Panel hanya dari sisi hotspot** (opsi, bawaan mati): permintaan dari jaringan sumber ditolak.
  Unit di rantai tetap bisa diatur dari hotspot unit di belakangnya.
- Dua rute tanpa login, keduanya hanya menjawab dari sisi hotspot dan tidak berisi data rahasia:
  `/chain` (daftar ID unit untuk deteksi loop) dan `/updsrv` (alamat server update).

## 7. Status di panel

WiFi sumber (sumber ke berapa, sinyal, IP, gateway/DNS, kanal), rantai di atas, hotspot, klien terhubung / maksimal,
NAT, internet + cek terakhir, tindakan watchdog terakhir, uptime + alasan reset, RAM bebas dan terendah,
suhu chip (di ESP32 klasik hanya perkiraan), daya pancar, firmware (versi, tanggal build, slot), chip,
nama unit (`.local`), ID unit, dan **tabel klien** (MAC, IP, sinyal). Diperbarui tiap 5 detik.

## 8. Nama unit dan mDNS

- Bawaan: `repeater-xxxxxx` (6 digit terakhir MAC), jadi kelima unit tidak lagi memakai nama yang sama.
- Bisa diganti di panel, mis. `repeater1` -> `http://repeater1.local`.
- mDNS hanya bekerja di satu segmen jaringan: dari hotspot unit itu sendiri, atau dari "Ap" untuk unit 1.
  Alamat IP tetap bisa dipakai.

## 9. Langkah yang perlu Anda lakukan

1. **Flash pertama lewat USB** (kelima unit masih firmware lama tanpa OTA). Colokkan satu unit ke Pi lalu:
   `cd ~/esp32_repeater && ~/.platformio/penv/bin/pio run -e esp32 -t upload`
   Pengaturan (SSID, password) tetap aman karena NVS tidak dihapus oleh upload ini.
2. Buka panel unit itu, **ganti password admin**, cek status, biarkan 10 menit.
3. Ulangi untuk unit lain. Setelah itu semua update berikutnya cukup lewat server:
   commit -> `bash ~/esp32_repeater/tools/ota_publish.sh esp32` -> panel satu unit "Pasang dari server" ->
   uji -> unit lain.

Server update di Pi sudah terpasang sebagai layanan user `esp32-ota.service` (jalan otomatis saat Pi menyala,
tanpa sudo). Cek: `systemctl --user status esp32-ota`.
