"""Halaman /dompet di Pi: dompet utama pemilik (terpisah dari node ESP32). Dipanggil dari ota_server.py.

handle(pool, method, path, query, form, cookie_token) -> (kode, isi, content-type, header tambahan) atau None.
"""
import html
import io
import os
import tarfile
import time
from urllib.parse import quote

import pool_chain
import wallet

esc = html.escape

LIVE = """<div class=box id=live style="margin:10px 0"><b id=lv_h>&#9935;&#65039; memuat status mining...</b>
<small id=lv_s></small><div id=lv_n style="font-size:.85em;margin-top:6px"></div>
<small><a href=/pool>detail mining</a></small></div><div id=lv_r></div>
<script>
const LA='%s';
async function lv(){try{const d=await(await fetch('/pool/status.json?alamat='+LA)).json();
document.getElementById('lv_h').innerHTML='&#9935;&#65039; '+d.aktif+' dari '+d.total+' node sedang mining &middot; '+d.khs.toLocaleString('id-ID')+' kH/s total';
document.getElementById('lv_s').textContent='Mencari blok #'+d.tinggi+', target '+d.target+' nol';
document.getElementById('lv_n').innerHTML=d.node.map(n=>'<span class=dot style="background:#22c55e"></span>'+(n.panel?'<a href="'+n.panel+'" target=_blank>'+n.nama.replace(/[<>&]/g,'')+'</a>':n.nama.replace(/[<>&]/g,''))+(n.mo?' &#9935;&#65039;':'')+' '+n.khs+' kH/s &middot; '+n.lapor+' dtk lalu').join('<br>')||'<small>Tidak ada node aktif. Jalankan "Mining bersama (Pi)" di panel ESP32.</small>';
if(LA&&d.hadiah.length){const k='lv_last_'+LA,last=+(localStorage.getItem(k)||0),baru=d.hadiah.filter(h=>h.tinggi>last);
if(last&&baru.length)document.getElementById('lv_r').innerHTML=baru.map(h=>'<div class=ok>&#127881; +'+h.jumlah+' koin dari blok #'+h.tinggi+(h.penemu?' oleh '+h.penemu.replace(/[<>&]/g,''):'')+(h.jenis=='blok offline'?' (blok offline)':h.jenis=='bagi hadiah'?' (bagian share blok #'+h.blok+')':'')+'</div>').join('')+document.getElementById('lv_r').innerHTML;
localStorage.setItem(k,Math.max(last,...d.hadiah.map(h=>h.tinggi)))}}catch(e){document.getElementById('lv_h').textContent='Status mining tidak terbaca'}}
lv();setInterval(lv,5000);
</script>"""


def _ok(body, title="Dompet utama"):
    return 200, pool_chain._page(title, body), "text/html; charset=utf-8", {}


def _go(where, cookie=None):
    h = {"Location": where}
    if cookie is not None:
        h["Set-Cookie"] = ("dompet=%s; Path=/; HttpOnly; SameSite=Strict" % cookie) if cookie else \
            "dompet=; Path=/; Max-Age=0; HttpOnly; SameSite=Strict"
    return 303, "", "text/plain; charset=utf-8", h


def _msg(q):
    m = q.get("pesan", [""])[0]
    ok = q.get("ok", ["1"])[0] == "1"
    return ("<div class=%s>%s</div>" % ("ok" if ok else "warn", esc(m))) if m else ""


def _home(pool, q):
    st = pool.wallets_store
    ws = st.list()
    utama = pool.utama
    led = pool.ledger()
    rows = "".join("<tr><td>%s%s<br><code>%s</code></td><td><b>%s</b></td></tr>"
                   % (esc(w["nama"]), " &#11088; utama" if w["alamat"] == utama else "", w["alamat"],
                      pool_chain._grp(led.bal.get(w["alamat"], 0))) for w in ws) \
        or "<tr><td colspan=2>Belum ada dompet utama. Buat di bawah.</td></tr>"
    opts = "".join("<option>%s</option>" % esc(w["nama"]) for w in ws)
    kode = ("<input name=kode placeholder='kode pendaftaran dari pemilik' maxlength=6 inputmode=numeric><br>"
            "<small>Kode pendaftaran tampil di halaman dompet pemilik dan di log Pi "
            "(<code>journalctl --user -u esp32-ota | grep kode</code>).</small><br>") if ws else \
        "<small>Akun pertama menjadi <b>pemilik</b> dan dompetnya menjadi dompet utama.</small><br>"
    body = (LIVE % "") + """<h1>&#128091; Dompet utama</h1>%s
<p><small>Dompet pemilik yang disimpan di Pi, <b>terpisah dari node ESP32</b>. Hadiah mining semua node masuk ke dompet
utama (&#11088;), jadi kalau node rusak koin tidak hilang. Node hanya memakai kuncinya sendiri untuk menandatangani
kiriman blok. Kunci dompet dienkripsi dengan sandi dompet. Simpan cadangannya: kalau kartu SD Pi rusak, dompet
bisa dipulihkan dari cadangan di Pi baru. Koin mainan untuk belajar, tidak bernilai uang.</small></p>
<table><tr><th>Dompet</th><th>Saldo</th></tr>%s</table>
<h2>&#128273; Masuk</h2><form method=post action=/dompet/masuk><select name=nama>%s</select>
<input name=sandi type=password placeholder="sandi dompet" autocomplete=current-password> <button>Masuk</button></form>
<h2>&#128221; Daftar akun baru</h2><form method=post action=/dompet/buat>
<input name=nama placeholder="nama akun, mis. pemilik" maxlength=24 pattern="[a-z0-9][a-z0-9_-]*"><br>
<input name=sandi type=password placeholder="sandi dompet (min. 8)" autocomplete=new-password><br>
<input name=sandi2 type=password placeholder="ulangi sandi" autocomplete=new-password><br>%s<button>Daftar</button>
<small>Setiap akun punya dompet sendiri. Sandi tidak bisa direset; lupa sandi = pulihkan dari cadangan.</small></form>
<h2>Pulihkan dompet</h2>
<details><summary>Dari kunci pemulihan (64 hex)</summary><form method=post action=/dompet/pulih>
<input name=kunci placeholder="kunci pemulihan" maxlength=64><br><input name=nama placeholder="nama dompet" maxlength=24><br>
<input name=sandi type=password placeholder="sandi baru (min. 8)" autocomplete=new-password><br>%s<button>Pulihkan</button></form></details>
<details><summary>Dari file cadangan (.json)</summary><form method=post action=/dompet/pulihfile>
<input type=file accept=".json,application/json" onchange="const r=new FileReader();r.onload=()=>this.form.isi.value=r.result;r.readAsText(this.files[0])">
<textarea name=isi rows=4 style="width:100%%;background:#1e293b;color:#e2e8f0" placeholder="atau tempel isi file cadangan"></textarea><br>
<input name=sandi type=password placeholder="sandi dompet saat cadangan dibuat"><br>%s<button>Pulihkan</button></form></details>
<p><a href=/wallet>Saldo semua dompet</a> &middot; <a href=/pool>Mining</a> &middot; <a href=/chain>Rantai blok</a></p>""" % (
        _msg(q), rows, opts or "<option disabled>belum ada</option>", kode, kode, kode)
    return _ok(body)


def _created(d, skhex, tok):
    body = """<h1>&#9989; Dompet "%s" dibuat</h1>
<div class=warn><b>Simpan cadangan sekarang.</b> Kunci pemulihan di bawah ini hanya ditampilkan sekali. Siapa pun yang tahu
kunci ini bisa memakai koinnya. Tulis atau simpan di tempat aman (bukan di Pi yang sama).</div>
<div class=kv><span>Alamat</span><code>%s</code><span>Kunci pemulihan</span><code>%s</code></div>
<p><a class=btn href=/dompet/unduh>&#128190; Unduh file cadangan (terenkripsi dengan sandi)</a></p>
<p><label><input type=checkbox onchange="document.getElementById('lanjut').style.display=this.checked?'':'none'">
Saya sudah menyimpan kunci pemulihan atau file cadangan</label></p>
<p id=lanjut style="display:none"><a href=/dompet/saya>Lanjut ke dompet &rarr;</a></p>""" % (
        esc(d["nama"]), d["alamat"], skhex)
    code, page, ct, _ = _ok(body)
    return code, page, ct, {"Set-Cookie": "dompet=%s; Path=/; HttpOnly; SameSite=Strict" % tok}


def _mine(pool, s, q):
    name = s[0]
    d = pool.wallets_store.get(name)
    if not d:
        return _go("/dompet", "")
    addr = d["alamat"]
    info = pool.wallet_info(addr)
    names = pool.names()
    others = [w for w in pool.wallets() if w["alamat"] != addr]
    for w in pool.wallets_store.list():
        if w["alamat"] != addr and all(o["alamat"] != w["alamat"] for o in others):
            others.append({"alamat": w["alamat"], "nama": w["nama"], "saldo": 0})
    opts = "".join("<option value=%s>%s (%s)</option>" % (w["alamat"], esc(w["nama"] or w["alamat"][:14]),
                                                         pool_chain._grp(w["saldo"])) for w in others)
    hist = "".join("<tr><td class=%s><b>%s%s</b></td><td>%s<br><small>%s%s</small></td></tr>"
                   % ("wp" if e["jumlah"] > 0 else "wm", "+" if e["jumlah"] > 0 else "", pool_chain._grp(e["jumlah"]),
                      {"hadiah": "&#127942; hadiah blok", "blok offline": "&#128225; hadiah blok offline",
                       "bagi hadiah": "&#9935;&#65039; " + esc(e["catatan"]), "temuan": "&#127942; " + esc(e["catatan"])}.get(
                          e["jenis"], ("ke " if e["jenis"] == "kirim" else "dari ") + esc(e["nama_lawan"] or e["lawan"][:16])),
                      esc(e["status"]), (" &middot; " + esc(e["catatan"])) if e["catatan"] and e["jenis"] in ("kirim", "terima") else "")
                   for e in info["riwayat"]) or "<tr><td colspan=2>Belum ada</td></tr>"
    is_main = pool.utama == addr
    body = """<h1>&#128091; %s%s</h1>%s""" % (esc(name), " &#11088;" if pool.utama == addr else "", LIVE % addr) + """%s
<div class=grid><div class=box><b>%s koin</b><small>saldo%s</small></div><div class=box><b>%d</b><small>transfer keluar</small></div></div>
<div class=kv><span>Alamat</span><code>%s</code></div>
%s
<h2>Kirim koin</h2><form method=post action=/dompet/kirim><select name=ke><option value="">pilih penerima</option>%s</select>
<input name=ke2 placeholder="atau tempel alamat esp1..." maxlength=44><br>
<input name=jumlah type=number min=1 placeholder="jumlah koin"> <input name=catatan maxlength=60 placeholder="catatan (opsional)"><br>
<button>Kirim</button></form>
<h2>Riwayat</h2><table>%s</table>
<h2>Cadangan</h2>
<p><a href=/dompet/unduh>&#128190; Unduh file cadangan dompet</a> &middot; <a href=/dompet/cadangan-pi.tar.gz>&#128230; Unduh cadangan semua data Pi
(rantai blok, statistik, dompet terenkripsi)</a></p>
<form method=post action=/dompet/kunci><input name=sandi type=password placeholder="sandi dompet"> <button>Tampilkan kunci pemulihan</button></form>
%s
<form method=post action=/dompet/keluar><button>Keluar</button></form>
<p><a href=/dompet>Semua dompet</a> &middot; <a href=/wallet>Saldo semua dompet</a></p>""" % (
        _msg(q), pool_chain._grp(info["saldo"]),
        (", tersedia %s" % pool_chain._grp(info["tersedia"])) if info["tersedia"] != info["saldo"] else "",
        info["nonce_berikut"] - 1, addr,
        "<p>&#11088; Dompet utama: hadiah mining semua node masuk ke sini (kecuali node yang diatur ke alamat lain).</p>"
        if is_main else ("<form method=post action=/dompet/utama><button>&#11088; Jadikan dompet utama (penerima hadiah mining)</button></form>"
                         if name == pool.owner else ""),
        opts, hist,
        ("<h2>&#128101; Pendaftaran akun</h2><p>Kamu pemilik. Kode pendaftaran untuk akun baru: <code style='font-size:1.4em'>%s</code></p>"
         "<form method=post action=/dompet/kode><button>Buat kode baru</button></form>"
         "<h2>&#128260; Mulai rantai baru</h2><p><small>Rantai sekarang (%d blok) diarsipkan ke ~/esp32-chain/arsip/, lalu "
         "rantai dimulai dari nol dengan aturan baru. Akun dompet, kunci, dan node terdaftar tetap, tapi <b>semua saldo kembali "
         "ke 0</b> karena saldo dihitung dari rantai.</small></p><form method=post action=/dompet/reset>"
         "<input name=konfirmasi placeholder='ketik MULAI BARU' maxlength=12 autocomplete=off><br>"
         "<input name=sandi type=password placeholder='sandi dompet kamu'><br><button class=danger>Arsipkan dan mulai baru</button></form>"
         % (esc(pool.reg_code), len(pool.chain)))
        if name == pool.owner else "")
    return _ok(body, "Dompet " + name)


def _backup_tar(pool):
    buf = io.BytesIO()
    with pool.lock, tarfile.open(fileobj=buf, mode="w:gz") as tar:
        tar.add(pool_chain.DIR, arcname="esp32-chain")
    return buf.getvalue()


def handle(pool, method, path, q, form, tok):
    st = pool.wallets_store
    s = st.session(tok)
    now = pool_chain.t12()
    if method == "GET":
        if path == "/dompet":
            return _go("/dompet/saya") if s else _home(pool, q)
        if path == "/dompet/saya":
            return _mine(pool, s, q) if s else _go("/dompet")
        if path == "/dompet/unduh" and s:
            d = st.get(s[0])
            import json
            return 200, json.dumps(d, indent=1), "application/json; charset=utf-8", {
                "Content-Disposition": "attachment; filename=dompet-%s-cadangan.json" % s[0]}
        if path == "/dompet/cadangan-pi.tar.gz" and s:
            return 200, _backup_tar(pool), "application/gzip", {
                "Content-Disposition": "attachment; filename=cadangan-pi-esp32-%s.tar.gz" % time.strftime("%Y%m%d-%H%M")}
        if path.startswith("/dompet"):
            return _go("/dompet")
        return None
    # POST
    need = bool(st.list())
    if path in ("/dompet/buat", "/dompet/pulih", "/dompet/pulihfile") and need and \
            (not pool.reg_code or form.get("kode", "").strip() != pool.reg_code):
        return _go("/dompet?ok=0&pesan=" + quote("Kode pendaftaran salah. Minta ke pemilik (halaman dompet pemilik atau log Pi)."))
    if path == "/dompet/buat":
        if form.get("sandi", "") != form.get("sandi2", ""):
            return _go("/dompet?ok=0&pesan=" + quote("Sandi dan ulangan sandi tidak sama"))
        d, sk = st.create(form.get("nama", ""), form.get("sandi", ""), now)
        if not d:
            return _go("/dompet?ok=0&pesan=" + quote(sk))
        if not need:
            pool.set_owner(d["nama"])
        if not pool.utama:
            pool.set_utama(d["alamat"])
        return _created(d, sk, st.login(d["nama"], form["sandi"]))
    if path in ("/dompet/pulih", "/dompet/pulihfile"):
        if path == "/dompet/pulih":
            d, e = st.create(form.get("nama", ""), form.get("sandi", ""), now, form.get("kunci", ""))
        else:
            d, e = st.restore_file(form.get("isi", ""), form.get("sandi", ""), now)
        if not d:
            return _go("/dompet?ok=0&pesan=" + quote(e))
        if not need:
            pool.set_owner(d["nama"])
        if not pool.utama:
            pool.set_utama(d["alamat"])
        return _go("/dompet/saya?pesan=" + quote("Dompet dipulihkan, saldo dihitung dari rantai blok"),
                   st.login(d["nama"], form["sandi"]))
    if path == "/dompet/masuk":
        nm = form.get("nama", "")
        t = st.login(nm, form.get("sandi", ""))
        if t:
            return _go("/dompet/saya", t)
        lk = st.locked(nm)
        return _go("/dompet?ok=0&pesan=" + quote("Terlalu banyak sandi salah, coba lagi %d detik lagi" % lk if lk
                                                 else "Nama atau sandi salah"))
    if not s:
        return _go("/dompet")
    if path == "/dompet/keluar":
        st.logout(tok)
        return _go("/dompet", "")
    if path == "/dompet/kode" and s[0] == pool.owner:
        pool.new_reg_code()
        return _go("/dompet/saya?pesan=" + quote("Kode pendaftaran baru dibuat"))
    if path == "/dompet/reset" and s[0] == pool.owner:
        if form.get("konfirmasi", "").strip().upper() != "MULAI BARU":
            return _go("/dompet/saya?ok=0&pesan=" + quote("Ketik MULAI BARU untuk konfirmasi"))
        if not st.check_password(s[0], form.get("sandi", "")):
            return _go("/dompet/saya?ok=0&pesan=" + quote("Sandi salah"))
        dst, n = pool.reset_chain()
        return _go("/dompet/saya?pesan=" + quote("Rantai baru dimulai. %d blok lama diarsipkan di %s" % (n, dst)))
    if path == "/dompet/utama" and s[0] == pool.owner:
        pool.set_utama(st.get(s[0])["alamat"])
        return _go("/dompet/saya?pesan=" + quote("Sekarang dompet utama: hadiah mining node masuk ke sini"))
    if path == "/dompet/kunci":
        sk = st.check_password(s[0], form.get("sandi", ""))
        if not sk:
            return _go("/dompet/saya?ok=0&pesan=" + quote("Sandi salah"))
        return _ok("<h1>&#128273; Kunci pemulihan</h1><div class=warn>Jangan dibagikan. Siapa pun yang tahu kunci ini bisa "
                   "memakai koinnya.</div><code>%s</code><p><a href=/dompet/saya>Kembali</a></p>" % sk)
    if path == "/dompet/kirim":
        ke = (form.get("ke2", "").strip() or form.get("ke", "")).lower()
        try:
            jumlah = int(form.get("jumlah", "0"))
        except ValueError:
            jumlah = 0
        addr = st.get(s[0])["alamat"]
        info = pool.wallet_info(addr)
        tx = st.sign_tx(s[1], ke, jumlah, info["nonce_berikut"], form.get("catatan", ""))
        r = pool.submit_tx(tx, "dompet-pi")
        kv = dict(l.split("=", 1) for l in r.splitlines() if "=" in l)
        ok = kv.get("status") == "diterima"
        return _go("/dompet/saya?ok=%d&pesan=%s" % (ok, quote(
            "Transfer %d koin diterima, menunggu blok berikutnya" % jumlah if ok else "Ditolak: " + kv.get("msg", kv.get("status", "")))))
    return _go("/dompet")
