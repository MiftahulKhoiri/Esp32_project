# Mining bersama, blockchain mini, dan dompet koin

Fitur edukasi sejak v2.5.0 (dompet sejak v2.6.0). Cara kerjanya meniru Bitcoin, tetapi **tidak tersambung ke
jaringan Bitcoin**. Koinnya hanya mainan dan **tidak bernilai uang**. Fungsi repeater tetap berjalan selama mining.

## Gambaran

```
 ESP32 (tugas "Mining bersama (Pi)")            Pi: tools/ota_server.py + pool_chain.py + wallet.py
 ──────────────────────────────────             ─────────────────────────────────────────────────────
 GET  /pool/work?id&name&hs&ssid&fw&addr&own ─► bagi header blok + rentang nonce (~5 detik kerja)
 hash SHA-256 ganda (hardware/software)
 POST /pool/submit (+ tanda tangan kalau ketemu) ─► cek kerja + tanda tangan, tutup blok, simpan rantai
 Pi mati? tambang sendiri, simpan blok di NVS
 POST /pool/offline (saat Pi aktif lagi) ─────────► verifikasi, catat sebagai data blok berikutnya
 Browser panel: POST /wallet/sign ke ESP32,
 lalu POST /tx ke Pi ─────────────────────────────► cek tanda tangan, nonce, saldo, lalu ke mempool
```

ESP32 selalu menyambung keluar ke Pi (pull), jadi unit di belakang NAT rantai repeater tetap bisa ikut.

## Blok

- Header 80 byte seperti Bitcoin: versi `0x20000000`, hash blok sebelumnya, merkle, waktu, bits `0x1d00ffff`, nonce.
  Semua angka little-endian. Hash ditulis terbalik (byte terakhir di depan).
- "Merkle" di sini adalah SHA-256 ganda dari JSON data blok (`sort_keys`, pemisah `,` dan `:`, UTF-8). Ini bukan pohon
  merkle sungguhan, supaya mudah dicek.
- Blok sah kalau hash diawali minimal *target* digit hex nol. Target diatur otomatis atau manual di halaman `/pool` (rentang 1–10, otomatis 3–10).
  Target 1–3 cocok untuk mencoba, tapi blok muncul hampir tiap detik dan rantai cepat membesar (sekitar 1 KB per blok).
  Untuk dipakai lama, pakai 5–7.
- Data pertama selalu **catatan hadiah**: nama penemu, ID (MAC), hotspot, firmware, IP, alamat dompet penerima, dan
  50 koin. Karena catatan ini ikut di-hash, nama penemu tidak bisa diganti tanpa merusak blok itu dan semua blok
  sesudahnya. Data lain berasal dari hasil tugas yang dikirim ke Pi, catatan dari halaman `/chain`, blok offline, dan
  transfer koin (maksimal 20 per blok).
- Begitu satu unit menemukan blok, tinggi itu ditutup. Unit lain pindah ke blok berikutnya dalam ±5 detik. Kiriman yang
  telat dihitung **basi** dan tidak masuk rantai.

## Kesulitan otomatis dan pembagian hadiah (v2.7)

- **Kesulitan otomatis** (bawaan aktif di rantai baru): tiap menit Pi memperkirakan kecepatan total pool dari share
  10 menit terakhir (atau dari laporan kH/s unit) lalu memilih target nol supaya satu blok muncul kira-kira tiap
  *menit per blok* (bawaan 2 menit), dibatasi 3–10 nol. Bisa dimatikan di `/pool` untuk target manual.
- **Share**: bersama setiap potongan kerja Pi memberi target share yang lebih mudah dari target blok (kira-kira 16 share
  per potongan). Unit mengirim nonce share (maks 32) di `/pool/submit` (`shares=n1,n2,…`). Pi menghitung ulang setiap
  hash, menolak nonce di luar rentang potongan itu dan nonce ganda. Poin share = 16^nol_share.
- **Hadiah dibagi**: catatan hadiah blok memakai `dibagi: true` (50 koin belum dikreditkan). Blok berikutnya diawali
  catatan `bagi hadiah` yang membagi 50 koin sesuai poin ronde itu; penemu mendapat poin tambahan 16^target dan sisa
  pembulatan. Pembagian ikut di-hash, dan pemeriksa saldo menolak pembagian yang jumlahnya bukan 50 atau dibagi dua kali.
  Hadiah blok terakhir baru dibagi saat blok berikutnya ditemukan.
- **Mulai rantai baru**: pemilik dompet (halaman `/dompet/saya`, ketik `MULAI BARU` + sandi) bisa mengarsipkan rantai ke
  `~/esp32-chain/arsip/rantai-<waktu>/` (chain.jsonl, pending.json, tx_ditolak.jsonl, pool.json) lalu mulai dari blok #1.
  Akun dompet, kunci, dan node terdaftar tetap; saldo kembali 0 karena dihitung dari rantai.

## Pi tidak aktif

Unit menambang sendiri (mode offline) dengan hash ujung rantai terakhir yang diketahuinya. Blok yang ditemukan disimpan
di NVS (maksimal 5, tetap ada walau restart) lalu dikirim ke `/pool/offline` begitu Pi bisa dihubungi lagi. Unit mencari
ulang alamat Pi tiap menit lewat mDNS. Blok offline tidak bisa menyambung ke rantai karena ujungnya sudah
berubah. Karena itu Pi memverifikasinya (merkle, kerja, tanda tangan) lalu mencatatnya sebagai data di blok berikutnya,
dengan hadiah 25 koin.

## Identitas dan keamanan kiriman

- Setiap unit punya kunci **ECDSA secp256k1** sendiri. Kunci dibuat sekali di unit dan disimpan di NVS namespace
  `wallet`. **Reset pabrik tidak menghapusnya**, karena reset pabrik hanya menghapus namespace `rep`.
- Alamat dompet = `esp1` + 40 hex pertama SHA-256(kunci publik terkompresi 33 byte).
- Kiriman blok ditandatangani unit:
  - blok bersama: `POOL|<id>|<job>|<ext>|<nonce>|<alamat hadiah>`
  - blok offline: `OFFLINE|<id>|<header hex>|<alamat hadiah>`
- Pi mendaftarkan kunci publik unit saat kiriman bertanda tangan pertama (seperti SSH). Setelah itu, kiriman dengan ID
  unit itu wajib ditandatangani kunci yang sama. Orang lain di jaringan tidak bisa memakai ID unit untuk mencuri hadiah.
  Kalau kunci unit memang diganti, tekan **Lupakan kunci** di `/pool/node`.
- Tidak perlu login untuk mining. Hadiah otomatis masuk ke *Alamat penerima hadiah* yang diatur di kartu Dompet.
  Kalau kosong, hadiah masuk ke dompet unit sendiri. Kolom ini bisa diisi dompet pemilik supaya semua unit membayar ke
  satu dompet.

## Dompet utama di Pi (dompet pemilik, terpisah dari node)

Sejak v2.6.1, koin pemilik disimpan di **Dompet utama** di Pi (`http://<ip-pi>:8070/dompet`), bukan di node ESP32.

- **Hadiah ke dompet utama.** Hadiah mining semua node (blok bersama dan blok offline) otomatis masuk ke dompet utama.
  Pengecualiannya node yang *Alamat penerima hadiah*-nya diisi alamat lain di panel. Kalau node rusak, koin tidak hilang.
  Node hanya memakai kuncinya sendiri sebagai identitas untuk menandatangani kiriman blok.
- **Kunci dan sandi.** Dompet punya kunci secp256k1 sendiri. Kuncinya disimpan di `~/esp32-chain/dompet/<nama>.json`,
  terenkripsi AES-256-GCM dengan kunci turunan scrypt dari **sandi dompet**. Sandi dompet terpisah dari password admin
  ESP32 dan tidak bisa direset.
- **Cadangan wajib saat dibuat.** Kunci pemulihan (64 hex) hanya ditampilkan sekali, ada tombol unduh file cadangan
  terenkripsi, dan pengguna harus mencentang "sudah menyimpan cadangan" sebelum lanjut.
- **Pulihkan.** Dompet bisa dipulihkan dari kunci pemulihan atau dari file cadangan + sandinya, misalnya di Pi baru
  setelah kartu SD rusak. Saldo otomatis kembali karena dihitung dari rantai blok.
- **Daftar dulu, lalu masuk.** Akun pertama yang mendaftar menjadi **pemilik** dan dompetnya menjadi dompet utama.
  Akun berikutnya (dan pemulihan) butuh **kode pendaftaran** 6 angka. Kode itu tampil di halaman dompet pemilik dan di log
  Pi (`journalctl --user -u esp32-ota | grep kode`), jadi orang lain di jaringan tidak bisa sembarang mendaftar. Pemilik
  bisa membuat kode baru kapan saja.
- **Salah sandi 5 kali** membuat akun dikunci 5 menit. Lupa sandi hanya bisa diatasi dengan memulihkan dari cadangan.
- **Status mining di halaman dompet** (diperbarui tiap 5 detik): berapa node sedang mining dari total node, kecepatan
  total, blok yang dicari dan targetnya, daftar node aktif, serta notifikasi "+50 koin dari blok #n oleh <node>" saat
  hadiah baru masuk. Datanya dari `/pool/status.json`.
- **Bisa lebih dari satu dompet.** Salah satunya ditandai &#11088; utama sebagai penerima hadiah. Hanya pemilik yang
  bisa memindahkan tanda utama. Node juga bisa diarahkan ke dompet akun mana pun lewat *Alamat penerima hadiah*.
- **Masuk** dengan nama + sandi membuka sesi 30 menit (cookie). Setelah masuk tersedia saldo, kirim koin, riwayat,
  unduh cadangan dompet, tampilkan kunci pemulihan (perlu sandi lagi), dan **unduh cadangan semua data Pi**
  (`cadangan-pi-esp32-*.tar.gz`, berisi `~/esp32-chain`: rantai, statistik, dompet terenkripsi).
- Server Pi memakai HTTP biasa, jadi sandi dikirim tanpa enkripsi di jaringan lokal. Pakai hanya di jaringan sendiri.

## Dompet dan transfer

- Model akun: saldo dan nonce tiap alamat dihitung ulang dengan memutar seluruh rantai.
- Transfer ditandatangani unit pengirim atas pesan
  `KOIN-ESP32|1|<dari>|<ke>|<jumlah>|<nonce>|<waktu>|<catatan>`.
  Tanda tangan berupa r‖s (64 byte hex) atas SHA-256 pesan itu.
- Pi menolak transfer berikut, mencatatnya di `~/esp32-chain/tx_ditolak.jsonl`, dan menampilkannya di `/wallet` serta di
  kartu Dompet:
  - tanda tangan tidak sah;
  - kunci publik bukan milik alamat pengirim;
  - **transfer ganda (double spend)**, yaitu nonce yang sudah dipakai;
  - nonce melompat;
  - saldo tidak cukup (saldo dikurangi transfer yang masih menunggu);
  - kirim ke diri sendiri;
  - catatan berisi karakter terlarang.
- Transfer yang diterima menunggu di mempool, lalu masuk ke blok berikutnya.
- Cadangan kunci ada di kartu Dompet: **Tampilkan kunci pribadi** dan **Pulihkan dari cadangan**. Keduanya butuh login
  admin dan konfirmasi.
- Uji celah:
  - Di panel, tombol *Transfer ganda*, *Saldo kurang*, dan *Tanda tangan palsu*.
  - Di Pi, `python3 tools/uji_dompet.py [http://<ip-pi>:8070]` mencoba 7 serangan. Semuanya harus ditolak.

## Halaman dan unduhan di Pi

| Alamat | Isi |
|---|---|
| `/pool` | Kecepatan total, unit aktif, target, papan skor (blok + saldo), unit, blok terbaru, ubah target |
| `/pool/node` | Kelola node: ganti nama tampilan, keluarkan/pulihkan, lupakan, lupakan kunci |
| `/chain` | Rantai blok per halaman (20 blok, terbaru di atas) dengan cek keaslian. Simulasi pemalsuan: data, penemu, atau jumlah transfer. Tambah catatan |
| `/dompet` | Dompet utama pemilik: buat, masuk, kirim, cadangan, pulihkan, unduh cadangan data Pi |
| `/wallet` | Saldo semua dompet, mempool, transfer yang ditolak |
| `/chain.json` | Seluruh rantai, bisa diverifikasi ulang dengan program sendiri |
| `/chain.csv` | Per blok: tinggi, waktu, penemu, ID, hotspot, firmware, nonce, percobaan, hash, prev, data, valid |
| `/pool/units.csv` | Per unit: kecepatan, percobaan, blok, basi, offline, hash terbaik |
| `/wallet/tx.csv` | Semua transfer yang sudah masuk blok |

Data disimpan di `~/esp32-chain/`:

- `chain.jsonl`: rantai blok.
- `pool.json`: target, statistik, dan node.
- `pending.json`: data yang menunggu blok.
- `tx_ditolak.jsonl`: log transfer yang ditolak.

## Pengaturan di panel ESP32

- **Alat → Tugas → Mining bersama (Pi)**. Parameter `[ringan][,detik]`, contohnya kosong, `600`, `ringan`, atau
  `ringan,600`. Mode *ringan* memberi jeda lebih panjang ke repeater. Di awal tugas, firmware menguji SHA software dan
  hardware, lalu memakai yang lebih cepat.
- **Alat → Hasil mining di Pi**:
  - tautan ke halaman Pi dan unduhan;
  - centang **Ikut mining bersama otomatis**, supaya unit ikut lagi 90 detik setelah restart atau update. Kalau tugas
    dihentikan manual, tugas tidak dimulai ulang sampai boot berikutnya.
- **Alat → Dompet koin**: saldo, alamat, alamat penerima hadiah, kirim koin, riwayat, uji celah, dan cadangan kunci.
- **Pengaturan → Hotspot → Mode khusus mining**:
  - Hotspot dimatikan, dan unit hanya tersambung ke WiFi sumber.
  - WiFi sumber harus akses point utama (misalnya hotspot ponsel), bukan hotspot ESP32 lain. Panel memberi peringatan
    kalau sumbernya ESP32.
  - Panel lalu dibuka dari jaringan akses point utama di `http://<ip-sumber>` atau `http://<nama-unit>.local`.
  - Cara termudah membuka panelnya: buka `/pool/node` atau `/dompet` di Pi. Nama node yang tersambung langsung ke
    jaringan Pi menjadi tautan ke panelnya (sejak v2.6.3, unit melaporkan IP-nya). mDNS `.local` sering tidak jalan di
    Chrome Android.
  - Kalau sumber putus 3 menit, hotspot darurat menyala. Tombol BOOT yang ditahan 5 detik juga mengembalikan pengaturan
    pabrik, termasuk hotspot.
