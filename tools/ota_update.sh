#!/usr/bin/env bash
# Update firmware ESP32 repeater lewat jaringan (OTA web, firmware v2 ke atas).
#
# Pakai:
#   bash ~/esp32-tools/ota_update.sh [-p PASSWORD_ADMIN] [-f firmware.bin] [-b] [-F] IP1 [IP2 ...]
#
#   -p  password admin panel (bawaan: $ESP_ADMIN_PASS), sama untuk semua unit
#   -f  pakai file firmware ini untuk semua unit (bawaan: dipilih otomatis sesuai chip,
#       dari ~/esp32_repeater/.pio/build/<env>/firmware.bin)
#   -b  build dulu firmware untuk env yang dibutuhkan sebelum mengunggah
#   -F  paksa unggah walaupun versi unit sudah sama
#
# Urutan IP penting: tulis unit TERJAUH dari Pi lebih dulu, unit tempat Pi tersambung paling akhir.
# Contoh (Pi tersambung ke hotspot ESP32_Repeater5, rantai 1->2->3->4->5):
#   bash ~/esp32-tools/ota_update.sh -b -p rahasia 10.10.10.1 10.10.11.1 10.10.12.1 10.10.13.1 10.10.14.1
#
# Catatan:
# - Unit yang masih firmware v1 (tanpa OTA) harus di-flash sekali lewat USB dulu.
# - Unit yang masih memakai password admin bawaan harus diganti dulu lewat panel.
# - Uji dulu di SATU unit sebelum semua (lihat ATURAN_PENGEMBANGAN.md).

set -u
PROJ="$HOME/esp32_repeater"
PIO="$HOME/.platformio/penv/bin/pio"
PASS="${ESP_ADMIN_PASS:-}"
FW=""
BUILD=0
FORCE=0

usage() { sed -n '2,21p' "$0" | sed 's/^# \{0,1\}//'; exit 1; }

while getopts "p:f:bFh" o; do
  case "$o" in
    p) PASS="$OPTARG" ;;
    f) FW="$OPTARG" ;;
    b) BUILD=1 ;;
    F) FORCE=1 ;;
    *) usage ;;
  esac
done
shift $((OPTIND - 1))
[ $# -ge 1 ] || usage
[ -z "$FW" ] || [ -f "$FW" ] || { echo "File $FW tidak ada"; exit 1; }
if [ -z "$PASS" ]; then read -r -s -p "Password admin panel: " PASS; echo; fi

# curl dengan password lewat stdin (tidak terlihat di daftar proses)
ccurl() { printf 'user = "admin:%s"\n' "$PASS" | curl -s -K - "$@"; }

jget() { python3 -c 'import json,sys
try: print(json.load(sys.stdin).get(sys.argv[1],""))
except Exception: print("")' "$1"; }

env_for_chip() {
  case "$1" in
    ESP32-S3*) echo esp32s3 ;;
    ESP32-C3*) echo esp32c3 ;;
    ESP32-S2*|ESP32-C6*|ESP32-H2*|ESP32-P4*) echo "" ;;
    ESP32*) echo esp32 ;;
    *) echo "" ;;
  esac
}

declare -A BUILT
ok=0; fail=0; skip=0
for ip in "$@"; do
  echo "=== $ip ==="
  st=$(ccurl -m 6 -w '\n%{http_code}' "http://$ip/status")
  code=$(tail -n1 <<<"$st"); body=$(sed '$d' <<<"$st")
  case "$code" in
    200) ;;
    401) echo "  Password admin salah"; fail=$((fail+1)); continue ;;
    403) echo "  Ditolak: $body"; fail=$((fail+1)); continue ;;
    *) echo "  Tidak bisa dihubungi (HTTP $code)"; fail=$((fail+1)); continue ;;
  esac
  chip=$(jget chip <<<"$body"); old=$(jget fw <<<"$body"); name=$(jget ap_ssid <<<"$body")
  csrf=$(jget csrf <<<"$body")
  if [ -z "$old" ] || [ -z "$csrf" ]; then
    echo "  $name memakai firmware lama tanpa OTA. Flash sekali lewat USB dulu."; fail=$((fail+1)); continue
  fi
  bin="$FW"; newver=""
  if [ -z "$bin" ]; then
    env=$(env_for_chip "$chip")
    [ -n "$env" ] || { echo "  Chip $chip belum didukung"; fail=$((fail+1)); continue; }
    if [ "$BUILD" = 1 ] && [ -z "${BUILT[$env]:-}" ]; then
      echo "  Build env $env..."
      (cd "$PROJ" && "$PIO" run -e "$env" >/tmp/ota_build_$env.log 2>&1) \
        || { echo "  Build gagal, lihat /tmp/ota_build_$env.log"; exit 1; }
      BUILT[$env]=1
    fi
    bin="$PROJ/.pio/build/$env/firmware.bin"
    [ -f "$bin" ] || { echo "  $bin belum ada. Jalankan dengan -b atau build dulu."; fail=$((fail+1)); continue; }
    verfile="$(dirname "$bin")/fw_version.txt"
    [ -f "$verfile" ] && newver=$(tr -d '\n' <"$verfile")
  fi
  if [ -n "$newver" ] && [ "$newver" = "$old" ] && [ "$FORCE" = 0 ]; then
    echo "  $name sudah v$old, dilewati (pakai -F untuk memaksa)"; skip=$((skip+1)); continue
  fi
  case "$newver" in *-dirty*) echo "  PERINGATAN: firmware dibuild dari kode yang belum di-commit ($newver)";; esac
  size=$(stat -c %s "$bin")
  echo "  $name, chip $chip, v$old -> ${newver:-$(basename "$bin")} ($size byte)"
  up=$(ccurl -m 240 -o /tmp/ota_resp.html -w '%{http_code}' \
        -H "X-CSRF-Token: $csrf" -H "X-FW-Size: $size" -F "firmware=@$bin" "http://$ip/update")
  if [ "$up" != "200" ]; then
    echo "  GAGAL (HTTP $up): $(sed 's/<[^>]*>/ /g' /tmp/ota_resp.html | tr -s ' ' | head -c 300)"
    fail=$((fail+1)); continue
  fi
  echo -n "  Terpasang, menunggu restart"
  sleep 5
  back=""; state=""
  for _ in $(seq 1 30); do
    if b2=$(ccurl -m 3 "http://$ip/status"); then
      back=$(jget fw <<<"$b2"); state=$(jget ota <<<"$b2")
      [ -n "$back" ] && break
    fi
    echo -n "."; sleep 2
  done
  echo
  if [ -z "$back" ]; then
    echo "  Unit belum kembali dalam 65 detik (mungkin Pi ikut terputus). Cek manual."; fail=$((fail+1))
  elif [ "$back" = "$old" ] && [ "$FORCE" = 0 ]; then
    echo "  Versi tidak berubah (v$back). Kemungkinan rollback, cek panel."; fail=$((fail+1))
  else
    echo "  OK, sekarang v$back (status OTA: $state; jadi 'ok' setelah lolos uji kesehatan)"; ok=$((ok+1))
  fi
done
echo "Selesai: $ok berhasil, $skip dilewati, $fail gagal."
[ "$fail" = 0 ]
