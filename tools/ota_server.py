#!/usr/bin/env python3
"""Server update firmware untuk ESP32 repeater (jalan di Pi, tanpa sudo).

- Menyajikan isi ~/esp32-ota secara read-only lewat HTTP port 8070:
    /<env>/manifest.txt   (version=, size=, sha256=, chip_id=)
    /<env>/firmware.bin
  Isi folder dibuat oleh tools/ota_publish.sh.
- Mengumumkan layanan mDNS "_esp32ota._tcp" lewat avahi-daemon (D-Bus), supaya ESP32 yang
  tersambung ke hotspot "Ap" bisa menemukan alamat Pi otomatis walaupun IP Pi berganti.
  Unit di belakang rantai mendapat alamat ini dari unit di atasnya (/updsrv).

Jalankan sebagai layanan user:  systemctl --user enable --now esp32-ota.service
"""
import functools
import http.server
import os
import socketserver
import sys
import threading

ROOT = os.path.expanduser(os.environ.get("ESP32_OTA_DIR", "~/esp32-ota"))
PORT = int(os.environ.get("ESP32_OTA_PORT", "8070"))
SERVICE_NAME = "ESP32 repeater OTA"


class Handler(http.server.SimpleHTTPRequestHandler):
    # Hanya GET/HEAD file; tidak ada daftar isi folder.
    def list_directory(self, path):
        self.send_error(404)
        return None

    def log_message(self, fmt, *args):
        sys.stdout.write("%s %s\n" % (self.client_address[0], fmt % args))
        sys.stdout.flush()


class Server(socketserver.ThreadingMixIn, http.server.HTTPServer):
    daemon_threads = True
    allow_reuse_address = True


def publish_mdns():
    """Daftarkan layanan ke avahi lewat D-Bus. Kalau gagal, server HTTP tetap jalan
    (ESP32 masih bisa menemukan Pi lewat nama raspberrypi.local)."""
    try:
        import dbus
        bus = dbus.SystemBus()
        server = dbus.Interface(bus.get_object("org.freedesktop.Avahi", "/"), "org.freedesktop.Avahi.Server")
        group = dbus.Interface(bus.get_object("org.freedesktop.Avahi", server.EntryGroupNew()),
                               "org.freedesktop.Avahi.EntryGroup")
        # interface -1 (semua), protocol 0 (IPv4)
        group.AddService(-1, 0, dbus.UInt32(0), SERVICE_NAME, "_esp32ota._tcp", "", "",
                         dbus.UInt16(PORT), [b"path=/"])
        group.Commit()
        print("mDNS: layanan _esp32ota._tcp port %d diumumkan" % PORT, flush=True)
        return group  # simpan referensi supaya pendaftaran tidak hilang
    except Exception as e:  # noqa: BLE001
        print("mDNS: gagal mengumumkan layanan (%s); pakai raspberrypi.local" % e, flush=True)
        return None


def main():
    os.makedirs(ROOT, exist_ok=True)
    handler = functools.partial(Handler, directory=ROOT)
    httpd = Server(("0.0.0.0", PORT), handler)
    group = publish_mdns()  # noqa: F841
    # Avahi bisa restart (mis. jaringan berganti); umumkan ulang tiap 10 menit.
    def refresh():
        nonlocal group
        while True:
            threading.Event().wait(600)
            try:
                if group is not None:
                    group.Reset()
            except Exception:  # noqa: BLE001
                pass
            group = publish_mdns()
    threading.Thread(target=refresh, daemon=True).start()
    print("Server update ESP32: http://0.0.0.0:%d/ dari %s" % (PORT, ROOT), flush=True)
    httpd.serve_forever()


if __name__ == "__main__":
    main()
