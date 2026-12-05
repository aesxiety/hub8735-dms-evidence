// Dipanggil board: POST /upload?device=&kind=photo|video&name=&event=&score=
// Header: X-Device-Key. Body: multipart/form-data, field "file".
import { sb, BUCKET, EXT, json, safeEq, nowWita, fmtTs, parseName } from '../lib/common.js';

const CT = { photo: 'image/jpeg', video: 'video/mp4' };
const SAFE = /^[A-Za-z0-9_.-]{1,64}$/;
// Batas body fungsi Vercel 4,5 MB
const MAX = { photo: 4 * 1024 * 1024, video: 4.4 * 1024 * 1024 };

export async function POST(request) {
  const key = process.env.DEVICE_KEY || '';
  if (!key || !safeEq(request.headers.get('x-device-key'), key)) {
    return json({ ok: false, detail: 'kunci perangkat salah' }, 401);
  }

  const q = new URL(request.url).searchParams;
  const device = q.get('device') || '';
  const kind = q.get('kind') || '';
  const name = q.get('name') || '';
  const score = Number.parseInt(q.get('score') ?? '-1', 10);
  if (!EXT[kind]) return json({ ok: false, detail: 'kind harus photo atau video' }, 400);
  if (!SAFE.test(device) || !SAFE.test(name)) {
    return json({ ok: false, detail: 'device / name tidak valid' }, 400);
  }

  let file;
  try {
    file = (await request.formData()).get('file');
  } catch {
    return json({ ok: false, detail: 'multipart tidak valid' }, 400);
  }
  if (!file || typeof file === 'string') return json({ ok: false, detail: 'field file kosong' }, 400);
  const buf = Buffer.from(await file.arrayBuffer());
  const size = buf.length;
  if (size === 0) return json({ ok: false, detail: 'file kosong' }, 400);
  if (size > MAX[kind]) return json({ ok: false, detail: 'file terlalu besar' }, 413);
  const magicOk = kind === 'photo'
    ? buf[0] === 0xff && buf[1] === 0xd8
    : buf.subarray(4, 8).toString('latin1') === 'ftyp';
  if (!magicOk) return json({ ok: false, detail: `isi file bukan ${kind} yang valid` }, 400);

  const db = sb();
  const now = nowWita();
  const { event, ts, clockBad, hasDate } = parseName(name, q.get('event') || '', now);
  const day = !hasDate ? 'NO_DATE' : clockBad ? fmtTs(now).slice(0, 10) : fmtTs(ts).slice(0, 10);

  // Foto dan video satu kejadian dicari lewat (device, name)
  let { data: row, error: e1 } = await db.from('evidence').select('*')
    .eq('device', device).eq('name', name).order('id', { ascending: false }).limit(1).maybeSingle();
  if (e1) return json({ ok: false, detail: 'db: ' + e1.message }, 502);
  if (row && !hasDate) {
    // Nomor urut (N0001) bisa terulang kalau microSD diganti:
    // dianggap kejadian yang sama hanya bila baru diterima < 10 menit lalu
    const age = now.getTime() - new Date(String(row.received_at).slice(0, 19) + 'Z').getTime();
    if (age > 10 * 60 * 1000) row = null;
  }

  const stem = row ? row.stem : hasDate ? name : `${name}_${fmtTs(now).replace(/\D/g, '')}`;
  const folder = row ? row.folder : `${device}/${day}`;

  const up = await db.storage.from(BUCKET).upload(`${folder}/${stem}${EXT[kind]}`, buf, {
    contentType: CT[kind],
    upsert: true,
  });
  if (up.error) return json({ ok: false, detail: 'storage: ' + up.error.message }, 502);

  const col = `${kind}_size`;
  if (!row) {
    const ins = await db.from('evidence').insert({
      device, name, stem, event,
      score: score >= 0 ? score : null,
      event_ts: fmtTs(ts), clock_bad: clockBad, folder,
      [col]: size, received_at: fmtTs(now),
    }).select('*').single();
    if (ins.error) {
      if (ins.error.code !== '23505') return json({ ok: false, detail: 'db: ' + ins.error.message }, 502);
      // dua request bersamaan membuat baris yang sama: pakai yang sudah ada
      const again = await db.from('evidence').select('*').eq('device', device).eq('stem', stem).single();
      if (again.error) return json({ ok: false, detail: 'db: ' + again.error.message }, 502);
      row = again.data;
    }
  }
  if (row) {
    const upd = await db.from('evidence')
      .update({ [col]: size, score: score >= 0 ? score : row.score })
      .eq('id', row.id);
    if (upd.error) return json({ ok: false, detail: 'db: ' + upd.error.message }, 502);
  }
  console.log(`[UPLOAD] ${device} ${kind} ${stem}${EXT[kind]} ${size} byte (${event})`);
  return json({ ok: true, kind, bytes: size });
}
