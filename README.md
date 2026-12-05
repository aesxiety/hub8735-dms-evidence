# HUB 8735 DMS - Evidence Server

Sistem Driver Monitoring (DMS) berbasis board HUB 8735 (Realtek RTL8735B / AmebaPro2) dengan penyimpanan bukti (foto + video) ke server.

## Isi repo
- `HUB8735_DMS.ino` : firmware board (deteksi YOLOv7-tiny di NPU, WiFi manager tanpa hardcode, upload evidence)
- `api/`, `lib/`, `public/`, `vercel.json`, `package.json` : server evidence (Vercel serverless + dashboard web)
- `import_sd.py` : impor evidence lama dari microSD ke server

## Alur
Board mendeteksi kejadian -> simpan JPG + MP4 ke microSD (`EVIDENCE/<tanggal>/`) -> upload HTTPS ke `/api/upload` -> Supabase (tabel `evidence` + Storage privat) -> dashboard web (login).

## WiFi tanpa hardcode
WiFi disimpan di `WIFICONFIG/wifi.cfg` pada microSD. Jika belum ada atau gagal konek, board membuat hotspot `HUB8735-<SSID>` dan halaman setup di http://192.168.1.1. Perintah Serial: `RESETWIFI`, `SETWIFI ssid|password`, `SETSERVER host[:port][|kunci]`.

Catatan: password hotspot bawaan hanyalah nilai default (`AP_DEFAULT_PASS`), ganti lewat halaman setup atau `SETAP`.

## Setup server
Environment variable (isi sendiri, jangan di-commit): `SUPABASE_URL`, `SUPABASE_SERVICE_ROLE_KEY`, `DEVICE_KEY`, `DASH_PASSWORD`, `SESSION_SECRET`.
Skema tabel ada di `schema.sql`. Deploy ke Vercel, lalu di board: `SETSERVER <domain-vercel>|<DEVICE_KEY>`.

Repo training model: https://github.com/aesxiety/yolov7-tiny-helmet-detection
