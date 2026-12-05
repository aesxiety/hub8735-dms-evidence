/*
 HUB 8735 - DMS (Driver Monitoring System) YOLOv7-tiny 11 kelas + RTSP + OSD
 WiFi tanpa hardcode: halaman web setup (SoftAP), disimpan di microSD

 Model:
   - File .nb hasil konversi Realtek, WAJIB dinamai yolov7_tiny.nb
   - Lewat microSD : NN_MDL/yolov7_tiny.nb (Tools -> load model dari SD card)
   - Lewat flash   : salin ke folder common_nn_models paket board, lalu upload
   - Urutan kelas di ObjectClassList.h harus sama dengan data.yaml (11 kelas)

 Logika DMS (titik awal, sesuaikan setelah uji di kabin):
   - MENGANTUK        : eyes_closed terus-menerus >= 1,5 detik
   - TIDAK FOKUS      : head_down / distracted bertahan >= 2,5 detik
   - PAKAI PONSEL     : phone stabil >= 1 detik
   - MEROKOK          : cigarette stabil >= 1 detik
   - SERING MENGUAP   : 3x menguap dalam 60 detik
   - KAMERA TERTUTUP  : camera_blocked bertahan >= 3 detik
   - TIDAK ADA WAJAH  : tidak ada face/person >= 5 detik (status saja,
                        tanpa alarm dan tanpa evidence, supaya microSD
                        tidak penuh saat unit parkir)

 Susunan microSD:
   NN_MDL/      yolov7_tiny.nb
   WIFICONFIG/  wifi.cfg, server.cfg,
                setup.html (satu file, ringan) (halaman setup + reset WiFi),
                ap.cfg (awalan nama, password, channel hotspot board)
   EVIDENCE/    <YYYYMMDD>/  satu folder per hari, isi foto .jpg dan video .mp4
                evidence.cnt (nomor urut cadangan)
                ARSIP/ dan folder lain buatan sendiri tidak disentuh board
   File config / evidence yang masih di root atau lepas di EVIDENCE/
   dipindahkan otomatis ke foldernya saat boot.

 Hotspot board (selalu menyala, juga saat sudah terhubung ke router):
   - Nama / password / channel dibaca dari WIFICONFIG/ap.cfg (dibuat otomatis
     dengan nilai default saat pertama boot), tidak ditulis di sketch
   - Nama hotspot mengikuti WiFi yang tersambung: awalan + "-" + nama WiFi,
     contoh tersambung ke "Kantor" -> hotspot "HUB8735-Kantor"
     (belum ada WiFi tersimpan: "HUB8735-Setup")
   - Ganti lewat halaman web bagian "Hotspot Board", atau Serial: SETAP awalan|password|channel
   - Channel hotspot harus sama dengan channel router (batasan SDK Ameba)
   - Dengan HP tersambung ke hotspot ini, buka http://<IP hotspot> untuk ganti WiFi

 Alur WiFi:
   1. Boot -> baca wifi.cfg dari microSD
   2. Ada  -> konek ke WiFi tersebut (3x percobaan @10 detik)
   3. Tidak ada / gagal -> MODE SETUP:
        - HP sambung ke WiFi "HUB8735-Setup" (pass 12345678)
        - Buka browser: http://192.168.1.1
        - Pilih WiFi, isi password, tekan Simpan -> board reboot
   4. Ganti / reset WiFi saat sudah terhubung: buka http://<IP board>
      atau ketik RESETWIFI di Serial Monitor (115200)
      Atau langsung: SETWIFI namawifi|password

 Output alarm pin 13 (flash LED bawaan, bisa diganti buzzer/relay):
   - Ada alarm DMS -> berkedip
   - Tidak ada     -> mati

 Evidence (bukti) ke microSD saat alarm DMS:
   - Folder per tanggal                -> EVIDENCE/20261204/
   - Foto JPEG (dengan kotak deteksi)  -> DMS_DROWSY_20261204_113001.jpg
   - Video MP4 singkat (10 detik)      -> DMS_DROWSY_20261204_113001.mp4
   - Tag: DROWSY, DISTRACT, PHONE, SMOKING, YAWN, BLOCKED
   - Jeda antar evidence 30 detik (selama alarm masih ada)
   - Nama file pakai jam internet (NTP, WITA). Kalau NTP gagal:
     EVIDENCE/NO_DATE/DMS_DROWSY_N0001, ... (nomor tersimpan di microSD)

 Upload ke server (dashboard web):
   - Setelah video selesai direkam, foto + video dikirim (HTTP POST)
     ke server evidence (FastAPI di laptop/PC)
   - Query: /api/upload?device=..&kind=photo|video&name=..&event=DROWSY&score=..
   - Atur alamat server lewat Serial Monitor (disimpan di WIFICONFIG/server.cfg):
       SETSERVER 192.168.1.40:8000              -> server di jaringan lokal (HTTP biasa)
       SETSERVER nama-app.vercel.app|KUNCI      -> server Vercel + Supabase (HTTPS, port 443)
       SETSERVER OFF                            -> matikan upload
       SERVER                                   -> lihat alamat server sekarang
     Nama domain tanpa port otomatis memakai HTTPS 443; alamat IP tanpa port memakai 8000.
     KUNCI = nilai DEVICE_KEY di Vercel; dikirim sebagai header X-Device-Key
     (jangan memakai karakter '#' atau '|' di dalam kunci).
   - File tetap tersimpan di microSD walau upload gagal
*/

#include "WiFi.h"
#include "WiFiSSLClient.h"
#include "StreamIO.h"
#include "VideoStream.h"
#include "RTSP.h"
#include "NNObjectDetection.h"
#include "VideoStreamOverlay.h"
#include "ObjectClassList.h"
#include "AmebaFatFS.h"
#include "MP4Recording.h"
#include <NTPClient.h>
#include <WiFiUdp.h>
#include <time.h>

// ================== KONFIGURASI ==================
#define CHANNEL     0      // H264: RTSP + MP4
#define CHANNELJPEG 1      // JPEG: foto evidence
#define CHANNELNN   3      // RGB: deteksi DMS

#define NNWIDTH     576
#define NNHEIGHT    320

// Index kelas (harus sama dengan ObjectClassList.h dan data.yaml)
#define CLS_CIGARETTE       0
#define CLS_PHONE           1
#define CLS_YAWN            2
#define CLS_EYES_CLOSED     3
#define CLS_EYES_OPEN       4
#define CLS_PERSON          5
#define CLS_FACE            6
#define CLS_HEAD_DOWN       7
#define CLS_DISTRACTED      8
#define CLS_GLASSES         9
#define CLS_CAMERA_BLOCKED  10
#define NUM_CLASSES         11

// Kalau baris ini error saat compile, ObjectClassList.h belum versi 11 kelas
static_assert(sizeof(itemList) / sizeof(itemList[0]) == NUM_CLASSES,
              "ObjectClassList.h harus berisi 11 kelas DMS");

// Skor minimal per kelas (0-100). Naikkan kalau kelas itu sering salah
// deteksi, turunkan kalau sering terlewat.
uint8_t minScore[NUM_CLASSES] = {
    50,   // 0 cigarette
    50,   // 1 phone
    50,   // 2 yawn
    50,   // 3 eyes_closed
    50,   // 4 eyes_open
    50,   // 5 person
    50,   // 6 face
    50,   // 7 head_down
    50,   // 8 distracted
    50,   // 9 glasses
    50,   // 10 camera_blocked
};

// Ambang waktu logika DMS (milidetik)
#define GAP_MS           500     // deteksi boleh hilang selama ini tanpa reset hitungan
#define DROWSY_MS        1500    // eyes_closed terus-menerus
#define DISTRACT_MS      2500    // head_down / distracted
#define PHONE_MS         1000    // phone stabil
#define SMOKING_MS       1000    // cigarette stabil
#define BLOCKED_MS       3000    // camera_blocked
#define NOFACE_MS        5000    // tidak ada face / person
#define YAWN_MIN_MS      400     // lama minimal supaya dihitung 1x menguap
#define YAWN_COUNT       3       // jumlah menguap ...
#define YAWN_WINDOW_MS   60000   // ... dalam rentang waktu ini
#define ALARM_HOLD_MS    1500    // tahan status alarm setelah kondisi hilang

// 1 = cetak setiap deteksi ke Serial (untuk uji tiap kelas), 0 = diam
#define DEBUG_DET        0

// Output alarm
#define ALARM_PIN         13     // flash LED bawaan; bisa diganti buzzer/relay
#define ALARM_LEVEL       25     // kecerahan saat alarm (maks 255)
#define ALARM_BLINK_MS    300    // periode kedip

// Susunan folder microSD
#define DIR_WIFI               "WIFICONFIG"   // wifi.cfg, setup.html, server.cfg
#define DIR_EVIDENCE           "EVIDENCE"
#define NO_DATE_DIR            "NO_DATE"
#define WEB_READ_TIMEOUT_MS    500     // tunggu data dari browser per percobaan baca
#define WEB_REQUEST_MAX_MS     2000    // batas total membaca satu request
#define WEB_CLOSE_WAIT_MS      500     // tunggu browser menutup koneksi setelah balasan terkirim
#define WEB_FILE_MAX           7000    // batas ukuran tiap file halaman (byte), lihat catatan di bagian web

// Evidence
#define EVIDENCE_VIDEO_SEC     10      // durasi video (detik)
#define EVIDENCE_COOLDOWN_MS   30000   // jeda minimal antar evidence
#define EVIDENCE_CNT_FILE      "evidence.cnt"
#define NTP_SERVER             "pool.ntp.org"
#define NTP_OFFSET_SEC         28800   // WITA = UTC+8

// Upload ke server evidence
#define DEVICE_ID              "HUB8735-01"   // ganti per unit
#define SERVER_CFG_FILE        "server.cfg"
#define SERVER_CFG_SIZE        128
#define UPLOAD_CHUNK           4096

// WiFi
#define WIFI_CFG_FILE     "wifi.cfg"
#define WIFI_CFG_SIZE     200    // file selalu ditulis dengan panjang tetap
#define WIFI_RETRY        3
#define WIFI_TIMEOUT_MS   10000

// Hotspot (Access Point) dari board. Nilai di bawah hanya DEFAULT: dipakai sekali
// untuk membuat WIFICONFIG/ap.cfg kalau belum ada. Setelah itu nama, password
// dan channel dibaca dari ap.cfg dan bisa diganti lewat halaman web
// (bagian "Hotspot Board") atau Serial Monitor (SETAP).
#define AP_CFG_FILE       "ap.cfg"
#define AP_CFG_SIZE       120
#define AP_DEFAULT_PREFIX "HUB8735"
#define AP_DEFAULT_PASS   "12345678"
#define AP_DEFAULT_CH     "1"
char apPrefix[17] = AP_DEFAULT_PREFIX;   // awalan nama hotspot (1-16 karakter)
char apSSID[33]   = AP_DEFAULT_PREFIX "-Setup";   // nama lengkap, dibuat dari awalan + nama WiFi
char apPass[64]   = AP_DEFAULT_PASS;   // 8 sampai 63 karakter
char apChannel[4] = AP_DEFAULT_CH;     // harus sama dengan channel router (batasan SDK)
// =================================================

// ---- Event DMS, urut dari prioritas tertinggi ----
enum {
    EV_DROWSY = 0,
    EV_DISTRACT,
    EV_PHONE,
    EV_SMOKING,
    EV_YAWN,
    EV_BLOCKED,
    EV_NOFACE,
    EV_COUNT
};
// Tag untuk nama file dan parameter "event" ke server
const char *evTag[EV_COUNT] = { "DROWSY", "DISTRACT", "PHONE", "SMOKING", "YAWN", "BLOCKED", "NOFACE" };
// Teks di OSD dan Serial (font OSD tidak punya '_')
const char *evText[EV_COUNT] = { "MENGANTUK", "TIDAK FOKUS", "PAKAI PONSEL", "MEROKOK",
                                 "SERING MENGUAP", "KAMERA TERTUTUP", "TIDAK ADA WAJAH" };
// Event mana yang menyalakan output alarm dan menyimpan evidence
const bool evUseAlarm[EV_COUNT]    = { true, true, true, true, true, true, false };
const bool evUseEvidence[EV_COUNT] = { true, true, true, true, true, true, false };

// Hitung lama sebuah kondisi terdeteksi terus-menerus
struct Track {
    bool on;
    unsigned long startMs;
    unsigned long lastMs;
};

// Diisi callback NN, dibaca loop()
volatile unsigned long evLastMs[EV_COUNT];
volatile bool evSeen[EV_COUNT];
volatile int evScore[EV_COUNT];

VideoSetting config(VIDEO_HD, 30, VIDEO_H264, 0);
VideoSetting configNN(NNWIDTH, NNHEIGHT, 10, VIDEO_RGB, 0);
VideoSetting configJPEG(VIDEO_HD, CAM_FPS, VIDEO_JPEG, 1);
NNObjectDetection ObjDet;
RTSP rtsp;
MP4Recording mp4;
StreamIO videoStreamer(1, 2);      // 1 video -> RTSP + MP4
StreamIO videoStreamerNN(1, 1);
AmebaFatFS fs;
WiFiServer portalServer(80);
WiFiUDP ntpUDP;
NTPClient timeClient(ntpUDP, NTP_SERVER, NTP_OFFSET_SEC, 60000);
bool ntpOk = false;
unsigned long evidenceCount = 0;
unsigned long lastEvidenceMs = 0;
bool evidencePernah = false;
bool mp4Ready = false;              // true setelah MP4 di-setup

// Upload
String serverHost = "";             // kosong = upload mati
String serverKey = "";              // kunci perangkat (header X-Device-Key), kosong = tidak dikirim
uint16_t serverPort = 8000;
bool uploadPending = false;         // ada evidence yang menunggu dikirim
String pendingName = "";
String pendingDir = "";             // contoh "EVIDENCE/20261204"
String pendingEvent = "";
int pendingScore = -1;
unsigned long evidenceStartMs = 0;
static uint8_t uploadBuf[UPLOAD_CHUNK];

IPAddress ip;
int rtsp_portnum;

String wifiSSID = "";
String wifiPass = "";

// Halaman web
// File halaman di WIFICONFIG/, dimuat ke RAM saat boot
struct WebAsset {
    const char *url;
    const char *file;
    const char *type;
    String data;
};
WebAsset webAssets[] = {
    { "/", "setup.html", "text/html; charset=utf-8", "" },
};
const int WEB_ASSET_COUNT = sizeof(webAssets) / sizeof(webAssets[0]);
String scanJson = "[]";             // hasil scan WiFi terakhir
bool setupMode = false;             // true = mode Access Point
volatile int webAction = 0;         // 0 tidak ada, 1 simpan WiFi, 2 reset WiFi, 3 simpan hotspot
String webApSSID = "";
String webApPass = "";
String webApCh = "";
String webSSID = "";
String webPass = "";

void ODPostProcess(std::vector<ObjectDetectionResult> results);
void checkSerialCommand();
unsigned long trackUpdate(Track &t, bool detected, unsigned long now);
void raiseEvent(int ev, int score, unsigned long now);
int currentEvent(unsigned long now, bool alarmOnly);
void updateDMS(const bool *found, const int *best, unsigned long now);

void setFlash(int level) { analogWrite(ALARM_PIN, level); }

void rebootBoard()
{
    Serial.println("Reboot...");
    delay(500);
    NVIC_SystemReset();
}

// ================= microSD =================
// Susunan folder di microSD:
//   NN_MDL/      model .nb (nama folder ini ditentukan SDK)
//   WIFICONFIG/  wifi.cfg, server.cfg,
//                setup.html (satu file, ringan) (halaman setup + reset WiFi)
//   EVIDENCE/    <YYYYMMDD>/ satu folder per hari:
//                  DMS_<TAG>_<YYYYMMDD>_<HHMMSS>.jpg dan .mp4
//                NO_DATE/ kalau jam NTP tidak tersedia
//                evidence.cnt (nomor urut cadangan)
//                ARSIP/ dan folder lain buatan sendiri tidak disentuh
//
// Pola contoh resmi (RecordMP4/VideoOnlyWithNTPClient): microSD di-mount
// sekali dan DIBIARKAN ter-mount selama MP4 bisa merekam.
// fs.end() (SD_DeInit) saat MP4 aktif membuat MP4 gagal membuka file.
bool sdMounted = false;
bool sdKeepMounted = false;   // true setelah kamera + MP4 siap

bool sdOpen()
{
    if (sdMounted) return true;
    if (!fs.begin()) return false;
    sdMounted = true;
    return true;
}

void sdClose()
{
    if (sdKeepMounted || !sdMounted) return;
    fs.end();
    sdMounted = false;
}

// Path lengkap sebuah file di dalam folder, contoh sdPath("WIFICONFIG", "wifi.cfg")
String sdPath(const char *dir, const String &name)
{
    return String(fs.getRootPath()) + dir + "/" + name;
}

// Folder tanggal dari nama file evidence, contoh
// "DMS_YAWN_20261204_152120.mp4" -> "20261204". Tanpa tanggal -> "NO_DATE".
String dateFolderOf(const String &fname)
{
    int dot = fname.lastIndexOf('.');
    if (dot < 0) dot = fname.length();
    int u2 = fname.lastIndexOf('_', dot);
    int u1 = (u2 > 0) ? fname.lastIndexOf('_', u2 - 1) : -1;
    if (u1 >= 0 && u2 - u1 - 1 == 8) {
        String d = fname.substring(u1 + 1, u2);
        bool digits = true;
        for (unsigned int i = 0; i < d.length(); i++) {
            if (d[i] < '0' || d[i] > '9') digits = false;
        }
        if (digits) return d;
    }
    return String(NO_DATE_DIR);
}

// Pindahkan evidence yang masih lepas di sebuah folder (DMS_*.jpg/.mp4,
// NOHELM_*.jpg/.mp4) ke EVIDENCE/<tanggal>/. srcDir tanpa '/' di akhir,
// kecuali root ("0:/"). Mengembalikan jumlah file yang dipindah.
// Nama file dari readDir dipisah '\0' (butuh Tools -> Standard Lib =
// Arduino_STD_PRINTF, bawaan).
static char dirBuf[4096];

int moveLooseEvidence(const String &srcDir)
{
    String prefix = srcDir.endsWith("/") ? srcDir : srcDir + "/";
    int moved = 0;
    memset(dirBuf, 0, sizeof(dirBuf));
    if (fs.readDir((char *)srcDir.c_str(), dirBuf, sizeof(dirBuf)) != 0) return 0;

    char *p = dirBuf;
    char *end = dirBuf + sizeof(dirBuf) - 1;
    while (p < end && strlen(p) > 0) {
        String f = String(p);
        p += strlen(p) + 1;
        if (f.length() > 60) continue;
        if (!(f.startsWith("DMS_") || f.startsWith("NOHELM_"))) continue;
        if (!(f.endsWith(".jpg") || f.endsWith(".mp4"))) continue;
        String dir = sdPath(DIR_EVIDENCE, dateFolderOf(f));
        if (!fs.exists(dir)) fs.mkdir(dir);
        if (fs.rename(prefix + f, dir + "/" + f)) moved++;
    }
    return moved;
}

// Buat folder standar, lalu rapikan file yang belum di tempatnya:
//   - wifi.cfg, server.cfg lepas di root atau di EVIDENCE/ -> WIFICONFIG/
//   - evidence.cnt lepas di root -> EVIDENCE/
//   - evidence lepas di root atau langsung di EVIDENCE/ -> EVIDENCE/<tanggal>/
// Aman dijalankan setiap boot: file yang sudah di tempatnya tidak disentuh,
// subfolder (contoh EVIDENCE/ARSIP) tidak dibuka, dan tidak ada file yang dihapus.
void prepareSD()
{
    if (!sdOpen()) {
        Serial.println("[SD] microSD tidak terbaca");
        return;
    }
    String root = String(fs.getRootPath());
    String evRoot = root + DIR_EVIDENCE;

    const char *dirs[] = { DIR_WIFI, DIR_EVIDENCE };
    for (int i = 0; i < 2; i++) {
        if (!fs.exists(root + dirs[i])) fs.mkdir(root + dirs[i]);
    }

    // 1. File config lepas -> foldernya
    const char *cfgName[] = { WIFI_CFG_FILE, SERVER_CFG_FILE, EVIDENCE_CNT_FILE };
    const char *cfgDir[]  = { DIR_WIFI,      DIR_WIFI,        DIR_EVIDENCE };
    for (int i = 0; i < 3; i++) {
        String newPath = sdPath(cfgDir[i], cfgName[i]);
        String oldPaths[2] = { root + cfgName[i], evRoot + "/" + cfgName[i] };
        for (int k = 0; k < 2; k++) {
            if (oldPaths[k] == newPath) continue;
            if (fs.exists(oldPaths[k]) && !fs.exists(newPath)) {
                if (fs.rename(oldPaths[k], newPath)) {
                    Serial.print("[SD] Pindah ke ");
                    Serial.print(cfgDir[i]);
                    Serial.print("/: ");
                    Serial.println(cfgName[i]);
                }
            }
        }
    }

    // 2. Evidence lepas -> EVIDENCE/<tanggal>/
    int moved = moveLooseEvidence(root) + moveLooseEvidence(evRoot);
    if (moved > 0) {
        Serial.print("[SD] Evidence dirapikan ke EVIDENCE/<tanggal>/: ");
        Serial.print(moved);
        Serial.println(" file");
    }
    sdClose();
}

// Isi wifi.cfg: baris 1 = SSID, baris 2 = password, sisanya '#'
// (panjang tetap, supaya sisa isi lama tidak tertinggal)

bool loadWiFiConfig()
{
    char buf[WIFI_CFG_SIZE + 1];
    memset(buf, 0, sizeof(buf));

    if (!sdOpen()) {
        Serial.println("[SD] microSD tidak terbaca");
        return false;
    }
    String path = sdPath(DIR_WIFI, WIFI_CFG_FILE);
    if (!fs.exists(path)) {     // fs.open() membuat file kosong kalau belum ada
        sdClose();
        Serial.println("[SD] WIFICONFIG/wifi.cfg belum ada");
        return false;
    }

    File file = fs.open(path);
    if (!file) {
        sdClose();
        return false;
    }
    file.read(buf, WIFI_CFG_SIZE);
    file.close();
    sdClose();

    String content = String(buf);
    int nl1 = content.indexOf('\n');
    int nl2 = (nl1 > 0) ? content.indexOf('\n', nl1 + 1) : -1;
    if (nl1 <= 0 || nl2 < 0) {
        Serial.println("[SD] wifi.cfg kosong / format salah (WiFi sudah di-reset?)");
        return false;
    }

    wifiSSID = content.substring(0, nl1);
    wifiPass = content.substring(nl1 + 1, nl2);
    wifiSSID.trim();
    wifiPass.trim();

    if (wifiSSID.length() == 0) {
        Serial.println("[SD] wifi.cfg kosong (WiFi sudah di-reset)");
        return false;
    }
    Serial.print("[SD] WiFi tersimpan: ");
    Serial.println(wifiSSID);
    return true;
}

bool saveWiFiConfig(const String &s, const String &p)
{
    if (!sdOpen()) {
        Serial.println("[SD] microSD tidak terbaca, gagal simpan");
        return false;
    }
    String root = String(fs.getRootPath());
    if (!fs.exists(root + DIR_WIFI)) fs.mkdir(root + DIR_WIFI);

    String content = s + "\n" + p + "\n";
    while (content.length() < WIFI_CFG_SIZE) content += "#";

    File file = fs.open(sdPath(DIR_WIFI, WIFI_CFG_FILE));
    if (!file) {
        sdClose();
        return false;
    }
    file.print(content);
    file.close();
    sdClose();
    Serial.println("[SD] WiFi tersimpan ke WIFICONFIG/wifi.cfg");
    return true;
}

void clearWiFiConfig()
{
    saveWiFiConfig("", "");   // SSID kosong = belum ada config
}

// Isi ap.cfg: baris 1 = awalan nama hotspot, baris 2 = password, baris 3 = channel,
// sisanya '#' (panjang tetap)
bool apValid(const String &s, const String &p, const String &c)
{
    if (s.length() == 0 || s.length() > 16) return false;   // awalan nama hotspot
    if (p.length() < 8 || p.length() > 63) return false;
    int ch = c.toInt();
    if (ch < 1 || ch > 13) return false;
    for (unsigned int i = 0; i < s.length(); i++) if ((unsigned char)s[i] < 0x20) return false;
    for (unsigned int i = 0; i < p.length(); i++) if ((unsigned char)p[i] < 0x20) return false;
    return true;
}

bool saveAPConfig(const String &s, const String &p, const String &c)
{
    if (!sdOpen()) return false;
    String root = String(fs.getRootPath());
    if (!fs.exists(root + DIR_WIFI)) fs.mkdir(root + DIR_WIFI);
    String content = s + "\n" + p + "\n" + c + "\n";
    while (content.length() < AP_CFG_SIZE) content += "#";
    File file = fs.open(sdPath(DIR_WIFI, AP_CFG_FILE));
    if (!file) {
        sdClose();
        return false;
    }
    file.print(content);
    file.close();
    sdClose();
    return true;
}

// Baca ap.cfg ke apSSID / apPass / apChannel. Belum ada atau rusak ->
// pakai default dan tulis ap.cfg baru.
void loadAPConfig()
{
    char buf[AP_CFG_SIZE + 1];
    memset(buf, 0, sizeof(buf));
    bool ok = false;
    if (sdOpen()) {
        String path = sdPath(DIR_WIFI, AP_CFG_FILE);
        if (fs.exists(path)) {
            File file = fs.open(path);
            if (file) {
                file.read(buf, AP_CFG_SIZE);
                file.close();
            }
            sdClose();
            String content = String(buf);
            int n1 = content.indexOf('\n');
            int n2 = (n1 > 0) ? content.indexOf('\n', n1 + 1) : -1;
            int n3 = (n2 > 0) ? content.indexOf('\n', n2 + 1) : -1;
            if (n3 > 0) {
                String s = content.substring(0, n1);
                String p = content.substring(n1 + 1, n2);
                String c = content.substring(n2 + 1, n3);
                s.trim();
                p.trim();
                c.trim();
                if (s.endsWith("-Setup") && s.length() > 6) {   // ap.cfg versi lama
                    s = s.substring(0, s.length() - 6);
                }
                if (apValid(s, p, c)) {
                    strncpy(apPrefix, s.c_str(), sizeof(apPrefix) - 1);
                    strncpy(apPass, p.c_str(), sizeof(apPass) - 1);
                    strncpy(apChannel, c.c_str(), sizeof(apChannel) - 1);
                    ok = true;
                }
            }
        } else {
            sdClose();
        }
    }
    if (!ok) {
        Serial.println("[AP] ap.cfg belum ada / tidak valid, membuat dengan nilai default");
        if (saveAPConfig(AP_DEFAULT_PREFIX, AP_DEFAULT_PASS, AP_DEFAULT_CH)) {
            Serial.println("[AP] WIFICONFIG/ap.cfg dibuat");
        }
    }
    Serial.print("[AP] Awalan nama hotspot: ");
    Serial.print(apPrefix);
    Serial.print(", channel ");
    Serial.println(apChannel);
}

// Nama hotspot = awalan + "-" + nama WiFi yang tersambung, contoh "HUB8735-Kantor".
// Belum ada WiFi (mode setup) -> "HUB8735-Setup". Dipotong supaya muat 32 karakter.
void buildApName(const String &suffix)
{
    String name = String(apPrefix) + "-";
    int room = 32 - (int)name.length();
    String sfx = suffix;
    if ((int)sfx.length() > room) sfx = sfx.substring(0, room);
    name += sfx;
    strncpy(apSSID, name.c_str(), sizeof(apSSID) - 1);
    apSSID[sizeof(apSSID) - 1] = 0;
}

// ================= Evidence =================
// Nomor urut evidence disimpan di microSD (dipakai kalau NTP gagal)
void loadEvidenceCount()
{
    char buf[17];
    memset(buf, 0, sizeof(buf));
    if (!sdOpen()) return;
    String path = sdPath(DIR_EVIDENCE, EVIDENCE_CNT_FILE);
    if (fs.exists(path)) {
        File file = fs.open(path);
        if (file) {
            file.read(buf, 16);
            file.close();
            evidenceCount = strtoul(buf, NULL, 10);
        }
    }
    sdClose();
}

void saveEvidenceCount()
{
    if (!sdOpen()) return;
    File file = fs.open(sdPath(DIR_EVIDENCE, EVIDENCE_CNT_FILE));
    if (file) {
        String c = String(evidenceCount);
        while (c.length() < 16) c += " ";      // panjang tetap
        file.print(c);
        file.close();
    }
    sdClose();
}

void syncNTP()
{
    timeClient.begin();
    for (int i = 0; i < 5 && !ntpOk; i++) {
        ntpOk = timeClient.forceUpdate();
        if (!ntpOk) delay(1000);
    }
    if (ntpOk) {
        Serial.print("Jam NTP (WITA): ");
        Serial.println(timeClient.getFormattedTime());
    } else {
        Serial.println("NTP gagal, evidence masuk EVIDENCE/NO_DATE dengan nomor urut");
    }
}

// Simpan foto JPEG lalu mulai rekam video MP4.
// Lokasi: EVIDENCE/<YYYYMMDD>/DMS_<TAG>_<YYYYMMDD>_<HHMMSS>.jpg dan .mp4
// Tanpa jam NTP: EVIDENCE/NO_DATE/DMS_<TAG>_N0001.jpg dan .mp4
void saveEvidence(int ev)
{
    evidenceCount++;
    if (!ntpOk) saveEvidenceCount();

    String dateDir = NO_DATE_DIR;
    String name = String("DMS_") + evTag[ev] + "_";
    if (ntpOk) {
        char d[12];
        char h[12];
        time_t t = (time_t)timeClient.getEpochTime();   // sudah + offset WITA
        struct tm *tmv = gmtime(&t);
        strftime(d, sizeof(d), "%Y%m%d", tmv);
        strftime(h, sizeof(h), "%H%M%S", tmv);
        dateDir = d;
        name += String(d) + "_" + h;
    } else {
        char n[12];
        snprintf(n, sizeof(n), "N%04lu", evidenceCount);
        name += n;
    }
    // Folder relatif terhadap root microSD, contoh "EVIDENCE/20261204"
    String relDir = String(DIR_EVIDENCE) + "/" + dateDir;

    // 1. Foto (channel JPEG, sudah ada kotak deteksi dari OSD)
    uint32_t img_addr = 0;
    uint32_t img_len = 0;
    if (sdOpen()) {
        String root = String(fs.getRootPath());
        if (!fs.exists(root + DIR_EVIDENCE)) fs.mkdir(root + DIR_EVIDENCE);
        if (!fs.exists(root + relDir)) fs.mkdir(root + relDir);

        File file = fs.open(root + relDir + "/" + name + ".jpg");
        if (file) {
            Camera.getImage(CHANNELJPEG, &img_addr, &img_len);
            file.write((uint8_t *)img_addr, img_len);
            file.close();
            Serial.print("[EVIDENCE] Foto: ");
            Serial.print(relDir + "/" + name);
            Serial.print(".jpg (");
            Serial.print(img_len);
            Serial.println(" byte)");
        }
        sdClose();
    } else {
        Serial.println("[EVIDENCE] microSD tidak terbaca, foto gagal");
    }

    // Tandai untuk dikirim ke server setelah video selesai
    pendingDir = relDir;
    pendingName = name;
    pendingEvent = evTag[ev];
    pendingScore = evScore[ev];
    evidenceStartMs = millis();
    uploadPending = true;

    // 2. Video MP4 singkat, di folder yang sama dengan fotonya
    if (!mp4.getRecordingState()) {
        mp4.setRecordingFileName(relDir + "/" + name);
        mp4.begin();
        Serial.print("[EVIDENCE] Rekam video: ");
        Serial.print(relDir + "/" + name);
        Serial.print(".mp4 (");
        Serial.print(EVIDENCE_VIDEO_SEC);
        Serial.println(" detik)");
    }
}

// ================= Server evidence =================
// WIFICONFIG/server.cfg berisi "alamat[:port][|kunci]", contoh:
//   192.168.1.40:8000
//   nama-app.vercel.app|KUNCIRAHASIA
static bool isIpLiteral(const String &h)
{
    if (h.length() == 0) return false;
    for (unsigned int i = 0; i < h.length(); i++) {
        if (!((h[i] >= '0' && h[i] <= '9') || h[i] == '.')) return false;
    }
    return true;
}

void applyServerString(const String &v)
{
    String t = v;
    t.trim();
    serverHost = "";
    serverKey = "";
    serverPort = 8000;
    if (t.length() == 0 || t.equalsIgnoreCase("OFF")) return;

    int bar = t.indexOf('|');
    if (bar >= 0) {
        serverKey = t.substring(bar + 1);
        serverKey.trim();
        t = t.substring(0, bar);
        t.trim();
    }
    int colon = t.indexOf(':');
    if (colon > 0) {
        serverHost = t.substring(0, colon);
        int port = t.substring(colon + 1).toInt();
        if (port > 0 && port < 65536) serverPort = port;
    } else {
        serverHost = t;
        serverPort = isIpLiteral(t) ? 8000 : 443;   // domain -> HTTPS
    }
}

void loadServerConfig()
{
    char buf[SERVER_CFG_SIZE + 1];
    memset(buf, 0, sizeof(buf));
    if (!sdOpen()) return;
    String path = sdPath(DIR_WIFI, SERVER_CFG_FILE);
    if (fs.exists(path)) {
        File file = fs.open(path);
        if (file) {
            file.read(buf, SERVER_CFG_SIZE);
            file.close();
        }
    }
    sdClose();
    String v = String(buf);
    v.replace("#", "");
    applyServerString(v);
}

bool saveServerConfig(const String &v)
{
    if (!sdOpen()) return false;
    File file = fs.open(sdPath(DIR_WIFI, SERVER_CFG_FILE));
    if (!file) {
        sdClose();
        return false;
    }
    String c = v;
    while (c.length() < SERVER_CFG_SIZE) c += "#";   // panjang tetap
    file.print(c);
    file.close();
    sdClose();
    return true;
}

void printServer()
{
    if (serverHost.length() == 0) {
        Serial.println("[UPLOAD] Server belum diatur (ketik: SETSERVER alamat[:port][|kunci])");
    } else {
        Serial.print("[UPLOAD] Server: ");
        Serial.print(serverPort == 443 ? "https://" : "http://");
        Serial.print(serverHost);
        Serial.print(":");
        Serial.print(serverPort);
        Serial.println(serverKey.length() > 0 ? " (kunci perangkat diatur)" : " (tanpa kunci perangkat)");
    }
}

// Kirim satu file lewat sebuah klien jaringan (WiFiClient untuk HTTP, WiFiSSLClient
// untuk HTTPS). Dibuat template supaya tidak bergantung pada kelas induk kedua klien.
// Isi request multipart sama persis untuk keduanya.
template <typename C>
bool sendUpload(const String &url, const String &head, const String &tail, File &file,
                uint32_t fileLen, String &statusOut)
{
    C client;
    client.setRecvTimeout(10000);
    if (!client.connect((char *)serverHost.c_str(), serverPort)) {
        statusOut = "gagal konek";
        return false;
    }

    const char *boundary = "----AMB82_Boundary";
    uint32_t contentLength = head.length() + fileLen + tail.length();

    client.print("POST " + url + " HTTP/1.1\r\n");
    client.print("Host: " + serverHost + "\r\n");
    if (serverKey.length() > 0) client.print("X-Device-Key: " + serverKey + "\r\n");
    client.print("Content-Type: multipart/form-data; boundary=");
    client.print(boundary);
    client.print("\r\nContent-Length: ");
    client.print(contentLength);
    client.print("\r\nConnection: close\r\n\r\n");
    client.print(head);

    // Isi file dikirim per 4 KB (write() = 1 berhasil / 0 gagal)
    uint32_t sent = 0;
    bool ok = true;
    while (sent < fileLen) {
        int n = file.read(uploadBuf, UPLOAD_CHUNK);
        if (n <= 0) { ok = false; break; }
        // write() mengembalikan 1/0 (berhasil/gagal), bukan jumlah byte
        int tries = 0;
        while (client.write(uploadBuf, n) == 0) {
            if (++tries >= 20) { ok = false; break; }
            delay(50);
        }
        if (!ok) break;
        sent += n;
    }
    client.print(tail);

    // Baca baris status respons, contoh "HTTP/1.1 200 OK". Lewat HTTPS server butuh
    // 1-3 detik (menyimpan ke Supabase), jadi tunggu sampai 15 detik.
    String status = "";
    unsigned long t0 = millis();
    while (ok && millis() - t0 < 15000) {
        int c = client.read();
        if (c < 0) {
            if (!client.connected()) break;
            continue;                       // timeout baca, ulangi sampai batas waktu
        }
        if (c == 0) break;
        if (c == '\n') break;
        if (c != '\r') status += (char)c;
    }
    client.stop();
    statusOut = ok ? status : String("kirim terputus");
    return ok && status.indexOf(" 200") > 0;
}

// Kirim satu file dari microSD ke server (multipart, pola contoh resmi HttpUploadImage)
bool uploadFile(const char *kind, const String &dir, const String &name, const char *ext,
                const char *contentType, const String &event, int score)
{
    String path = String(fs.getRootPath()) + dir + "/" + name + ext;
    File file = fs.open(path);
    if (!file) {
        Serial.print("[UPLOAD] File tidak ada: ");
        Serial.println(path);
        return false;
    }
    uint32_t fileLen = file.size();
    if (fileLen == 0) {
        file.close();
        Serial.print("[UPLOAD] File kosong: ");
        Serial.println(path);
        return false;
    }

    const char *boundary = "----AMB82_Boundary";
    String head = "--";
    head += boundary;
    head += "\r\nContent-Disposition: form-data; name=\"file\"; filename=\"";
    head += name + ext;
    head += "\"\r\nContent-Type: ";
    head += contentType;
    head += "\r\n\r\n";
    String tail = "\r\n--";
    tail += boundary;
    tail += "--\r\n";

    String url = "/api/upload?device=" + String(DEVICE_ID) + "&kind=" + kind + "&name=" + name;
    if (event.length() > 0) url += "&event=" + event;
    if (score >= 0) url += "&score=" + String(score);

    String status = "";
    bool success;
    if (serverPort == 443) {
        success = sendUpload<WiFiSSLClient>(url, head, tail, file, fileLen, status);
    } else {
        success = sendUpload<WiFiClient>(url, head, tail, file, fileLen, status);
    }
    file.close();

    Serial.print("[UPLOAD] ");
    Serial.print(kind);
    Serial.print(" ");
    Serial.print(name + ext);
    Serial.print(" (");
    Serial.print(fileLen);
    Serial.print(" byte) -> ");
    if (success) {
        Serial.println("OK");
    } else {
        Serial.print("GAGAL ");
        Serial.println(status);
    }
    return success;
}

// Dipanggil dari loop(): kirim foto + video setelah rekaman selesai
void processUpload()
{
    if (!uploadPending) return;
    if (mp4.getRecordingState()) return;   // video masih direkam
    if (millis() - evidenceStartMs < (EVIDENCE_VIDEO_SEC * 1000UL) + 1500) return;

    uploadPending = false;
    if (serverHost.length() == 0) return;
    if (WiFi.status() != WL_CONNECTED) {
        Serial.println("[UPLOAD] WiFi putus, evidence hanya di microSD");
        return;
    }
    uploadFile("photo", pendingDir, pendingName, ".jpg", "image/jpeg", pendingEvent, pendingScore);
    uploadFile("video", pendingDir, pendingName, ".mp4", "video/mp4", pendingEvent, -1);
}

// ================= Hotspot board =================
bool apRunning = false;
bool concurrentOn = false;   // true = AP dan koneksi ke router jalan bersamaan

// Alamat IP hotspot board. Mode concurrent: interface 1 = AP. Hanya AP: interface 0.
IPAddress apAddress()
{
    return WiFi.localIP(concurrentOn ? 1 : 0);
}

void startAP()
{
    if (apRunning) return;
    WiFi.apbegin(apSSID, apPass, apChannel, 0);
    apRunning = true;
}

// ================= Koneksi WiFi =================
bool connectWiFi()
{
    for (int attempt = 1; attempt <= WIFI_RETRY; attempt++) {
        Serial.print("Menghubungkan ke ");
        Serial.print(wifiSSID);
        Serial.print(" (percobaan ");
        Serial.print(attempt);
        Serial.println(")");

        WiFi.begin((char *)wifiSSID.c_str(), (char *)wifiPass.c_str());

        unsigned long t0 = millis();
        while (WiFi.status() != WL_CONNECTED && millis() - t0 < WIFI_TIMEOUT_MS) {
            delay(500);
        }
        if (WiFi.status() == WL_CONNECTED) return true;
        WiFi.disconnect();
        delay(1000);
    }
    return false;
}

// ================= Halaman web (setup + reset WiFi) =================
// Halaman diambil dari microSD: WIFICONFIG/setup.html (satu file).
// Isinya dimuat ke RAM sekali saat boot, supaya server web tidak menyentuh
// microSD saat MP4 merekam.
// Tiap file dibatasi WEB_FILE_MAX: buffer kirim TCP di SDK hanya 5 x 1460 =
// 7300 byte, jadi balasan dijaga tetap di bawah itu dan halaman dipecah
// menjadi tiga file kecil.
// Dipakai di dua mode:
//   - Mode setup : http://192.168.1.1 (HP tersambung ke "HUB8735-Setup")
//   - Normal     : http://<IP board>  (ganti / reset WiFi tanpa Serial Monitor)
// API (semua GET, balasan JSON):
//   /api/status           -> mode, SSID, IP, URL RTSP, server evidence
//   /api/scan[?fresh=1]   -> daftar WiFi (scan ulang hanya di mode setup)
//   /api/save?s=..&p=..   -> simpan WiFi lalu reboot
//   /api/reset            -> hapus WiFi tersimpan lalu reboot ke mode setup

// Halaman cadangan kalau WIFICONFIG/setup.html tidak ada di microSD
const char FALLBACK_PAGE[] =
    "<!DOCTYPE html><html><head><meta name='viewport' content='width=device-width,initial-scale=1'>"
    "<title>HUB 8735 Setup</title><style>"
    "body{font-family:sans-serif;max-width:420px;margin:24px auto;padding:0 16px}"
    "input,button{width:100%;padding:10px;margin:6px 0 14px;box-sizing:border-box;font-size:16px}"
    "</style></head><body><h2>HUB 8735 - Setup WiFi</h2>"
    "<p><small>WIFICONFIG/setup.html tidak ada di microSD, memakai halaman cadangan.</small></p>"
    "<label>SSID</label><input id='s'><label>Password</label><input id='p' type='password'>"
    "<button onclick=\"location='/api/save?s='+encodeURIComponent(document.getElementById('s').value)"
    "+'&p='+encodeURIComponent(document.getElementById('p').value)\">Simpan &amp; Reboot</button>"
    "<button onclick=\"if(confirm('Reset WiFi?'))location='/api/reset'\">Reset WiFi</button>"
    "</body></html>";

String urlDecode(const String &in)
{
    String out = "";
    for (unsigned int i = 0; i < in.length(); i++) {
        char c = in[i];
        if (c == '+') {
            out += ' ';
        } else if (c == '%' && i + 2 < in.length()) {
            char hex[3] = { in[i + 1], in[i + 2], 0 };
            out += (char)strtol(hex, NULL, 16);
            i += 2;
        } else {
            out += c;
        }
    }
    return out;
}

// Ambil nilai parameter dari query "a=1&b=2" (nama harus cocok persis)
String getParam(const String &query, const String &key)
{
    String k = key + "=";
    int start = 0;
    while (start < (int)query.length()) {
        int end = query.indexOf('&', start);
        if (end < 0) end = query.length();
        if (query.substring(start, end).startsWith(k)) {
            return urlDecode(query.substring(start + k.length(), end));
        }
        start = end + 1;
    }
    return "";
}

String jsonEscape(const String &s)
{
    String o = "";
    for (unsigned int i = 0; i < s.length(); i++) {
        char c = s[i];
        if (c == '"' || c == '\\') {
            o += '\\';
            o += c;
        } else if ((unsigned char)c >= 0x20) {
            o += c;
        }
    }
    return o;
}

String ipToString(IPAddress a)
{
    return String(a[0]) + "." + String(a[1]) + "." + String(a[2]) + "." + String(a[3]);
}

bool hasControlChar(const String &s)
{
    for (unsigned int i = 0; i < s.length(); i++) {
        if ((unsigned char)s[i] < 0x20) return true;
    }
    return false;
}

// Muat file halaman dari WIFICONFIG/ ke RAM (dipanggil sekali saat boot)
void loadWebPage()
{
    if (!sdOpen()) return;
    for (int i = 0; i < WEB_ASSET_COUNT; i++) {
        webAssets[i].data = "";
        String path = sdPath(DIR_WIFI, webAssets[i].file);
        Serial.print("[WEB] WIFICONFIG/");
        Serial.print(webAssets[i].file);
        if (!fs.exists(path)) {
            Serial.println(" tidak ada");
            continue;
        }
        File file = fs.open(path);
        if (!file) {
            Serial.println(" gagal dibuka");
            continue;
        }
        uint32_t len = file.size();
        if (len == 0 || len > WEB_FILE_MAX) {
            Serial.print(" dilewati, ukuran ");
            Serial.print(len);
            Serial.println(" byte (kosong atau melebihi WEB_FILE_MAX)");
        } else {
            // Dibaca per 256 byte. Satu read() besar pernah menghasilkan 1024 byte
            // pertama yang terulang (halaman tampil berulang dan terpotong).
            String data;
            data.reserve(len + 1);
            char chunk[257];
            uint32_t got = 0;
            while (got < len) {
                uint32_t want = (len - got > 256) ? 256 : (len - got);
                int n = file.read(chunk, want);
                if (n <= 0) break;
                chunk[n] = 0;
                data += chunk;
                got += n;
            }
            if (got == len) webAssets[i].data = data;
            // Checksum sederhana + ujung file, untuk memastikan isi tidak rusak
            uint32_t sum = 0;
            for (uint32_t k = 0; k < webAssets[i].data.length(); k++) sum = sum * 31 + (uint8_t)webAssets[i].data[k];
            Serial.print(" dimuat, ");
            Serial.print(webAssets[i].data.length());
            Serial.print(" byte, checksum ");
            Serial.print(sum, HEX);
            Serial.print(", ujung: ");
            String tail = webAssets[i].data.substring(webAssets[i].data.length() > 16 ? webAssets[i].data.length() - 16 : 0);
            tail.replace("\n", " ");
            Serial.println(tail);
        }
        file.close();
    }
    sdClose();
    if (webAssets[0].data.length() == 0) {
        Serial.println("[WEB] setup.html tidak termuat, pakai halaman cadangan");
    }
}

// Scan WiFi di sekitar, hasil disimpan sebagai JSON untuk /api/scan
void doScan()
{
    int n = WiFi.scanNetworks();
    String j = "[";
    bool first = true;
    for (int i = 0; i < n; i++) {
        String s = String(WiFi.SSID(i));
        if (s.length() == 0) continue;
        if (!first) j += ",";
        first = false;
        j += "{\"ssid\":\"" + jsonEscape(s) + "\",\"rssi\":" + String(WiFi.RSSI(i)) + "}";
    }
    j += "]";
    scanJson = j;
}

// Kirim balasan HTTP. Header + isi digabung jadi SATU buffer dan ditulis dengan
// satu write() (balasan kecil, di bawah buffer kirim TCP 7300 byte).
// Sebelumnya header dikirim dengan beberapa print() kecil lalu isi per potongan;
// browser menerima potongan pertama berulang-ulang (halaman tampil 3x dan
// terpotong, JavaScript tidak pernah sampai). Setiap write() dicatat di Serial.
void sendResponse(WiFiClient &c, const char *status, const char *type, const String &body)
{
    String out = "HTTP/1.1 ";
    out += status;
    out += "\r\nContent-Type: ";
    out += type;
    out += "\r\nCache-Control: no-store\r\nConnection: close\r\nContent-Length: ";
    out += String(body.length());
    out += "\r\n\r\n";
    out += body;

    Serial.print("[HTTP]   -> ");
    Serial.print(status);
    Serial.print(", isi ");
    Serial.print(body.length());
    Serial.print(" byte, total ");
    Serial.print(out.length());
    Serial.println(" byte");

    // PENTING: write(buf, len) di SDK ini mengembalikan 1 (berhasil) atau 0 (gagal),
    // BUKAN jumlah byte terkirim. Mengira nilainya jumlah byte membuat isi yang
    // sama terkirim ulang dari offset +1 berulang-ulang (halaman berulang, terpotong).
    // Jadi: nilai > 0 berarti seluruh potongan sudah terkirim.
    const uint8_t *p = (const uint8_t *)out.c_str();
    size_t left = out.length();
    size_t total = left;
    int calls = 0;
    int gagal = 0;
    const size_t maxChunk = 1024;
    while (left > 0 && gagal < 20) {
        size_t n = left > maxChunk ? maxChunk : left;
        size_t w = c.write(p, n);
        calls++;
        if (w == 0) {
            gagal++;
            vTaskDelay(50 / portTICK_PERIOD_MS);
            continue;
        }
        gagal = 0;
        p += n;
        left -= n;
        if (left > 0) vTaskDelay(10 / portTICK_PERIOD_MS);
    }
    Serial.print("[HTTP]   terkirim ");
    Serial.print(total - left);
    Serial.print(" dari ");
    Serial.print(total);
    Serial.print(" byte dalam ");
    Serial.print(calls);
    Serial.println(" write()");
}

void sendJson(WiFiClient &c, const String &body)
{
    sendResponse(c, "200 OK", "application/json", body);
}

void sendJsonError(WiFiClient &c, const char *msg)
{
    sendJson(c, String("{\"ok\":false,\"error\":\"") + msg + "\"}");
}

String statusJson()
{
    String j = "{\"device\":\"" DEVICE_ID "\",\"mode\":\"";
    j += setupMode ? "setup" : "normal";
    j += "\",\"ssid\":\"";
    if (!setupMode) j += jsonEscape(wifiSSID);
    j += "\",\"ip\":\"";
    j += ipToString(ip);
    j += "\",\"rtsp\":\"";
    if (!setupMode) j += "rtsp://" + ipToString(ip) + ":" + String(rtsp_portnum);
    j += "\",\"server\":\"";
    if (serverHost.length() > 0) j += jsonEscape(serverHost) + ":" + String(serverPort);
    j += "\",\"ap\":\"" + jsonEscape(String(apSSID));
    j += "\",\"app\":\"" + jsonEscape(String(apPrefix));
    j += "\",\"apch\":\"" + String(apChannel);
    j += "\",\"apip\":\"" + ipToString(apAddress());
    j += "\"}";
    return j;
}

// Baca request sampai baris kosong. Memakai read() yang punya timeout,
// BUKAN available(): di SDK ini available() menunggu terus kalau browser
// membuka koneksi tapi tidak mengirim apa-apa (browser sering membuka
// koneksi cadangan). Server satu-thread jadi macet di koneksi kosong itu,
// dan permintaan berikutnya (setup.js, /api/status, dst) tidak pernah
// dilayani. Header tetap dibaca sampai habis supaya koneksi tidak ditutup
// dengan data tersisa (itu membuat browser membuang balasan).
String readRequestLine(WiFiClient &client)
{
    String firstLine = "";
    String currentLine = "";
    bool gotFirst = false;
    unsigned long t0 = millis();

    client.setRecvTimeout(WEB_READ_TIMEOUT_MS);
    while (millis() - t0 < WEB_REQUEST_MAX_MS) {
        int c = client.read();
        if (c <= 0) {
            if (!client.connected()) break;   // browser menutup koneksi
            continue;                         // timeout, cek batas waktu
        }
        if (c == '\n') {
            if (!gotFirst) {
                firstLine = currentLine;
                gotFirst = true;
            }
            if (currentLine.length() == 0) break;   // header selesai
            currentLine = "";
        } else if (c != '\r' && currentLine.length() < 300) {
            currentLine += (char)c;
        }
    }
    return firstLine;
}

// Setelah balasan terkirim, tunggu browser menutup koneksi lebih dulu
// (Connection: close), baru board menutup. Menutup dari sisi board sesaat
// setelah write() membuat ujung balasan bisa hilang, dan halaman terpotong.
void waitPeerClose(WiFiClient &c)
{
    unsigned long t0 = millis();
    bool closed = false;
    c.setRecvTimeout(100);
    while (millis() - t0 < WEB_CLOSE_WAIT_MS) {
        int r = c.read();
        if (r == 0) { closed = true; break; }              // 0 = browser sudah menutup
        if (r < 0 && !c.connected()) { closed = true; break; }
    }
    Serial.print("[HTTP]   browser ");
    Serial.println(closed ? "menutup koneksi" : "belum menutup (timeout)");
}

// Layani satu request. Mengembalikan true kalau board harus reboot
// setelah balasan terkirim (hanya di mode setup; di mode normal reboot
// dikerjakan loop() supaya tidak bentrok dengan rekaman MP4).
bool handleWebClient(WiFiClient &client)
{
    String req = readRequestLine(client);   // contoh: "GET /api/save?s=..&p=.. HTTP/1.1"
    if (req.length() == 0) {
        Serial.println("[HTTP] koneksi kosong, diabaikan");   // koneksi cadangan browser
        return false;
    }
    int a = req.indexOf(' ');
    int b = (a >= 0) ? req.indexOf(' ', a + 1) : -1;
    String url = (a >= 0 && b > a) ? req.substring(a + 1, b) : String("/");
    String path = url;
    String query = "";
    int q = url.indexOf('?');
    if (q >= 0) {
        path = url.substring(0, q);
        query = url.substring(q + 1);
    }
    Serial.print("[HTTP] ");
    Serial.println(path);   // query tidak dicetak (berisi password WiFi)

    if (path == "/api/status") {
        sendJson(client, statusJson());
        return false;
    }

    if (path == "/api/scan") {
        if (setupMode && getParam(query, "fresh") == "1") doScan();
        sendJson(client, scanJson);
        return false;
    }

    if (path == "/api/save") {
        String s = getParam(query, "s");
        String p = getParam(query, "p");
        s.trim();
        if (s.length() == 0 || s.length() > 32 || hasControlChar(s)) {
            sendJsonError(client, "SSID kosong atau tidak valid");
            return false;
        }
        if ((p.length() > 0 && p.length() < 8) || p.length() > 63 || hasControlChar(p)) {
            sendJsonError(client, "Password harus 8 sampai 63 karakter, atau kosong");
            return false;
        }
        if (setupMode) {
            if (!saveWiFiConfig(s, p)) {
                sendJsonError(client, "Gagal simpan ke microSD");
                return false;
            }
            sendJson(client, "{\"ok\":true}");
            return true;
        }
        if (webAction != 0) {
            sendJsonError(client, "Permintaan sebelumnya masih diproses");
            return false;
        }
        webSSID = s;
        webPass = p;
        webAction = 1;   // dikerjakan loop()
        sendJson(client, "{\"ok\":true}");
        return false;
    }

    // Ganti hotspot board: nama, password (kosong = tetap), channel. Berlaku setelah reboot.
    if (path == "/api/apsave") {
        String as = getParam(query, "s");
        String ap = getParam(query, "p");
        String ac = getParam(query, "c");
        as.trim();
        ac.trim();
        if (ap.length() == 0) ap = String(apPass);
        if (!apValid(as, ap, ac)) {
            sendJsonError(client, "Awalan 1-16 karakter, password 8-63 karakter, channel 1-13");
            return false;
        }
        if (setupMode) {
            if (!saveAPConfig(as, ap, ac)) {
                sendJsonError(client, "Gagal simpan ke microSD");
                return false;
            }
            sendJson(client, "{\"ok\":true}");
            return true;
        }
        if (webAction != 0) {
            sendJsonError(client, "Permintaan sebelumnya masih diproses");
            return false;
        }
        webApSSID = as;
        webApPass = ap;
        webApCh = ac;
        webAction = 3;   // dikerjakan loop()
        sendJson(client, "{\"ok\":true}");
        return false;
    }

    if (path == "/api/reset") {
        if (setupMode) {
            clearWiFiConfig();
            sendJson(client, "{\"ok\":true}");
            return true;
        }
        if (webAction != 0) {
            sendJsonError(client, "Permintaan sebelumnya masih diproses");
            return false;
        }
        webAction = 2;   // dikerjakan loop()
        sendJson(client, "{\"ok\":true}");
        return false;
    }

    // Uji pengiriman: 190 baris x 16 byte, bernomor 0000..0189. Kalau di browser
    // ada nomor yang berulang / hilang / berhenti, masalahnya di pengiriman.
    if (path == "/test") {
        String t = "";
        for (int i = 0; i < 190; i++) {
            char line[20];
            snprintf(line, sizeof(line), "%04d abcdefghij\n", i);
            t += line;
        }
        sendResponse(client, "200 OK", "text/plain; charset=utf-8", t);
        return false;
    }

    if (path.startsWith("/favicon")) {
        sendResponse(client, "404 Not Found", "text/plain", "");
        return false;
    }

    // File halaman tambahan (kalau ada); "/" dan path lain -> setup.html
    for (int i = 1; i < WEB_ASSET_COUNT; i++) {
        if (path == webAssets[i].url) {
            if (webAssets[i].data.length() > 0) {
                sendResponse(client, "200 OK", webAssets[i].type, webAssets[i].data);
            } else {
                sendResponse(client, "404 Not Found", "text/plain", "");
            }
            return false;
        }
    }
    if (webAssets[0].data.length() > 0) {
        sendResponse(client, "200 OK", webAssets[0].type, webAssets[0].data);
    } else {
        sendResponse(client, "200 OK", "text/html; charset=utf-8", String(FALLBACK_PAGE));
    }
    return false;
}

// Perintah Serial tetap jalan selama mode setup
void serialTask(void *param)
{
    (void)param;
    while (true) {
        checkSerialCommand();
        vTaskDelay(20 / portTICK_PERIOD_MS);
    }
}

// Server web di mode normal. Jalan di task sendiri karena available()
// (accept) di SDK ini menunggu sampai ada yang membuka halaman.
void webTask(void *param)
{
    (void)param;
    while (true) {
        WiFiClient client = portalServer.available();
        if (!client.connected()) {
            vTaskDelay(10 / portTICK_PERIOD_MS);
            continue;
        }
        handleWebClient(client);
        waitPeerClose(client);
        client.stop();
    }
}

// Mode setup: board jadi Access Point dan hanya melayani halaman setup
void startConfigPortal()
{
    setupMode = true;
    Serial.println("=== MODE SETUP WIFI ===");
    if (!apRunning) {      // belum ada WiFi tersimpan: hanya AP
        startAP();
        delay(2000);
    }
    ip = apAddress();

    doScan();   // daftar WiFi di sekitar untuk pilihan di halaman
    portalServer.begin();

    Serial.print("Sambungkan HP ke WiFi \"");
    Serial.print(apSSID);
    Serial.println("\" (password: lihat WIFICONFIG/ap.cfg)");
    Serial.print("Lalu buka di browser: http://");
    Serial.println(ip);

    xTaskCreate(serialTask, "SerialTask", 4 * 1024, NULL, 1, NULL);
    setFlash(0);

    while (true) {
        WiFiClient client = portalServer.available();   // menunggu HP membuka halaman
        if (!client.connected()) {
            delay(10);
            continue;
        }
        bool reboot = handleWebClient(client);
        waitPeerClose(client);
        if (reboot) delay(1000);
        client.stop();
        if (reboot) rebootBoard();
    }
}

// ================= Perintah Serial =================
//   RESETWIFI              -> hapus config, reboot ke mode setup
//   SETWIFI ssid|password  -> simpan WiFi baru, reboot
void checkSerialCommand()
{
    static String cmd = "";
    if (mp4Ready && mp4.getRecordingState()) return;   // tunggu video selesai (microSD sedang dipakai)
    while (Serial.available()) {
        char c = Serial.read();
        if (c == '\n' || c == '\r') {
            cmd.trim();
            if (cmd.equalsIgnoreCase("RESETWIFI")) {
                Serial.println("Hapus config WiFi...");
                clearWiFiConfig();
                rebootBoard();
            } else if (cmd.equalsIgnoreCase("AP")) {
                Serial.print("[AP] ");
                Serial.print(apSSID);
                Serial.print(" (awalan ");
                Serial.print(apPrefix);
                Serial.print(") channel ");
                Serial.print(apChannel);
                Serial.println(" (password ada di WIFICONFIG/ap.cfg)");
            } else if (cmd.startsWith("SETAP ")) {
                // SETAP awalan|password|channel   (password / channel boleh kosong = tetap)
                String d = cmd.substring(6);
                int s1 = d.indexOf('|');
                int s2 = (s1 >= 0) ? d.indexOf('|', s1 + 1) : -1;
                String as = (s1 >= 0) ? d.substring(0, s1) : d;
                String ap = (s1 >= 0) ? ((s2 >= 0) ? d.substring(s1 + 1, s2) : d.substring(s1 + 1)) : String(apPass);
                String ac = (s2 >= 0) ? d.substring(s2 + 1) : String(apChannel);
                as.trim();
                ap.trim();
                ac.trim();
                if (ap.length() == 0) ap = String(apPass);
                if (ac.length() == 0) ac = String(apChannel);
                if (!apValid(as, ap, ac)) {
                    Serial.println("SETAP ERROR: awalan 1-16, password 8-63, channel 1-13");
                } else if (saveAPConfig(as, ap, ac)) {
                    Serial.println("SETAP OK, reboot...");
                    rebootBoard();
                } else {
                    Serial.println("SETAP ERROR: gagal simpan ke microSD");
                }
            } else if (cmd.equalsIgnoreCase("SERVER")) {
                printServer();
            } else if (cmd.startsWith("SETSERVER ")) {
                String v = cmd.substring(10);
                v.trim();
                if (saveServerConfig(v)) {
                    applyServerString(v);
                    printServer();
                } else {
                    Serial.println("SETSERVER ERROR: gagal simpan ke microSD");
                }
            } else if (cmd.startsWith("SETWIFI ")) {
                String data = cmd.substring(8);
                int sep = data.indexOf('|');
                String s = (sep >= 0) ? data.substring(0, sep) : data;
                String p = (sep >= 0) ? data.substring(sep + 1) : "";
                if (s.length() == 0) {
                    Serial.println("SETWIFI ERROR: SSID kosong");
                } else if (saveWiFiConfig(s, p)) {
                    Serial.print("SETWIFI OK: ");
                    Serial.println(s);
                    rebootBoard();
                } else {
                    Serial.println("SETWIFI ERROR: gagal simpan ke microSD");
                }
            }
            cmd = "";
        } else if (cmd.length() < 200) {
            cmd += c;
        }
    }
}

// ================= Logika DMS =================
// Mengembalikan lama (ms) kondisi terdeteksi terus-menerus.
// Deteksi boleh hilang sampai GAP_MS tanpa mengulang hitungan
// (model masih sering melewatkan objek di beberapa frame).
unsigned long trackUpdate(Track &t, bool detected, unsigned long now)
{
    if (detected) {
        if (!t.on) {
            t.on = true;
            t.startMs = now;
        }
        t.lastMs = now;
    } else if (t.on && now - t.lastMs > GAP_MS) {
        t.on = false;
    }
    return t.on ? (t.lastMs - t.startMs) : 0;
}

void raiseEvent(int ev, int score, unsigned long now)
{
    evScore[ev] = score;
    evLastMs[ev] = now;
    evSeen[ev] = true;
}

// Event aktif dengan prioritas tertinggi, -1 kalau tidak ada.
// alarmOnly = true: hanya event yang menyalakan alarm.
int currentEvent(unsigned long now, bool alarmOnly)
{
    for (int e = 0; e < EV_COUNT; e++) {
        if (alarmOnly && !evUseAlarm[e]) continue;
        // selisih bertanda: aman kalau callback memperbarui waktu setelah "now" diambil
        if (evSeen[e] && (long)(now - evLastMs[e]) < (long)ALARM_HOLD_MS) return e;
    }
    return -1;
}

// Dipanggil sekali per frame NN
void updateDMS(const bool *found, const int *best, unsigned long now)
{
    static Track tDrowsy, tDistract, tPhone, tSmoke, tBlocked, tYawn;
    static bool yawnCounted = false;
    static unsigned long yawnTimes[YAWN_COUNT];
    static int yawnN = 0;
    static unsigned long lastFaceMs = 0;
    static bool faceInit = false;

    // --- Mengantuk: eyes_closed terus-menerus, eyes_open langsung membatalkan ---
    if (found[CLS_EYES_OPEN]) tDrowsy.on = false;
    bool closed = found[CLS_EYES_CLOSED] && !found[CLS_EYES_OPEN];
    if (trackUpdate(tDrowsy, closed, now) >= DROWSY_MS) {
        raiseEvent(EV_DROWSY, best[CLS_EYES_CLOSED], now);
    }

    // --- Tidak fokus: head_down atau distracted ---
    bool distract = found[CLS_HEAD_DOWN] || found[CLS_DISTRACTED];
    if (trackUpdate(tDistract, distract, now) >= DISTRACT_MS) {
        int s = best[CLS_HEAD_DOWN] > best[CLS_DISTRACTED] ? best[CLS_HEAD_DOWN] : best[CLS_DISTRACTED];
        raiseEvent(EV_DISTRACT, s, now);
    }

    // --- Ponsel ---
    if (trackUpdate(tPhone, found[CLS_PHONE], now) >= PHONE_MS) {
        raiseEvent(EV_PHONE, best[CLS_PHONE], now);
    }

    // --- Rokok ---
    if (trackUpdate(tSmoke, found[CLS_CIGARETTE], now) >= SMOKING_MS) {
        raiseEvent(EV_SMOKING, best[CLS_CIGARETTE], now);
    }

    // --- Menguap: hitung per kejadian, alarm kalau YAWN_COUNT kali dalam YAWN_WINDOW_MS ---
    unsigned long yawnDur = trackUpdate(tYawn, found[CLS_YAWN], now);
    if (!tYawn.on) yawnCounted = false;
    if (yawnDur >= YAWN_MIN_MS && !yawnCounted) {
        yawnCounted = true;
        if (yawnN < YAWN_COUNT) {
            yawnTimes[yawnN++] = now;
        } else {
            for (int i = 1; i < YAWN_COUNT; i++) yawnTimes[i - 1] = yawnTimes[i];
            yawnTimes[YAWN_COUNT - 1] = now;
        }
        printf("[DMS] Menguap ke-%d\r\n", yawnN);
        if (yawnN == YAWN_COUNT && now - yawnTimes[0] <= YAWN_WINDOW_MS) {
            raiseEvent(EV_YAWN, best[CLS_YAWN], now);
            yawnN = 0;
        }
    }

    // --- Kamera tertutup ---
    if (trackUpdate(tBlocked, found[CLS_CAMERA_BLOCKED], now) >= BLOCKED_MS) {
        raiseEvent(EV_BLOCKED, best[CLS_CAMERA_BLOCKED], now);
    }

    // --- Tidak ada wajah / orang (pengemudi tidak di kursi atau kamera bergeser) ---
    bool anyone = found[CLS_FACE] || found[CLS_PERSON] || found[CLS_EYES_OPEN] ||
                  found[CLS_EYES_CLOSED] || found[CLS_YAWN] || found[CLS_HEAD_DOWN] ||
                  found[CLS_DISTRACTED];
    if (anyone || !faceInit) {
        lastFaceMs = now;
        faceInit = true;
    } else if (now - lastFaceMs >= NOFACE_MS && !found[CLS_CAMERA_BLOCKED]) {
        raiseEvent(EV_NOFACE, 0, now);
    }
}

// ---------------------------------------------------
void setup()
{
    Serial.begin(115200);
    delay(1000);
    Serial.println("=== HUB 8735 DMS start ===");

    pinMode(ALARM_PIN, OUTPUT);
    setFlash(0);

    // ---- microSD: folder standar + halaman web ----
    prepareSD();
    loadWebPage();

    // ---- WiFi tanpa hardcode ----
    loadAPConfig();
    bool hasCfg = loadWiFiConfig();
    buildApName(hasCfg ? wifiSSID : String("Setup"));   // contoh HUB8735-Kantor
    Serial.print("[AP] Nama hotspot: ");
    Serial.println(apSSID);
    if (hasCfg) {
        // Hotspot tetap menyala walau board terhubung ke router (mode concurrent).
        // Urutan menurut contoh resmi: enableConcurrent, AP dulu, baru konek router.
        WiFi.enableConcurrent();
        concurrentOn = true;
        startAP();
        delay(1000);
    }
    if (!hasCfg || !connectWiFi()) {
        if (hasCfg) Serial.println("Gagal konek ke WiFi tersimpan");
        startConfigPortal();   // tidak kembali; board reboot setelah simpan
    }
    ip = WiFi.localIP();
    Serial.print("Terhubung, IP: ");
    Serial.println(ip);
    Serial.print("Hotspot ");
    Serial.print(apSSID);
    Serial.print(" aktif, IP: ");
    Serial.println(apAddress());
    doScan();   // daftar WiFi untuk halaman web (scan sekali saat boot)

    // ---- Persiapan evidence ----
    loadEvidenceCount();
    loadServerConfig();
    printServer();
    syncNTP();

    // ---- Kamera, RTSP, NN ----
    config.setBitrate(1 * 1024 * 1024);
    Camera.configVideoChannel(CHANNEL, config);
    Camera.configVideoChannel(CHANNELNN, configNN);
    Camera.configVideoChannel(CHANNELJPEG, configJPEG);
    Camera.videoInit();

    rtsp.configVideo(config);
    rtsp.begin();
    rtsp_portnum = rtsp.getPort();

    // MP4 evidence: video saja (tanpa mikrofon)
    mp4.configVideo(config);
    mp4.setRecordingDuration(EVIDENCE_VIDEO_SEC);
    mp4.setRecordingFileCount(1);
    mp4.setRecordingDataType(STORAGE_VIDEO);
    mp4Ready = true;

    // microSD tetap ter-mount mulai sekarang (dipakai MP4 + foto)
    sdKeepMounted = true;
    if (!sdOpen()) Serial.println("[SD] microSD tidak terbaca, evidence tidak bisa disimpan");

    // Model DMS custom: yolov7_tiny.nb (11 kelas)
    ObjDet.configVideo(configNN);
    ObjDet.setResultCallback(ODPostProcess);
    ObjDet.modelSelect(OBJECT_DETECTION, CUSTOMIZED_YOLOV7TINY, NA_MODEL, NA_MODEL);
    ObjDet.begin();

    videoStreamer.registerInput(Camera.getStream(CHANNEL));
    videoStreamer.registerOutput1(rtsp);
    videoStreamer.registerOutput2(mp4);
    if (videoStreamer.begin() != 0) {
        Serial.println("StreamIO RTSP/MP4 gagal start");
    }
    Camera.channelBegin(CHANNEL);
    Camera.channelBegin(CHANNELJPEG);

    videoStreamerNN.registerInput(Camera.getStream(CHANNELNN));
    videoStreamerNN.setStackSize();
    videoStreamerNN.setTaskPriority();
    videoStreamerNN.registerOutput(ObjDet);
    if (videoStreamerNN.begin() != 0) {
        Serial.println("StreamIO NN gagal start");
    }
    Camera.channelBegin(CHANNELNN);

    OSD.configVideo(CHANNEL, config);
    OSD.configVideo(CHANNELJPEG, configJPEG);   // kotak deteksi juga di foto
    OSD.begin();

    // Tanda sistem siap
    setFlash(30);
    delay(2000);
    setFlash(0);

    Serial.print("URL RTSP: rtsp://");
    Serial.print(ip);
    Serial.print(":");
    Serial.println(rtsp_portnum);

    // Halaman web ganti / reset WiFi di mode normal
    portalServer.begin();
    xTaskCreate(webTask, "WebTask", 8 * 1024, NULL, 1, NULL);
    Serial.print("Halaman WiFi: http://");
    Serial.println(ip);
    Serial.println("Reset WiFi: lewat halaman di atas, atau ketik RESETWIFI di Serial Monitor");
}

// ---------------------------------------------------
void loop()
{
    static int currentLevel = -1;
    static int shownEvent = -2;
    unsigned long now = millis();

    checkSerialCommand();

    // Permintaan dari halaman web (simpan / reset WiFi), tunggu rekaman selesai
    if (webAction != 0 && !mp4.getRecordingState()) {
        int act = webAction;
        delay(500);   // beri waktu balasan HTTP terkirim
        if (act == 1) {
            Serial.println("[WEB] Simpan WiFi baru");
            if (saveWiFiConfig(webSSID, webPass)) rebootBoard();
        } else if (act == 3) {
            Serial.println("[WEB] Simpan hotspot baru");
            if (saveAPConfig(webApSSID, webApPass, webApCh)) rebootBoard();
        } else {
            Serial.println("[WEB] Reset WiFi");
            clearWiFiConfig();
            rebootBoard();
        }
        webAction = 0;
    }

    // Status untuk Serial (termasuk TIDAK ADA WAJAH)
    int anyEvent = currentEvent(now, false);
    if (anyEvent != shownEvent) {
        shownEvent = anyEvent;
        if (anyEvent >= 0) {
            Serial.print("[DMS] ");
            Serial.print(evUseAlarm[anyEvent] ? "ALARM: " : "STATUS: ");
            Serial.println(evText[anyEvent]);
        } else {
            Serial.println("[DMS] Normal");
        }
    }

    // Output alarm: berkedip selama ada alarm
    int alarmEvent = currentEvent(now, true);
    int level = 0;
    if (alarmEvent >= 0 && ((now / ALARM_BLINK_MS) % 2 == 0)) level = ALARM_LEVEL;
    if (level != currentLevel) {
        currentLevel = level;
        setFlash(level);
    }

    // Evidence: ada alarm, jeda sudah lewat, tidak sedang merekam
    if (alarmEvent >= 0 && evUseEvidence[alarmEvent] && !uploadPending && !mp4.getRecordingState() &&
        (!evidencePernah || now - lastEvidenceMs >= EVIDENCE_COOLDOWN_MS)) {
        evidencePernah = true;
        lastEvidenceMs = now;
        saveEvidence(alarmEvent);
    }

    // Kirim evidence ke server setelah video selesai
    processUpload();

    delay(20);
}

// ---------------------------------------------------
// Warna kotak per kelas: merah = perilaku berisiko, hijau = normal, putih = netral
uint32_t classColor(int cls)
{
    switch (cls) {
        case CLS_CIGARETTE:
        case CLS_PHONE:
        case CLS_YAWN:
        case CLS_EYES_CLOSED:
        case CLS_HEAD_DOWN:
        case CLS_DISTRACTED:
        case CLS_CAMERA_BLOCKED:
            return OSD_COLOR_RED;
        case CLS_EYES_OPEN:
            return OSD_COLOR_GREEN;
        default:
            return OSD_COLOR_WHITE;   // person, face, glasses
    }
}

void ODPostProcess(std::vector<ObjectDetectionResult> results)
{
    uint16_t im_h = config.height();
    uint16_t im_w = config.width();
    int count = ObjDet.getResultCount();
    bool found[NUM_CLASSES];
    int best[NUM_CLASSES];
    for (int c = 0; c < NUM_CLASSES; c++) {
        found[c] = false;
        best[c] = 0;
    }

    OSD.createBitmap(CHANNEL);
    OSD.createBitmap(CHANNELJPEG);

    for (int i = 0; i < count && i < (int)results.size(); i++) {
        int obj_type = results[i].type();
        if (obj_type < 0 || obj_type >= NUM_CLASSES) continue;

        ObjectDetectionResult item = results[i];
        int score = item.score();
        if (score < minScore[obj_type]) continue;

        // Logika DMS memakai semua kelas; "filter" hanya mengatur tampilan kotak
        found[obj_type] = true;
        if (score > best[obj_type]) best[obj_type] = score;

#if DEBUG_DET
        printf("[DET] %s %d\r\n", itemList[obj_type].objectName, score);
#endif

        if (!itemList[obj_type].filter) continue;

        uint32_t color = classColor(obj_type);

        int xmin = (int)(item.xMin() * im_w);
        int xmax = (int)(item.xMax() * im_w);
        int ymin = (int)(item.yMin() * im_h);
        int ymax = (int)(item.yMax() * im_h);

        if (xmin < 0) xmin = 0;
        if (ymin < 0) ymin = 0;
        if (xmax > im_w - 1) xmax = im_w - 1;
        if (ymax > im_h - 1) ymax = im_h - 1;

        OSD.drawRect(CHANNEL, xmin, ymin, xmax, ymax, 3, color);
        OSD.drawRect(CHANNELJPEG, xmin, ymin, xmax, ymax, 3, color);

        char text_str[32];
        snprintf(text_str, sizeof(text_str), "%s %d", itemList[obj_type].objectName, score);
        // Font OSD tidak punya karakter '_' (contoh: eyes_closed) -> ganti spasi
        for (char *c = text_str; *c; c++) {
            if (*c == '_') *c = ' ';
        }
        int text_y = ymin - OSD.getTextHeight(CHANNEL);
        if (text_y < 0) text_y = ymin;
        OSD.drawText(CHANNEL, xmin, text_y, text_str, color);
        OSD.drawText(CHANNELJPEG, xmin, text_y, text_str, color);
    }

    // Perbarui logika DMS, lalu tulis status di pojok kiri atas video dan foto
    unsigned long now = millis();
    updateDMS(found, best, now);

    int ev = currentEvent(now, false);
    if (ev >= 0) {
        char status_str[40];
        snprintf(status_str, sizeof(status_str), "%s%s", evUseAlarm[ev] ? "ALARM: " : "", evText[ev]);
        uint32_t sc = evUseAlarm[ev] ? OSD_COLOR_RED : OSD_COLOR_CYAN;
        OSD.drawText(CHANNEL, 10, 10, status_str, sc);
        OSD.drawText(CHANNELJPEG, 10, 10, status_str, sc);
    }

    OSD.update(CHANNEL);
    OSD.update(CHANNELJPEG);
}