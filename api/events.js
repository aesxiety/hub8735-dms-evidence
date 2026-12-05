// GET    /api/events?event=&device=&date=YYYY-MM-DD&limit=&offset=   daftar (butuh login)
// DELETE /api/events?id=123                                           hapus (butuh login)
import { sb, BUCKET, json, isAuthed, normTs, mediaPaths } from '../lib/common.js';

const DATE = /^\d{4}-\d{2}-\d{2}$/;

export async function GET(request) {
  if (!isAuthed(request)) return json({ detail: 'login diperlukan' }, 401);
  const p = new URL(request.url).searchParams;
  const limit = Math.min(Math.max(parseInt(p.get('limit') || '24', 10) || 24, 1), 100);
  const offset = Math.max(parseInt(p.get('offset') || '0', 10) || 0, 0);

  let q = sb().from('evidence').select('*', { count: 'exact' });
  if (p.get('event')) q = q.eq('event', p.get('event').toUpperCase());
  if (p.get('device')) q = q.eq('device', p.get('device'));
  const date = p.get('date');
  if (date && DATE.test(date)) {
    const next = new Date(Date.parse(date + 'T00:00:00Z') + 86400000).toISOString().slice(0, 10);
    q = q.gte('event_ts', `${date}T00:00:00`).lt('event_ts', `${next}T00:00:00`);
  }
  const { data, count, error } = await q
    .order('event_ts', { ascending: false }).order('id', { ascending: false })
    .range(offset, offset + limit - 1);
  if (error) return json({ detail: error.message }, 502);

  // Bucket privat: tiap file diberi link bertanda tangan yang berlaku 1 jam
  const paths = [];
  for (const r of data) { const m = mediaPaths(r); if (m.photo) paths.push(m.photo); if (m.video) paths.push(m.video); }
  const urls = {};
  if (paths.length) {
    const s = await sb().storage.from(BUCKET).createSignedUrls(paths, 3600);
    if (s.error) return json({ detail: 'storage: ' + s.error.message }, 502);
    for (const it of s.data) if (it.signedUrl) urls[it.path] = it.signedUrl;
  }

  const items = data.map((r) => {
    const m = mediaPaths(r);
    return {
      id: r.id, device: r.device, name: r.name, event: r.event, score: r.score,
      event_ts: normTs(r.event_ts), clock_bad: r.clock_bad, received_at: normTs(r.received_at),
      photo_url: m.photo ? urls[m.photo] || null : null, photo_size: r.photo_size,
      video_url: m.video ? urls[m.video] || null : null, video_size: r.video_size,
    };
  });
  return json({ total: count ?? items.length, items });
}

export async function DELETE(request) {
  if (!isAuthed(request)) return json({ detail: 'login diperlukan' }, 401);
  const id = parseInt(new URL(request.url).searchParams.get('id') || '', 10);
  if (!id) return json({ detail: 'id tidak valid' }, 400);
  const db = sb();
  const { data: r, error } = await db.from('evidence').select('*').eq('id', id).maybeSingle();
  if (error) return json({ detail: error.message }, 502);
  if (!r) return json({ detail: 'tidak ditemukan' }, 404);
  const m = mediaPaths(r);
  const paths = [m.photo, m.video].filter(Boolean);
  if (paths.length) {
    const rm = await db.storage.from(BUCKET).remove(paths);
    if (rm.error) return json({ detail: 'storage: ' + rm.error.message }, 502);
  }
  const del = await db.from('evidence').delete().eq('id', id);
  if (del.error) return json({ detail: del.error.message }, 502);
  return json({ ok: true });
}
