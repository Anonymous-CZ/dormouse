begin;
create extension if not exists pgtap with schema extensions;
set local search_path = public, extensions, pg_catalog;
-- 断言条数必须与下面这句一致：每条以 select ok/is/throws_ok/matches 开头的语句算一条。
-- 增删断言后请重新数一遍（本仓库踩过多次 plan 与实际不符：67 vs 63、77 vs 72、83 vs 74），
-- 表现为 "You planned N tests but ran M"，全部通过也会判 FAIL。
-- 注意最后那种「plan 对但跑不到」还可能是一条断言里的 SQL 直接报 ERROR 把事务打停，
-- 后面的断言根本没执行 —— 数条数前先确认没有 ERROR（3.32.0 的危险族白名单 bug 即如此）。
select plan(82);

-- Fixed users and transaction-local settings keep the fixture independent of existing data.
insert into auth.users(id) values ('4a000000-0000-4000-8000-000000000001'), ('4a000000-0000-4000-8000-000000000002');
select ok(not has_schema_privilege('anon','dormouse_private','usage'), 'device cannot directly access private schema');
select ok(not has_table_privilege('authenticated','dormouse_private.commands','select'), 'owner cannot directly select queue');
select ok(not has_function_privilege('anon','public.create_pairing_v2(text)','execute'), 'anonymous users cannot create pairings');
select ok(not has_function_privilege('anon','public.send_command_v2(uuid,uuid,text,jsonb)','execute'), 'devices cannot enqueue');
select ok(has_function_privilege('anon','public.claim_pairing_v2(text,text[])','execute'), 'devices can claim');
select ok((select bool_and(relrowsecurity) from pg_class where relnamespace = 'dormouse_private'::regnamespace and relkind = 'r'), 'RLS enabled on private tables');

set local role authenticated;
set local request.jwt.claim.sub = '4a000000-0000-4000-8000-000000000001';
select throws_ok($$select public.create_pairing_v2('  ')$$,'22023','invalid label','blank label rejected');
do $$begin perform set_config('test.pair',public.create_pairing_v2('Test PC')->>'pairing_token',true); end$$;
select matches(current_setting('test.pair'), '^[0-9a-f]{64}$','one-time code has expected format');
set local role anon;
do $$declare c jsonb := public.claim_pairing_v2(current_setting('test.pair')); begin
  perform set_config('test.device',c->>'device_id',true);
  perform set_config('test.token',c->>'device_token',true);
end$$;
select throws_ok($$select public.claim_pairing_v2(current_setting('test.pair'))$$,'42501','pairing unavailable','code cannot be reused');
select throws_ok($$select public.poll_command_v2(current_setting('test.device')::uuid,'bad token')$$,'42501','device unavailable','wrong device credential denied');
select throws_ok($$select public.poll_command_v2(current_setting('test.device')::uuid,current_setting('test.token'),array['arbitrary'])$$,'22023','invalid capabilities','unsupported capability denied');
set local role authenticated;
select is(public.list_devices_v2()->0->'capabilities','[]'::jsonb,'capabilities default to empty');
select ok(not ((public.list_devices_v2()->0) ?| array['token_hash','device_token','owner_id']), 'device secrets excluded');
set local test.request = '4b000000-0000-4000-8000-000000000001';
select throws_ok($$select public.send_command_v2(current_setting('test.device')::uuid,current_setting('test.request')::uuid,'volume_set','{"level":10}')$$,'42501','capability unavailable','explicit consent required');
set local role anon;
select is(public.poll_command_v2(current_setting('test.device')::uuid,current_setting('test.token'),array['volume_set']),null::jsonb,'empty queue after enabling volume');
set local role authenticated;
select throws_ok($$select public.send_command_v2(current_setting('test.device')::uuid,current_setting('test.request')::uuid,'shutdown','{}')$$,'22023','invalid command','command whitelist enforced');
select throws_ok($$select public.send_command_v2(current_setting('test.device')::uuid,current_setting('test.request')::uuid,'volume_set','{"level":10,"extra":1}')$$,'22023','invalid payload','extra fields rejected');
select throws_ok($$select public.send_command_v2(current_setting('test.device')::uuid,current_setting('test.request')::uuid,'volume_set','{"level":"10"}')$$,'22023','invalid payload','number cannot be string');
select throws_ok($$select public.send_command_v2(current_setting('test.device')::uuid,current_setting('test.request')::uuid,'volume_set','{"level":0.5}')$$,'22023','invalid level','fraction rejected');
select throws_ok($$select public.send_command_v2(current_setting('test.device')::uuid,current_setting('test.request')::uuid,'volume_set','{"level":101}')$$,'22023','invalid level','out-of-range level rejected');
do $$declare c jsonb := public.send_command_v2(current_setting('test.device')::uuid,current_setting('test.request')::uuid,'volume_set','{"level":0}'); begin
  perform set_config('test.cmd',c->>'command_id',true);
end$$;
select is(public.send_command_v2(current_setting('test.device')::uuid,current_setting('test.request')::uuid,'volume_set','{"level":0}')->>'command_id',current_setting('test.cmd'),'retry returns same command ID');
select throws_ok($$select public.send_command_v2(current_setting('test.device')::uuid,current_setting('test.request')::uuid,'volume_set','{"level":1}')$$,'22023','request id conflict','request ID cannot be reused with other arguments');
select is(jsonb_array_length(public.list_commands_v2(current_setting('test.device')::uuid)),1,'retry does not duplicate history');
set local request.jwt.claim.sub = '4a000000-0000-4000-8000-000000000002';
select is(public.list_devices_v2(),'[]'::jsonb,'other user cannot list device');
select throws_ok($$select public.list_commands_v2(current_setting('test.device')::uuid)$$,'42501','device unavailable','history isolated between owners');
select throws_ok($$select public.send_command_v2(current_setting('test.device')::uuid,gen_random_uuid(),'volume_set','{"level":1}')$$,'42501','device unavailable','other owner cannot enqueue');
select throws_ok($$select public.revoke_device_v2(current_setting('test.device')::uuid)$$,'42501','device unavailable','other owner cannot revoke');
set local role anon;
select throws_ok($$select public.ack_command_v2(current_setting('test.device')::uuid,current_setting('test.token'),current_setting('test.cmd')::uuid,'succeeded')$$,'22023','receipt conflict','queued command must be delivered first');
select is(public.poll_command_v2(current_setting('test.device')::uuid,current_setting('test.token'))->'payload','{"level":0}'::jsonb,'device receives absolute level');
select is(public.poll_command_v2(current_setting('test.device')::uuid,current_setting('test.token')),null::jsonb,'active lease excludes second poll');
reset role;
update dormouse_private.commands set lease_until = clock_timestamp() - interval '1 second' where id = current_setting('test.cmd')::uuid;
set local role anon;
select is(public.poll_command_v2(current_setting('test.device')::uuid,current_setting('test.token'))->>'command_id',current_setting('test.cmd'),'lost poll response is redelivered after lease');
reset role;
update dormouse_private.commands set expires_at = clock_timestamp() - interval '1 second' where id = current_setting('test.cmd')::uuid;
select dormouse_private.expire_commands(current_setting('test.device')::uuid);
select is((select status from dormouse_private.commands where id=current_setting('test.cmd')::uuid),'unknown','delivery without receipt has unknown outcome');
-- 回执结果落库并在历史里回读；3.25 不传结果仍兼容。持久化经 list_commands_v2
-- （security definer）回读，不直接查私有表 —— anon 角色对 dormouse_private 无权限。
set local role anon;
select is(public.ack_command_v2(current_setting('test.device')::uuid,current_setting('test.token'),current_setting('test.cmd')::uuid,'succeeded','{"reason":"applied"}')->>'result','{"reason":"applied"}'::jsonb::text,'result stored on receipt');
set local role anon;
select is(public.ack_command_v2(current_setting('test.device')::uuid,current_setting('test.token'),current_setting('test.cmd')::uuid,'succeeded')->>'status','succeeded','successful receipt recorded');
select is(public.ack_command_v2(current_setting('test.device')::uuid,current_setting('test.token'),current_setting('test.cmd')::uuid,'succeeded')->>'status','succeeded','duplicate receipt is idempotent');
select is(public.ack_command_v2(current_setting('test.device')::uuid,current_setting('test.token'),current_setting('test.cmd')::uuid,'failed'),jsonb_build_object('command_id',current_setting('test.cmd'),'status','succeeded','result','{"reason":"applied"}'::jsonb),'conflicting receipt returns recorded terminal result');
select is(public.poll_command_v2(current_setting('test.device')::uuid,current_setting('test.token')),null::jsonb,'acknowledged command leaves queue');
set local request.jwt.claim.sub = '4a000000-0000-4000-8000-000000000001';
set local role authenticated;
-- 历史回读 result（放在 sub 恢复之后：前面隔离测试把 sub 切到 0002，期间不能查属主 RPC）。
select is((select item->>'result' from jsonb_array_elements(public.list_commands_v2(current_setting('test.device')::uuid)) item where item->>'command_id'=current_setting('test.cmd')),'{"reason":"applied"}'::jsonb::text,'history returns result');
do $$begin perform set_config('test.stale',public.send_command_v2(current_setting('test.device')::uuid,gen_random_uuid(),'volume_set','{"level":100}')->>'command_id',true); end$$;
reset role;
update dormouse_private.commands set expires_at = clock_timestamp() - interval '1 second' where id = current_setting('test.stale')::uuid;
set local role anon;
select is(public.poll_command_v2(current_setting('test.device')::uuid,current_setting('test.token')),null::jsonb,'expired command is skipped');
select is(public.ack_command_v2(current_setting('test.device')::uuid,current_setting('test.token'),current_setting('test.stale')::uuid,'succeeded')->>'status','expired','late ack preserves expiry');
set local role authenticated;
do $$begin perform public.send_command_v2(current_setting('test.device')::uuid,gen_random_uuid(),'volume_set','{"level":45}'); end$$;
set local role anon;
select is(public.poll_command_v2(current_setting('test.device')::uuid,current_setting('test.token'),'{}'),null::jsonb,'withdrawing capability suppresses pending delivery');
set local role authenticated;
select is(public.list_commands_v2(current_setting('test.device')::uuid)->0->>'status','cancelled','consent withdrawal cancels outstanding command');
set local role anon;
do $$begin perform public.poll_command_v2(current_setting('test.device')::uuid,current_setting('test.token'),array['volume_set']); end$$;
set local role authenticated;
do $$begin perform public.send_command_v2(current_setting('test.device')::uuid,gen_random_uuid(),'volume_set','{"level":54}'); end$$;
set local role anon;
do $$begin perform set_config('test.receipt',public.poll_command_v2(current_setting('test.device')::uuid,current_setting('test.token'))->>'command_id',true); end$$;
select is(public.ack_command_v2(current_setting('test.device')::uuid,current_setting('test.token'),current_setting('test.receipt')::uuid,'unknown')->>'status','unknown','device reports unknown without claiming failure');
select is(public.ack_command_v2(current_setting('test.device')::uuid,current_setting('test.token'),current_setting('test.receipt')::uuid,'expired')->>'status','expired','device confirms the deadline passed before execution');
set local role authenticated;
do $$begin perform public.send_command_v2(current_setting('test.device')::uuid,gen_random_uuid(),'volume_set','{"level":55}'); end$$;
set local role anon;
do $$begin perform set_config('test.delivered', public.poll_command_v2(current_setting('test.device')::uuid,current_setting('test.token'))->>'command_id', true); end$$;
set local role authenticated;
reset role;
insert into dormouse_private.commands(device_id,request_id,command,payload,status,expires_at)
select current_setting('test.device')::uuid,gen_random_uuid(),'volume_set','{"level":5}','succeeded',clock_timestamp() from generate_series(1,30);
set local role authenticated;
select throws_ok($$select public.send_command_v2(current_setting('test.device')::uuid,gen_random_uuid(),'volume_set','{"level":5}')$$,'54000','device command limit reached','recent completed commands count toward minute limit');
reset role;
update dormouse_private.commands set created_at = clock_timestamp() - interval '2 minutes' where device_id = current_setting('test.device')::uuid and status = 'succeeded' and payload = '{"level":5}'::jsonb;
set local role authenticated;
do $$begin for i in 1..9 loop perform public.send_command_v2(current_setting('test.device')::uuid,gen_random_uuid(),'volume_set','{"level":25}'); end loop; end$$;
select throws_ok($$select public.send_command_v2(current_setting('test.device')::uuid,gen_random_uuid(),'volume_set','{"level":5}')$$,'54000','device command limit reached','eleventh outstanding command rejected');
-- 音量与显示族（3.26 / 3.27）：放在限额断言之后、撤销之前。校验类断言不入队；
-- 成功入队前要先清掉填充用的 queued（见下面 update），否则在途仍满 10。
-- 能力先经 poll 放宽（poll 会顺带取回一条在途命令，返回值不看）。
set local role anon;
do $$begin perform public.poll_command_v2(current_setting('test.device')::uuid,current_setting('test.token'),array['volume_set','volume_step','volume_mute','monitor_off','monitor_on','set_brightness','get_brightness','diagnose_power']); end$$;
reset role;
select throws_ok($$select public.send_command_v2(current_setting('test.device')::uuid,gen_random_uuid(),'volume_step','{"delta":5,"extra":1}')$$,'22023','invalid payload','step rejects extra fields');
select throws_ok($$select public.send_command_v2(current_setting('test.device')::uuid,gen_random_uuid(),'volume_step','{"delta":101}')$$,'22023','invalid delta','step out of range rejected');
select throws_ok($$select public.send_command_v2(current_setting('test.device')::uuid,gen_random_uuid(),'volume_step','{"delta":0.5}')$$,'22023','invalid delta','fraction delta rejected');
select throws_ok($$select public.send_command_v2(current_setting('test.device')::uuid,gen_random_uuid(),'volume_mute','{"mute":"true"}')$$,'22023','invalid mute','mute must be boolean');
-- 上面的限额夹具留下 1 条 delivered + 9 条 queued，在途已满 10。校验失败在入队前就返回，
-- 但成功入队仍计入同一上限（CI：remote_v2.test.sql:122 device command limit reached，计划 67 实际 50）。
-- 只取消填充用的 queued；保留 delivered，撤销后「已下发变 unknown、新入队变 cancelled」仍成立。
update dormouse_private.commands set status = 'cancelled'
 where device_id = current_setting('test.device')::uuid and status = 'queued' and command = 'volume_set' and payload = '{"level":25}'::jsonb;
select is(public.send_command_v2(current_setting('test.device')::uuid,gen_random_uuid(),'volume_mute','{}')->>'status','queued','mute without field enqueues');
select throws_ok($$select public.send_command_v2(current_setting('test.device')::uuid,gen_random_uuid(),'monitor_off','{"x":1}')$$,'22023','invalid payload','monitor_off rejects extra fields');
select throws_ok($$select public.send_command_v2(current_setting('test.device')::uuid,gen_random_uuid(),'set_brightness','{"level":101}')$$,'22023','invalid level','brightness out of range');
select throws_ok($$select public.send_command_v2(current_setting('test.device')::uuid,gen_random_uuid(),'set_brightness','{"level":40,"monitorIndex":32}')$$,'22023','invalid monitorIndex','monitorIndex out of range');
select throws_ok($$select public.send_command_v2(current_setting('test.device')::uuid,gen_random_uuid(),'set_brightness','{"level":"40"}')$$,'22023','invalid payload','brightness level cannot be string');
-- ->> 比函数调用的逗号更紧。不给整次调用加括号时，它会绑到未知类型的字面量上，
-- json/jsonb 两个 ->> 重载都匹配，报 operator is not unique（CI 停在本行，计划 67 实际 55）。
select is((public.send_command_v2(current_setting('test.device')::uuid,gen_random_uuid(),'set_brightness','{"level":40,"monitorIndex":-1}'))->>'status','queued','brightness with monitorIndex -1 enqueues');
-- 电源族（3.28）：能力再放宽到电源七条。校验类断言不入队；成功入队前先清 queued。
set local role anon;
do $$begin perform public.poll_command_v2(current_setting('test.device')::uuid,current_setting('test.token'),array['volume_set','volume_step','volume_mute','monitor_off','monitor_on','set_brightness','get_brightness','diagnose_power','hibernate','sleep','wake','schedule_create','schedule_cancel','status_refresh','set_wake_keep_awake']); end$$;
reset role;
update dormouse_private.commands set status = 'cancelled'
 where device_id = current_setting('test.device')::uuid and status = 'queued' and command = 'volume_set' and payload = '{"level":25}'::jsonb;
select throws_ok($$select public.send_command_v2(current_setting('test.device')::uuid,gen_random_uuid(),'hibernate','{"x":1}')$$,'22023','invalid payload','hibernate rejects extra fields');
select throws_ok($$select public.send_command_v2(current_setting('test.device')::uuid,gen_random_uuid(),'schedule_cancel','{}')$$,'22023','missing id','schedule_cancel missing id');
select throws_ok($$select public.send_command_v2(current_setting('test.device')::uuid,gen_random_uuid(),'set_wake_keep_awake','{"minutes":721}')$$,'22023','invalid minutes','keep awake out of range');
select is((public.send_command_v2(current_setting('test.device')::uuid,gen_random_uuid(),'hibernate','{}'))->>'status','queued','hibernate enqueues');
-- 软件族（3.31）：能力再放宽到全量 24 条。校验类断言不入队；成功入队前先清 queued。
set local role anon;
do $$begin perform public.poll_command_v2(current_setting('test.device')::uuid,current_setting('test.token'),array['volume_set','volume_step','volume_mute','monitor_off','monitor_on','set_brightness','get_brightness','diagnose_power','hibernate','sleep','wake','schedule_create','schedule_cancel','status_refresh','set_wake_keep_awake','program_start','program_stop','program_schedule_upsert','program_schedule_delete','program_config_upsert','program_config_delete','set_thermal_guard','kill_process','set_input_lock']); end$$;
reset role;
update dormouse_private.commands set status = 'cancelled'
 where device_id = current_setting('test.device')::uuid and status = 'queued' and command = 'volume_set' and payload = '{"level":25}'::jsonb;
select throws_ok($$select public.send_command_v2(current_setting('test.device')::uuid,gen_random_uuid(),'program_start','{}')$$,'22023','missing program_id','program_start missing program_id');
select throws_ok($$select public.send_command_v2(current_setting('test.device')::uuid,gen_random_uuid(),'program_schedule_upsert','{"program_id":"p1"}')$$,'22023','missing trigger','program_schedule_upsert missing trigger');
select throws_ok($$select public.send_command_v2(current_setting('test.device')::uuid,gen_random_uuid(),'program_schedule_upsert','{"program_id":"p1","trigger":"hourly"}')$$,'22023','invalid trigger','program_schedule_upsert invalid trigger');
select throws_ok($$select public.send_command_v2(current_setting('test.device')::uuid,gen_random_uuid(),'program_config_upsert','{"program_id":"p1"}')$$,'22023','missing config_revision','program_config_upsert missing config_revision');
-- 软件族的负载白名单只有 ID + 触发/版本号：多带 label、时间或配置字段必须整条拒绝，
-- 否则网页会以为「计划/配置已下发」，实际命令在入队前就被判 invalid payload。
select throws_ok($$select public.send_command_v2(current_setting('test.device')::uuid,gen_random_uuid(),'program_schedule_upsert','{"program_id":"p1","trigger":"daily","label":"x"}')$$,'22023','invalid payload','program_schedule_upsert rejects extra fields');
select throws_ok($$select public.send_command_v2(current_setting('test.device')::uuid,gen_random_uuid(),'program_config_upsert','{"program_id":"p1","config_revision":1,"name":"x"}')$$,'22023','invalid payload','program_config_upsert rejects config fields');
select is((public.send_command_v2(current_setting('test.device')::uuid,gen_random_uuid(),'program_start','{"program_id":"notepad"}'))->>'status','queued','program_start enqueues');
-- 危险操作族（3.31.2）：check_caps 已在 3.31 放行全量，本段只验负载校验。
select throws_ok($$select public.send_command_v2(current_setting('test.device')::uuid,gen_random_uuid(),'set_thermal_guard','{}')$$,'22023','missing enabled','set_thermal_guard missing enabled');
select throws_ok($$select public.send_command_v2(current_setting('test.device')::uuid,gen_random_uuid(),'set_thermal_guard','{"enabled":"true"}')$$,'22023','invalid enabled','set_thermal_guard enabled must be boolean');
select throws_ok($$select public.send_command_v2(current_setting('test.device')::uuid,gen_random_uuid(),'set_thermal_guard','{"enabled":true,"action":"reboot"}')$$,'22023','invalid action','set_thermal_guard invalid action');
select throws_ok($$select public.send_command_v2(current_setting('test.device')::uuid,gen_random_uuid(),'kill_process','{"pid":1234}')$$,'22023','missing expected_name','kill_process missing expected_name');
select throws_ok($$select public.send_command_v2(current_setting('test.device')::uuid,gen_random_uuid(),'kill_process','{"pid":-1,"expected_name":"x.exe"}')$$,'22023','invalid pid','kill_process negative pid');
select throws_ok($$select public.send_command_v2(current_setting('test.device')::uuid,gen_random_uuid(),'set_input_lock','{"mouse":true}')$$,'22023','missing keyboard','set_input_lock missing keyboard');
select throws_ok($$select public.send_command_v2(current_setting('test.device')::uuid,gen_random_uuid(),'set_input_lock','{"mouse":true,"keyboard":false,"minutes":200}')$$,'22023','invalid minutes','set_input_lock minutes out of range');
select is((public.send_command_v2(current_setting('test.device')::uuid,gen_random_uuid(),'set_thermal_guard','{"enabled":true,"cpu_max_c":85}'))->>'status','queued','set_thermal_guard enqueues');
select ok(public.revoke_device_v2(current_setting('test.device')::uuid),'owner revokes device');
select is((select item->>'status' from jsonb_array_elements(public.list_commands_v2(current_setting('test.device')::uuid)) item where item->>'command_id'=current_setting('test.delivered')),'unknown','revoking after delivery preserves uncertainty');
select ok(public.revoke_device_v2(current_setting('test.device')::uuid),'repeated revocation succeeds');
select is(public.list_commands_v2(current_setting('test.device')::uuid)->0->>'status','cancelled','revocation cancels queued command');
set local role anon;
select throws_ok($$select public.poll_command_v2(current_setting('test.device')::uuid,current_setting('test.token'))$$,'42501','device unavailable','revoked token cannot poll');
select throws_ok($$select public.ack_command_v2(current_setting('test.device')::uuid,current_setting('test.token'),current_setting('test.cmd')::uuid,'succeeded')$$,'42501','device unavailable','revoked token cannot acknowledge');
set local role authenticated;
do $$begin perform set_config('test.pair',public.create_pairing_v2('Expired PC')->>'pairing_token',true); end$$;
reset role;
update dormouse_private.pairings set expires_at = clock_timestamp() - interval '1 second' where token_hash = dormouse_private.token_hash(current_setting('test.pair'));
set local role anon;
select throws_ok($$select public.claim_pairing_v2(current_setting('test.pair'),array['volume_set'])$$,'42501','pairing unavailable','expired pairing cannot be claimed');
reset role;
select * from finish();
rollback;
