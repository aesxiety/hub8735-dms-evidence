import { sb, json, isAuthed, nowWita, normTs, QUOTA_BYTES } from '../lib/common.js';

export async function GET(request) {
  if (!isAuthed(request)) return json({ detail: 'login diperlukan' }, 401);
  const { data, error } = await sb().rpc('dms_stats');
  if (error) return json({ detail: error.message }, 502);

  const byDay = new Map((data.by_day || []).map((d) => [String(d.date).slice(0, 10), d.n]));
  const by_day = [];
  for (let i = 13; i >= 0; i--) {
    const d = new Date(nowWita().getTime() - i * 86400000).toISOString().slice(0, 10);
    by_day.push({ date: d, n: byDay.get(d) || 0 });
  }
  return json({
    total: data.total, today: data.today, bytes: data.bytes, last_id: data.last_id,
    last_received: normTs(data.last_received),
    by_event: data.by_event, by_device: data.by_device, by_day,
    quota: QUOTA_BYTES,
  });
}
