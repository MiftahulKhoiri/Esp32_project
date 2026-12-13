#!/usr/bin/env bash
# Siapkan Raspberry Pi (atau Linux lain berbasis Debian) untuk proyek ESP32 WiFi Repeater:
#   - PlatformIO (build firmware), esptool (flash lewat USB)
#   - skrip flash/OTA di ~/esp32-tools
#   - server update firmware (systemd user service esp32-ota, port 8070, mDNS _esp32ota._tcp)
#
# Pakai (dari folder repo):   bash tools/setup_pi.sh
# Aman dijalankan berulang kali. Skrip ini TIDAK memakai sudo; kalau ada yang butuh sudo,
# perintahnya ditampilkan supaya kamu jalankan sendiri, lalu jalankan skrip ini lagi.
set -eu
PROJ="$(cd "$(dirname "$0")/.." && pwd)"
TOOLS="$HOME/esp32-tools"
PIO="$HOME/.platformio/penv/bin/pio"
ok() { echo "  [ok] $*"; }
todo() { echo "  [PERLU] $*"; NEED=1; }
NEED=0

echo "== 1. Paket sistem"
missing=""
for p in git python3 python3-venv python3-dbus python3-cryptography avahi-daemon curl; do
  dpkg -s "$p" >/dev/null 2>&1 || missing="$missing $p"
done
if [ -n "$missing" ]; then
  todo "pasang paket:  sudo apt update && sudo apt install -y$missing"
else
  ok "git, python3, python3-venv, python3-dbus, python3-cryptography, avahi-daemon, curl"
fi
if id -nG | tr ' ' '\n' | grep -qx dialout; then
  ok "user $USER ada di grup dialout (akses port USB)"
else
  todo "akses port USB:  sudo usermod -aG dialout $USER   (lalu logout/login)"
fi
if [ "$(loginctl show-user "$USER" -p Linger --value 2>/dev/null)" = "yes" ]; then
  ok "linger aktif (server update tetap jalan tanpa login)"
else
  todo "server update jalan tanpa login:  sudo loginctl enable-linger $USER"
fi
if [ "$NEED" = 1 ]; then
  echo
  echo "Jalankan perintah [PERLU] di atas, lalu ulangi: bash tools/setup_pi.sh"
  exit 1
fi

echo "== 2. PlatformIO"
if [ -x "$PIO" ]; then
  ok "$("$PIO" --version)"
else
  curl -fsSL -o /tmp/get-platformio.py \
    https://raw.githubusercontent.com/platformio/platformio-core-installer/master/get-platformio.py
  python3 /tmp/get-platformio.py
  ok "PlatformIO terpasang di ~/.platformio"
fi

echo "== 3. esptool + skrip flash di $TOOLS"
mkdir -p "$TOOLS"
[ -x "$TOOLS/.venv/bin/esptool" ] || { python3 -m venv "$TOOLS/.venv" && "$TOOLS/.venv/bin/pip" install -q esptool; }
ok "esptool $("$TOOLS/.venv/bin/esptool" version 2>/dev/null | tail -1)"
cp "$PROJ/tools/update_app.sh" "$PROJ/tools/ota_update.sh" "$TOOLS/"
ok "update_app.sh dan ota_update.sh disalin ke $TOOLS"

echo "== 4. Server update firmware"
mkdir -p "$HOME/esp32-ota" "$HOME/esp32-results"
mkdir -p "$HOME/.config/systemd/user"
sed "s#%h/esp32_repeater#$PROJ#" "$PROJ/tools/esp32-ota.service" > "$HOME/.config/systemd/user/esp32-ota.service"
export XDG_RUNTIME_DIR="${XDG_RUNTIME_DIR:-/run/user/$(id -u)}"
systemctl --user daemon-reload
systemctl --user enable --now esp32-ota.service >/dev/null 2>&1
systemctl --user restart esp32-ota.service
up=0
for i in 1 2 3 4 5 6 7 8 9 10; do
  sleep 1
  curl -fs -o /dev/null "http://127.0.0.1:8070/results" && { up=1; break; }
done
if [ "$up" = 1 ]; then
  ok "server update jalan: http://$(hostname -I | awk '{print $1}'):8070/  (log: journalctl --user -u esp32-ota -f)"
else
  echo "  [GAGAL] server update tidak menjawab, cek: journalctl --user -u esp32-ota -n 50"
  exit 1
fi

echo
echo "Selesai. Langkah berikutnya (lihat README.md):"
echo "  build          : $PIO run -e esp32"
echo "  flash pertama  : $PIO run -e esp32 -t upload"
echo "  terbitkan      : bash tools/ota_publish.sh esp32"
