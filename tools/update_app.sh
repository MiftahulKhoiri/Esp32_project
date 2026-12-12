#!/bin/bash
# Flash firmware lewat USB tanpa menghapus pengaturan (NVS tetap aman). Coba ulang sampai 3x.
# Menulis aplikasi ke slot pertama (0x10000) DAN boot_app0.bin ke otadata (0xe000), supaya unit
# yang pernah di-update lewat OTA (sedang jalan dari slot kedua) boot dari aplikasi baru ini.
#
# Pakai: bash ~/esp32-tools/update_app.sh [env]      env: esp32 (bawaan), esp32s3, esp32c3
ENV=${1:-esp32}
case "$ENV" in
  esp32) CHIP=esp32 ;;
  esp32s3) CHIP=esp32s3 ;;
  esp32c3) CHIP=esp32c3 ;;
  *) echo "env tidak dikenal: $ENV"; exit 2 ;;
esac
E=/home/pi5/esp32-tools/.venv/bin/esptool
BIN=/home/pi5/esp32_repeater/.pio/build/$ENV/firmware.bin
BOOTAPP=$(ls ~/.platformio/packages/framework-arduinoespressif32/tools/partitions/boot_app0.bin 2>/dev/null | head -1)
[ -f "$BIN" ] || { echo "HASIL: $BIN belum ada, build dulu"; exit 2; }
[ -f "$BOOTAPP" ] || { echo "HASIL: boot_app0.bin tidak ditemukan"; exit 2; }
for a in 1 2 3; do
  P=""
  for w in $(seq 1 30); do P=$(ls /dev/ttyUSB* /dev/ttyACM* 2>/dev/null | head -1); [ -n "$P" ] && break; sleep 2; done
  [ -z "$P" ] && { echo "HASIL: TIDAK ADA PORT"; exit 3; }
  sleep 1
  echo "== percobaan $a ($P, chip $CHIP)"
  if $E --chip $CHIP --port "$P" --baud 115200 write-flash 0xe000 "$BOOTAPP" 0x10000 "$BIN" 2>&1 | grep -E "^MAC|Wrote|verified|ERROR|WARNING: Failed" | tee /tmp/fl.txt && [ "$(grep -c verified /tmp/fl.txt)" -ge 2 ]; then
    echo "HASIL: OK"; exit 0
  fi
  sleep 2
done
echo "HASIL: GAGAL"; exit 1
