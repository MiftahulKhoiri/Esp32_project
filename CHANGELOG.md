# Riwayat versi

Setiap versi diterbitkan ke server update di Pi dengan `tools/ota_publish.sh`. Nomor lengkapnya `BASE_VERSION+hash git`.
Semua versi diuji dulu di satu unit sebelum dipasang ke unit lain.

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
