#!/usr/bin/env python3
"""Uji celah dompet koin: kirim transfer nakal ke server Pi dan pastikan semuanya DITOLAK.

    python3 tools/uji_dompet.py                       # server lokal http://127.0.0.1:8070
    python3 tools/uji_dompet.py http://10.146.52.3:8070

Memakai kunci sementara buatan skrip ini (bukan kunci ESP32). Setiap percobaan dicatat server di
~/esp32-chain/tx_ditolak.jsonl dan tampil di halaman /wallet bagian "Transfer ditolak".
"""
import json
import sys
import time
import urllib.request

from cryptography.hazmat.primitives import hashes
from cryptography.hazmat.primitives.asymmetric import ec
from cryptography.hazmat.primitives.asymmetric.utils import decode_dss_signature
from cryptography.hazmat.primitives.serialization import Encoding, PublicFormat

sys.path.insert(0, __file__.rsplit("/", 1)[0])
import wallet  # noqa: E402

BASE = (sys.argv[1] if len(sys.argv) > 1 else "http://127.0.0.1:8070").rstrip("/")


class Key:
    def __init__(self):
        self.sk = ec.generate_private_key(ec.SECP256K1())
        self.pub = self.sk.public_key().public_bytes(Encoding.X962, PublicFormat.CompressedPoint).hex()
        self.addr = wallet.addr_of(self.pub)

    def tx(self, ke, jumlah, nonce, catatan="uji"):
        t = {"dari": self.addr, "pub": self.pub, "ke": ke, "jumlah": jumlah, "nonce": nonce,
             "waktu": int(time.time()), "catatan": catatan}
        r, s = decode_dss_signature(self.sk.sign(wallet.tx_msg(t).encode(), ec.ECDSA(hashes.SHA256())))
        t["sig"] = "%064x%064x" % (r, s)
        return t


def send(t):
    body = "".join("%s=%s\n" % (k, v) for k, v in t.items()).encode()
    r = urllib.request.urlopen(urllib.request.Request(BASE + "/tx", data=body), timeout=5).read().decode()
    return dict(l.split("=", 1) for l in r.splitlines() if "=" in l)


def info(addr):
    return json.load(urllib.request.urlopen(BASE + "/wallet/%s.json" % addr, timeout=5))


def main():
    me, other = Key(), Key()
    ws = json.load(urllib.request.urlopen(BASE + "/wallets.json", timeout=5))
    victim = next((w["alamat"] for w in ws if w["saldo"] > 0), other.addr)
    print("Server:", BASE)
    print("Dompet uji:", me.addr, "(saldo %d)" % info(me.addr)["saldo"])
    cases = []
    t = me.tx(other.addr, 1_000_000, 1)
    cases.append(("Saldo tidak cukup", t))
    t = me.tx(other.addr, 5, 1)
    t["jumlah"] = 500                      # jumlah diubah setelah ditandatangani
    cases.append(("Jumlah diubah setelah tanda tangan", t))
    t = me.tx(other.addr, 5, 1)
    t["dari"] = victim                     # mencuri: pakai alamat orang lain dengan kunci sendiri
    cases.append(("Mencuri dari alamat lain (%s...)" % victim[:12], t))
    t = me.tx(other.addr, 5, 1)
    t["sig"] = "0" * 128
    cases.append(("Tanda tangan palsu", t))
    cases.append(("Nonce melompat", me.tx(other.addr, 5, 7)))
    cases.append(("Kirim ke diri sendiri", me.tx(me.addr, 5, 1)))
    t = me.tx(other.addr, 5, 1, "abc|def")
    cases.append(("Catatan berisi karakter terlarang", t))
    ok = 0
    for name, t in cases:
        r = send(t)
        good = r.get("status") == "tolak"
        ok += good
        print("%s %-40s -> %s: %s" % ("LULUS" if good else "GAGAL", name, r.get("status"), r.get("msg", "")))
    print("%d dari %d serangan ditolak" % (ok, len(cases)))
    return 0 if ok == len(cases) else 1


if __name__ == "__main__":
    sys.exit(main())
