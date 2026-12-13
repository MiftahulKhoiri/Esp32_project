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

import pi_wallet
import wallet

DIR = os.path.expanduser(os.environ.get("ESP32_CHAIN_DIR", "~/esp32-chain"))
CHAIN = os.path.join(DIR, "chain.jsonl")
STATE = os.path.join(DIR, "pool.json")
PENDING = os.path.join(DIR, "pending.json")
TXLOG = os.path.join(DIR, "tx_ditolak.jsonl")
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


def validate(blocks, ledger=None):
    """Periksa setiap blok (hash, kerja, sambungan, penemu, hadiah, transfer). Kembalikan daftar (blok, [masalah]).
    ledger (wallet.Ledger) ikut diisi: saldo dihitung dari rantai."""
    out, prev = [], "0" * 64
    led = ledger if ledger is not None else wallet.Ledger()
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
        if b.get("sig") and not wallet.verify(b.get("pub", ""), "POOL|%s|%s|%d|%d|%s" % (
                b["id"], b.get("job", ""), b.get("ext", 0), b["nonce"], b.get("payto_ttd", cb.get("alamat", ""))), b["sig"]):
            errs.append("tanda tangan penemu tidak sah")
        errs += led.apply_block(b)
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
        self.utama = st.get("utama", "")          # alamat dompet utama di Pi (penerima hadiah bawaan)
        self.wallets_store = pi_wallet.Store(DIR)
        self.owner = st.get("pemilik", "")        # akun pertama yang mendaftar
        self.reg_code = st.get("kode_daftar", "")  # kode pendaftaran akun berikutnya (dibuat setelah akun pertama)
        self.pending = _load_json(PENDING, [])
        self.jobs = {}           # id -> pekerjaan (5 terakhir)
        self.job = None
        self.seq = int(time.time()) % 100000
        self.uid = 0
        self.tries_since = 0     # total percobaan semua unit sejak blok terakhir
        self._ledger = None
        self.rejected = []
        if os.path.exists(TXLOG):
            with open(TXLOG, encoding="utf-8") as f:
                self.rejected = [json.loads(l) for l in f if l.strip()][-50:]

    # ---------- penyimpanan ----------
    def _save_state(self):
        _save_json(STATE, {"zeros": self.zeros, "units": self.units, "utama": self.utama, "pemilik": self.owner, "kode_daftar": self.reg_code,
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
            cb = {"jenis": "hadiah", "penambang": name, "id": uid, "hotspot": unit.get("ssid", ""),
                  "firmware": unit.get("fw", ""), "ip": unit.get("ip", "")}
            pay = self.payout(unit)
            if pay:
                cb["alamat"], cb["koin"] = pay, wallet.REWARD
            data = [cb] + j["data"]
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

    def work(self, uid, name, hs, ip, ssid="", fw="", addr="", own="", sta="", mo=""):
        with self.lock:
            unit = self._touch(uid, name, ip)
            if unit.get("kicked"):
                return "stop=1\nmsg=unit ini dikeluarkan dari mining bersama oleh pemilik Pi\n"
            name = unit.get("alias") or name
            unit["ssid"], unit["fw"] = ssid or unit.get("ssid", ""), fw or unit.get("fw", "")
            if wallet.ADDR_RE.match(addr):
                unit["addr"] = addr          # penerima hadiah (bisa dompet pemilik)
            if wallet.ADDR_RE.match(own):
                unit["own"] = own            # dompet unit sendiri
            if sta and len(sta) <= 15 and all(c.isdigit() or c == "." for c in sta):
                unit["sta"] = sta            # IP unit di jaringan sumbernya
            if mo in ("0", "1"):
                unit["mo"] = mo == "1"       # mode khusus mining (hotspot mati)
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
            if unit.get("kicked"):
                return "status=tolak\nmsg=unit dikeluarkan dari pool\n"
            name = unit.get("alias") or name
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

    def payout(self, unit):
        """Alamat penerima hadiah: alamat yang diatur di node (kalau berbeda dari dompet node sendiri),
        selain itu dompet utama di Pi, selain itu dompet node."""
        addr, own = unit.get("addr", ""), unit.get("own", "")
        if addr and own and addr != own:
            return addr
        return self.utama or addr

    def new_reg_code(self):
        import secrets
        with self.lock:
            self.reg_code = "%06d" % secrets.randbelow(1000000)
            self._save_state()
        print("Dompet: kode pendaftaran akun baru = %s" % self.reg_code, flush=True)
        return self.reg_code

    def set_owner(self, name):
        with self.lock:
            self.owner = name
            self._save_state()
        if not self.reg_code:
            self.new_reg_code()

    @staticmethod
    def panel_url(u):
        """Alamat panel node yang bisa dibuka dari jaringan Pi: hanya kalau node tersambung langsung
        (IP yang dilihat Pi = IP node di jaringan sumbernya). Node di belakang unit lain terlihat dengan IP unit itu."""
        if u.get("sta") and u.get("sta") == u.get("ip"):
            return "http://" + u["sta"]
        return ""

    def live_status(self, addr=""):
        """Ringkasan untuk banner halaman dompet: node yang sedang mining + hadiah terbaru ke alamat."""
        with self.lock:
            now = time.time()
            nodes = [u for u in self.units.values() if not u.get("kicked")]
            act = [u for u in nodes if now - u.get("last", 0) < ACTIVE_SEC]
            out = {"aktif": len(act), "total": len(nodes), "khs": round(sum(u.get("hs", 0) for u in act) / 1000, 1),
                   "tinggi": len(self.chain) + 1, "target": self.zeros,
                   "node": [{"nama": u.get("alias") or u.get("name", ""), "khs": round(u.get("hs", 0) / 1000, 1),
                             "lapor": int(now - u.get("last", 0)), "panel": self.panel_url(u), "mo": u.get("mo", False)} for u in sorted(act, key=lambda u: -u.get("hs", 0))],
                   "hadiah": []}
            if addr:
                led = self.ledger()
                out["hadiah"] = [{"tinggi": e["tinggi"], "jumlah": e["jumlah"], "penemu": e.get("penemu", ""),
                                  "jenis": e["jenis"]} for e in led.hist.get(addr, [])
                                 if e["jenis"] in ("hadiah", "blok offline")][-5:][::-1]
            return out

    def set_utama(self, addr):
        with self.lock:
            self.utama = addr
            self.job = None
            self._save_state()
        print("Dompet utama: %s" % addr, flush=True)

    def _check_sig(self, unit, kv, msg):
        """Kiriman bertanda tangan: kunci publik unit didaftarkan saat pertama dipakai (seperti SSH), lalu
        kiriman berikutnya wajib ditandatangani kunci yang sama. Kembalikan pesan salah atau None."""
        pub, sig = kv.get("pub", "").lower(), kv.get("sig", "").lower()
        if not sig:
            return "kiriman tanpa tanda tangan, padahal unit ini sudah terdaftar dengan kunci" if unit.get("pubkey") else None
        if not wallet.verify(pub, msg, sig):
            return "tanda tangan kiriman tidak sah"
        if unit.get("pubkey") and unit["pubkey"] != pub:
            return "kunci bukan milik unit ini (ID dipalsukan?)"
        if not unit.get("pubkey"):
            unit["pubkey"] = pub
            print("Pool: kunci unit %s didaftarkan (%s)" % (unit.get("name"), wallet.addr_of(pub)), flush=True)
        return None

    def _found(self, kv, uid, name, unit):
        j = self.jobs.get(kv.get("job", ""))
        if j is None or uid not in j["units"]:
            unit["stale"] += 1
            return "status=basi\nmsg=pekerjaan sudah kedaluwarsa\n"
        u = j["units"][uid]
        ext, nonce = int(kv.get("ext", 0)), int(kv.get("nonce", 0))
        pay = u["data"][0].get("alamat", "")
        if kv.get("sig") and kv.get("payto", "") != pay and pay != self.utama:
            return "status=tolak\nmsg=alamat hadiah di tanda tangan tidak sama dengan blok\n"
        e = self._check_sig(unit, kv, "POOL|%s|%s|%d|%d|%s" % (uid, kv.get("job", ""), ext, nonce, kv.get("payto", "")))
        if e:
            print("Pool: kiriman blok dari %s DITOLAK: %s" % (uid, e), flush=True)
            return "status=tolak\nmsg=%s\n" % e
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
               "job": j["id"], "ext": ext, "ditandatangani": bool(kv.get("sig")), "payto_ttd": kv.get("payto", ""), "pub": kv.get("pub", "").lower(), "sig": kv.get("sig", "").lower(),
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
        if self._ledger is not None:
            self._ledger.apply_block(blk)   # saldo diperbarui bertahap, tidak memutar ulang seluruh rantai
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
            e = self._check_sig(unit, kv, "OFFLINE|%s|%s|%s" % (uid, kv.get("hdr", ""), kv.get("addr", "")))
            if e:
                print("Pool: blok offline dari %s DITOLAK: %s" % (uid, e), flush=True)
                return "status=tolak\nmsg=%s\n" % e
            if h in self.offline_seen:
                return "status=duplikat\n"
            self.offline_seen.add(h)
            unit["offline"] = unit.get("offline", 0) + 1
            t = int(kv.get("t", 0) or 0)
            item = {"jenis": "blok offline", "penambang": name, "id": uid, "hash": h, "nol": z,
                    "nonce": struct.unpack("<I", hdr[76:80])[0],
                    "waktu": t12(t) if t > 1700000000 else "jam unit belum sinkron", "data": data}
            addr = kv.get("addr", "")
            if not (unit.get("own") and addr and addr != unit["own"]):
                addr = self.utama or addr       # hadiah blok offline juga ke dompet utama
            if wallet.ADDR_RE.match(addr):
                item["alamat"], item["koin"] = addr, wallet.OFFLINE_REWARD
            self.add_pending(item)
            self._save_state()
        print("Pool: blok offline dari %s diterima (%d nol)" % (name, z), flush=True)
        return "status=diterima\nhash=%s\n" % h

    # ---------- dompet ----------
    def ledger(self):
        with self.lock:
            if self._ledger is None:
                led = wallet.Ledger()
                validate(self.chain, led)
                self._ledger = led
            return self._ledger

    def _reject(self, tx, why, ip):
        e = {"waktu": t12(), "ip": ip, "alasan": why, "dari": tx.get("dari", ""), "ke": tx.get("ke", ""),
             "jumlah": tx.get("jumlah", ""), "nonce": tx.get("nonce", "")}
        self.rejected = (self.rejected + [e])[-50:]
        with open(TXLOG, "a", encoding="utf-8") as f:
            f.write(json.dumps(e, ensure_ascii=False) + "\n")
        print("Dompet: transfer DITOLAK dari %s (%s): %s" % (e["dari"][:14], ip, why), flush=True)
        return "status=tolak\nmsg=%s\n" % why

    def submit_tx(self, kv, ip):
        """Transfer dari panel ESP32: cek tanda tangan, nonce (anti transfer ganda), dan saldo, lalu ke mempool."""
        try:
            tx = wallet.parse_tx(kv)
        except ValueError:
            return self._reject({}, "angka tidak valid", ip)
        err = wallet.check_tx(tx)
        if err:
            return self._reject(tx, err, ip)
        tx["txid"] = wallet.txid_of(tx)
        with self.lock:
            led = self.ledger()
            mine = [d for d in self.pending if d.get("jenis") == "transfer" and d["dari"] == tx["dari"]]
            if any(d["txid"] == tx["txid"] for d in mine):
                return "status=duplikat\ntxid=%s\n" % tx["txid"]
            used = led.nonce.get(tx["dari"], 0) + len(mine)
            if tx["nonce"] <= used:
                return self._reject(tx, "transfer ganda (double spend): nonce %d sudah dipakai" % tx["nonce"], ip)
            if tx["nonce"] != used + 1:
                return self._reject(tx, "nonce %d melompat, seharusnya %d" % (tx["nonce"], used + 1), ip)
            avail = led.bal.get(tx["dari"], 0) - sum(d["jumlah"] for d in mine)
            if tx["jumlah"] > avail:
                return self._reject(tx, "saldo tidak cukup (tersedia %d, diminta %d)" % (avail, tx["jumlah"]), ip)
            item = {"jenis": "transfer"}
            item.update(tx)
            self.add_pending(item)
        print("Dompet: transfer %d koin %s -> %s masuk mempool" % (tx["jumlah"], tx["dari"][:14], tx["ke"][:14]), flush=True)
        return "status=diterima\ntxid=%s\nmsg=menunggu blok berikutnya\n" % tx["txid"]

    def names(self):
        with self.lock:
            n = {u["own"]: (u.get("alias") or u.get("name", uid)) for uid, u in self.units.items() if u.get("own")}
            n.update({u["addr"]: u.get("alias") or u.get("name", uid) for uid, u in self.units.items()
                      if u.get("addr") and u["addr"] not in n})
            for w in self.wallets_store.list():
                n[w["alamat"]] = "\u2B50 " + w["nama"] if w["alamat"] == self.utama else "\U0001F45B " + w["nama"]
            return n

    def wallet_info(self, addr):
        with self.lock:
            led = self.ledger()
            mine_out = [d for d in self.pending if d.get("jenis") == "transfer" and d["dari"] == addr]
            mine_in = [d for d in self.pending if d.get("jenis") == "transfer" and d["ke"] == addr]
            names = self.names()
            hist = [dict(e, status="masuk blok #%d" % e["tinggi"]) for e in led.hist.get(addr, [])][-30:]
            for d in mine_out:
                hist.append({"tinggi": 0, "waktu": d["waktu"], "jenis": "kirim", "jumlah": -d["jumlah"], "lawan": d["ke"],
                             "catatan": d["catatan"], "txid": d["txid"], "status": "menunggu blok"})
            for d in mine_in:
                hist.append({"tinggi": 0, "waktu": d["waktu"], "jenis": "terima", "jumlah": d["jumlah"], "lawan": d["dari"],
                             "catatan": d["catatan"], "txid": d["txid"], "status": "menunggu blok"})
            for e in hist:
                e["nama_lawan"] = names.get(e["lawan"], "")
                e["waktu_teks"] = t12(e["waktu"]) if e["waktu"] > 1700000000 else ""
            bal = led.bal.get(addr, 0)
            return {"alamat": addr, "nama": names.get(addr, ""), "saldo": bal,
                    "tersedia": bal - sum(d["jumlah"] for d in mine_out),
                    "nonce_berikut": led.nonce.get(addr, 0) + len(mine_out) + 1,
                    "riwayat": list(reversed(hist))[:30],
                    "ditolak": [e for e in self.rejected if e["dari"] == addr][-5:][::-1]}

    def wallets(self):
        with self.lock:
            led = self.ledger()
            names = self.names()
            addrs = set(names) | set(led.bal)
            return sorted(({"alamat": a, "nama": names.get(a, ""), "saldo": led.bal.get(a, 0)} for a in addrs),
                          key=lambda w: (-w["saldo"], w["nama"]))

    def tx_csv(self):
        with self.lock:
            blocks = list(self.chain)
        names = self.names()
        buf = io.StringIO()
        w = csv.writer(buf)
        w.writerow(["tinggi", "waktu", "txid", "dari", "nama_pengirim", "ke", "nama_penerima", "jumlah", "nonce",
                    "catatan", "tanda_tangan"])
        for b in blocks:
            for d in b["data"]:
                if d.get("jenis") == "transfer":
                    w.writerow([b["height"], t12(d["waktu"]) if d["waktu"] > 1700000000 else "", d["txid"], d["dari"],
                                names.get(d["dari"], ""), d["ke"], names.get(d["ke"], ""), d["jumlah"], d["nonce"],
                                d["catatan"], d["sig"]])
        return "\ufeff" + buf.getvalue()

    def wallet_page(self):
        esc = html.escape
        ws = self.wallets()
        with self.lock:
            pend = [d for d in self.pending if d.get("jenis") == "transfer"]
            rej = list(reversed(self.rejected[-20:]))
            led = self.ledger()
        names = self.names()
        nm = lambda a: esc(names.get(a, "") or a[:14] + "...")
        rows = "".join("<tr><td>%s<br><code>%s</code></td><td><b>%s</b></td><td>%d</td></tr>"
                       % (esc(w["nama"] or "-"), w["alamat"], _grp(w["saldo"]), led.nonce.get(w["alamat"], 0)) for w in ws) \
            or "<tr><td colspan=3>Belum ada dompet. Jalankan Mining bersama dengan firmware v2.6.0 atau lebih baru.</td></tr>"
        mp = "".join("<tr><td>%s &rarr; %s</td><td>%s</td><td>%d</td><td>%s</td></tr>"
                     % (nm(d["dari"]), nm(d["ke"]), _grp(d["jumlah"]), d["nonce"], esc(d["catatan"])) for d in pend) \
            or "<tr><td colspan=4>Kosong</td></tr>"
        rj = "".join("<tr><td>%s</td><td>%s &rarr; %s</td><td>%s</td><td class=err>%s</td></tr>"
                     % (esc(e["waktu"].split(" ", 1)[-1]), nm(e["dari"]) if e["dari"] else "-", nm(e["ke"]) if e["ke"] else "-",
                        esc(str(e["jumlah"])), esc(e["alasan"])) for e in rej) or "<tr><td colspan=4>Belum ada</td></tr>"
        total = sum(w["saldo"] for w in ws)
        body = """<h1>&#128091; Dompet koin</h1>
<p><small>Koin mainan untuk belajar, tidak bernilai uang. Hadiah %d koin per blok (%d untuk blok offline).
Total beredar: %s koin. Saldo dihitung ulang dari rantai blok.</small></p>
<h2>Saldo</h2><table><tr><th>Unit / alamat</th><th>Saldo</th><th>Transfer keluar</th></tr>%s</table>
<h2>Menunggu blok (mempool)</h2><table><tr><th>Dari &rarr; ke</th><th>Jumlah</th><th>Nonce</th><th>Catatan</th></tr>%s</table>
<h2>&#128683; Transfer ditolak</h2><table><tr><th>Waktu</th><th>Dari &rarr; ke</th><th>Jumlah</th><th>Alasan</th></tr>%s</table>
<p>Unduh: <a href=/wallet/tx.csv>semua transfer (CSV)</a> &middot; <a href=/chain.json>rantai (JSON)</a> &middot;
<a href=/chain>rantai blok</a> &middot; <a href=/pool>mining</a></p>""" % (
            wallet.REWARD, wallet.OFFLINE_REWARD, _grp(total), rows, mp, rj)
        return _page("Dompet koin", body, refresh=10)

    def node_action(self, form):
        uid, act = form.get("id", ""), form.get("aksi", "")
        with self.lock:
            u = self.units.get(uid)
            if u is None:
                return
            if act == "nama":
                alias = "".join(c for c in form.get("nama", "").strip() if c.isalnum() or c in "-_ ")[:32]
                u["alias"] = alias
            elif act == "keluarkan":
                u["kicked"] = True
            elif act == "pulihkan":
                u["kicked"] = False
            elif act == "lupakankunci":
                u.pop("pubkey", None)
            elif act == "lupakan" and time.time() - u.get("last", 0) > ACTIVE_SEC:
                del self.units[uid]
            self.job = None   # nama baru dipakai di catatan hadiah pekerjaan berikutnya
            self._save_state()
        print("Pool: node %s -> %s" % (uid, act), flush=True)

    def _panel_html(self, u):
        esc = html.escape
        url = self.panel_url(u)
        mo = " &middot; &#9935;&#65039; hotspot mati (mode khusus mining)" if u.get("mo") else ""
        if url:
            return "<a href='%s' target=_blank>%s</a> (tersambung langsung ke jaringan Pi)%s" % (esc(url), esc(url), mo)
        if u.get("sta"):
            return ("IP %s di jaringan unit di depannya; Pi melihatnya lewat %s. Buka dari HP yang tersambung ke "
                    "hotspot unit di depannya.%s" % (esc(u["sta"]), esc(u.get("ip", "")), mo))
        return "<a href='http://%s' target=_blank>http://%s</a> (alamat yang terlihat Pi; firmware lama)" % (
            esc(u.get("ip", "")), esc(u.get("ip", "")))

    def node_page(self):
        esc = html.escape
        with self.lock:
            now = time.time()
            units = sorted(self.units.items(), key=lambda kv: kv[1].get("alias") or kv[1].get("name", ""))
            cards = []
            for uid, u in units:
                on = now - u.get("last", 0) < ACTIVE_SEC
                st = "&#128308; dikeluarkan" if u.get("kicked") else "&#128994; online" if on else "&#9898; offline"
                cards.append(
                    "<div class=blk><div class=bh><b>%s</b><span>%s</span></div>"
                    "<div class=kv><span>Nama di unit</span><code>%s</code><span>ID</span><code>%s</code>"
                    "<span>Hotspot</span><code>%s</code><span>Firmware</span><code>%s</code><span>Panel</span><code>%s</code>"
                    "<span>Dompet</span><code>%s</code><span>Kunci</span><code>%s</code><span>Terakhir lapor</span><code>%s</code><span>Blok</span><code>%d</code></div>"
                    "<form method=post action=/pool/node><input type=hidden name=id value='%s'>"
                    "<input name=nama value='%s' maxlength=32 placeholder='nama tampilan di pool'> "
                    "<button name=aksi value=nama>Ganti nama</button> "
                    "<button name=aksi value=%s>%s</button>%s%s</form></div>"
                    % (esc(u.get("alias") or u.get("name", "")), st, esc(u.get("name", "")), esc(uid), esc(u.get("ssid", "")),
                       esc(u.get("fw", "")), self._panel_html(u), esc(u.get("addr", "")),
                       ("terdaftar " + wallet.addr_of(u["pubkey"])[:14] + "...") if u.get("pubkey") else "belum terdaftar",
                       esc(t12(u.get("last", 0))),
                       u.get("blocks", 0), esc(uid), esc(u.get("alias", "")),
                       "pulihkan" if u.get("kicked") else "keluarkan", "Pulihkan" if u.get("kicked") else "Keluarkan",
                       "" if on else " <button name=aksi value=lupakan>Lupakan</button>",
                       " <button name=aksi value=lupakankunci title='Kalau kunci dompet unit diganti/dipulihkan'>Lupakan kunci</button>"
                       if u.get("pubkey") else ""))
        body = """<h1>&#129302; Kelola node</h1>
<p><small>Unit ikut mining bersama dengan menjalankan tugas "Mining bersama (Pi)" di panel ESP32 (atau centang
"Ikut mining bersama otomatis" supaya ikut lagi setelah restart/update). Nama tampilan dipakai untuk blok berikutnya;
blok lama tetap memakai nama saat ditemukan. Unit yang dikeluarkan menghentikan tugasnya sendiri.</small></p>
%s<p><a href=/pool>Kembali ke halaman mining</a></p>""" % ("".join(cards) or "<p>Belum ada node.</p>")
        return _page("Kelola node", body)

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
                                     "last": 0, "best": 0, "addr": ""})
            e["addr"] = b["data"][0].get("alamat", "") or e["addr"]
            e["name"], e["blocks"], e["last"] = b["penambang"], e["blocks"] + 1, b["height"]
            e["best"] = max(e["best"], b["nol"])
        return sorted(score.values(), key=lambda e: (-e["blocks"], e["last"]))

    def _score_html(self):
        medal = ["&#129351;", "&#129352;", "&#129353;"]
        bal = self.ledger().bal
        rows = "".join(
            "<tr><td>%s</td><td>%s<br><small>%s%s</small></td><td><b>%d</b></td><td>#%d</td><td>%d</td><td>%s</td></tr>"
            % (medal[i] if i < 3 else str(i + 1), html.escape(e["name"]), html.escape(e["id"]),
               (" &middot; " + html.escape(e["hotspot"])) if e["hotspot"] else "", e["blocks"], e["last"], e["best"],
               _grp(bal.get(e["addr"], 0)) if e["addr"] else "-")
            for i, e in enumerate(self.scoreboard()))
        return ("<h2>&#127942; Papan skor</h2><table><tr><th></th><th>Unit</th><th>Blok</th><th>Terakhir</th>"
                "<th>Nol terbaik</th><th>Saldo</th></tr>%s</table>" % (rows or "<tr><td colspan=6>Belum ada blok</td></tr>"))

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
            % ("#ef4444" if u.get("kicked") else "#22c55e" if now - u.get("last", 0) < ACTIVE_SEC else "#64748b",
               esc(u.get("alias") or u.get("name", "")), esc(uid),
               "dikeluarkan" if u.get("kicked") else
               "%.1f kH/s" % (u.get("hs", 0) / 1000) if now - u.get("last", 0) < ACTIVE_SEC else "offline",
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
%s<p><small>Data menunggu masuk blok: %d. Pekerjaan: %s. Halaman diperbarui tiap 5 detik.</small></p>
%s
<h2>Unit <small><a href=/pool/node>kelola node</a></small></h2><table><tr><th>Unit</th><th>Kecepatan</th><th>Percobaan</th><th>Nol terbaik</th><th>Blok</th><th>Basi / offline</th><th>Lapor</th></tr>%s</table>
<h2>Blok terbaru</h2><table><tr><th>Tinggi</th><th>Hash</th><th>Penambang</th><th>Data</th><th>Waktu</th></tr>%s</table>
<form method=post action=/pool/config><p>Target nol: <select name=zeros>%s</select> <button>Simpan</button>
<small>Setiap tambah 1 nol = 16x lebih lama.</small></p></form>
<p>Unduh: <a href=/chain.json>rantai (JSON)</a> &middot; <a href=/chain.csv>rantai (CSV)</a> &middot; <a href=/pool/units.csv>statistik unit (CSV)</a> &middot; <a href=/wallet>dompet koin</a></p>""" % (
            total / 1000, len(active), height, zeros, eta, _grp(since),
            ("<div class=warn>&#9888;&#65039; Target %d nol sangat rendah: blok ditemukan hampir tiap detik dan rantai cepat "
             "membesar (sekitar 1 KB per blok, %s blok sekarang). Bagus untuk mencoba; untuk dipakai lama pakai 5-7 nol.</div>"
             % (zeros, _grp(height - 1))) if zeros <= 3 else "", npend,
            ("#%s, %d data" % (j["id"], len(j["data"]))) if j else "belum dibuat", self._score_html(), rows, blks, opts)
        return _page("Mining bersama", body, refresh=5)

    def chain_page(self, uji=None, apa="data", hal=1):
        esc = html.escape
        with self.lock:
            blocks = json.loads(json.dumps(self.chain))
            pending = list(self.pending)
        note = ""
        if uji is not None and 1 <= uji <= len(blocks):
            b = blocks[uji - 1]
            tx = next((d for d in b["data"] if d.get("jenis") == "transfer"), None)
            if apa == "transfer" and tx:   # menaikkan jumlah transfer orang lain
                tx["jumlah"] += 1000
            elif apa == "penemu":   # mengaku-aku sebagai penemu blok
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
                    "<a href=/chain>Kembali ke rantai asli</a></div>" % ({"penemu": "penemu", "transfer": "jumlah transfer"}.get(apa, "data"), uji))
        if uji is None:
            # hasil cek rantai asli disimpan sampai ada blok baru (rantai panjang butuh beberapa detik di Pi)
            with self.lock:
                if getattr(self, "_valid_cache", (None,))[0] != len(self.chain):
                    self._valid_cache = (len(self.chain), validate(blocks))
                res = self._valid_cache[1]
        else:
            res = validate(blocks)
        bad = [b["height"] for b, e in res if e]
        status = ("<div class=ok>&#9989; Rantai valid: %d blok, semua hash dan sambungan cocok.</div>" % len(res)
                  if not bad else "<div class=bad>&#10060; Rantai rusak di blok #%s%s</div>" % (
                      ", #".join(map(str, bad[:20])), " (dan %d lainnya)" % (len(bad) - 20) if len(bad) > 20 else ""))
        PER = 20
        pages = max(1, (len(res) + PER - 1) // PER)
        if uji is not None and 1 <= uji <= len(res) and hal == 1:
            hal = (len(res) - uji) // PER + 1      # langsung ke halaman blok yang diuji
        hal = min(max(1, hal), pages)
        shown = list(reversed(res))[(hal - 1) * PER:hal * PER]
        q = ("&uji=%d&apa=%s" % (uji, esc(apa))) if uji else ""
        nav = ("<p class=pg>%s Halaman %d dari %d (%d blok, terbaru di atas) %s</p>" % (
            "<a href='/chain?hal=%d%s'>&larr; lebih baru</a> &middot;" % (hal - 1, q) if hal > 1 else "", hal, pages, len(res),
            "&middot; <a href='/chain?hal=%d%s'>lebih lama &rarr;</a>" % (hal + 1, q) if hal < pages else "")) if pages > 1 else ""
        cards = []
        for b, errs in shown:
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
        uji_opts = len(self.chain)
        body = """<h1>&#9939;&#65039; Blockchain mini</h1>%s%s
<p>Unduh: <a href=/chain.json>JSON (bisa diverifikasi ulang)</a> &middot; <a href=/chain.csv>CSV per blok</a> &middot;
<a href=/pool/units.csv>statistik unit (CSV)</a> &middot; <a href=/wallet/tx.csv>transfer (CSV)</a> &middot;
<a href=/pool>halaman mining</a> &middot; <a href=/wallet>dompet koin</a></p>
<form method=get action=/chain><p>Uji pemalsuan: ubah <select name=apa><option value=data>data</option><option value=penemu>penemu</option><option value=transfer>jumlah transfer</option></select>
blok # <input name=uji type=number min=1 max=%s value=1 style="width:90px"> <button>Simulasikan</button></p></form>
<form method=post action=/chain/add><p>Tambah catatan ke blok berikutnya:<br><input name=catatan maxlength=200 placeholder="mis. Tes rantai 5 unit">
<button>Tambah</button></p></form>
<details><summary>Data menunggu blok berikutnya (%d)</summary><ul>%s</ul></details>
%s
<h2>Blok</h2>%s%s""" % (note, status, uji_opts or 1, len(pending), pend, self._score_html(), nav,
         "".join(cards) or "<p>Belum ada blok. Jalankan \"Mining bersama (Pi)\" di panel ESP32.</p>") + nav
        return _page("Blockchain mini", body)


def _item_text(d):
    j = d.get("jenis", "")
    if j == "hadiah":
        return "Hadiah penemu: %s (ID %s%s%s)%s" % (d.get("penambang", ""), d.get("id", ""),
                                                     ", hotspot " + d["hotspot"] if d.get("hotspot") else "",
                                                     ", fw " + d["firmware"] if d.get("firmware") else "",
                                                     " +%d koin ke %s" % (d["koin"], d["alamat"]) if d.get("alamat") else "")
    if j == "hasil tugas":
        return "Hasil tugas %s dari %s (%s): %s" % (d.get("tugas", ""), d.get("unit", ""), d.get("waktu", ""), d.get("hasil", ""))
    if j == "transfer":
        return "Transfer %s koin: %s -> %s (nonce %d%s) txid %s" % (_grp(d.get("jumlah", 0)), d.get("dari", ""), d.get("ke", ""),
                                                                 d.get("nonce", 0), ", \"%s\"" % d["catatan"] if d.get("catatan") else "",
                                                                 d.get("txid", "")[:16])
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
input{width:min(100%%,420px)}.wp{color:#22c55e}.wm{color:#f87171}form{margin:6px 0}</style></head><body>%s
<p><small>Edukasi: meniru proof-of-work Bitcoin, tidak tersambung ke jaringan Bitcoin. <a href=/results>Hasil tugas</a></small></p>
</body></html>""" % ('<meta http-equiv="refresh" content="%d">' % refresh if refresh else "", title, body))
