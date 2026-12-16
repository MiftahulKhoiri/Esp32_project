# Riwayat versi

Setiap versi diterbitkan ke server update di Pi dengan `tools/ota_publish.sh`. Nomor lengkapnya `BASE_VERSION+hash git`.
Semua versi diuji dulu di satu unit sebelum dipasang ke unit lain.

## v2.8 — Pilih WiFi sumber dengan sinyal terkuat (16 Des 2026)

| Versi | Commit | Perubahan |
|---|---|---|
| 2.8.0 | tag `v2.8.0` | Pilihan **Cara memilih sumber** di Pengaturan → WiFi sumber: *Urutan prioritas* (bawaan, perilaku lama) atau *Sinyal terkuat*. Mode sinyal terkuat memindai dulu saat mulai/sumber hilang lalu menyambung ke sumber terdaftar dengan RSSI terbaik; saat tersambung sinyal dibandingkan tiap 3 menit dan unit pindah hanya kalau sumber lain lebih kuat ≥ 8 dB (dan ≥ -80 dBm) pada 2 cek berturut-turut. Pencegahan loop rantai tetap berlaku. Mengganti mode berlaku tanpa restart. Status menampilkan "sinyal terkuat". |

## v2.7 — Kesulitan otomatis + hadiah dibagi sesuai kerja (14 Des 2026)

| Versi | Commit | Perubahan |
|---|---|---|
| 2.7.4 | tag `v2.7.4` | Perbaikan **IP klien kembar / bentrok**: saat DNS WiFi sumber berubah (mis. tepat setelah boot), server DHCP hotspot tidak lagi dinyalakan ulang (DNS diperbarui langsung), jadi daftar sewa tidak hilang dan klien baru tidak diberi IP yang masih dipakai klien lain. Daftar klien mengambil IP dari tabel ARP dulu, lalu sewa DHCP, lalu catatan event; IP yang sama pada dua klien ditandai "bentrok". |
| 2.7.3 | tag `v2.7.3` | **Simpan tanpa restart** kalau tidak perlu: watchdog, password admin, daya pancar, URL/interval update, opsi panel hanya dari hotspot, dan nama unit/mDNS langsung berlaku; perubahan WiFi sumber disambung ulang langsung (tetap di sumber yang sedang dipakai kalau masih ada di daftar). Hanya nama/password/IP hotspot, maksimal klien, dan mode khusus mining yang membuat unit restart. Panel menyimpan lewat fetch: "Tersimpan ✓" tanpa pindah halaman, pesan gagal tampil sebagai toast, ganti password admin memuat ulang panel untuk login ulang. |
| 2.7.2 | tag `v2.7.2` | Perbaikan **IP klien hotspot tampil "-"**: daftar sewa DHCP kosong setiap server DHCP hotspot dinyalakan ulang (mis. saat pindah WiFi sumber dan DNS berubah), padahal klien tetap memakai IP lama. IP kini juga diambil dari catatan event "IP diberikan ke klien" dan tabel ARP. Klien hotspot bisa **diberi nama** dari panel (ketuk nama/✏️, disimpan per MAC di NVS), dan hostname yang dikirim perangkat lewat DHCP tampil sebagai nama bawaan. |
| 2.7.1 | tag `v2.7.1` | Tugas "Simulasi mining (edukasi)" diganti nama menjadi **Mining demo**: latihan di unit saja, hasil tidak masuk rantai dan tidak masuk dompet (ditulis di keterangan dan hasil tugas). Pi tidak mencatat hasil mining demo yang dikirim lewat "Kirim ke Pi" ke rantai (tetap ada di `/results`). |
| 2.7.0 | tag `v2.7.0` | Unit mengirim **share** (nonce dengan target lebih mudah, maks 32 per potongan kerja); Pi memeriksa ulang setiap share. Hadiah 50 koin per blok **dibagi ke semua unit sesuai share** lewat catatan `bagi hadiah` di blok berikutnya (penemu dapat bagian terbesar). **Kesulitan otomatis** di Pi (target menit per blok, 3–10 nol). Pemilik bisa **mulai rantai baru** dari `/dompet/saya` (rantai lama diarsipkan di `~/esp32-chain/arsip/`). Panel: jumlah share terkirim, label riwayat dompet "bagian hadiah"/"temuan blok". |

## v2.6 — Dompet koin, node, mode khusus mining (14 Des 2026)

| Versi | Commit | Perubahan |
|---|---|---|
| 2.6.3 | tag `v2.6.3` | Unit melaporkan IP di jaringan sumbernya dan status mode khusus mining. `/pool/node` dan `/dompet` menampilkan tautan panel node yang tersambung langsung ke jaringan Pi (berguna untuk node dengan hotspot mati). Pi: `/chain` per halaman (20 blok), cek rantai disimpan sampai ada blok baru, saldo diperbarui bertahap, peringatan di `/pool` kalau target ≤ 3 nol. |
| Pi | 14 Des | Halaman `/dompet`: banner status mining (node aktif dari total, kH/s, blok/target, daftar node) dan notifikasi hadiah baru; `/pool/status.json`. Hanya server Pi, firmware tidak berubah. |
| 2.6.2 | tag `v2.6.2` | Perbaikan panel tampil polos (CSS hilang): halaman dikirim per potongan ~2 KB, bukan satu String besar yang gagal saat heap terfragmentasi. |
| 2.6.1 | tag `v2.6.1` | **Dompet utama di Pi** (`/dompet`), terpisah dari node: kunci terenkripsi sandi dompet (scrypt + AES-GCM), kunci pemulihan + file cadangan wajib saat dibuat, pulihkan dari kunci/file, pendaftaran akun (akun pertama = pemilik, akun berikutnya butuh kode pendaftaran dari pemilik/log Pi), salah sandi 5x dikunci 5 menit, bisa beberapa akun/dompet. Hadiah mining semua node (juga blok offline) otomatis ke dompet utama kecuali node diatur ke alamat lain. Unduh cadangan semua data Pi (`.tar.gz`). Panel: teks kartu Dompet dan tautan Dompet utama. |
| 2.6.0 | tag `v2.6.0` | Dompet koin edukasi: kunci ECDSA secp256k1 per unit (NVS `wallet`, tidak terhapus reset pabrik), alamat `esp1…`, hadiah 50 koin per blok (25 blok offline), transfer bertanda tangan dari kartu 👛 Dompet, Pi menolak tanda tangan palsu, transfer ganda, nonce melompat, dan saldo kurang (dicatat dan ditampilkan). Uji celah dari panel dan `tools/uji_dompet.py`. Cadangan/pulihkan kunci. Alamat penerima hadiah bisa diisi dompet pemilik. Kiriman blok ditandatangani, kunci unit didaftarkan Pi saat pertama (anti pemalsuan ID). Ikut mining bersama otomatis setelah restart/OTA. Kelola node di `/pool/node` (ganti nama, keluarkan, lupakan kunci). Mode khusus mining (hotspot mati, peringatan kalau sumber bukan akses point utama, hotspot darurat setelah 3 menit putus). SHA hardware dipilih otomatis lewat uji cepat; parameter `ringan`. Halaman `/wallet`, unduhan `/wallet/tx.csv`. |

## v2.5 — Mining bersama + blockchain mini (14 Des 2026)

| Versi | Commit | Perubahan |
|---|---|---|
| 2.5.0 | `29c8105` | Tugas "Mining bersama (Pi)": Pi membagi header + rentang nonce (~5 dtk), blok pertama menutup tinggi itu, kiriman telat = basi. Identitas penemu (nama, ID, hotspot, firmware) di dalam data yang di-hash. Pi mati: unit menambang sendiri, blok offline disimpan di NVS (maks 5) dan dikirim saat Pi aktif lagi. Riwayat mencatat "🏆 Blok #n ditemukan oleh unit ini". Pi: `/pool` (papan skor), `/chain` (cek keaslian + simulasi pemalsuan), unduh `/chain.json`, `/chain.csv`, `/pool/units.csv`. |

## v2.4 — Tampilan panel untuk HP (13 Des 2026)

| Versi | Commit | Perubahan |
|---|---|---|
| 2.4.7 | `3cd3153` | Riwayat tugas tampil per kotak: waktu di atas, teks terbungkus, huruf lebih besar. Status/Hasil tugas memakai label di atas nilai. Teks panjang (hash) tetap di dalam kartu. |
| 2.4.6 | `8d5465e` | Log realtime berwarna per baris: jam redup dan label warna (MINING, STA, AP, OTA, NTP, WEB, WD). Kotak status tugas di atas log. Progres mining ditulis tiap 10 detik dengan pemisah ribuan. Target mining 1–15 nol dengan perkiraan waktu. Penanda tugas aktif di Dashboard (tekan untuk ke tab Alat). `/live` mengirim nama tugas. |
| 2.4.5 | `65a7521` | Kotak konfirmasi milik panel (ikut tema) menggantikan `confirm()`/`alert()` browser. Restart juga minta konfirmasi. |
| 2.4.4 | `d2cd4bf` | Penjelasan tugas disembunyikan di balik ikon (!). Segmen jam yang mati dibuat lebih samar. Log realtime paling atas di tab Alat. |
| 2.4.3 | `fd06730` | Tema pindah ke Pengaturan → Tampilan. Bar sinyal memakai SVG. Jam digital 7 segmen HH:MM:SS tanpa font internet. Log realtime pindah ke tab Alat. Semua teks penjelasan lewat ikon (!). Zona waktu dipasang paling awal, jadi log sebelum NTP sudah WITA. |
| 2.4.2 | `8c32e3e` | Tab 🏠 Dashboard ala launcher HP: jam besar, tanggal, sinyal, koneksi, klien. Kartu ℹ️ Informasi di Sistem. Kepala halaman diringkas. |
| 2.4.1 | `2a54b15` | Menu utama di bawah (Pantau, Alat, Pengaturan, Sistem). Hanya kelompok terpilih yang tampil. Bar ringkasan satu baris. |
| 2.4.0 | `86229cd` | Bar ringkasan, indikator warna, kartu terbuka diingat, pengaturan per kelompok, navigasi bawah, toast, tema terang/gelap, jam 12 jam AM/PM. |

## v2.3 — Simulasi mining

| Versi | Commit | Perubahan |
|---|---|---|
| 2.3.1 | `ae93f2e` | Hasil mining berlabel: percobaan, waktu, nonce, hash, kecepatan, per blok. Tugas benchmark matriks dan bilangan prima dihapus. |
| 2.3.0 | `bc7cbf7` | Tugas simulasi mining edukasi: SHA-256 ganda, target nol manual, mode terus, batas waktu, proses tampil di log. Stack tugas 8 KB. |

## v2.2 — Tugas tambahan dan hasil ke Pi

| Versi | Commit | Perubahan |
|---|---|---|
| 2.2.1 | `1d0ef82`, `9103365` | Riwayat 10 hasil tugas di ESP32. Tombol hapus riwayat, unduh CSV, dan kirim ke Pi. Server Pi mengumpulkan hasil di `/results`. |
| 2.2.0 | `94f1927` | Tugas tes kecepatan unduh (Pi/internet/URL) dan hitung bilangan prima. |

## v2.1 — Panel realtime

| Versi | Commit | Perubahan |
|---|---|---|
| 2.1.3 | `b09adb2` | Jam nyata NTP (WITA) di panel, cap waktu di setiap baris log. |
| 2.1.2 | `608b633` | Info penyimpanan: ukuran firmware vs slot OTA, entri NVS, total flash. |
| 2.1.1 | `143f6b8` | Ikon emoji di setiap bagian panel. |
| 2.1.0 | `65e1db8` | Bagian panel bisa dilipat, grafik live, log live (salinan Serial), tugas dari web. |

## v2.0 — Firmware v2

| Versi | Commit | Perubahan |
|---|---|---|
| 2.0.2 | `36aa653` | Uji OTA: latar panel hijau. |
| 2.0.1 | `575d4f3` | Perbaikan: ID unit diambil dari eFuse (sebelumnya 000000000000, sehingga deteksi loop salah). Baca NVS tanpa log error. |
| 2.0.0 | `da193c6`, `0ef013d` | Sumber cadangan (3 WiFi) dan pencegahan loop. OTA web dengan rollback. Keamanan panel (CSRF, ganti password wajib, opsi panel hanya dari hotspot). Watchdog internet. Status lengkap. Hostname unik + mDNS. Versi otomatis. Update tarik dari server Pi dengan pencarian alamat otomatis. |
| awal | `8a46a6d` | Kondisi firmware sebelum peningkatan (v1): AP+STA NAPT, panel dasar. |
