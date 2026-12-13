#!/usr/bin/env bash
# Build firmware lalu terbitkan ke server update di Pi (~/esp32-ota), supaya ESP32 bisa menariknya
# lewat tombol "Cek update" / "Pasang dari server" di panel, atau cek otomatis berkala.
#
# Pakai:
#   bash ~/esp32_repeater/tools/ota_publish.sh [-f] [env ...]     env bawaan: esp32
#     -f   izinkan menerbitkan build dari kode yang belum di-commit (-dirty). Hanya untuk uji.
#
# Contoh: bash ~/esp32_repeater/tools/ota_publish.sh esp32 esp32s3
#
# Hasil: ~/esp32-ota/<env>/firmware.bin dan ~/esp32-ota/<env>/manifest.txt
# Ingat aturan: uji di SATU unit dulu sebelum unit lain (ATURAN_PENGEMBANGAN.md bagian 5).
set -eu
PROJ="$HOME/esp32_repeater"
PIO="$HOME/.platformio/penv/bin/pio"
OUT="${ESP32_OTA_DIR:-$HOME/esp32-ota}"
FORCE=0
if [ "${1:-}" = "-f" ]; then FORCE=1; shift; fi
[ $# -ge 1 ] || set -- esp32

for env in "$@"; do
  case "$env" in
    esp32) chip=0 ;;
    esp32s3) chip=9 ;;
    esp32c3) chip=5 ;;
    *) echo "env tidak dikenal: $env"; exit 2 ;;
  esac
  echo "=== $env: build ==="
  (cd "$PROJ" && nice -n 10 "$PIO" run -e "$env" -j 2 >/tmp/ota_publish_$env.log 2>&1) \
    || { echo "Build gagal, lihat /tmp/ota_publish_$env.log"; exit 1; }
  b="$PROJ/.pio/build/$env"
  ver=$(tr -d '\n' <"$b/fw_version.txt")
  case "$ver" in
    *-dirty*) if [ "$FORCE" = 0 ]; then echo "Versi $ver dari kode yang belum di-commit. Commit dulu, atau pakai -f untuk uji."; exit 1; fi ;;
  esac
  mkdir -p "$OUT/$env"
  tmp="$OUT/$env/.firmware.bin.tmp"
  cp "$b/firmware.bin" "$tmp"
  size=$(stat -c %s "$tmp")
  sha=$(sha256sum "$tmp" | cut -d' ' -f1)
  # Ganti file secara atomik: firmware dulu, manifest terakhir (ESP32 membaca manifest lebih dulu)
  mv "$tmp" "$OUT/$env/firmware.bin"
  printf 'version=%s\nsize=%s\nsha256=%s\nchip_id=%s\n' "$ver" "$size" "$sha" "$chip" >"$OUT/$env/.manifest.tmp"
  mv "$OUT/$env/.manifest.tmp" "$OUT/$env/manifest.txt"
  echo "Terbit: $env v$ver ($size byte, sha256 ${sha:0:12}...)"
done
# Simpan juga ke GitHub (branch "firmware", 3 versi terbaru). Matikan dengan ESP32_NO_GITHUB=1.
if [ "$FORCE" = 0 ]; then
  bash "$PROJ/tools/fw_archive.sh" "$@" || echo "Peringatan: arsip ke GitHub gagal (firmware tetap terbit di server Pi)"
fi
ip4=$(hostname -I 2>/dev/null | awk '{print $1}')
echo "Server: http://${ip4:-<ip-pi>}:8070/  (ESP32 menemukan alamat ini otomatis lewat mDNS)"
