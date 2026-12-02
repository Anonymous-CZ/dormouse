-- 睡鼠管家官方 Supabase 插件（v2 远控数据库）。
-- 单文件自包含：create schema + 三表 + 8 个 RPC + 授权全部在本文件内，
-- 不依赖任何站点特有对象。czblog 侧副本（202612020002_dormouse_remote_v2.sql）
-- 以本文件内容为准；变更时请同步更新下方上游提交号。
-- 上游提交: 0a8fcce
begin;

create schema dormouse_private;
revoke all on schema dormouse_private from public, anon, authenticated;

create table dormouse_private.pairings (
  token_hash bytea primary key,
  owner_id uuid not null references auth.users(id) on delete cascade,
  label text not null,
  expires_at timestamptz not null
);
create table dormouse_private.devices (
  id uuid primary key default gen_random_uuid(),
  owner_id uuid not null references auth.users(id) on delete cascade,
  label text not null,
  token_hash bytea,
  capabilities text[] not null,
  paired_at timestamptz not null default clock_timestamp(),
  revoked_at timestamptz
);
create table dormouse_private.commands (
  id uuid primary key default gen_random_uuid(),
  device_id uuid not null references dormouse_private.devices(id) on delete cascade,
  request_id uuid not null,
  command text not null check (command = 'volume_set'),
  payload jsonb not null,
  status text not null default 'queued' check (status in ('queued','delivered','succeeded','failed','expired','cancelled','unknown')),
  lease_until timestamptz,
  created_at timestamptz not null default clock_timestamp(),
  expires_at timestamptz not null,
  unique (device_id, request_id)
);
create index on dormouse_private.devices(owner_id);
create index on dormouse_private.commands(device_id, created_at, id);
alter table dormouse_private.pairings enable row level security;
alter table dormouse_private.devices enable row level security;
alter table dormouse_private.commands enable row level security;
revoke all on all tables in schema dormouse_private from public, anon, authenticated;

create function dormouse_private.new_token() returns text language sql volatile set search_path = pg_catalog as $$
  select replace(gen_random_uuid()::text || gen_random_uuid()::text, '-', '')
$$;
create function dormouse_private.token_hash(token text) returns bytea language sql immutable strict set search_path = pg_catalog as $$
  select sha256(convert_to(token, 'UTF8'))
$$;
create function dormouse_private.check_caps(caps text[]) returns text[] language plpgsql immutable set search_path = pg_catalog as $$
begin
  if caps is null or not (caps = '{}'::text[] or caps = array['volume_set']) then
    raise exception 'invalid capabilities' using errcode = '22023';
  end if;
  return caps;
end $$;
create function dormouse_private.require_owner() returns uuid language plpgsql stable set search_path = pg_catalog as $$
declare uid uuid := auth.uid();
begin
  if uid is null then raise exception 'login required' using errcode = '42501'; end if;
  return uid;
end $$;
create function dormouse_private.owned_device(device uuid) returns dormouse_private.devices language plpgsql set search_path = pg_catalog as $$
declare d dormouse_private.devices;
begin
  select * into d from dormouse_private.devices where id = device and owner_id = dormouse_private.require_owner() for update;
  if not found then raise exception 'device unavailable' using errcode = '42501'; end if;
  return d;
end $$;
create function dormouse_private.check_device(device uuid, token text) returns dormouse_private.devices language plpgsql set search_path = pg_catalog as $$
declare d dormouse_private.devices;
begin
  select * into d from dormouse_private.devices where id = device and revoked_at is null and token_hash = dormouse_private.token_hash(token) for update;
  if not found then raise exception 'device unavailable' using errcode = '42501'; end if;
  return d;
end $$;
create function dormouse_private.expire_commands(device uuid) returns void language sql set search_path = pg_catalog as $$
  update dormouse_private.commands set status = case status when 'delivered' then 'unknown' else 'expired' end
    where device_id = device and status in ('queued','delivered') and expires_at <= clock_timestamp()
$$;

create function public.create_pairing_v2(p_label text) returns jsonb language plpgsql security definer set search_path = pg_catalog set timezone = 'UTC' as $$
declare
  owner_id uuid := dormouse_private.require_owner();
  token text := dormouse_private.new_token();
  expiry timestamptz := clock_timestamp() + interval '10 minutes';
begin
  if p_label is null or length(trim(p_label)) not between 1 and 80 then raise exception 'invalid label' using errcode = '22023'; end if;
  delete from dormouse_private.pairings where expires_at <= clock_timestamp();
  insert into dormouse_private.pairings values (dormouse_private.token_hash(token), owner_id, trim(p_label), expiry);
  return jsonb_build_object('pairing_token', token, 'expires_at', expiry);
end $$;
create function public.claim_pairing_v2(p_pairing_token text, p_capabilities text[] default '{}') returns jsonb language plpgsql security definer set search_path = pg_catalog as $$
declare
  pair dormouse_private.pairings;
  device uuid;
  token text := dormouse_private.new_token();
begin
  delete from dormouse_private.pairings where token_hash = dormouse_private.token_hash(p_pairing_token) and expires_at > clock_timestamp() returning * into pair;
  if not found then raise exception 'pairing unavailable' using errcode = '42501'; end if;
  insert into dormouse_private.devices(owner_id,label,token_hash,capabilities) values
    (pair.owner_id, pair.label, dormouse_private.token_hash(token), dormouse_private.check_caps(p_capabilities)) returning id into device;
  return jsonb_build_object('device_id',device,'device_token',token);
end $$;
create function public.list_devices_v2() returns jsonb language sql stable security definer set search_path = pg_catalog set timezone = 'UTC' as $$
  select coalesce(jsonb_agg(jsonb_build_object('device_id',id,'label',label,'paired_at',paired_at,'revoked_at',revoked_at,'capabilities',capabilities) order by paired_at desc,id), '[]')
  from dormouse_private.devices where owner_id = dormouse_private.require_owner()
$$;
create function public.revoke_device_v2(p_device_id uuid) returns boolean language plpgsql security definer set search_path = pg_catalog as $$
declare d dormouse_private.devices := dormouse_private.owned_device(p_device_id);
begin
  perform dormouse_private.expire_commands(d.id);
  update dormouse_private.devices set revoked_at = coalesce(revoked_at,clock_timestamp()), token_hash = null, capabilities = '{}' where id = d.id;
  update dormouse_private.commands set status = case status when 'delivered' then 'unknown' else 'cancelled' end where device_id = d.id and status in ('queued','delivered');
  return true;
end $$;
create function public.send_command_v2(p_device_id uuid, p_request_id uuid, p_command text, p_payload jsonb) returns jsonb language plpgsql security definer set search_path = pg_catalog as $$
declare d dormouse_private.devices := dormouse_private.owned_device(p_device_id);
        c dormouse_private.commands;
        level numeric;
begin
  if d.revoked_at is not null then raise exception 'device unavailable' using errcode = '42501'; end if;
  if p_request_id is null or p_command is distinct from 'volume_set' or jsonb_typeof(p_payload) is distinct from 'object' then
    raise exception 'invalid command' using errcode = '22023';
  end if;
  if p_payload - 'level' <> '{}'::jsonb or jsonb_typeof(p_payload->'level') is distinct from 'number' then
    raise exception 'invalid payload' using errcode = '22023';
  end if;
  level := (p_payload->>'level')::numeric;
  if level <> trunc(level) or level not between 0 and 100 then raise exception 'invalid level' using errcode = '22023'; end if;
  perform dormouse_private.expire_commands(d.id);
  select * into c from dormouse_private.commands where device_id = d.id and request_id = p_request_id;
  if found then
    if c.command <> p_command or c.payload <> p_payload then raise exception 'request id conflict' using errcode = '22023'; end if;
  else
    if not (p_command = any(d.capabilities)) then raise exception 'capability unavailable' using errcode = '42501'; end if;
    if (select count(*) from dormouse_private.commands where device_id = d.id and status in ('queued','delivered')) >= 10
       or (select count(*) from dormouse_private.commands where device_id = d.id and created_at > clock_timestamp() - interval '1 minute') >= 30 then
      raise exception 'device command limit reached' using errcode = '54000';
    end if;
    insert into dormouse_private.commands(device_id,request_id,command,payload,expires_at) values
      (d.id,p_request_id,p_command,jsonb_build_object('level',level::integer),clock_timestamp() + interval '60 seconds') returning * into c;
  end if;
  return jsonb_build_object('command_id',c.id,'status',c.status);
end $$;
create function public.poll_command_v2(p_device_id uuid,p_device_token text,p_capabilities text[] default null) returns jsonb language plpgsql security definer set search_path = pg_catalog set timezone = 'UTC' as $$
declare d dormouse_private.devices := dormouse_private.check_device(p_device_id,p_device_token);
        c dormouse_private.commands;
begin
  perform dormouse_private.expire_commands(d.id);
  if p_capabilities is not null and p_capabilities <> d.capabilities then
    update dormouse_private.devices set capabilities = dormouse_private.check_caps(p_capabilities) where id = d.id returning * into d;
    update dormouse_private.commands set status = case status when 'delivered' then 'unknown' else 'cancelled' end where device_id = d.id and status in ('queued','delivered') and not (command = any(d.capabilities));
  end if;
  select * into c from dormouse_private.commands where device_id = d.id and status in ('queued','delivered') and expires_at > clock_timestamp() and command = any(d.capabilities) order by created_at,id limit 1;
  if not found or c.lease_until > clock_timestamp() then return null; end if;
  update dormouse_private.commands set status = 'delivered', lease_until = least(c.expires_at, clock_timestamp() + interval '20 seconds') where id = c.id;
  return jsonb_build_object('command_id',c.id,'command',c.command,'payload',c.payload,'expires_at',c.expires_at);
end $$;
create function public.ack_command_v2(p_device_id uuid,p_device_token text,p_command_id uuid,p_status text) returns jsonb language plpgsql security definer set search_path = pg_catalog as $$
declare d dormouse_private.devices := dormouse_private.check_device(p_device_id,p_device_token);
        c dormouse_private.commands;
begin
  if p_status is null or p_status not in ('succeeded','failed','unknown','expired') then raise exception 'invalid receipt' using errcode = '22023'; end if;
  perform dormouse_private.expire_commands(d.id);
  select * into c from dormouse_private.commands where id = p_command_id and device_id = d.id;
  if not found then raise exception 'command unavailable' using errcode = '42501'; end if;
  if c.status in ('delivered','unknown') then
    update dormouse_private.commands set status = p_status where id = c.id returning * into c;
  elsif c.status = 'queued' then
    raise exception 'receipt conflict' using errcode = '22023';
  end if;
  return jsonb_build_object('command_id',c.id,'status',c.status);
end $$;
create function public.list_commands_v2(p_device_id uuid) returns jsonb language plpgsql security definer set search_path = pg_catalog set timezone = 'UTC' as $$
declare d dormouse_private.devices := dormouse_private.owned_device(p_device_id);
begin
  perform dormouse_private.expire_commands(d.id);
  return (select coalesce(jsonb_agg(to_jsonb(history) order by created_at desc,command_id),'[]') from
    (select id as command_id,request_id,command,payload,status,created_at,expires_at from dormouse_private.commands where device_id = d.id order by created_at desc,id limit 100) history);
end $$;

revoke all on all functions in schema dormouse_private from public,anon,authenticated;
revoke all on function public.create_pairing_v2(text), public.claim_pairing_v2(text,text[]), public.list_devices_v2(), public.revoke_device_v2(uuid), public.send_command_v2(uuid,uuid,text,jsonb), public.poll_command_v2(uuid,text,text[]), public.ack_command_v2(uuid,text,uuid,text), public.list_commands_v2(uuid) from public,anon,authenticated;
grant execute on function public.create_pairing_v2(text), public.list_devices_v2(), public.revoke_device_v2(uuid), public.send_command_v2(uuid,uuid,text,jsonb), public.list_commands_v2(uuid) to authenticated;
grant execute on function public.claim_pairing_v2(text,text[]), public.poll_command_v2(uuid,text,text[]), public.ack_command_v2(uuid,text,uuid,text) to anon;
commit;
