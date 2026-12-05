import { createClient } from '@supabase/supabase-js';
import crypto from 'node:crypto';

export const BUCKET = 'evidence';
export const EXT = { photo: '.jpg', video: '.mp4' };
export const QUOTA_BYTES = 1024 * 1024 * 1024; // kuota Storage paket gratis Supabase

let _sb;
export function sb() {
  if (!_sb) {
    // Nama variabel mengikuti integrasi Supabase-Vercel, dengan cadangan nama sendiri
    const url = process.env.SUPABASE_URL || process.env.NEXT_PUBLIC_SUPABASE_URL;
    const key = process.env.SUPABASE_SERVICE_ROLE_KEY || process.env.SUPABASE_SERVICE_KEY;
    _sb = createClient(url, key, {
      auth: { persistSession: false, autoRefreshToken: false },
    });
  }
  return _sb;
}

export function json(data, status = 200, headers = {}) {
  return new Response(JSON.stringify(data), {
    status,
    headers: { 'content-type': 'application/json', 'cache-control': 'no-store', ...headers },
  });
}

export function safeEq(a, b) {
  const A = Buffer.from(String(a ?? ''));
  const B = Buffer.from(String(b ?? ''));
  return A.length === B.length && crypto.timingSafeEqual(A, B);
}

// ---- Sesi dashboard: cookie bertanda tangan HMAC, berlaku 7 hari ----
const secret = () => process.env.SESSION_SECRET || process.env.DASH_PASSWORD || '';
const sign = (exp) => crypto.createHmac('sha256', secret()).update(String(exp)).digest('hex');

export function makeSession() {
  const exp = Math.floor(Date.now() / 1000) + 7 * 86400;
  return `${exp}.${sign(exp)}`;
}

export function isAuthed(request) {
  if (!process.env.DASH_PASSWORD) return false;
  const m = (request.headers.get('cookie') || '').match(/(?:^|;\s*)dms_session=([^;]+)/);
  if (!m) return false;
  const [exp, sig] = m[1].split('.');
  if (!exp || !sig || Number(exp) < Date.now() / 1000) return false;
  return safeEq(sig, sign(exp));
}

// ---- Waktu: semua tanggal dalam WITA (UTC+8), disimpan sebagai 'YYYY-MM-DD HH:MM:SS' ----
export const nowWita = () => new Date(Date.now() + 8 * 3600 * 1000);
export const fmtTs = (d) => d.toISOString().slice(0, 19).replace('T', ' ');
export const normTs = (s) => (s ? String(s).replace('T', ' ').slice(0, 19) : s);

const NAME_DATED = /^([A-Z]+)_(?:([A-Z]+)_)?(\d{8})_(\d{6})$/; // DMS_YAWN_20261204_152120 | NOHELM_...
const NAME_UNDATED = /^([A-Z]+)_([A-Z]+)_N\d+$/; // DMS_DROWSY_N0001

// Kembalikan { event, ts, clockBad, hasDate }
export function parseName(name, eventHint, now) {
  let event = /^[A-Za-z0-9]{1,16}$/.test(eventHint || '') ? eventHint.toUpperCase() : '';
  let m = NAME_DATED.exec(name);
  if (m) {
    event = event || m[2] || m[1];
    const [, , , d, t] = m;
    const ts = new Date(Date.UTC(+d.slice(0, 4), +d.slice(4, 6) - 1, +d.slice(6, 8),
      +t.slice(0, 2), +t.slice(2, 4), +t.slice(4, 6)));
    // Jam board salah (NTP gagal / belum sinkron): pakai jam server
    if (Number.isNaN(ts.getTime()) || ts > new Date(now.getTime() + 86400000) || ts.getUTCFullYear() < 2024) {
      return { event, ts: now, clockBad: true, hasDate: true };
    }
    return { event, ts, clockBad: false, hasDate: true };
  }
  m = NAME_UNDATED.exec(name);
  if (m) event = event || m[2];
  return { event: event || 'UNKNOWN', ts: now, clockBad: false, hasDate: false };
}

export const mediaPaths = (r) => ({
  photo: r.photo_size ? `${r.folder}/${r.stem}${EXT.photo}` : null,
  video: r.video_size ? `${r.folder}/${r.stem}${EXT.video}` : null,
});
