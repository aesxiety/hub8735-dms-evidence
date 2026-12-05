-- HUB 8735 DMS - skema Supabase. Jalankan sekali di SQL Editor.

create table if not exists public.evidence (
  id          bigint generated always as identity primary key,
  device      text      not null,
  name        text      not null,   -- nama dari board, tanpa ekstensi
  stem        text      not null,   -- nama file di Storage, tanpa ekstensi
  event       text      not null,   -- DROWSY, PHONE, ...
  score       int,
  event_ts    timestamp not null,   -- jam kejadian (WITA)
  clock_bad   boolean   not null default false,
  folder      text      not null,   -- contoh HUB8735-01/2026-12-05
  photo_size  int,
  video_size  int,
  received_at timestamp not null default (now() at time zone 'Asia/Makassar'),
  unique (device, stem)
);
create index if not exists evidence_ts_idx on public.evidence (event_ts desc, id desc);
create index if not exists evidence_dn_idx on public.evidence (device, name);

-- RLS aktif tanpa policy: hanya service role (fungsi Vercel) yang bisa akses.
alter table public.evidence enable row level security;

create or replace function public.dms_stats() returns json
language sql stable as $$
  select json_build_object(
    'total',  (select count(*) from public.evidence),
    'today',  (select count(*) from public.evidence
                where event_ts::date = (now() at time zone 'Asia/Makassar')::date),
    'bytes',  (select coalesce(sum(coalesce(photo_size,0) + coalesce(video_size,0)),0) from public.evidence),
    'last_id',(select coalesce(max(id),0) from public.evidence),
    'last_received', (select max(received_at) from public.evidence),
    'by_event',  (select coalesce(json_agg(json_build_object('event', event, 'n', n) order by n desc), '[]'::json)
                    from (select event, count(*) n from public.evidence group by event) t),
    'by_device', (select coalesce(json_agg(json_build_object('device', device, 'n', n) order by n desc), '[]'::json)
                    from (select device, count(*) n from public.evidence group by device) t),
    'by_day',    (select coalesce(json_agg(json_build_object('date', d, 'n', n) order by d), '[]'::json)
                    from (select event_ts::date d, count(*) n from public.evidence
                           where event_ts::date >= (now() at time zone 'Asia/Makassar')::date - 13
                           group by 1) t)
  );
$$;
revoke all on function public.dms_stats() from public, anon, authenticated;
grant execute on function public.dms_stats() to service_role;

-- Bucket privat untuk foto + video
insert into storage.buckets (id, name, public, file_size_limit)
values ('evidence', 'evidence', false, 5242880)
on conflict (id) do nothing;
