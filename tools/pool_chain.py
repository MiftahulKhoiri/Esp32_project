"""Mining bersama (pool) + blockchain mini untuk ESP32 repeater. Edukasi, TIDAK tersambung ke Bitcoin.

Dipakai oleh tools/ota_server.py (port 8070). Semua data disimpan di ~/esp32-chain/:
    chain.jsonl   satu blok per baris (rantai permanen)
    pool.json     pengaturan (target nol) + statistik per unit
    pending.json  data yang menunggu masuk blok berikutnya (hasil tugas, catatan, blok offline)

Cara kerja:
- Pi menyusun "pekerjaan": header blok 80 byte seperti Bitcoin (versi, hash blok sebelumnya, merkle,
  waktu, bits, nonce). Setiap unit mendapat header sendiri karena data blok diawali catatan "hadiah"
  atas nama unit itu, lalu rentang nonce sendiri (GET /pool/work). Unit melapor lewat POST /pool/submit.
- Blok sah kalau hash SHA-256 ganda header (ditulis terbalik seperti Bitcoin) diawali minimal <target>
  digit hex nol DAN hash blok sebelumnya masih ujung rantai. Kalau unit lain lebih dulu: "basi".
- "Merkle" di sini = SHA-256 ganda dari JSON data blok (bukan pohon merkle sungguhan) supaya mudah dicek.
- Unit yang tidak bisa menghubungi Pi menambang sendiri; blok offline-nya dikirim nanti lewat
  POST /pool/offline, diverifikasi, lalu dicatat sebagai data di blok berikutnya.

Halaman: /pool (statistik langsung), /chain (rantai + cek keaslian, ?uji=N simulasi pemalsuan).
Unduhan: /chain.json (bisa diverifikasi ulang), /chain.csv (per blok), /pool/units.csv (per unit).
"""
import csv
import datetime
import hashlib
import html
import io
import json
import os
import struct
import threading
import time

DIR = os.path.expanduser(os.environ.get("ESP32_CHAIN_DIR", "~/esp32-chain"))
CHAIN = os.path.join(DIR, "chain.jsonl")
STATE = os.path.join(DIR, "pool.json")
PENDING = os.path.join(DIR, "pending.json")
DEFAULT_ZEROS = 6
MAX_DATA = 20          # item data per blok (di luar catatan hadiah)
ACTIVE_SEC = 90        # unit dianggap aktif kalau melapor dalam 90 detik terakhir
JOB_REFRESH = 120      # pekerjaan diperbarui kalau ada data baru dan pekerjaan sudah berumur 2 menit
VERSION = 0x20000000
BITS = 0x1d00ffff      # hanya hiasan; target sebenarnya = jumlah digit nol


def sha256d(b):
    return hashlib.sha256(hashlib.sha256(b).digest()).digest()


def disp(h):
    """Hash ditulis terbalik seperti di Bitcoin (byte terakhir di depan), sama dengan firmware."""
    return h[::-1].hex()


def zeros_of(hx):
    return len(hx) - len(hx.lstrip("0"))


def canon(data):
    return json.dumps(data, sort_keys=True, separators=(",", ":"), ensure_ascii=False).encode("utf-8")


def merkle_of(data):
    return disp(sha256d(canon(data)))


def header(prev, merkle, t, nonce=None):
    b = (struct.pack("<I", VERSION) + bytes.fromhex(prev)[::-1] + bytes.fromhex(merkle)[::-1]
         + struct.pack("<II", t & 0xffffffff, BITS))
    if nonce is not None:
        b += struct.pack("<I", nonce & 0xffffffff)
    return b


def block_hash(b):
    return disp(sha256d(header(b["prev"], b["merkle"], b["time"], b["nonce"])))


def t12(ts=None):
    d = datetime.datetime.fromtimestamp(ts if ts else time.time())
    return d.strftime("%Y-%m-%d %I:%M:%S %p")


def validate(blocks):
    """Periksa setiap blok. Kembalikan daftar (blok, [masalah])."""
    out, prev = [], "0" * 64
    for b in blocks:
        errs = []
        if merkle_of(b["data"]) != b["merkle"]:
            errs.append("data tidak cocok dengan merkle (isi blok diubah)")
        h = block_hash(b)
        if h != b["hash"]:
            errs.append("hash tersimpan tidak cocok dengan header")
        if zeros_of(h) < b["target"]:
            errs.append("hash tidak memenuhi target %d nol (tidak ada kerja/proof-of-work)" % b["target"])
        if b["prev"] != prev:
            errs.append("prev tidak sama dengan hash blok sebelumnya (rantai putus)")
        cb = b["data"][0] if b["data"] else {}
        if cb.get("jenis") != "hadiah" or cb.get("id") != b.get("id") or cb.get("penambang") != b.get("penambang"):
            errs.append("identitas penemu tidak sama dengan catatan hadiah di dalam blok")
        out.append((b, errs))
        prev = b["hash"]
    return out


def _load_json(path, default):
    try:
        with open(path, encoding="utf-8") as f:
            return json.load(f)
    except (OSError, ValueError):
        return default


def _save_json(path, obj):
    tmp = path + ".tmp"
    with open(tmp, "w", encoding="utf-8") as f:
        json.dump(obj, f, ensure_ascii=False)
    os.replace(tmp, path)


class Pool:
    def __init__(self):
        os.makedirs(DIR, exist_ok=True)
        self.lock = threading.RLock()
        self.chain = []
        if os.path.exists(CHAIN):
            with open(CHAIN, encoding="utf-8") as f:
                self.chain = [json.loads(l) for l in f if l.strip()]
        st = _load_json(STATE, {})
        self.zeros = int(st.get("zeros", DEFAULT_ZEROS))
        self.units = st.get("units", {})
        self.offline_seen = set(st.get("offline_seen", []))
        self.pending = _load_json(PENDING, [])
        self.jobs = {}           # id -> pekerjaan (5 terakhir)
        self.job = None
        self.seq = int(time.time()) % 100000
        self.uid = 0
        self.tries_since = 0     # total percobaan semua unit sejak blok terakhir

    # ---------- penyimpanan ----------
    def _save_state(self):
        _save_json(STATE, {"zeros": self.zeros, "units": self.units,
                           "offline_seen": sorted(self.offline_seen)[-500:]})

    def _save_pending(self):
        _save_json(PENDING, self.pending)

    def tip(self):
        return self.chain[-1]["hash"] if self.chain else "0" * 64

    def add_pending(self, item):
        with self.lock:
            self.uid += 1
            item = dict(item)
            item["uid"] = "%d-%d" % (int(time.time() * 1000), self.uid)
            self.pending.append(item)
            self.pending = self.pending[-500:]
            self._save_pending()

    # ---------- pekerjaan ----------
    def _new_job(self):
        self.seq += 1
        j = {"id": str(self.seq), "height": len(self.chain) + 1, "prev": self.tip(),
             "data": list(self.pending[:MAX_DATA]), "time": int(time.time()), "zeros": self.zeros,
             "units": {}, "created": time.time()}
        self.jobs[j["id"]] = j
        for k in sorted(self.jobs, key=lambda k: self.jobs[k]["created"])[:-5]:
            del self.jobs[k]
        self.job = j
        return j

    def _current_job(self):
        j = self.job
        if (j is None or j["prev"] != self.tip() or j["zeros"] != self.zeros
                or (len(self.pending) and [d["uid"] for d in j["data"]] != [d["uid"] for d in self.pending[:MAX_DATA]]
                    and time.time() - j["created"] > JOB_REFRESH)):
            j = self._new_job()
        return j

    def _unit_part(self, j, uid, name, unit):
        u = j["units"].get(uid)
        if u is None:
            # Identitas penemu ada DI DALAM data yang di-hash (seperti coinbase Bitcoin): nama penemu
            # tidak bisa diganti tanpa merusak merkle, hash blok, dan semua blok sesudahnya.
            data = [{"jenis": "hadiah", "penambang": name, "id": uid, "hotspot": unit.get("ssid", ""),
                     "firmware": unit.get("fw", ""), "ip": unit.get("ip", "")}] + j["data"]
            u = {"data": data, "merkle": merkle_of(data), "pos": 0}
            j["units"][uid] = u
        return u

    def _touch(self, uid, name, ip):
        u = self.units.setdefault(uid, {"name": name, "tries": 0, "blocks": 0, "stale": 0, "offline": 0,
                                        "bestz": 0, "best": "", "hs": 0, "first": time.time()})
        u["name"] = name or u.get("name") or uid
        u["ip"] = ip
        u["last"] = time.time()
        return u

    def work(self, uid, name, hs, ip, ssid="", fw=""):
        with self.lock:
            unit = self._touch(uid, name, ip)
            unit["ssid"], unit["fw"] = ssid or unit.get("ssid", ""), fw or unit.get("fw", "")
            j = self._current_job()
            u = self._unit_part(j, uid, name, unit)
            # Potongan kerja kecil (~5 detik) supaya semua unit cepat pindah ke blok berikutnya
            # begitu ada unit yang menemukan blok; kiriman telat untuk tinggi yang sudah ditutup = "basi".
            count = int(hs * 5) if hs > 0 else 50000
            count = max(10000, min(count, 500000))
            pos = u["pos"]
            if (pos & 0xffffffff) + count > 0x100000000:       # jangan melewati batas nonce 32-bit
                pos = ((pos >> 32) + 1) << 32
            u["pos"] = pos + count
            ext, start = pos >> 32, pos & 0xffffffff
            hdr = header(j["prev"], u["merkle"], j["time"] + ext)
            return ("job=%s\next=%d\nhdr=%s\nstart=%d\ncount=%d\nzeros=%d\nheight=%d\n"
                    % (j["id"], ext, hdr.hex(), start, count, j["zeros"], j["height"]))

    def submit(self, kv, ip):
        uid = kv.get("id", "")[:32]
        name = kv.get("name", "")[:40]
        if not uid:
            return "status=tolak\nmsg=id kosong\n"
        with self.lock:
            unit = self._touch(uid, name, ip)
            tries = max(0, min(int(kv.get("tries", 0) or 0), 50_000_000))
            ms = max(1, int(kv.get("ms", 1) or 1))
            unit["tries"] += tries
            self.tries_since += tries
            unit["hs"] = round(tries * 1000.0 / ms, 1)
            bz = int(kv.get("bestz", 0) or 0)
            if bz > unit.get("bestz", 0):
                unit["bestz"], unit["best"] = bz, kv.get("best", "")[:64]
            res = "status=kerja\nheight=%d\n" % (len(self.chain) + 1)
            if "nonce" in kv:
                res = self._found(kv, uid, name, unit)
            self._save_state()
            return res

    def _found(self, kv, uid, name, unit):
        j = self.jobs.get(kv.get("job", ""))
        if j is None or uid not in j["units"]:
            unit["stale"] += 1
            return "status=basi\nmsg=pekerjaan sudah kedaluwarsa\n"
        u = j["units"][uid]
        ext, nonce = int(kv.get("ext", 0)), int(kv.get("nonce", 0))
        t = j["time"] + ext
        h = disp(sha256d(header(j["prev"], u["merkle"], t, nonce)))
        z = zeros_of(h)
        if z < j["zeros"]:
            return "status=tolak\nmsg=hash hanya %d nol, target %d\n" % (z, j["zeros"])
        if j["prev"] != self.tip():
            unit["stale"] += 1
            return "status=basi\nmsg=unit lain lebih dulu menemukan blok #%d\n" % j["height"]
        cb = u["data"][0]
        blk = {"height": len(self.chain) + 1, "time": t, "prev": j["prev"], "merkle": u["merkle"],
               "nonce": nonce, "target": j["zeros"], "hash": h, "nol": z, "penambang": cb["penambang"], "id": uid,
               "hotspot": cb.get("hotspot", ""), "firmware": cb.get("firmware", ""),
               "percobaan": self.tries_since, "percobaan_penemu": unit["tries"] - unit.get("tries_at_block", 0),
               "ditemukan": t12(), "data": u["data"]}
        self.chain.append(blk)
        with open(CHAIN, "a", encoding="utf-8") as f:
            f.write(json.dumps(blk, ensure_ascii=False) + "\n")
        used = {d["uid"] for d in u["data"] if "uid" in d}
        self.pending = [d for d in self.pending if d["uid"] not in used]
        self._save_pending()
        unit["blocks"] += 1
        for x in self.units.values():
            x["tries_at_block"] = x.get("tries", 0)
        self.tries_since = 0
        self.job = None
        print("Pool: blok #%d ditemukan %s, %s" % (blk["height"], name, h), flush=True)
        return "status=blok\nheight=%d\nhash=%s\n" % (blk["height"], h)

    def offline(self, kv, ip):
        """Blok yang ditemukan unit saat Pi mati. Diverifikasi lalu dicatat sebagai data blok berikutnya."""
        uid, name = kv.get("id", "")[:32], kv.get("name", "")[:40]
        try:
            hdr = bytes.fromhex(kv.get("hdr", ""))
        except ValueError:
            hdr = b""
        data = kv.get("data", "")[:200]
        claim = int(kv.get("zeros", 0) or 0)
        if len(hdr) != 80 or not uid:
            return "status=tolak\nmsg=header tidak valid\n"
        if hdr[36:68] != sha256d(data.encode("utf-8")):
            return "status=tolak\nmsg=merkle tidak cocok dengan data\n"
        h = disp(sha256d(hdr))
        z = zeros_of(h)
        if z < max(claim, 4):
            return "status=tolak\nmsg=hash hanya %d nol\n" % z
        with self.lock:
            unit = self._touch(uid, name, ip)
            if h in self.offline_seen:
                return "status=duplikat\n"
            self.offline_seen.add(h)
            unit["offline"] = unit.get("offline", 0) + 1
            t = int(kv.get("t", 0) or 0)
            self.add_pending({"jenis": "blok offline", "penambang": name, "id": uid, "hash": h, "nol": z,
                              "nonce": struct.unpack("<I", hdr[76:80])[0],
                              "waktu": t12(t) if t > 1700000000 else "jam unit belum sinkron", "data": data})
            self._save_state()
        print("Pool: blok offline dari %s diterima (%d nol)" % (name, z), flush=True)
        return "status=diterima\nhash=%s\n" % h

    def set_zeros(self, z):
        with self.lock:
            if 1 <= z <= 10:
                self.zeros = z
                self.job = None
                self._save_state()

    # ---------- unduhan ----------
    def chain_json(self):
        with self.lock:
            blocks = list(self.chain)
        return json.dumps({"keterangan": "Blockchain mini ESP32 (edukasi). hash = SHA-256 ganda header 80 byte "
                                         "(versi 0x20000000, prev, merkle, waktu, bits 0x1d00ffff, nonce; little-endian; "
                                         "hash ditulis terbalik). merkle = SHA-256 ganda JSON data "
                                         "(sort_keys, separators , :, ensure_ascii False), juga ditulis terbalik.",
                           "diunduh": t12(), "blok": blocks}, ensure_ascii=False, indent=1)

    def chain_csv(self):
        with self.lock:
            rows = validate(list(self.chain))
        buf = io.StringIO()
        w = csv.writer(buf)
        w.writerow(["tinggi", "waktu_blok", "ditemukan", "penambang", "id_unit", "hotspot", "firmware", "nonce",
                    "target_nol", "nol", "percobaan_pool", "percobaan_penemu", "hash", "prev_hash", "merkle",
                    "jumlah_data", "data", "valid"])
        for b, errs in rows:
            items = "; ".join(_item_text(d) for d in b["data"])
            w.writerow([b["height"], t12(b["time"]), b.get("ditemukan", ""), b["penambang"], b["id"],
                        b.get("hotspot", ""), b.get("firmware", ""), b["nonce"], b["target"], b["nol"],
                        b.get("percobaan", ""), b.get("percobaan_penemu", ""), b["hash"], b["prev"], b["merkle"],
                        len(b["data"]), items, "ya" if not errs else "TIDAK: " + "; ".join(errs)])
        return "﻿" + buf.getvalue()

    def units_csv(self):
        with self.lock:
            units = dict(self.units)
        buf = io.StringIO()
        w = csv.writer(buf)
        w.writerow(["unit", "id", "hotspot", "firmware", "ip", "terakhir_lapor", "kecepatan_kHs", "total_percobaan", "blok_ditemukan",
                    "blok_basi", "blok_offline", "nol_terbaik", "hash_terbaik"])
        for uid, u in sorted(units.items(), key=lambda kv: kv[1].get("name", "")):
            w.writerow([u.get("name", ""), uid, u.get("ssid", ""), u.get("fw", ""), u.get("ip", ""), t12(u.get("last", 0)), round(u.get("hs", 0) / 1000, 2),
                        u.get("tries", 0), u.get("blocks", 0), u.get("stale", 0), u.get("offline", 0),
                        u.get("bestz", 0), u.get("best", "")])
        return "﻿" + buf.getvalue()

    def scoreboard(self):
        """Papan skor dihitung dari rantai itu sendiri (bukan statistik), jadi ikut terlindungi hash."""
        score = {}
        for b in self.chain:
            k = b["id"]
            e = score.setdefault(k, {"name": b["penambang"], "id": k, "hotspot": b.get("hotspot", ""), "blocks": 0,
                                     "last": 0, "best": 0})
            e["name"], e["blocks"], e["last"] = b["penambang"], e["blocks"] + 1, b["height"]
            e["best"] = max(e["best"], b["nol"])
        return sorted(score.values(), key=lambda e: (-e["blocks"], e["last"]))

    def _score_html(self):
        medal = ["&#129351;", "&#129352;", "&#129353;"]
        rows = "".join(
            "<tr><td>%s</td><td>%s<br><small>%s%s</small></td><td><b>%d</b></td><td>#%d</td><td>%d</td></tr>"
            % (medal[i] if i < 3 else str(i + 1), html.escape(e["name"]), html.escape(e["id"]),
               (" &middot; " + html.escape(e["hotspot"])) if e["hotspot"] else "", e["blocks"], e["last"], e["best"])
            for i, e in enumerate(self.scoreboard()))
        return ("<h2>&#127942; Papan skor</h2><table><tr><th></th><th>Unit</th><th>Blok</th><th>Terakhir</th>"
                "<th>Nol terbaik</th></tr>%s</table>" % (rows or "<tr><td colspan=5>Belum ada blok</td></tr>"))

    # ---------- halaman ----------
    def pool_page(self):
        esc = html.escape
        with self.lock:
            now = time.time()
            units = sorted(self.units.items(), key=lambda kv: kv[1].get("name", ""))
            active = [u for _, u in units if now - u.get("last", 0) < ACTIVE_SEC]
            total = sum(u.get("hs", 0) for u in active)
            j = self.job
            height = len(self.chain) + 1
            recent = list(reversed(self.chain[-5:]))
            npend = len(self.pending)
            zeros = self.zeros
            since = self.tries_since
        expect = 16 ** zeros
        eta = _dur(expect / total) if total > 0 else "-"
        rows = "".join(
            "<tr><td><span class=dot style='background:%s'></span>%s<br><small>%s</small></td><td>%s</td>"
            "<td>%s</td><td>%s</td><td>%d</td><td>%d / %d</td><td>%s</td></tr>"
            % ("#22c55e" if now - u.get("last", 0) < ACTIVE_SEC else "#64748b", esc(u.get("name", "")), esc(uid),
               "%.1f kH/s" % (u.get("hs", 0) / 1000) if now - u.get("last", 0) < ACTIVE_SEC else "diam",
               _grp(u.get("tries", 0)), "%d" % u.get("bestz", 0), u.get("blocks", 0), u.get("stale", 0),
               u.get("offline", 0), esc(t12(u.get("last", 0)).split(" ", 1)[1]))
            for uid, u in units) or "<tr><td colspan=7>Belum ada unit. Jalankan tugas \"Mining bersama (Pi)\" di panel ESP32 (tab Alat).</td></tr>"
        blks = "".join(
            "<tr><td>#%d</td><td class=mono>%s&hellip;</td><td>%s</td><td>%d</td><td>%s</td></tr>"
            % (b["height"], b["hash"][:20], esc(b["penambang"]), len(b["data"]) - 1, esc(t12(b["time"])))
            for b in recent) or "<tr><td colspan=5>Belum ada blok</td></tr>"
        opts = "".join("<option%s>%d</option>" % (" selected" if z == zeros else "", z) for z in range(1, 11))
        body = """<h1>&#9935;&#65039; Mining bersama</h1>
<div class=grid>
<div class=box><b>%.1f kH/s</b><small>kecepatan total</small></div>
<div class=box><b>%d</b><small>unit aktif</small></div>
<div class=box><b>#%d</b><small>blok yang dicari</small></div>
<div class=box><b>%d nol</b><small>target</small></div>
<div class=box><b>%s</b><small>perkiraan per blok</small></div>
<div class=box><b>%s</b><small>percobaan blok ini</small></div>
</div>
<p><small>Data menunggu masuk blok: %d. Pekerjaan: %s. Halaman diperbarui tiap 5 detik.</small></p>
%s
<h2>Unit</h2><table><tr><th>Unit</th><th>Kecepatan</th><th>Percobaan</th><th>Nol terbaik</th><th>Blok</th><th>Basi / offline</th><th>Lapor</th></tr>%s</table>
<h2>Blok terbaru</h2><table><tr><th>Tinggi</th><th>Hash</th><th>Penambang</th><th>Data</th><th>Waktu</th></tr>%s</table>
<form method=post action=/pool/config><p>Target nol: <select name=zeros>%s</select> <button>Simpan</button>
<small>Setiap tambah 1 nol = 16x lebih lama.</small></p></form>
<p>Unduh: <a href=/chain.json>rantai (JSON)</a> &middot; <a href=/chain.csv>rantai (CSV)</a> &middot; <a href=/pool/units.csv>statistik unit (CSV)</a></p>""" % (
            total / 1000, len(active), height, zeros, eta, _grp(since), npend,
            ("#%s, %d data" % (j["id"], len(j["data"]))) if j else "belum dibuat", self._score_html(), rows, blks, opts)
        return _page("Mining bersama", body, refresh=5)

    def chain_page(self, uji=None, apa="data"):
        esc = html.escape
        with self.lock:
            blocks = json.loads(json.dumps(self.chain))
            pending = list(self.pending)
        note = ""
        if uji is not None and 1 <= uji <= len(blocks):
            b = blocks[uji - 1]
            if apa == "penemu":   # mengaku-aku sebagai penemu blok
                b["data"][0]["penambang"] = b["penambang"] = "unit-palsu"
                b["data"][0]["id"] = b["id"] = "000000000000"
            else:
                target = next((d for d in b["data"] if d.get("jenis") != "hadiah"), b["data"][0])
                key = "hasil" if "hasil" in target else "isi" if "isi" in target else "penambang"
                target[key] = str(target.get(key, "")) + " (DIUBAH)"
            b["merkle"] = merkle_of(b["data"])   # pemalsu menghitung ulang merkle dan hash...
            b["hash"] = block_hash(b)            # ...tapi tidak menambang ulang
            note = ("<div class=warn>&#129514; Simulasi (tidak disimpan): %s blok #%d diubah, merkle dan hash dihitung "
                    "ulang tanpa menambang. Akibatnya hash blok itu tidak memenuhi target, dan blok sesudahnya menunjuk "
                    "ke hash lama sehingga rantai putus. Pemalsu harus menambang ulang blok itu DAN semua blok sesudahnya. "
                    "<a href=/chain>Kembali ke rantai asli</a></div>" % ("penemu" if apa == "penemu" else "data", uji))
        res = validate(blocks)
        bad = [b["height"] for b, e in res if e]
        status = ("<div class=ok>&#9989; Rantai valid: %d blok, semua hash dan sambungan cocok.</div>" % len(res)
                  if not bad else "<div class=bad>&#10060; Rantai rusak di blok #%s</div>" % ", #".join(map(str, bad)))
        cards = []
        for b, errs in reversed(res):
            items = "".join("<li>%s</li>" % esc(_item_text(d)) for d in b["data"])
            cards.append(
                "<div class='blk %s'><div class=bh><b>%s Blok #%d</b><small>%s</small></div>"
                "<div class=kv><span>Hash</span><code>%s</code><span>Prev</span><code>%s</code>"
                "<span>Merkle</span><code>%s</code><span>Nonce</span><code>%s</code>"
                "<span>Target</span><code>%d nol (dapat %d), %s percobaan pool</code>"
                "<span>Penemu</span><code>&#127942; %s</code></div>"
                "<ul>%s</ul>%s</div>"
                % ("bad" if errs else "", "&#10060;" if errs else "&#9989;", b["height"], esc(t12(b["time"])),
                   b["hash"], b["prev"], b["merkle"], _grp(b["nonce"]), b["target"], zeros_of(b["hash"]),
                   _grp(b.get("percobaan", 0)),
                   esc("%s (ID %s%s%s)" % (b["penambang"], b["id"], ", hotspot " + b["hotspot"] if b.get("hotspot") else "",
                                           ", fw " + b["firmware"] if b.get("firmware") else "")), items,
                   "".join("<p class=err>%s</p>" % esc(e) for e in errs)))
        pend = "".join("<li>%s</li>" % esc(_item_text(d)) for d in pending[:20]) or "<li>kosong</li>"
        uji_opts = "".join("<option>%d</option>" % b["height"] for b in self.chain)
        body = """<h1>&#9939;&#65039; Blockchain mini</h1>%s%s
<p>Unduh: <a href=/chain.json>JSON (bisa diverifikasi ulang)</a> &middot; <a href=/chain.csv>CSV per blok</a> &middot;
<a href=/pool/units.csv>statistik unit (CSV)</a> &middot; <a href=/pool>halaman mining</a></p>
<form method=get action=/chain><p>Uji pemalsuan: ubah <select name=apa><option value=data>data</option><option value=penemu>penemu</option></select>
blok <select name=uji>%s</select> <button>Simulasikan</button></p></form>
<form method=post action=/chain/add><p>Tambah catatan ke blok berikutnya:<br><input name=catatan maxlength=200 placeholder="mis. Tes rantai 5 unit">
<button>Tambah</button></p></form>
<details><summary>Data menunggu blok berikutnya (%d)</summary><ul>%s</ul></details>
%s
<h2>Blok</h2>%s""" % (note, status, uji_opts or "<option disabled>belum ada blok</option>", len(pending), pend, self._score_html(),
         "".join(cards) or "<p>Belum ada blok. Jalankan \"Mining bersama (Pi)\" di panel ESP32.</p>")
        return _page("Blockchain mini", body)


def _item_text(d):
    j = d.get("jenis", "")
    if j == "hadiah":
        return "Hadiah penemu: %s (ID %s%s%s)" % (d.get("penambang", ""), d.get("id", ""),
                                                   ", hotspot " + d["hotspot"] if d.get("hotspot") else "",
                                                   ", fw " + d["firmware"] if d.get("firmware") else "")
    if j == "hasil tugas":
        return "Hasil tugas %s dari %s (%s): %s" % (d.get("tugas", ""), d.get("unit", ""), d.get("waktu", ""), d.get("hasil", ""))
    if j == "catatan":
        return "Catatan: %s" % d.get("isi", "")
    if j == "blok offline":
        return "Blok offline dari %s, %d nol, %s: %s" % (d.get("penambang", ""), d.get("nol", 0), d.get("waktu", ""), d.get("hash", ""))
    return json.dumps(d, ensure_ascii=False)


def _grp(n):
    return "{:,}".format(int(n)).replace(",", ".")


def _dur(s):
    if s < 120:
        return "%.0f dtk" % s
    if s < 7200:
        return "%.0f mnt" % (s / 60)
    if s < 172800:
        return "%.1f jam" % (s / 3600)
    return "%.0f hari" % (s / 86400)


def _page(title, body, refresh=None):
    return ("""<!DOCTYPE html><html lang="id"><head><meta charset="utf-8">%s
<meta name="viewport" content="width=device-width,initial-scale=1"><title>%s</title>
<style>body{font-family:system-ui,sans-serif;background:#0f172a;color:#e2e8f0;margin:0;padding:16px;max-width:1000px}
a{color:#93c5fd}small{color:#94a3b8}table{border-collapse:collapse;width:100%%;font-size:.85em}
td,th{border-bottom:1px solid #334155;padding:6px;text-align:left;vertical-align:top}th{color:#94a3b8}
.grid{display:grid;grid-template-columns:repeat(auto-fill,minmax(140px,1fr));gap:8px}
.box{background:#1e293b;border-radius:10px;padding:10px}.box b{display:block;font-size:1.3em}
.dot{display:inline-block;width:8px;height:8px;border-radius:50%%;margin-right:6px}
.mono,code{font-family:ui-monospace,monospace;font-size:.85em;overflow-wrap:anywhere}
.blk{background:#1e293b;border-radius:10px;padding:10px;margin:10px 0;border-left:4px solid #22c55e}
.blk.bad{border-left-color:#ef4444}.bh{display:flex;justify-content:space-between;gap:8px;flex-wrap:wrap}
.kv{display:grid;grid-template-columns:90px 1fr;gap:2px 8px;margin:6px 0;font-size:.9em}.kv span{color:#94a3b8}
ul{margin:4px 0;padding-left:20px;font-size:.9em}.err{color:#fca5a5;margin:4px 0}
.ok,.bad.blk,.warn,div.bad{border-radius:10px;padding:10px;margin:8px 0}.ok{background:#14532d}div.bad:not(.blk){background:#7f1d1d}
.warn{background:#78350f}input,select,button{padding:6px;background:#1e293b;color:#e2e8f0;border:1px solid #334155;border-radius:6px}
input{width:min(100%%,420px)}</style></head><body>%s
<p><small>Edukasi: meniru proof-of-work Bitcoin, tidak tersambung ke jaringan Bitcoin. <a href=/results>Hasil tugas</a></small></p>
</body></html>""" % ('<meta http-equiv="refresh" content="%d">' % refresh if refresh else "", title, body))
