-- 3.26.0 音量族迁移：放宽 check_caps 到音量三条，send_command_v2 接受
-- volume_step / volume_mute，给回执加结果字段。只追加，不重建 schema。
-- czblog 侧复制本文件为晚于 202612020002 的迁移，并写上上游提交号。
-- 上游提交: d6aa461a966f4a18f86bd7965a462c88983f3f92（release 3.27.0 一并提交）
begin;

-- 回执结果：小对象，<=4KB。旧行 result 为 null，兼容 3.25 客户端。
alter table dormouse_private.commands add column if not exists result jsonb;

-- 基础迁移的 commands_command_check 只允许 volume_set；放宽到音量族三条，
-- 否则 volume_step / volume_mute 入队即违反约束（CI 实测）。
alter table dormouse_private.commands drop constraint if exists commands_command_check;

-- 能力白名单：本期只放音量族。去重 + 固定顺序，客户端与数据库用同一顺序，
-- 避免每次轮询都把能力重写一遍并取消在途命令。
create or replace function dormouse_private.check_caps(caps text[]) returns text[] language plpgsql immutable set search_path = pg_catalog as $$
declare
  allowed text[] := array['volume_set','volume_step','volume_mute'];
  out text[] := array[]::text[];
  c text;
begin
  if caps is null then return out; end if;
  foreach c in array caps loop
    if c is null or c = '' or not (c = any(allowed)) then
      raise exception 'invalid capabilities' using errcode = '22023';
    end if;
  end loop;
  foreach c in array allowed loop
    if c = any(caps) and not (c = any(out)) then
      out := array_append(out, c);
    end if;
  end loop;
  return out;
end $$;

-- 入队负载校验：volume_set(level)、volume_step(delta)、volume_mute(mute 可选)。
-- 空对象命令不允许额外字段；音量 level/delta 必须整数且在范围内。
create or replace function public.send_command_v2(p_device_id uuid, p_request_id uuid, p_command text, p_payload jsonb) returns jsonb language plpgsql security definer set search_path = pg_catalog as $$
declare d dormouse_private.devices := dormouse_private.owned_device(p_device_id);
        c dormouse_private.commands;
        level numeric;
        delta numeric;
begin
  if d.revoked_at is not null then raise exception 'device unavailable' using errcode = '42501'; end if;
  if p_request_id is null or jsonb_typeof(p_payload) is distinct from 'object' then
    raise exception 'invalid command' using errcode = '22023';
  end if;
  if p_command = 'volume_set' then
    if p_payload - 'level' <> '{}'::jsonb or jsonb_typeof(p_payload->'level') is distinct from 'number' then
      raise exception 'invalid payload' using errcode = '22023';
    end if;
    level := (p_payload->>'level')::numeric;
    if level <> trunc(level) or level not between 0 and 100 then raise exception 'invalid level' using errcode = '22023'; end if;
  elsif p_command = 'volume_step' then
    if p_payload - 'delta' <> '{}'::jsonb or jsonb_typeof(p_payload->'delta') is distinct from 'number' then
      raise exception 'invalid payload' using errcode = '22023';
    end if;
    delta := (p_payload->>'delta')::numeric;
    if delta <> trunc(delta) or delta not between -100 and 100 then raise exception 'invalid delta' using errcode = '22023'; end if;
  elsif p_command = 'volume_mute' then
    if p_payload - 'mute' <> '{}'::jsonb then raise exception 'invalid payload' using errcode = '22023'; end if;
    if p_payload ? 'mute' and jsonb_typeof(p_payload->'mute') is distinct from 'boolean' then
      raise exception 'invalid mute' using errcode = '22023';
    end if;
  else
    raise exception 'invalid command' using errcode = '22023';
  end if;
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
      (d.id,p_request_id,p_command,p_payload,clock_timestamp() + interval '60 seconds') returning * into c;
  end if;
  return jsonb_build_object('command_id',c.id,'status',c.status);
end $$;

-- 回执带可选结果：3.25 客户端不传 p_result 仍能回执。result 仅在写入回执时落库。
-- create or replace 对参数签名不同的旧重载无效：基础迁移的 4 参版本不会被替换，
-- 会与 5 参新版并存（同名不同参是合法重载，4 参调用会静默走旧版丢 result），必须显式 drop。
drop function if exists public.ack_command_v2(uuid,text,uuid,text);
create or replace function public.ack_command_v2(p_device_id uuid,p_device_token text,p_command_id uuid,p_status text,p_result jsonb default null) returns jsonb language plpgsql security definer set search_path = pg_catalog as $$
declare d dormouse_private.devices := dormouse_private.check_device(p_device_id,p_device_token);
        c dormouse_private.commands;
begin
  if p_status is null or p_status not in ('succeeded','failed','unknown','expired') then raise exception 'invalid receipt' using errcode = '22023'; end if;
  if p_result is not null and (jsonb_typeof(p_result) is distinct from 'object' or octet_length(p_result::text) > 4096) then
    raise exception 'invalid result' using errcode = '22023';
  end if;
  perform dormouse_private.expire_commands(d.id);
  select * into c from dormouse_private.commands where id = p_command_id and device_id = d.id;
  if not found then raise exception 'command unavailable' using errcode = '42501'; end if;
  if c.status in ('delivered','unknown') then
    update dormouse_private.commands set status = p_status, result = coalesce(p_result, result) where id = c.id returning * into c;
  elsif c.status = 'queued' then
    raise exception 'receipt conflict' using errcode = '22023';
  end if;
  return jsonb_build_object('command_id',c.id,'status',c.status,'result',c.result);
end $$;

-- 历史记录带出结果。
create or replace function public.list_commands_v2(p_device_id uuid) returns jsonb language plpgsql security definer set search_path = pg_catalog set timezone = 'UTC' as $$
declare d dormouse_private.devices := dormouse_private.owned_device(p_device_id);
begin
  perform dormouse_private.expire_commands(d.id);
  return (select coalesce(jsonb_agg(to_jsonb(history) order by created_at desc,command_id),'[]') from
    (select id as command_id,request_id,command,payload,status,result,created_at,expires_at from dormouse_private.commands where device_id = d.id order by created_at desc,id limit 100) history);
end $$;

revoke all on function public.send_command_v2(uuid,uuid,text,jsonb), public.ack_command_v2(uuid,text,uuid,text,jsonb), public.list_commands_v2(uuid) from public,anon,authenticated;
grant execute on function public.send_command_v2(uuid,uuid,text,jsonb), public.list_commands_v2(uuid) to authenticated;
grant execute on function public.ack_command_v2(uuid,text,uuid,text,jsonb) to anon;
commit;
