# Firmware ESP32 WiFi Repeater (3 versi terbaru)

Branch ini dibuat otomatis oleh `tools/fw_archive.sh` dan selalu ditimpa. Kode sumber ada di branch `main`.

| Versi | Env | Ukuran | SHA-256 (awal) | Build |
|---|---|---|---|---|
| [2.8.0+12c34f8](2.8.0+12c34f8/esp32) | esp32 | 1406064 byte | `041592329bf2` | 2026-12-16 07:55 pm |
| [2.7.4+c1e84c9](2.7.4+c1e84c9/esp32) | esp32 | 1403520 byte | `e52fef213688` | 2026-12-16 07:31 pm |
| [2.7.3+f560351](2.7.3+f560351/esp32) | esp32 | 1402944 byte | `0e779bb0bc4e` | 2026-12-15 08:02 pm |

- `firmware.bin`: update lewat panel (Sistem → Unggah firmware manual) atau `tools/update_app.sh`. Pengaturan tetap aman.
- `firmware.factory.bin`: flash penuh unit baru lewat USB:
  `esptool --chip esp32 --port /dev/ttyUSB0 write-flash 0x0 firmware.factory.bin` (menghapus pengaturan).
