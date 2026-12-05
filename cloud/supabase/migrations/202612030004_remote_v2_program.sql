-- 3.31.0 软件族迁移：check_caps 放宽到软件六条，send_command_v2 接受软件负载。只追加。
-- czblog 侧复制本文件为晚于 202612030003 的迁移，并写上上游提交号。
-- 上游提交: <待填>
begin;

create or replace function dormouse_private.check_caps(caps text[]) returns text[] language plpgsql immutable set search_path = pg_catalog as $$
declare
  allowed text[] := array[
    'volume_set','volume_step','volume_mute',
    'monitor_off','monitor_on','set_brightness','get_brightness','diagnose_power',
    'hibernate','sleep','wake','schedule_create','schedule_cancel','status_refresh',
    'set_wake_keep_awake',
    'program_start','program_stop','program_schedule_upsert','program_schedule_delete',
    'program_config_upsert','program_config_delete',
    'set_thermal_guard','kill_process','set_input_lock'];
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
        minutes numeric;
        str_val text;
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
  elsif p_command in ('monitor_off','monitor_on','get_brightness','diagnose_power',
                     'hibernate','sleep','status_refresh') then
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
  elsif p_command = 'wake' or p_command = 'schedule_create' then
    null;  -- 客户端解析 at / countdownSec / action / label，数据库只校验是对象
  elsif p_command = 'schedule_cancel' then
    if p_payload - 'id' <> '{}'::jsonb then raise exception 'invalid payload' using errcode = '22023'; end if;
    if not (p_payload ? 'id') then raise exception 'missing id' using errcode = '22023'; end if;
    if jsonb_typeof(p_payload->'id') is distinct from 'string' then raise exception 'invalid id' using errcode = '22023'; end if;
  elsif p_command = 'set_wake_keep_awake' then
    if p_payload - 'minutes' <> '{}'::jsonb or jsonb_typeof(p_payload->'minutes') is distinct from 'number' then
      raise exception 'invalid payload' using errcode = '22023';
    end if;
    minutes := (p_payload->>'minutes')::numeric;
    if minutes <> trunc(minutes) or minutes not between 0 and 720 then raise exception 'invalid minutes' using errcode = '22023'; end if;
  elsif p_command = 'program_start' or p_command = 'program_stop' then
    if p_payload - 'program_id' <> '{}'::jsonb then raise exception 'invalid payload' using errcode = '22023'; end if;
    if not (p_payload ? 'program_id') then raise exception 'missing program_id' using errcode = '22023'; end if;
    if jsonb_typeof(p_payload->'program_id') is distinct from 'string' then raise exception 'invalid program_id' using errcode = '22023'; end if;
    if length(btrim(p_payload->>'program_id')) = 0 then raise exception 'empty program_id' using errcode = '22023'; end if;
  elsif p_command = 'program_schedule_upsert' then
    if p_payload - 'program_id' - 'trigger' <> '{}'::jsonb then raise exception 'invalid payload' using errcode = '22023'; end if;
    if not (p_payload ? 'program_id') then raise exception 'missing program_id' using errcode = '22023'; end if;
    if jsonb_typeof(p_payload->'program_id') is distinct from 'string' then raise exception 'invalid program_id' using errcode = '22023'; end if;
    if not (p_payload ? 'trigger') then raise exception 'missing trigger' using errcode = '22023'; end if;
    str_val := p_payload->>'trigger';
    if str_val not in ('once','daily','weekly') then raise exception 'invalid trigger' using errcode = '22023'; end if;
  elsif p_command = 'program_schedule_delete' then
    if p_payload - 'schedule_id' <> '{}'::jsonb then raise exception 'invalid payload' using errcode = '22023'; end if;
    if not (p_payload ? 'schedule_id') then raise exception 'missing schedule_id' using errcode = '22023'; end if;
    if jsonb_typeof(p_payload->'schedule_id') is distinct from 'string' then raise exception 'invalid schedule_id' using errcode = '22023'; end if;
  elsif p_command = 'program_config_upsert' or p_command = 'program_config_delete' then
    if p_payload - 'program_id' - 'config_revision' <> '{}'::jsonb then raise exception 'invalid payload' using errcode = '22023'; end if;
    if not (p_payload ? 'program_id') then raise exception 'missing program_id' using errcode = '22023'; end if;
    if jsonb_typeof(p_payload->'program_id') is distinct from 'string' then raise exception 'invalid program_id' using errcode = '22023'; end if;
    if not (p_payload ? 'config_revision') then raise exception 'missing config_revision' using errcode = '22023'; end if;
    if jsonb_typeof(p_payload->'config_revision') is distinct from 'number' then raise exception 'invalid config_revision' using errcode = '22023'; end if;
    if (p_payload->>'config_revision')::numeric <> trunc((p_payload->>'config_revision')::numeric) then
      raise exception 'invalid config_revision' using errcode = '22023';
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
