"""Dompet koin edukasi untuk blockchain mini ESP32 (TIDAK bernilai uang, tidak tersambung ke Bitcoin).

- Setiap ESP32 membuat kunci ECDSA secp256k1 sendiri (kunci pribadi tetap di NVS unit, tidak pernah dikirim).
- Alamat = "esp1" + 40 hex pertama SHA-256(kunci publik terkompresi 33 byte).
- Hadiah: 50 koin ke alamat penemu di setiap blok (catatan "hadiah"), 25 koin untuk blok offline.
- Transfer = pesan teks yang ditandatangani unit pengirim:
      KOIN-ESP32|1|<dari>|<ke>|<jumlah>|<nonce>|<waktu>|<catatan>
  tanda tangan = r||s (64 byte hex) atas SHA-256 pesan itu.
- Model akun: saldo dan nonce dihitung ulang dari rantai. Nonce pengirim harus tepat +1 dari transfer
  terakhirnya, jadi transfer ganda (double spend) dengan nonce yang sama ditolak.
"""
import hashlib
import re

from cryptography.exceptions import InvalidSignature
from cryptography.hazmat.primitives import hashes
from cryptography.hazmat.primitives.asymmetric import ec
from cryptography.hazmat.primitives.asymmetric.utils import encode_dss_signature

REWARD = 50
OFFLINE_REWARD = 25
MAX_AMOUNT = 1_000_000_000
ADDR_RE = re.compile(r"^esp1[0-9a-f]{40}$")
HEX_RE = re.compile(r"^[0-9a-f]+$")
TX_FIELDS = ("dari", "pub", "ke", "jumlah", "nonce", "waktu", "catatan", "sig")


def addr_of(pubhex):
    return "esp1" + hashlib.sha256(bytes.fromhex(pubhex)).hexdigest()[:40]


def clean_note(s):
    """Catatan transfer: ASCII terlihat saja (32-126) tanpa '|', maks 60 karakter. Sama dengan firmware."""
    return "".join(c for c in s if 32 <= ord(c) <= 126 and c != "|")[:60]


def verify(pubhex, msg, sighex):
    """True kalau sighex (r||s) sah untuk pesan msg dan kunci publik terkompresi pubhex."""
    try:
        if len(pubhex) != 66 or len(sighex) != 128:
            return False
        key = ec.EllipticCurvePublicKey.from_encoded_point(ec.SECP256K1(), bytes.fromhex(pubhex))
        key.verify(encode_dss_signature(int(sighex[:64], 16), int(sighex[64:], 16)), msg.encode(),
                   ec.ECDSA(hashes.SHA256()))
        return True
    except (InvalidSignature, ValueError):
        return False


def tx_msg(tx):
    return "KOIN-ESP32|1|%s|%s|%d|%d|%d|%s" % (tx["dari"], tx["ke"], tx["jumlah"], tx["nonce"], tx["waktu"],
                                                tx["catatan"])


def txid_of(tx):
    h = hashlib.sha256(hashlib.sha256((tx_msg(tx) + "|" + tx["sig"]).encode()).digest()).digest()
    return h[::-1].hex()


def parse_tx(kv):
    """Dari baris key=value (kiriman panel) ke dict transfer. ValueError kalau angka tidak valid."""
    tx = {k: kv.get(k, "") for k in TX_FIELDS}
    for k in ("jumlah", "nonce", "waktu"):
        tx[k] = int(tx[k] or 0)
    for k in ("dari", "pub", "ke", "sig"):
        tx[k] = tx[k].strip().lower()
    return tx


def check_tx(tx):
    """Cek bentuk dan tanda tangan transfer (tanpa saldo/nonce). Kembalikan pesan salah atau None."""
    if not ADDR_RE.match(tx.get("dari", "")) or not ADDR_RE.match(tx.get("ke", "")):
        return "alamat tidak valid"
    if tx["dari"] == tx["ke"]:
        return "tidak boleh mengirim ke alamat sendiri"
    if not (isinstance(tx.get("jumlah"), int) and 1 <= tx["jumlah"] <= MAX_AMOUNT):
        return "jumlah harus 1 sampai %d koin" % MAX_AMOUNT
    if not (isinstance(tx.get("nonce"), int) and tx["nonce"] >= 1):
        return "nonce tidak valid"
    if clean_note(tx.get("catatan", "")) != tx.get("catatan", ""):
        return "catatan berisi karakter yang tidak diizinkan"
    pub, sig = tx.get("pub", ""), tx.get("sig", "")
    if len(pub) != 66 or not HEX_RE.match(pub) or pub[:2] not in ("02", "03"):
        return "kunci publik tidak valid"
    if addr_of(pub) != tx["dari"]:
        return "kunci publik bukan milik alamat pengirim"
    if len(sig) != 128 or not HEX_RE.match(sig):
        return "format tanda tangan salah"
    try:
        key = ec.EllipticCurvePublicKey.from_encoded_point(ec.SECP256K1(), bytes.fromhex(pub))
        der = encode_dss_signature(int(sig[:64], 16), int(sig[64:], 16))
        key.verify(der, tx_msg(tx).encode(), ec.ECDSA(hashes.SHA256()))
    except (InvalidSignature, ValueError):
        return "tanda tangan tidak sah (pesan diubah atau bukan dari pemilik kunci)"
    return None


class Ledger:
    """Saldo, nonce, dan riwayat per alamat, dihitung ulang dengan memutar seluruh rantai."""

    def __init__(self):
        self.bal, self.nonce, self.hist = {}, {}, {}
        self.undist = {}   # tinggi blok -> hadiah yang belum dibagi (dibagi di blok berikutnya)

    def _h(self, addr, e):
        self.hist.setdefault(addr, []).append(e)

    def apply_block(self, b):
        errs = []
        h, t = b["height"], b["time"]
        for d in b["data"]:
            j = d.get("jenis")
            if j == "hadiah" and d.get("dibagi"):
                # hadiah blok ini dibagi ke semua penyumbang kerja (share) lewat catatan "bagi hadiah" di blok berikutnya
                if d.get("koin") != REWARD:
                    errs.append("hadiah tidak sah (%s koin, seharusnya %d)" % (d.get("koin"), REWARD))
                    continue
                self.undist[h] = REWARD
                if d.get("alamat"):
                    self._h(d["alamat"], {"tinggi": h, "waktu": t, "jenis": "temuan", "jumlah": 0, "lawan": "",
                                          "penemu": d.get("penambang", ""),
                                          "catatan": "menemukan blok, hadiah dibagi sesuai share", "txid": ""})
            elif j == "bagi hadiah":
                n, parts = d.get("blok"), d.get("pembagian", [])
                total = sum(p.get("koin", 0) for p in parts)
                if n not in self.undist:
                    errs.append("pembagian hadiah blok #%s tidak sah (blok tidak ada / sudah dibagi)" % n)
                    continue
                if (parts and total != self.undist[n]) or any(not ADDR_RE.match(p.get("alamat", "")) or p.get("koin", 0) < 0 for p in parts):
                    errs.append("pembagian hadiah blok #%s tidak sah (jumlah %s, seharusnya %d)" % (n, total, self.undist[n]))
                    continue
                del self.undist[n]
                for p in parts:
                    if p["koin"] <= 0:
                        continue
                    self.bal[p["alamat"]] = self.bal.get(p["alamat"], 0) + p["koin"]
                    self._h(p["alamat"], {"tinggi": h, "waktu": t, "jenis": "bagi hadiah", "jumlah": p["koin"], "lawan": "",
                                          "penemu": d.get("penemu", ""), "blok": n,
                                          "catatan": "bagian hadiah blok #%d (%s: %s share, %s%%)" % (
                                              n, p.get("penambang", ""), p.get("share", 0), p.get("persen", 0)), "txid": ""})
            elif j in ("hadiah", "blok offline") and d.get("alamat"):
                want = REWARD if j == "hadiah" else OFFLINE_REWARD
                if d.get("koin") != want or not ADDR_RE.match(d["alamat"]):
                    errs.append("hadiah tidak sah (%s koin, seharusnya %d)" % (d.get("koin"), want))
                    continue
                a = d["alamat"]
                self.bal[a] = self.bal.get(a, 0) + want
                self._h(a, {"tinggi": h, "waktu": t, "jenis": j, "jumlah": want, "lawan": "",
                            "penemu": d.get("penambang", ""), "catatan":
                            "hadiah blok" if j == "hadiah" else "hadiah blok offline", "txid": ""})
            elif j == "transfer":
                e = check_tx(d)
                if e is None and d.get("txid") != txid_of(d):
                    e = "txid tidak cocok"
                if e is None and d["nonce"] != self.nonce.get(d["dari"], 0) + 1:
                    e = "nonce %d, seharusnya %d (transfer ganda?)" % (d["nonce"], self.nonce.get(d["dari"], 0) + 1)
                if e is None and self.bal.get(d["dari"], 0) < d["jumlah"]:
                    e = "saldo pengirim tidak cukup"
                if e:
                    errs.append("transfer %s...: %s" % (d.get("txid", "")[:12], e))
                    continue
                self.bal[d["dari"]] = self.bal.get(d["dari"], 0) - d["jumlah"]
                self.bal[d["ke"]] = self.bal.get(d["ke"], 0) + d["jumlah"]
                self.nonce[d["dari"]] = d["nonce"]
                self._h(d["dari"], {"tinggi": h, "waktu": t, "jenis": "kirim", "jumlah": -d["jumlah"], "lawan": d["ke"],
                                    "catatan": d["catatan"], "txid": d["txid"]})
                self._h(d["ke"], {"tinggi": h, "waktu": t, "jenis": "terima", "jumlah": d["jumlah"], "lawan": d["dari"],
                                  "catatan": d["catatan"], "txid": d["txid"]})
        return errs
