-- 3.31.2 站点迁移：发版登记不得把旧客户端的升级通道清空。
--
-- 背景：3.28.0 及更早的客户端仍走 get_latest_release('cpp')，该函数只返回
-- download_url 非空、https、且不以 .zip 结尾的最新记录。3.29 起客户端改为直连
-- GitHub Releases，登记流程只写 asset_url（离线 zip），p_download_url 留空 ——
-- 而 admin_upsert_dormouse_release 会把 download_url 无条件覆盖成 null，于是旧
-- 客户端永远只看到「已是最新版本」，升级通道整条断掉（且每次登记都会把手工补的
-- 直链再清一次）。
--
-- 本迁移做两件事：
--   1) p_download_url 等字段未提供时**保留原值**，不再清空；
--   2) 若最终仍没有 download_url，则从同一 release 的资产地址派生裸 EXE 直链
--      （文件名固定 dormouse-paired.exe），让旧客户端能破冰升到新版本。
--
-- czblog 侧复制本文件为晚于 202612030005 的迁移，并写上上游提交号。
-- 上游提交: <待填>
begin;

create or replace function public.admin_upsert_dormouse_release(
  p_channel text,
  p_version text,
  p_download_url text,
  p_file_size bigint,
  p_changelog text,
  p_deactivate_previous boolean default true,
  p_asset_url text default null,
  p_asset_sha256 text default null,
  p_asset_size bigint default null)
returns public.dormouse_releases
language plpgsql
security definer
set search_path to 'public', 'auth', 'pg_catalog'
as $$
declare
  v_row public.dormouse_releases;
  v_version text := btrim(coalesce(p_version, ''));
  v_download_url text := nullif(btrim(coalesce(p_download_url, '')), '');
  v_asset_url text := nullif(btrim(coalesce(p_asset_url, '')), '');
  v_sha256 text := nullif(lower(btrim(coalesce(p_asset_sha256, ''))), '');
  v_target_id bigint;
begin
  perform public.admin_assert_dormouse_releases_admin();

  if p_channel is distinct from 'cpp' then
    raise exception 'rust 版本线已下线，只支持发布 cpp';
  end if;
  if v_version = '' then raise exception 'invalid version'; end if;

  if v_download_url is null and v_asset_url is null then
    raise exception 'download_url 与 asset_url 至少填写一个';
  end if;

  if v_download_url is not null then
    if v_download_url not ilike 'https://%' then
      raise exception 'download_url 必须是 https 直链';
    end if;
    if lower(v_download_url) like '%.zip' then
      raise exception 'download_url 不能是压缩包：旧客户端会把它当成 exe 覆盖自身';
    end if;
  end if;

  if v_asset_url is not null and v_asset_url not ilike 'https://%' then
    raise exception 'asset_url 必须是 https 地址';
  end if;

  if v_sha256 is not null and v_sha256 !~ '^[0-9a-f]{64}$' then
    raise exception 'asset_sha256 必须是 64 位十六进制';
  end if;

  if p_deactivate_previous then
    update public.dormouse_releases
      set is_active = false
      where channel = p_channel and is_active = true and version <> v_version;
  end if;

  insert into public.dormouse_releases (
    channel, version, changelog, download_url, file_size,
    asset_url, asset_sha256, asset_size, published_at, is_active
  )
  values (
    p_channel, v_version, p_changelog, v_download_url, p_file_size,
    v_asset_url, v_sha256, p_asset_size, now(), true
  )
  on conflict do nothing;

  select r.id into v_target_id
  from public.dormouse_releases as r
  where r.channel = p_channel and r.version = v_version
  order by r.is_active desc, r.id desc
  limit 1;

  -- 未提供的字段一律保留原值：登记流程只带 zip 资产时，不能把旧客户端要用的
  -- download_url / file_size 清掉。
  update public.dormouse_releases
    set changelog = p_changelog,
        download_url = coalesce(v_download_url, download_url),
        file_size = case when v_download_url is null then file_size else p_file_size end,
        asset_url = coalesce(v_asset_url, asset_url),
        asset_sha256 = coalesce(v_sha256, asset_sha256),
        asset_size = coalesce(p_asset_size, asset_size),
        published_at = now(),
        is_active = true
    where id = v_target_id
    returning * into v_row;

  -- 旧客户端只能看到 download_url 非空且不是 zip 的记录：登记只给了 zip 资产时，
  -- 从同一条 release 的资产地址派生裸 EXE 直链（资产名固定，见 release.yml）。
  if v_row.download_url is null
     and v_row.asset_url ~ '/releases/download/'
     and lower(v_row.asset_url) not like '%.exe' then
    update public.dormouse_releases
      set download_url = regexp_replace(v_row.asset_url, '/[^/]+$', '/dormouse-paired.exe')
      where id = v_row.id and download_url is null
      returning * into v_row;
  end if;

  return v_row;
end;
$$;

commit;
