// GET    /api/login   -> { ok: sudah login? }
// POST   /api/login   body {"password": "..."}  -> set cookie sesi
// DELETE /api/login   -> logout
import { json, isAuthed, makeSession, safeEq } from '../lib/common.js';

const cookie = (v, maxAge) =>
  `dms_session=${v}; Path=/; HttpOnly; Secure; SameSite=Lax; Max-Age=${maxAge}`;

export async function GET(request) {
  return json({ ok: isAuthed(request) });
}

export async function POST(request) {
  let body = {};
  try { body = await request.json(); } catch { /* kosong */ }
  const pw = process.env.DASH_PASSWORD || '';
  if (!pw || !safeEq(body.password, pw)) {
    await new Promise((r) => setTimeout(r, 800)); // perlambat tebak-tebakan
    return json({ ok: false, detail: 'kata sandi salah' }, 401);
  }
  return json({ ok: true }, 200, { 'set-cookie': cookie(makeSession(), 7 * 86400) });
}

export async function DELETE() {
  return json({ ok: true }, 200, { 'set-cookie': cookie('', 0) });
}
