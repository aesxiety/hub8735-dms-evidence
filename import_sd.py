"""
Impor evidence lama dari microSD (atau folder salinannya) ke server.

Contoh (microSD terbaca sebagai D:):
    python import_sd.py D:\\EVIDENCE
    python import_sd.py D:\\EVIDENCE --server https://hub8735-dms-evidence.vercel.app --key KUNCI_DEVICE --device HUB8735-01
    python import_sd.py D:\\EVIDENCE --skip-arsip

Aman dijalankan berulang: server menimpa file dengan nama yang sama,
bukan menggandakan. File di microSD tidak diubah / dihapus.
Hanya memakai pustaka standar Python (tanpa pip install).
"""
import argparse
import os
import re
import sys
import urllib.error
import urllib.parse
import urllib.request
import uuid

NAME = re.compile(r"^(DMS|NOHELM)_.+\.(jpg|mp4)$", re.IGNORECASE)
CTYPE = {"jpg": "image/jpeg", "mp4": "video/mp4"}


def post(server: str, device: str, key: str, path: str) -> str:
    base, ext = os.path.splitext(os.path.basename(path))
    kind = "photo" if ext.lower() == ".jpg" else "video"
    m = re.match(r"^(?:DMS|NOHELM)_(?:([A-Z]+)_)?\d", base)
    event = m.group(1) if m and m.group(1) else ("NOHELM" if base.startswith("NOHELM") else "")
    q = urllib.parse.urlencode({"device": device, "kind": kind, "name": base, "event": event})
    with open(path, "rb") as f:
        data = f.read()
    if len(data) > 4_300_000:
        return "LEWAT (>4.3 MB, batas Vercel)"
    b = "----imp" + uuid.uuid4().hex
    body = (
        f"--{b}\r\nContent-Disposition: form-data; name=\"file\"; filename=\"{base}{ext}\"\r\n"
        f"Content-Type: {CTYPE[ext.lower()[1:]]}\r\n\r\n"
    ).encode() + data + f"\r\n--{b}--\r\n".encode()
    req = urllib.request.Request(
        f"{server.rstrip('/')}/api/upload?{q}", data=body, method="POST",
        headers={"Content-Type": f"multipart/form-data; boundary={b}", "X-Device-Key": key},
    )
    try:
        with urllib.request.urlopen(req, timeout=60) as r:
            return "OK" if r.status == 200 else f"HTTP {r.status}"
    except urllib.error.HTTPError as e:
        return f"GAGAL {e.code} {e.read().decode(errors='ignore')[:80]}"
    except Exception as e:  # noqa: BLE001
        return f"GAGAL {e}"


def main() -> int:
    ap = argparse.ArgumentParser(description="Impor evidence microSD ke server")
    ap.add_argument("folder", help="folder EVIDENCE di microSD, contoh D:\\EVIDENCE")
    ap.add_argument("--server", default="https://hub8735-dms-evidence.vercel.app")
    ap.add_argument("--key", required=True, help="nilai DEVICE_KEY di Vercel")
    ap.add_argument("--device", default="HUB8735-01")
    ap.add_argument("--skip-arsip", action="store_true", help="lewati subfolder ARSIP")
    a = ap.parse_args()

    files = []
    for root, dirs, names in os.walk(a.folder):
        if a.skip_arsip:
            dirs[:] = [d for d in dirs if d.upper() != "ARSIP"]
        for n in names:
            if NAME.match(n):
                files.append(os.path.join(root, n))
    files.sort(key=os.path.basename)
    if not files:
        print("Tidak ada file evidence ditemukan di", a.folder)
        return 1

    ok = 0
    for i, p in enumerate(files, 1):
        res = post(a.server, a.device, a.key, p)
        ok += res == "OK"
        print(f"[{i}/{len(files)}] {os.path.basename(p)} -> {res}")
    print(f"Selesai: {ok} dari {len(files)} file terkirim ke {a.server}")
    return 0 if ok == len(files) else 2


if __name__ == "__main__":
    sys.exit(main())
