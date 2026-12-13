"""Dompet utama di Pi: dompet pemilik yang TERPISAH dari node ESP32.

Kalau sebuah node rusak, koin tidak hilang, karena hadiah mining dikirim ke dompet utama di Pi (node hanya
menandatangani kiriman blok sebagai identitas). Saldo tetap tercatat di rantai blok. Selama ada cadangan dompet,
kunci bisa dipulihkan walau kartu SD Pi rusak.

- Kunci ECDSA secp256k1, alamat esp1... (sama dengan dompet node, lihat wallet.py).
- Disimpan di ~/esp32-chain/dompet/<nama>.json. Kunci pribadi dienkripsi AES-256-GCM dengan kunci turunan scrypt
  dari sandi dompet (bukan password admin ESP32). Tanpa sandi, file cadangan tidak bisa dipakai.
- Masuk dengan sandi memberi sesi (cookie, 30 menit, hanya di memori server).
"""
import base64
import json
import os
import re
import secrets
import time

from cryptography.hazmat.primitives import hashes
from cryptography.hazmat.primitives.asymmetric import ec
from cryptography.hazmat.primitives.asymmetric.utils import decode_dss_signature
from cryptography.hazmat.primitives.ciphers.aead import AESGCM
from cryptography.hazmat.primitives.kdf.scrypt import Scrypt
from cryptography.hazmat.primitives.serialization import Encoding, PublicFormat

import wallet

NAME_RE = re.compile(r"^[a-z0-9][a-z0-9_-]{0,23}$")
SESSION_SEC = 1800


def _kdf(password, salt):
    return Scrypt(salt=salt, length=32, n=2 ** 15, r=8, p=1).derive(password.encode("utf-8"))


def _b64(b):
    return base64.b64encode(b).decode()


def key_from_hex(skhex):
    v = int(skhex, 16)
    return ec.derive_private_key(v, ec.SECP256K1())


def pub_of(sk):
    return sk.public_key().public_bytes(Encoding.X962, PublicFormat.CompressedPoint).hex()


def encrypt(skhex, password):
    salt, nonce = os.urandom(16), os.urandom(12)
    ct = AESGCM(_kdf(password, salt)).encrypt(nonce, bytes.fromhex(skhex), b"dompet-esp32")
    return {"kdf": "scrypt-n32768-r8-p1", "salt": _b64(salt), "nonce": _b64(nonce), "ct": _b64(ct)}


def decrypt(enc, password):
    """Kunci pribadi hex, atau None kalau sandi salah."""
    try:
        key = _kdf(password, base64.b64decode(enc["salt"]))
        return AESGCM(key).decrypt(base64.b64decode(enc["nonce"]), base64.b64decode(enc["ct"]), b"dompet-esp32").hex()
    except Exception:  # noqa: BLE001
        return None


class Store:
    def __init__(self, base_dir):
        self.dir = os.path.join(base_dir, "dompet")
        os.makedirs(self.dir, exist_ok=True)
        self.sessions = {}   # token -> (nama, kunci hex, kedaluwarsa)
        self.fails = {}      # nama -> (jumlah salah, terkunci sampai)

    def _path(self, name):
        return os.path.join(self.dir, name + ".json")

    def list(self):
        out = []
        for f in sorted(os.listdir(self.dir)):
            if f.endswith(".json"):
                try:
                    with open(os.path.join(self.dir, f), encoding="utf-8") as fh:
                        d = json.load(fh)
                    out.append({"nama": d["nama"], "alamat": d["alamat"], "dibuat": d.get("dibuat", "")})
                except (OSError, ValueError, KeyError):
                    pass
        return out

    def get(self, name):
        try:
            with open(self._path(name), encoding="utf-8") as f:
                return json.load(f)
        except (OSError, ValueError):
            return None

    def _save(self, name, skhex, password, created):
        sk = key_from_hex(skhex)
        pub = pub_of(sk)
        d = {"jenis": "dompet-esp32", "versi": 1, "nama": name, "alamat": wallet.addr_of(pub), "pub": pub,
             "dibuat": created, "kunci_terenkripsi": encrypt(skhex, password)}
        tmp = self._path(name) + ".tmp"
        with open(tmp, "w", encoding="utf-8") as f:
            json.dump(d, f, indent=1)
        os.chmod(tmp, 0o600)
        os.replace(tmp, self._path(name))
        return d

    def create(self, name, password, created, skhex=None):
        """Buat dompet baru (atau dari kunci pemulihan). Kembalikan (dompet, kunci hex) atau (None, pesan salah)."""
        name = name.strip().lower()
        if not NAME_RE.match(name):
            return None, "nama dompet: huruf kecil/angka/-/_ (maks 24)"
        if len(password) < 8:
            return None, "sandi dompet minimal 8 karakter"
        if self.get(name):
            return None, "nama dompet sudah dipakai"
        if skhex is None:
            skhex = "%064x" % ec.generate_private_key(ec.SECP256K1()).private_numbers().private_value
        else:
            skhex = skhex.strip().lower()
            if not re.match(r"^[0-9a-f]{64}$", skhex):
                return None, "kunci pemulihan harus 64 karakter hex"
            try:
                key_from_hex(skhex)
            except ValueError:
                return None, "kunci pemulihan tidak valid"
        if any(w["alamat"] == wallet.addr_of(pub_of(key_from_hex(skhex))) for w in self.list()):
            return None, "dompet dengan kunci ini sudah ada"
        return self._save(name, skhex, password, created), skhex

    def restore_file(self, text, password, created):
        """Pulihkan dari isi file cadangan (JSON terenkripsi) + sandinya."""
        try:
            d = json.loads(text)
            enc = d["kunci_terenkripsi"]
        except (ValueError, KeyError, TypeError):
            return None, "isi file cadangan tidak dikenali"
        skhex = decrypt(enc, password)
        if not skhex:
            return None, "sandi salah untuk file cadangan ini"
        name = str(d.get("nama", "dompet")).lower()
        if self.get(name):
            name = (name[:18] + "-pulih")
        return self.create(name, password, created, skhex)

    def locked(self, name):
        n, until = self.fails.get(name, (0, 0))
        return max(0, int(until - time.time()))

    def login(self, name, password):
        """Token sesi, atau None. Salah 5 kali -> dompet dikunci 5 menit (cegah tebak sandi)."""
        d = self.get(name)
        if not d or self.locked(name):
            return None
        skhex = decrypt(d["kunci_terenkripsi"], password)
        if not skhex:
            n = self.fails.get(name, (0, 0))[0] + 1
            self.fails[name] = (0, time.time() + 300) if n >= 5 else (n, 0)
            print("Dompet: sandi salah untuk %s (%d)%s" % (name, n, ", dikunci 5 menit" if n >= 5 else ""), flush=True)
            time.sleep(1)   # perlambat tebakan sandi
            return None
        self.fails.pop(name, None)
        tok = secrets.token_urlsafe(24)
        self.sessions[tok] = (name, skhex, time.time() + SESSION_SEC)
        return tok

    def session(self, tok):
        s = self.sessions.get(tok or "")
        if not s or s[2] < time.time():
            self.sessions.pop(tok or "", None)
            return None
        self.sessions[tok] = (s[0], s[1], time.time() + SESSION_SEC)
        return s

    def logout(self, tok):
        self.sessions.pop(tok or "", None)

    def check_password(self, name, password):
        d = self.get(name)
        return d and decrypt(d["kunci_terenkripsi"], password)

    def sign_tx(self, skhex, ke, jumlah, nonce, catatan):
        sk = key_from_hex(skhex)
        pub = pub_of(sk)
        tx = {"dari": wallet.addr_of(pub), "pub": pub, "ke": ke, "jumlah": jumlah, "nonce": nonce,
              "waktu": int(time.time()), "catatan": wallet.clean_note(catatan)}
        r, s = decode_dss_signature(sk.sign(wallet.tx_msg(tx).encode(), ec.ECDSA(hashes.SHA256())))
        tx["sig"] = "%064x%064x" % (r, s)
        return tx
