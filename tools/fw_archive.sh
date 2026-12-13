#!/usr/bin/env bash
# Simpan firmware hasil build ke arsip lokal lalu ke GitHub (branch "firmware"), hanya 3 versi terbaru.
#
# Pakai:  bash tools/fw_archive.sh [env ...]        (env bawaan: esp32)
#         bash tools/fw_archive.sh --push-only      (hanya kirim ulang arsip yang ada ke GitHub)
# Dipanggil otomatis oleh ota_publish.sh setelah firmware terbit (matikan dengan ESP32_NO_GITHUB=1).
#
# Arsip lokal : ~/esp32-fw-archive/<versi>/<env>/{firmware.bin, firmware.factory.bin, manifest.txt}
# GitHub      : branch "firmware" di remote origin. Branch ini SELALU ditimpa (force push) dengan satu commit
#               berisi 3 versi terbaru saja, jadi firmware lama tidak menumpuk di riwayat git.
#   firmware.bin          : untuk OTA (Pasang dari server / Unggah firmware manual) atau update_app.sh
#   firmware.factory.bin  : untuk flash penuh unit baru lewat USB di alamat 0x0 (bootloader + partisi + aplikasi)
set -eu
PROJ="$(cd "$(dirname "$0")/.." && pwd)"
ARCH="${ESP32_FW_ARCHIVE:-$HOME/esp32-fw-archive}"
KEEP="${ESP32_FW_KEEP:-3}"
BRANCH=firmware
PUSH_ONLY=0
if [ "${1:-}" = "--push-only" ]; then PUSH_ONLY=1; shift; fi
[ $# -ge 1 ] || set -- esp32
mkdir -p "$ARCH"

if [ "$PUSH_ONLY" = 0 ]; then
  for env in "$@"; do
    b="$PROJ/.pio/build/$env"
    [ -f "$b/firmware.bin" ] || { echo "Arsip: $b/firmware.bin belum ada, build dulu"; exit 1; }
    ver=$(tr -d '\n' <"$b/fw_version.txt")
    case "$ver" in *-dirty*) echo "Arsip: versi $ver belum di-commit, tidak diarsipkan"; exit 0 ;; esac
    d="$ARCH/$ver/$env"
    mkdir -p "$d"
    cp "$b/firmware.bin" "$d/"
    [ -f "$b/firmware.factory.bin" ] && cp "$b/firmware.factory.bin" "$d/"
    printf 'version=%s\nenv=%s\nsize=%s\nsha256=%s\nbuild=%s\n' "$ver" "$env" "$(stat -c %s "$d/firmware.bin")" \
      "$(sha256sum "$d/firmware.bin" | cut -d' ' -f1)" "$(date '+%Y-%m-%d %I:%M %p')" >"$d/manifest.txt"
    touch "$ARCH/$ver"
    echo "Arsip: $ver ($env) disimpan"
  done
fi

# Sisakan KEEP versi terbaru (urut waktu arsip)
ls -1dt "$ARCH"/*/ 2>/dev/null | tail -n +$((KEEP + 1)) | while read -r old; do
  rm -rf "$old"
  echo "Arsip: hapus versi lama $(basename "$old")"
done

[ "${ESP32_NO_GITHUB:-0}" = 1 ] && exit 0
url=$(git -C "$PROJ" remote get-url origin 2>/dev/null) || { echo "Arsip: remote origin belum ada, lewati GitHub"; exit 0; }

tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
cp -r "$ARCH"/. "$tmp/"
{
  echo "# Firmware ESP32 WiFi Repeater ($KEEP versi terbaru)"
  echo
  echo "Branch ini dibuat otomatis oleh \`tools/fw_archive.sh\` dan selalu ditimpa. Kode sumber ada di branch \`main\`."
  echo
  echo "| Versi | Env | Ukuran | SHA-256 (awal) | Build |"
  echo "|---|---|---|---|---|"
  for v in $(ls -1t "$ARCH"); do
    for m in "$ARCH/$v"/*/manifest.txt; do
      [ -f "$m" ] || continue
      e=$(sed -n 's/^env=//p' "$m"); s=$(sed -n 's/^size=//p' "$m"); h=$(sed -n 's/^sha256=//p' "$m"); t=$(sed -n 's/^build=//p' "$m")
      echo "| [$v]($v/$e) | $e | $s byte | \`${h:0:12}\` | $t |"
    done
  done
  echo
  echo "- \`firmware.bin\`: update lewat panel (Sistem → Unggah firmware manual) atau \`tools/update_app.sh\`. Pengaturan tetap aman."
  echo "- \`firmware.factory.bin\`: flash penuh unit baru lewat USB:"
  echo "  \`esptool --chip esp32 --port /dev/ttyUSB0 write-flash 0x0 firmware.factory.bin\` (menghapus pengaturan)."
} >"$tmp/README.md"
(
  cd "$tmp"
  git init -q -b "$BRANCH"
  git add -A
  git -c user.name="$(git -C "$PROJ" config user.name)" -c user.email="$(git -C "$PROJ" config user.email)" \
    commit -q -m "Firmware: $KEEP versi terbaru ($(ls -1t "$ARCH" | head -1))"
  git push -q -f "$url" "$BRANCH:$BRANCH"
)
echo "Arsip: branch $BRANCH di GitHub diperbarui ($(ls -1t "$ARCH" | tr '\n' ' '))"
