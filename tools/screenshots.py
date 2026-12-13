#!/usr/bin/env python3
"""Buat tangkapan layar panel web tanpa perangkat ESP32.

Halaman panel diambil dari src/main.cpp (PAGE + PAGE_STYLE), semua permintaan ke ESP32 diganti data contoh,
lalu dirender dengan Chromium/Chrome headless pada lebar HP (390 px).

Pakai:  python3 tools/screenshots.py [folder_keluaran]      (bawaan: docs/screenshots)
Butuh:  chromium (atau google-chrome), python3-pil, dan font emoji (mis. Noto Color Emoji) supaya ikon tampil.
"""
import os
import re
import shutil
import subprocess
import sys
import tempfile
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OUT = os.path.abspath(sys.argv[1] if len(sys.argv) > 1 else os.path.join(ROOT, "docs", "screenshots"))
src = open(os.path.join(ROOT, "src", "main.cpp"), encoding="utf-8").read()

m = re.search(r'#define PAGE_STYLE \\\n(.*?)\n\n', src, re.S)
style = "".join(re.findall(r'"((?:[^"\\]|\\.)*)"', m.group(1))).replace('\\"', '"')
page = re.search(r'const char PAGE\[\] PROGMEM = R"HTML\((.*?)\)HTML"', src, re.S).group(1)
page = page.replace("%STYLE%", style)
vals = {"S1": "Ap", "S2": "Rumah", "S3": "", "AP_SSID": "ESP32_Repeater1", "AP_IP": "10.10.10.1", "MAX_CLI": "8",
        "UNIT_NAME": "repeater1", "DEF_NAME": "repeater-34e898", "WD_INT": "30", "WD_RC": "2", "WD_SW": "5",
        "WD_RS": "15", "UPD_URL": "", "UPD_AUTO": "24", "AP_ONLY": "", "MINE_ONLY": "",
        "TX_OPTS": '<option value="78" selected>19.5 dBm (maks)</option>'}
page = re.sub(r"%([A-Z_0-9]+)%", lambda k: vals.get(k.group(1), "x"), page)

HASH = "000005b71c6ba823fd1f64cfdc8faf30fd19b76e6e0a1b2c3d4e5f6a7b8c9d0e"
MOCK = r"""<script>
const _now=Math.floor(Date.now()/1000),S=window.__S||{};
const LOG=['[10:36:26 PM] [NTP] Jam tersinkron','[10:36:27 PM] [STA] Terhubung ke sumber 1 "Ap", IP 192.168.43.20, kanal 6, RSSI -52',
'[10:36:27 PM] [AP] NAPT aktif','[10:38:02 PM] [AP] Klien masuk','[10:40:00 PM] [MINING] Mining demo mulai (hasil tidak masuk dompet): target 5 digit nol (rata-rata 1048576 percobaan per blok)',
'[10:40:00 PM] [MINING] Perkiraan waktu per blok: sekitar 2 menit (pada 10 kH/s)','[10:40:00 PM] [MINING] Blok #1: merkle 3fa9c1d2e4b5a6f7..., mulai mencari nonce',
'[10:40:04 PM] [MINING] Hash terbaik baru: 4 nol (nonce 41.233)','[10:40:04 PM] [MINING]   0000a3f1c2d4e5b6a7c8d9e0f1a2b3c4d5e6f7a8b9c0d1e2f3a4b5c6d7e8f9a0',
'[10:40:10 PM] [MINING] Blok #1: 101.376 percobaan, 10.1 kH/s, terbaik 4/5 nol','[10:40:20 PM] [MINING] Blok #1: 202.752 percobaan, 10.1 kH/s, terbaik 4/5 nol',
'[10:40:31 PM] [MINING] Hash terbaik baru: 5 nol (nonce 318.441)','[10:40:31 PM] [MINING]   HASH',
'[10:40:31 PM] [MINING] *** BLOK #1 DITEMUKAN *** nonce 318.441, 318.442 percobaan, 31.5 dtk','[10:40:31 PM] [MINING] Blok #2: merkle 9b1e77c0a4d2f3e1..., mulai mencari nonce'].join('\n').replace('HASH','%HASH%')+'\n';
const RES='✅ Blok ditemukan\nTarget: 5 digit nol (00000ffffff...)\nJumlah percobaan: 318.442\nWaktu dibutuhkan: 00:31 (31.5 dtk)\nNonce: 318.441\nHash: %HASH%\nKecepatan rata-rata: 10,1 kH/s';
const R=o=>({ok:true,status:200,json:async()=>o,text:async()=>typeof o=='string'?o:JSON.stringify(o),headers:{get:k=>k=='X-Next'?'1':null}});
let lg=0;
const PI='http://192.168.43.10:8070',ME='esp1c3a91f0e5d27b4486a0f3e2b9d1c7a55e6f04b21',
WS=[{alamat:ME,nama:'repeater1',saldo:135},{alamat:'esp17f20aa93c1e4d5b6a7980c1d2e3f4a5b6c7d8e9f',nama:'repeater2',saldo:100},{alamat:'esp1a0b1c2d3e4f5a6b7c8d9e0f1a2b3c4d5e6f7a8b9',nama:'repeater3',saldo:50}];
window.fetch=async(u)=>{
if(u=='/wallet')return R({addr:ME,pub:'02ab',pool:PI,auto:true,err:''});
if(u.startsWith(PI+'/wallets.json'))return R(WS);
if(u.startsWith(PI+'/wallet/'))return R({alamat:ME,nama:'repeater1',saldo:135,tersedia:125,nonce_berikut:3,ditolak:[{waktu:'2026-12-14 12:41:05 AM',alasan:'transfer ganda (double spend): nonce 2 sudah dipakai'}],riwayat:[
{jenis:'kirim',jumlah:-10,lawan:WS[2].alamat,nama_lawan:'repeater3',catatan:'bayar tes',status:'menunggu blok',waktu_teks:'2026-12-14 12:42:10 AM'},
{jenis:'hadiah',jumlah:50,lawan:'',nama_lawan:'',catatan:'hadiah blok',status:'masuk blok #7',waktu_teks:'2026-12-14 12:39:52 AM'},
{jenis:'terima',jumlah:5,lawan:WS[1].alamat,nama_lawan:'repeater2',catatan:'kembalian',status:'masuk blok #6',waktu_teks:'2026-12-14 12:35:12 AM'},
{jenis:'kirim',jumlah:-20,lawan:WS[1].alamat,nama_lawan:'repeater2',catatan:'',status:'masuk blok #5',waktu_teks:'2026-12-14 12:31:40 AM'}]});
if(u.startsWith('/live'))return R({t:Date.now(),sta:true,rssi:-52,cl:3,cnt:true,rx:1,tx:1,heap:150000,temp:52.3,now:_now,inet:true,wd:true,mx:8,job:S.run?'Mining demo':''});
if(u.startsWith('/status'))return R({sta:true,sta_ssid:'Ap',src:1,rssi:-52,sta_ip:'192.168.43.20',gw:'192.168.43.1',dns:'192.168.43.1',ch:6,chain:'',ap_ssid:'ESP32_Repeater1',ap_ip:'10.10.10.1',clients:3,max_cli:8,napt:true,wd_int:30,inet:true,inet_chk:5,inet_ok:5,wd_act:'-',wd_age:-1,up:93784,reset:'listrik nyala',heap:151200,heap_min:118400,temp:52.3,temp_approx:true,tx:78,fw:'2.4.7+3cd3153',build:'2026-12-13 11:28 PM',part:'app1',chip:'ESP32-D0WD-V3',host:'repeater1',id:'28:05:A5:34:E8:98',
cl:[{m:'A4:5E:60:11:22:33',i:'10.10.10.2',r:-41},{m:'3C:22:FB:44:55:66',i:'10.10.10.3',r:-58},{m:'D8:3A:DD:77:88:99',i:'10.10.10.4',r:-63}],upd_url:'http://192.168.43.10:8070',upd_via:'mDNS',pull_msg:'Sudah versi terbaru',pull_st:'idle',pull_age:600,pull_pct:0,env:'esp32',fl_total:4194304,fw_size:1353264,slot:1966080,nvs_used:41,nvs_total:630});
if(u.startsWith('/log'))return R(lg++?'':LOG);
if(u.startsWith('/task'))return R({run:!!S.run,name:'Mining demo',ms:S.run?47000:31500,pct:S.run?33:100,
msg:S.run?'Blok: #2\nPercobaan: 352.256 (perkiraan 1.048.576)\nKecepatan: 10.1 kH/s\nHash terbaik: 0000a1b2c3d4... (4 dari 5 nol)':RES,
list:[{id:'mining',label:'Mining demo',desc:'Demo: hasil tidak masuk rantai dan dompet. Meniru proof-of-work Bitcoin.',def:'5'},{id:'latency',label:'Latensi internet',desc:'Ping beberapa server.',def:'5'},{id:'speed',label:'Tes kecepatan unduh',desc:'Unduh 1 MB.',def:'pi'}],
hist:[{t:_now-120,name:'Mining demo',arg:'5',msg:RES},{t:_now-1800,name:'Latensi internet',arg:'5',msg:'Rata-rata: 38 ms\nTerendah: 31 ms\nTertinggi: 52 ms\nGagal: 0 dari 5'}],
send:'',pi:'http://192.168.43.10:8070'});
return R({})};
</script>""".replace("%HASH%", HASH)

i = page.index("<script>\nconst CSRF")
page = page[:i] + MOCK + page[i:]

# (nama file, tab, tema, kartu terbuka, status tugas berjalan, JS tambahan setelah halaman dimuat)
SCENES = [
    ("1_dashboard_gelap", "home", "d", [], 1, ""),
    ("2_dashboard_terang", "home", "l", [], 0, ""),
    ("3_pantau", "pantau", "d", ["d_st"], 0, ""),
    ("4_alat_mining", "alat", "d", ["d_log", "d_tk"], 1, ""),
    ("5_riwayat", "alat", "l", ["d_th"], 0, "$('d_log').open=false;$('d_tk').open=false;"),
    ("6_pengaturan", "atur", "d", ["d_wifi"], 0, ""),
    ("7_sistem", "sistem", "l", ["d_inf"], 0, ""),
    ("8_konfirmasi", "sistem", "d", ["d_up"], 0, "pull(1);"),
    ("9_dompet", "alat", "d", ["d_wal"], 0, "$('d_log').open=false;$('d_tk').open=false;"),
]

chrome = shutil.which("chromium") or shutil.which("chromium-browser") or shutil.which("google-chrome")
if not chrome:
    sys.exit("Chromium/Chrome tidak ditemukan")
from PIL import Image  # noqa: E402

os.makedirs(OUT, exist_ok=True)
tmp = tempfile.mkdtemp()
for name, tab, thm, opn, run, js in SCENES:
    pre = ("<script>window.__S={run:%d};localStorage.setItem('esp_tab','%s');localStorage.setItem('esp_thm','%s');"
           "localStorage.setItem('esp_open','%s');addEventListener('load',()=>setTimeout(()=>{%s},300))</script>"
           % (run, tab, thm, str(opn).replace("'", '"'), js))
    html = os.path.join(tmp, name + ".html")
    open(html, "w", encoding="utf-8").write(page.replace("<body>", "<body>" + pre, 1))
    png = os.path.join(tmp, name + ".png")
    subprocess.run([chrome, "--headless=new", "--no-sandbox", "--disable-gpu", "--hide-scrollbars",
                    "--user-data-dir=" + os.path.join(tmp, "prof_" + name), "--window-size=390,844",
                    "--virtual-time-budget=4000", "--screenshot=" + png, "file://" + html],
                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=90)
    if not os.path.exists(png):
        print("GAGAL:", name)
        continue
    out = os.path.join(OUT, name + ".jpg")
    Image.open(png).convert("RGB").save(out, quality=82, optimize=True, progressive=True)
    print("%-22s %6d byte" % (name + ".jpg", os.path.getsize(out)))
# Halaman server Pi (mining, rantai, dompet). Butuh server berisi data, mis.:
#   SHOT_PI=http://127.0.0.1:8070 python3 tools/screenshots.py
PI = os.environ.get("SHOT_PI", "").rstrip("/")
for name, path in ([("10_pi_mining", "/pool"), ("11_pi_rantai", "/chain"), ("12_pi_uji_palsu", "/chain?uji=2&apa=penemu"),
                    ("13_pi_dompet", "/wallet"), ("14_pi_dompet_utama", "/dompet")] if PI else []):
    png = os.path.join(tmp, name + ".png")
    subprocess.run([chrome, "--headless=new", "--no-sandbox", "--disable-gpu", "--hide-scrollbars",
                    "--user-data-dir=" + os.path.join(tmp, "prof_" + name), "--window-size=390,1100",
                    "--virtual-time-budget=2000", "--screenshot=" + png, PI + path],
                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=90)
    if os.path.exists(png):
        out = os.path.join(OUT, name + ".jpg")
        Image.open(png).convert("RGB").save(out, quality=82, optimize=True, progressive=True)
        print("%-22s %6d byte" % (name + ".jpg", os.path.getsize(out)))
shutil.rmtree(tmp, ignore_errors=True)
