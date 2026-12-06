import { createClient } from '@supabase/supabase-js'
const url = import.meta.env.VITE_SUPABASE_URL
const key = import.meta.env.VITE_SUPABASE_KEY
export const client = url && key ? createClient(url, key) : null

export interface Device {
  device_id: string
  label: string
  paired_at: string
  revoked_at: string | null
  capabilities?: string[] | null
}
export type CommandStatus = 'queued' | 'delivered' | 'succeeded' | 'failed' | 'expired' | 'cancelled' | 'unknown'
export interface Command {
  command_id: string
  request_id: string
  command: string
  payload: Record<string, unknown>
  status: CommandStatus
  result?: Record<string, unknown> | null
  created_at: string
  expires_at: string
}
export interface Pairing { pairing_token: string; expires_at: string }
export interface Intent { requestId: string; level: number }

async function rpc<T>(name: string, args: Record<string, unknown> = {}): Promise<T> {
  if (!client) throw new Error('尚未配置 Supabase 服务')
  const { data, error } = await client.rpc(name, args)
  if (error) throw new Error(error.message)
  return data as T
}
export const devices = () => rpc<Device[]>('list_devices_v2')
export const history = (id: string) => rpc<Command[]>('list_commands_v2', { p_device_id: id })
export const pair = (label: string) => rpc<Pairing>('create_pairing_v2', { p_label: label })
export const revoke = (id: string) => rpc<boolean>('revoke_device_v2', { p_device_id: id })
export const supportsVolume = (device: Device) => !device.revoked_at && Array.isArray(device.capabilities) && device.capabilities.includes('volume_set')
export function sendVolume(id: string, intent: Intent) {
  if (!Number.isInteger(intent.level) || intent.level < 0 || intent.level > 100) throw new Error('音量必须为 0–100 的整数')
  return rpc<Pick<Command, 'command_id' | 'status'>>('send_command_v2', {
    p_device_id: id, p_request_id: intent.requestId, p_command: 'volume_set', p_payload: { level: intent.level },
  })
}
export function sendVolumeStep(id: string, requestId: string, delta: number) {
  if (!Number.isInteger(delta) || delta < -100 || delta > 100) throw new Error('步进必须为 -100–100 的整数')
  return rpc<Pick<Command, 'command_id' | 'status'>>('send_command_v2', {
    p_device_id: id, p_request_id: requestId, p_command: 'volume_step', p_payload: { delta },
  })
}
export function sendVolumeMute(id: string, requestId: string, mute?: boolean) {
  return rpc<Pick<Command, 'command_id' | 'status'>>('send_command_v2', {
    p_device_id: id, p_request_id: requestId, p_command: 'volume_mute', p_payload: mute === undefined ? {} : { mute },
  })
}
export function sendMonitor(id: string, requestId: string, command: 'monitor_off' | 'monitor_on') {
  return rpc<Pick<Command, 'command_id' | 'status'>>('send_command_v2', {
    p_device_id: id, p_request_id: requestId, p_command: command, p_payload: {},
  })
}
export function sendBrightness(id: string, requestId: string, level: number, monitorIndex?: number) {
  if (!Number.isInteger(level) || level < 0 || level > 100) throw new Error('亮度必须为 0–100 的整数')
  if (monitorIndex !== undefined && (!Number.isInteger(monitorIndex) || monitorIndex < -1 || monitorIndex > 31)) {
    throw new Error('monitorIndex 必须为 -1–31 的整数')
  }
  return rpc<Pick<Command, 'command_id' | 'status'>>('send_command_v2', {
    p_device_id: id, p_request_id: requestId, p_command: 'set_brightness',
    p_payload: monitorIndex === undefined ? { level } : { level, monitorIndex },
  })
}
export function getBrightness(id: string, requestId: string) {
  return rpc<Pick<Command, 'command_id' | 'status'>>('send_command_v2', {
    p_device_id: id, p_request_id: requestId, p_command: 'get_brightness', p_payload: {},
  })
}
export function diagnosePower(id: string, requestId: string) {
  return rpc<Pick<Command, 'command_id' | 'status'>>('send_command_v2', {
    p_device_id: id, p_request_id: requestId, p_command: 'diagnose_power', p_payload: {},
  })
}
export function sendPower(id: string, requestId: string, command: 'hibernate' | 'sleep' | 'status_refresh') {
  return rpc<Pick<Command, 'command_id' | 'status'>>('send_command_v2', {
    p_device_id: id, p_request_id: requestId, p_command: command, p_payload: {},
  })
}
export function sendWake(id: string, requestId: string, payload: Record<string, unknown> = {}) {
  return rpc<Pick<Command, 'command_id' | 'status'>>('send_command_v2', {
    p_device_id: id, p_request_id: requestId, p_command: 'wake', p_payload: payload,
  })
}
export function sendScheduleCreate(id: string, requestId: string, payload: Record<string, unknown>) {
  return rpc<Pick<Command, 'command_id' | 'status'>>('send_command_v2', {
    p_device_id: id, p_request_id: requestId, p_command: 'schedule_create', p_payload: payload,
  })
}
export function sendScheduleCancel(id: string, requestId: string, scheduleId: string) {
  return rpc<Pick<Command, 'command_id' | 'status'>>('send_command_v2', {
    p_device_id: id, p_request_id: requestId, p_command: 'schedule_cancel', p_payload: { id: scheduleId },
  })
}
export function sendWakeKeepAwake(id: string, requestId: string, minutes: number) {
  if (!Number.isInteger(minutes) || minutes < 0 || minutes > 720) throw new Error('保持清醒时长必须为 0–720 的整数')
  return rpc<Pick<Command, 'command_id' | 'status'>>('send_command_v2', {
    p_device_id: id, p_request_id: requestId, p_command: 'set_wake_keep_awake', p_payload: { minutes },
  })
}
export function sendProgramStart(id: string, requestId: string, programId: string) {
  return rpc<Pick<Command, 'command_id' | 'status'>>('send_command_v2', {
    p_device_id: id, p_request_id: requestId, p_command: 'program_start', p_payload: { program_id: programId },
  })
}
export function sendProgramStop(id: string, requestId: string, programId: string) {
  return rpc<Pick<Command, 'command_id' | 'status'>>('send_command_v2', {
    p_device_id: id, p_request_id: requestId, p_command: 'program_stop', p_payload: { program_id: programId },
  })
}
// program_schedule_upsert 只接受 program_id + trigger：数据库迁移的负载白名单如此，
// 时间字段与重复细节由客户端本机计划页维护，网页多带任何一个键都会被整条判 invalid payload。
export function sendProgramScheduleUpsert(
  id: string, requestId: string, programId: string, trigger: 'once' | 'daily' | 'weekly',
) {
  return rpc<Pick<Command, 'command_id' | 'status'>>('send_command_v2', {
    p_device_id: id, p_request_id: requestId, p_command: 'program_schedule_upsert',
    p_payload: { program_id: programId, trigger },
  })
}
export function sendProgramScheduleDelete(id: string, requestId: string, scheduleId: string) {
  return rpc<Pick<Command, 'command_id' | 'status'>>('send_command_v2', {
    p_device_id: id, p_request_id: requestId, p_command: 'program_schedule_delete', p_payload: { schedule_id: scheduleId },
  })
}
export function sendProgramConfigUpsert(id: string, requestId: string, programId: string, configRevision: number) {
  return rpc<Pick<Command, 'command_id' | 'status'>>('send_command_v2', {
    p_device_id: id, p_request_id: requestId, p_command: 'program_config_upsert',
    p_payload: { program_id: programId, config_revision: configRevision },
  })
}
export function sendProgramConfigDelete(id: string, requestId: string, programId: string, configRevision: number) {
  return rpc<Pick<Command, 'command_id' | 'status'>>('send_command_v2', {
    p_device_id: id, p_request_id: requestId, p_command: 'program_config_delete',
    p_payload: { program_id: programId, config_revision: configRevision },
  })
}
export function sendThermalGuard(id: string, requestId: string, enabled: boolean, extra: Record<string, unknown> = {}) {
  return rpc<Pick<Command, 'command_id' | 'status'>>('send_command_v2', {
    p_device_id: id, p_request_id: requestId, p_command: 'set_thermal_guard',
    p_payload: { enabled, ...extra },
  })
}
export function sendKillProcess(id: string, requestId: string, pid: number, expectedName: string) {
  if (!Number.isInteger(pid) || pid < 0) throw new Error('pid 必须为非负整数')
  if (!expectedName) throw new Error('必须提供 expected_name 用于二次校验')
  return rpc<Pick<Command, 'command_id' | 'status'>>('send_command_v2', {
    p_device_id: id, p_request_id: requestId, p_command: 'kill_process',
    p_payload: { pid, expected_name: expectedName },
  })
}
export function sendInputLock(id: string, requestId: string, mouse: boolean, keyboard: boolean, minutes?: number) {
  return rpc<Pick<Command, 'command_id' | 'status'>>('send_command_v2', {
    p_device_id: id, p_request_id: requestId, p_command: 'set_input_lock',
    p_payload: minutes === undefined ? { mouse, keyboard } : { mouse, keyboard, minutes },
  })
}

export function intentKey(user: string, device: string) {
  return `dormouse:${url}:${user}:${device}:volume_set`
}
export function readIntent(key: string): Intent | null {
  const raw = sessionStorage.getItem(key)
  if (!raw) return null
  try {
    const parsed = JSON.parse(raw) as Intent
    if (typeof parsed?.requestId === 'string' && Number.isInteger(parsed.level) && parsed.level >= 0 && parsed.level <= 100) return parsed
  } catch { /* Discard an incomplete local record. */ }
  sessionStorage.removeItem(key)
  return null
}
