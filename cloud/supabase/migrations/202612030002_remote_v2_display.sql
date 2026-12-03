-- 3.27.0 显示族迁移：check_caps 放宽到显示五条，send_command_v2 接受显示负载。只追加。
-- czblog 侧复制本文件为晚于 202612020002 且晚于 3.26 追加迁移的迁移，并写上上游提交号。
-- 上游提交: <待填>
begin;

create or replace function dormouse_private.check_caps(caps text[]) returns text[] language plpgsql immutable set search_path = pg_catalog as $$
declare
  allowed text[] := array['volume_set','volume_step','volume_mute','monitor_off','monitor_on','set_brightness','get_brightness','diagnose_power'];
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

create or replace function public.send_command_v2(p_device_id uuid, p_request_id uuid, p_command text, p_payload jsonb) returns jsonb language plpgsql security definer set search_path = pg_catalog as $$
declare d dormouse_private.devices := dormouse_private.owned_device(p_device_id);
        c dormouse_private.commands;
        level numeric;
        delta numeric;
        monitor_index numeric;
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
  elsif p_command in ('monitor_off','monitor_on','get_brightness','diagnose_power') then
    if p_payload <> '{}'::jsonb then raise exception 'invalid payload' using errcode = '22023'; end if;
  elsif p_command = 'set_brightness' then
    if p_payload - 'level' - 'monitorIndex' <> '{}'::jsonb or jsonb_typeof(p_payload->'level') is distinct from 'number' then
      raise exception 'invalid payload' using errcode = '22023';
    end if;
    level := (p_payload->>'level')::numeric;
    if level <> trunc(level) or level not between 0 and 100 then raise exception 'invalid level' using errcode = '22023'; end if;
    if p_payload ? 'monitorIndex' then
      if jsonb_typeof(p_payload->'monitorIndex') is distinct from 'number' then
        raise exception 'invalid monitorIndex' using errcode = '22023';
      end if;
      monitor_index := (p_payload->>'monitorIndex')::numeric;
      if monitor_index <> trunc(monitor_index) or monitor_index not between -1 and 31 then
        raise exception 'invalid monitorIndex' using errcode = '22023';
      end if;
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

revoke all on function public.send_command_v2(uuid,uuid,text,jsonb) from public,anon,authenticated;
grant execute on function public.send_command_v2(uuid,uuid,text,jsonb) to authenticated;
commit;
