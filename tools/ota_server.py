#!/usr/bin/env python3
"""Server update firmware untuk ESP32 repeater (jalan di Pi, tanpa sudo).

- Menyajikan isi ~/esp32-ota secara read-only lewat HTTP port 8070:
    /<env>/manifest.txt   (version=, size=, sha256=, chip_id=)
    /<env>/firmware.bin
  Isi folder dibuat oleh tools/ota_publish.sh.
- Mengumumkan layanan mDNS "_esp32ota._tcp" lewat avahi-daemon (D-Bus), supaya ESP32 yang
  tersambung ke hotspot "Ap" bisa menemukan alamat Pi otomatis walaupun IP Pi berganti.
  Unit di belakang rantai mendapat alamat ini dari unit di atasnya (/updsrv).
- Mengumpulkan hasil tugas dari panel ESP32 (tombol "Kirim ke Pi"):
    POST /results       baris CSV dari ESP32: unit,id,firmware,waktu,tugas,parameter,hasil
    GET  /results       halaman tabel semua hasil (terbaru di atas), untuk membandingkan unit
    GET  /results.csv   unduh semua hasil (CSV)
  Disimpan di ~/esp32-results/results.csv (di luar folder firmware).
- Mining bersama + blockchain mini (lihat tools/pool_chain.py):
    GET /pool/work, POST /pool/submit, POST /pool/offline   dipakai tugas "Mining bersama (Pi)" di ESP32
    GET /pool, GET /chain[?uji=N], POST /pool/config, POST /chain/add   halaman untuk dilihat di browser
    GET /chain.json, /chain.csv, /pool/units.csv            unduh hasil mining
  Disimpan di ~/esp32-chain/. Hasil tugas yang dikirim ke /results juga ikut dicatat di blok berikutnya.

Jalankan sebagai layanan user:  systemctl --user enable --now esp32-ota.service
"""
import csv
import datetime
import functools
import html
import http.server
import io
import json
import os
import socketserver
import sys
import threading
from urllib.parse import parse_qs

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import pool_chain  # noqa: E402
import dompet_web  # noqa: E402

ROOT = os.path.expanduser(os.environ.get("ESP32_OTA_DIR", "~/esp32-ota"))
PORT = int(os.environ.get("ESP32_OTA_PORT", "8070"))
RESULTS = os.path.expanduser(os.environ.get("ESP32_RESULTS", "~/esp32-results/results.csv"))
SERVICE_NAME = "ESP32 repeater OTA"
HEADER = ["diterima", "ip", "unit", "id", "firmware", "waktu", "tugas", "parameter", "hasil"]
MAX_BODY = 32 * 1024
MAX_ROWS_PER_POST = 50
results_lock = threading.Lock()
POOL = pool_chain.Pool()


def read_results():
    if not os.path.exists(RESULTS):
        return []
    with results_lock, open(RESULTS, newline="", encoding="utf-8") as f:
        rows = list(csv.reader(f))
    return rows[1:] if rows and rows[0] == HEADER else rows


def is_demo(task):
    t = str(task).lower()
    return "demo" in t or "simulasi mining" in t


def append_results(ip, rows):
    os.makedirs(os.path.dirname(RESULTS), exist_ok=True)
    now = datetime.datetime.now().strftime("%Y-%m-%d %I:%M:%S %p")
    with results_lock:
        new = not os.path.exists(RESULTS)
        with open(RESULTS, "a", newline="", encoding="utf-8") as f:
            w = csv.writer(f)
            if new:
                w.writerow(HEADER)
            for r in rows:
                w.writerow([now, ip] + [str(x)[:300] for x in r[:7]])
    for r in rows:  # ikut dicatat di blok berikutnya (kecuali mining demo: latihan, tidak masuk rantai)
        if is_demo(r[4]):
            continue
        POOL.add_pending({"jenis": "hasil tugas", "unit": str(r[0])[:40], "tugas": str(r[4])[:48],
                          "waktu": str(r[3])[:32], "hasil": str(r[6])[:200]})


PAGE = """<!DOCTYPE html><html lang="id"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1"><title>Hasil tugas ESP32</title>
<style>body{{font-family:system-ui,sans-serif;background:#0f172a;color:#e2e8f0;margin:0;padding:16px}}
table{{border-collapse:collapse;width:100%;font-size:.85em}}td,th{{border-bottom:1px solid #334155;padding:6px;text-align:left;vertical-align:top}}
th{{color:#94a3b8}}a{{color:#93c5fd}}small{{color:#94a3b8}}select{{padding:6px;background:#1e293b;color:#e2e8f0;border:1px solid #334155}}</style></head>
<body><h1>&#129518; Hasil tugas ESP32</h1>
<p><small>{n} hasil dari {u} unit. Terbaru di atas. <a href="/results.csv">Unduh CSV</a></small></p>
<p>Saring tugas: <select onchange="location.search=this.value?'?tugas='+encodeURIComponent(this.value):''">{opts}</select></p>
<table><tr><th>Diterima</th><th>Unit</th><th>Firmware</th><th>Waktu di unit</th><th>Tugas</th><th>Parameter</th><th>Hasil</th></tr>{rows}</table>
</body></html>"""


class Handler(http.server.SimpleHTTPRequestHandler):
    # GET/HEAD file firmware tanpa daftar isi folder, plus /results.
    def list_directory(self, path):
        self.send_error(404)
        return None

    def log_message(self, fmt, *args):
        sys.stdout.write("%s %s\n" % (self.client_address[0], fmt % args))
        sys.stdout.flush()

    def _send(self, code, body, ctype, extra=None):
        data = body if isinstance(body, bytes) else body.encode("utf-8")
        self.send_response(code)
        self.send_header("Content-Type", ctype)
        self.send_header("Content-Length", str(len(data)))
        self.send_header("Cache-Control", "no-store")
        for k, v in (extra or {}).items():
            self.send_header(k, v)
        self.end_headers()
        self.wfile.write(data)

    def _kv(self, body):
        kv = {}
        for line in body.splitlines():
            k, sep, v = line.partition("=")
            if sep:
                kv[k.strip()] = v.strip()
        return kv

    def _body(self):
        try:
            n = int(self.headers.get("Content-Length", "0"))
        except ValueError:
            n = 0
        if n <= 0 or n > MAX_BODY:
            return None
        return self.rfile.read(n).decode("utf-8", "replace")

    def _cookie(self):
        for part in self.headers.get("Cookie", "").split(";"):
            k, _, v = part.strip().partition("=")
            if k == "dompet":
                return v
        return ""

    def _dompet(self, method, path, q, form):
        r = dompet_web.handle(POOL, method, path, q, form, self._cookie())
        if r is None:
            return False
        code, body, ctype, extra = r
        self._send(code, body, ctype, extra)
        return True

    def do_GET(self):
        path, _, query = self.path.partition("?")
        q = parse_qs(query)
        if path.startswith("/dompet") and self._dompet("GET", path, q, {}):
            return
        txt = "text/plain; charset=utf-8"
        if path == "/pool/work":
            try:
                hs = float(q.get("hs", ["0"])[0])
            except ValueError:
                hs = 0
            uid = q.get("id", [""])[0][:32]
            if not uid:
                return self._send(400, "id kosong", txt)
            return self._send(200, POOL.work(uid, q.get("name", [uid])[0][:40], hs, self.client_address[0],
                                             q.get("ssid", [""])[0][:32], q.get("fw", [""])[0][:40],
                                             q.get("addr", [""])[0][:44], q.get("own", [""])[0][:44],
                                             q.get("sta", [""])[0][:15], q.get("mo", [""])[0][:1]), txt)
        cors = {"Access-Control-Allow-Origin": "*"}
        if path == "/wallet":
            return self._send(200, POOL.wallet_page(), "text/html; charset=utf-8")
        if path == "/wallets.json":
            return self._send(200, json.dumps(POOL.wallets(), ensure_ascii=False), "application/json; charset=utf-8", cors)
        if path.startswith("/wallet/") and path.endswith(".json"):
            addr = path[8:-5]
            if not pool_chain.wallet.ADDR_RE.match(addr):
                return self._send(404, "{}", "application/json", cors)
            return self._send(200, json.dumps(POOL.wallet_info(addr), ensure_ascii=False), "application/json; charset=utf-8", cors)
        if path == "/wallet/tx.csv":
            return self._send(200, POOL.tx_csv(), "text/csv; charset=utf-8",
                              {"Content-Disposition": "attachment; filename=transfer-koin-esp32.csv"})
        if path == "/pool/status.json":
            return self._send(200, json.dumps(POOL.live_status(q.get("alamat", [""])[0][:44]), ensure_ascii=False),
                              "application/json; charset=utf-8", cors)
        if path == "/pool/node":
            return self._send(200, POOL.node_page(), "text/html; charset=utf-8")
        if path == "/pool":
            return self._send(200, POOL.pool_page(), "text/html; charset=utf-8")
        if path == "/chain":
            try:
                uji = int(q["uji"][0]) if "uji" in q else None
            except ValueError:
                uji = None
            try:
                hal = int(q.get("hal", ["1"])[0])
            except ValueError:
                hal = 1
            return self._send(200, POOL.chain_page(uji, q.get("apa", ["data"])[0], hal), "text/html; charset=utf-8")
        if path == "/chain.json":
            return self._send(200, POOL.chain_json(), "application/json; charset=utf-8",
                              {"Content-Disposition": "attachment; filename=blockchain-esp32.json"})
        if path == "/chain.csv":
            return self._send(200, POOL.chain_csv(), "text/csv; charset=utf-8",
                              {"Content-Disposition": "attachment; filename=blockchain-esp32.csv"})
        if path == "/pool/units.csv":
            return self._send(200, POOL.units_csv(), "text/csv; charset=utf-8",
                              {"Content-Disposition": "attachment; filename=mining-unit-esp32.csv"})
        if path == "/results.csv":
            buf = io.StringIO()
            w = csv.writer(buf)
            w.writerow(HEADER)
            w.writerows(read_results())
            return self._send(200, "﻿" + buf.getvalue(), "text/csv; charset=utf-8",
                              {"Content-Disposition": "attachment; filename=hasil-tugas-esp32.csv"})
        if path == "/results":
            want = parse_qs(query).get("tugas", [""])[0]
            rows = read_results()
            jobs = sorted({r[6] for r in rows if len(r) > 6})
            units = {r[2] for r in rows if len(r) > 2}
            shown = [r for r in rows if len(r) >= 9 and (not want or r[6] == want)]
            shown.reverse()
            esc = html.escape
            trs = "".join(
                "<tr><td>%s<br><small>%s</small></td><td>%s<br><small>%s</small></td><td>%s</td><td>%s</td>"
                "<td>%s</td><td>%s</td><td>%s</td></tr>"
                % (esc(r[0]), esc(r[1]), esc(r[2]), esc(r[3]), esc(r[4]), esc(r[5]), esc(r[6]), esc(r[7]), esc(r[8]))
                for r in shown[:1000]) or "<tr><td colspan=7>Belum ada hasil</td></tr>"
            opts = '<option value="">Semua</option>' + "".join(
                '<option%s>%s</option>' % (" selected" if j == want else "", esc(j)) for j in jobs)
            return self._send(200, PAGE.format(n=len(shown), u=len(units), opts=opts, rows=trs),
                              "text/html; charset=utf-8")
        return super().do_GET()

    def do_POST(self):
        path = self.path.partition("?")[0]
        txt = "text/plain; charset=utf-8"
        if path.startswith("/dompet/"):
            body = self._body() or ""
            form = {k: v[0] for k, v in parse_qs(body, keep_blank_values=True).items()}
            if self._dompet("POST", path, {}, form):
                return
        if path == "/tx":   # dari browser panel ESP32 (text/plain, tanpa preflight CORS)
            body = self._body()
            if body is None:
                return self._send(413, "status=tolak\nmsg=ukuran data tidak valid\n", txt, {"Access-Control-Allow-Origin": "*"})
            return self._send(200, POOL.submit_tx(self._kv(body), self.client_address[0]), txt,
                              {"Access-Control-Allow-Origin": "*"})
        if path in ("/pool/submit", "/pool/offline", "/pool/config", "/chain/add", "/pool/node"):
            body = self._body()
            if body is None:
                return self._send(413, "Ukuran data tidak valid", txt)
            ip = self.client_address[0]
            if path == "/pool/submit":
                try:
                    return self._send(200, POOL.submit(self._kv(body), ip), txt)
                except ValueError:
                    return self._send(400, "status=tolak\nmsg=angka tidak valid\n", txt)
            if path == "/pool/offline":
                try:
                    return self._send(200, POOL.offline(self._kv(body), ip), txt)
                except ValueError:
                    return self._send(400, "status=tolak\nmsg=angka tidak valid\n", txt)
            form = {k: v[0] for k, v in parse_qs(body).items()}
            if path == "/pool/node":
                POOL.node_action(form)
                return self._send(303, "", txt, {"Location": "/pool/node"})
            if path == "/pool/config":
                try:
                    POOL.set_zeros(int(form.get("zeros", "0") or 0), form.get("otomatis") == "1",
                                   float(form.get("menit", "") or POOL.block_min))
                except ValueError:
                    pass
                return self._send(303, "", txt, {"Location": "/pool"})
            note = form.get("catatan", "").strip()[:200]
            if note:
                POOL.add_pending({"jenis": "catatan", "isi": note, "dari": ip})
            return self._send(303, "", txt, {"Location": "/chain"})
        if path != "/results":
            return self.send_error(404)
        try:
            n = int(self.headers.get("Content-Length", "0"))
        except ValueError:
            n = 0
        if n <= 0 or n > MAX_BODY:
            return self._send(413, "Ukuran data tidak valid", "text/plain; charset=utf-8")
        body = self.rfile.read(n).decode("utf-8", "replace")
        rows = [r for r in csv.reader(io.StringIO(body)) if len(r) >= 7][:MAX_ROWS_PER_POST]
        if not rows:
            return self._send(400, "Tidak ada baris CSV yang valid", "text/plain; charset=utf-8")
        append_results(self.client_address[0], rows)
        print("Hasil: %d baris dari %s (%s)" % (len(rows), rows[0][0], self.client_address[0]), flush=True)
        return self._send(200, "ok %d" % len(rows), "text/plain; charset=utf-8")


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
    group = None if os.environ.get("ESP32_NO_MDNS") else publish_mdns()  # noqa: F841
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
            if not os.environ.get("ESP32_NO_MDNS"):
                group = publish_mdns()
    threading.Thread(target=refresh, daemon=True).start()
    print("Server update ESP32: http://0.0.0.0:%d/ dari %s, hasil tugas di %s" % (PORT, ROOT, RESULTS), flush=True)
    httpd.serve_forever()


if __name__ == "__main__":
    main()
