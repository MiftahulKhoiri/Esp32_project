# Contoh susunan jaringan

Susunan yang dipakai saat proyek ini dikembangkan. Password asli sengaja tidak ditulis di repo publik.

```
HP (hotspot "Ap")  ──>  ESP32_Repeater1  ──>  ESP32_Repeater2  ──>  ...  ──>  ESP32_Repeater5
        │
        └── Raspberry Pi 5 (build, server update port 8070)
```

- Lima unit berantai: setiap unit memakai hotspot unit di depannya sebagai **WiFi sumber**.
- Alamat panel tiap unit adalah gateway hotspotnya: `http://10.10.<n>.1`, mulai dari `10.10.10.1`.
  - Kalau subnet hotspot bentrok dengan jaringan sumber (unit di belakang unit lain), oktet ketiga otomatis naik (10.10.11.1, 10.10.12.1, dst.) lalu unit restart.
  - Alamat pasti bisa dilihat di detail WiFi HP (alamat gateway/router), di log serial (`[AP] Hotspot "..." di 10.10.x.1`), atau di tab Sistem → Informasi.
- Setiap unit juga punya nama mDNS unik, misalnya `http://repeater-34e898.local`. Bisa diganti di Pengaturan → Hotspot → Nama unit.

## Pi dan server update

- Pi tersambung ke WiFi utama (hotspot HP), **bukan** ke hotspot ESP32. Kalau Pi pindah ke hotspot ESP32 dan unit itu bermasalah, akses ke Pi bisa hilang.
- IP Pi di hotspot HP bisa berubah-ubah. Karena itu ESP32 mencari server update lewat mDNS (`_esp32ota._tcp`), bukan IP tetap.
- Unit di belakang rantai tidak bisa melihat mDNS Pi. Unit itu menanyakan alamat server ke unit di depannya (endpoint `/updsrv`), dan unit di depan menjawab dengan alamat yang ia temukan.
- Kalau pencarian gagal, isi URL manual di Pengaturan → Server update.

## Tips

- Jangan beri nama hotspot ESP32 sama dengan WiFi utama (misalnya sama-sama "Ap"). HP dan Pi bisa tersambung ke tempat yang salah.
- Ganti password admin dan password hotspot di setiap unit.
- Profil WiFi ESP32 di NetworkManager Pi sengaja **tidak** dipasang, supaya Pi tidak pernah berpindah ke hotspot ESP32.
