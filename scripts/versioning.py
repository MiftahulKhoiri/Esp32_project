# Mengisi FW_VERSION dan FW_BUILD secara otomatis saat build PlatformIO.
#   FW_VERSION = <BASE_VERSION>+<hash git 7 karakter>[-dirty]
#   FW_BUILD   = tanggal & jam build
# Versi juga ditulis ke .pio/build/<env>/fw_version.txt untuk skrip OTA di Pi
# (unit yang sudah memakai versi sama dilewati).
# Naikkan BASE_VERSION setiap rilis fitur/perbaikan (aturan: lihat ATURAN_PENGEMBANGAN.md).
import datetime
import os
import subprocess

Import("env")  # noqa: F821

BASE_VERSION = "2.2.0"


def git(*args):
    try:
        out = subprocess.check_output(["git", *args], cwd=env.subst("$PROJECT_DIR"),  # noqa: F821
                                      stderr=subprocess.DEVNULL)
        return out.decode().strip()
    except Exception:
        return ""


h = git("rev-parse", "--short=7", "HEAD") or "nogit"
if git("status", "--porcelain", "--", "src", "platformio.ini", "scripts"):
    h += "-dirty"
version = f"{BASE_VERSION}+{h}"
build = datetime.datetime.now().strftime("%Y-%m-%d %H:%M")

env.Append(CPPDEFINES=[  # noqa: F821
    ("FW_VERSION", env.StringifyMacro(version)),  # noqa: F821
    ("FW_BUILD", env.StringifyMacro(build)),  # noqa: F821
])

build_dir = env.subst("$BUILD_DIR")  # noqa: F821
os.makedirs(build_dir, exist_ok=True)
with open(os.path.join(build_dir, "fw_version.txt"), "w") as f:
    f.write(version + "\n")
print(f"[versi] FW_VERSION={version} FW_BUILD={build}")
