<script setup lang="ts">
import { computed, onMounted, onUnmounted, ref, watch } from 'vue'
import type { Session } from '@supabase/supabase-js'
import { client, devices, history, intentKey, pair, readIntent, revoke, sendVolume, supportsVolume } from './devices'
import type { Command, Device, Intent, Pairing } from './devices'

const session = ref<Session | null>(null)
const user = computed(() => session.value?.user.id ?? '')
const email = ref(''), password = ref(''), label = ref('')
const rows = ref<Device[]>([]), commands = ref<Command[]>([])
const selected = ref(''), pairing = ref<Pairing | null>(null)
const active = computed(() => rows.value.find(row => row.device_id === selected.value))
const level = ref(50), pending = ref<Intent | null>(null)
const busy = ref(false), confirming = ref(false), message = ref(''), failure = ref('')
const now = ref(Date.now()), loading = ref(false)
const statuses: Record<Command['status'], string> = {
  queued: '排队中', delivered: '已送达', succeeded: '已成功',
  failed: '失败', expired: '已过期', cancelled: '已取消', unknown: '结果未知，需本机核对',
}
const formatTime = (value: string) => new Date(value).toLocaleString('zh-CN', { hour12: false })
let listVersion = 0, historyVersion = 0, actionVersion = 0
let timer: ReturnType<typeof setInterval>, unsubscribe: (() => void) | undefined
const errorText = (e: unknown) => e instanceof Error ? e.message : '请求失败，请重试'

async function loadDevices() {
  const version = ++listVersion
  loading.value = true
  try {
    const result = await devices()
    if (version !== listVersion) return
    rows.value = result ?? []
    if (!rows.value.some(row => row.device_id === selected.value)) selected.value = rows.value[0]?.device_id ?? ''
  } catch (e) { if (version === listVersion) failure.value = errorText(e) }
  finally { if (version === listVersion) loading.value = false }
}
async function loadHistory() {
  const version = ++historyVersion, id = selected.value
  if (!id) return
  try {
    const result = await history(id)
    if (version === historyVersion && selected.value === id) commands.value = result ?? []
  } catch (e) { if (version === historyVersion) failure.value = errorText(e) }
}
async function act(work: (current: () => boolean) => Promise<void>) {
  if (busy.value) return
  const version = ++actionVersion
  busy.value = true
  message.value = failure.value = ''
  try { await work(() => version === actionVersion) }
  catch (e) { if (version === actionVersion) failure.value = errorText(e) }
  finally { if (version === actionVersion) busy.value = false }
}
function login() {
  void act(async () => {
    if (!client) return
    const { error } = await client.auth.signInWithPassword({ email: email.value.trim(), password: password.value })
    if (error) throw error
    password.value = ''
  })
}
function logout() {
  void act(async () => { const result = await client?.auth.signOut({ scope: 'local' }); if (result?.error) throw result.error })
}
function createPairing() {
  void act(async current => {
    const result = await pair(label.value.trim())
    if (current()) { pairing.value = result; label.value = ''; now.value = Date.now() }
  })
}
function applyVolume() {
  const device = active.value
  if (!device || !supportsVolume(device)) return
  void act(async current => {
    const key = intentKey(user.value, device.device_id)
    const intent = pending.value ?? { requestId: crypto.randomUUID(), level: level.value }
    sessionStorage.setItem(key, JSON.stringify(intent))
    pending.value = intent
    const result = await sendVolume(device.device_id, intent)
    sessionStorage.removeItem(key)
    if (current() && selected.value === device.device_id) {
      pending.value = null
      message.value = `命令已提交 · ${statuses[result.status] ?? result.status}`
      await loadHistory()
    }
  })
}
function revokeSelected() {
  const id = selected.value
  void act(async current => {
    await revoke(id)
    if (current()) { confirming.value = false; message.value = '设备授权已撤销'; await loadDevices(); await loadHistory() }
  })
}
watch(user, id => {
  ++actionVersion; ++historyVersion; ++listVersion
  busy.value = loading.value = confirming.value = false
  rows.value = []; commands.value = []; selected.value = ''; pairing.value = pending.value = null
  label.value = password.value = failure.value = message.value = ''
  if (id) void loadDevices()
})
watch(selected, id => {
  ++historyVersion
  commands.value = []; pending.value = null; level.value = 50; confirming.value = false
  if (!id) return
  try { pending.value = readIntent(intentKey(user.value, id)); if (pending.value) level.value = pending.value.level }
  catch (e) { failure.value = errorText(e) }
  void loadHistory()
})
onMounted(() => {
  if (!client) return
  const { data } = client.auth.onAuthStateChange((_event, value) => { session.value = value })
  unsubscribe = () => data.subscription.unsubscribe()
  timer = setInterval(() => {
    now.value = Date.now()
    if (pairing.value && Date.parse(pairing.value.expires_at) <= now.value) pairing.value = null
    if (user.value && !document.hidden && !busy.value) { void loadDevices(); void loadHistory() }
  }, 8000)
})
onUnmounted(() => { clearInterval(timer); unsubscribe?.(); ++actionVersion; ++listVersion; ++historyVersion })
</script>

<template>
  <header><div class="brand">Dormouse</div><div v-if="session" class="account"><span>{{ session.user.email }}</span><button class="plain" :disabled="busy" @click="logout">退出</button></div></header>
  <main>
    <h1>设备控制台<span>.</span></h1>
    <p v-if="failure" role="alert" class="alert">{{ failure }}</p><p v-if="message" role="status" class="notice">{{ message }}</p>
    <p v-if="!client" role="alert">请在构建环境配置 VITE_SUPABASE_URL 和 VITE_SUPABASE_KEY，再重新构建页面。</p>
    <form v-else-if="!session" class="login" @submit.prevent="login"><h2>属主登录</h2><label>邮箱<input v-model="email" type="email" required autocomplete="username"></label><label>密码<input v-model="password" type="password" required autocomplete="current-password"></label><button :disabled="busy">登录</button></form>
    <div v-else class="layout">
      <aside><section><div class="heading"><h2>我的设备</h2><button class="plain" :disabled="busy || loading" @click="loadDevices">刷新</button></div>
        <p v-if="!rows.length">{{ loading ? '正在读取设备…' : '暂无已配对设备' }}</p>
        <button v-for="row in rows" :key="row.device_id" class="device" :aria-pressed="row.device_id === selected" :disabled="busy" @click="selected = row.device_id"><strong>{{ row.label }}</strong><small>{{ row.revoked_at ? '已撤销' : '已配对' }}</small></button>
      </section><form @submit.prevent="createPairing"><h2>配对设备</h2><label>设备名称<input v-model="label" required placeholder="例如：书房电脑"></label><button :disabled="busy || !label.trim()">生成配对码</button>
        <div v-if="pairing" class="pair"><p>在客户端输入此配对码</p><code>{{ pairing.pairing_token }}</code><small>有效至 {{ formatTime(pairing.expires_at) }}</small></div>
      </form></aside>
      <article v-if="active"><div class="heading"><div><small>当前设备</small><h2 class="name">{{ active.label }}</h2></div><button v-if="!active.revoked_at && !confirming" class="plain danger" :disabled="busy" @click="confirming = true">撤销授权</button></div>
        <div v-if="confirming" class="alert"><p>撤销「{{ active.label }}」的授权后，此设备将无法继续接收命令。</p><button :disabled="busy" @click="revokeSelected">确认撤销</button> <button class="plain" :disabled="busy" @click="confirming = false">取消</button></div>
        <section v-if="supportsVolume(active)" class="volume"><div class="heading"><label for="volume">目标音量</label><output for="volume">{{ level }}<small>%</small></output></div><input id="volume" v-model.number="level" type="range" min="0" max="100" step="1" :disabled="busy || !!pending"><p v-if="pending">上次提交结果尚未确认，可重试同一请求。</p><button :disabled="busy" @click="applyVolume">{{ pending ? '重试原请求' : '设置音量' }}</button></section>
        <p v-else>{{ active.revoked_at ? '设备授权已撤销。' : '设备尚未上报可用的控制能力。' }}</p>
        <section><div class="heading"><h2>命令历史</h2><button class="plain" :disabled="busy" @click="loadHistory">刷新</button></div><p v-if="!commands.length">暂无命令记录</p>
          <ul><li v-for="cmd in commands" :key="cmd.command_id"><div><strong>{{ cmd.command === 'volume_set' ? `设置音量 ${cmd.payload?.level}%` : cmd.command }}</strong><small>{{ formatTime(cmd.created_at) }}</small></div><span>{{ statuses[cmd.status] ?? cmd.status }}</span></li></ul></section>
      </article><article v-else><h2>连接第一台设备</h2><p>生成配对码，在客户端完成认领后，设备会出现在列表中。</p></article>
    </div>
  </main>
</template>

<style>
:root{font-family:'DM Sans','Microsoft YaHei',sans-serif;color:#24322d;background:#f5f5ef;font-synthesis:none}*{box-sizing:border-box}body{margin:0}header,main{max-width:1120px;margin:auto;padding:24px clamp(18px,4vw,54px)}header,.heading,.account,li{display:flex;align-items:center;justify-content:space-between;gap:12px}header{border-bottom:1px solid #b8c2b7}.brand{font-family:Georgia,serif;font-size:28px;letter-spacing:-1.4px}.account{font-size:13px;flex-wrap:wrap}h1{font-size:clamp(36px,6vw,68px);letter-spacing:-.055em;margin:25px 0 36px}h1 span{color:#64831c}h2{font-size:20px;margin:0 0 18px}.heading h2{margin:0}.heading{margin-bottom:18px}.name{font-size:30px}.layout{display:grid;grid-template-columns:minmax(230px,1fr) minmax(0,2fr);gap:clamp(16px,4vw,48px)}aside section,form,article{background:#fffef8;border:1px solid #b9c3b7;padding:clamp(18px,3vw,30px);margin-bottom:18px}article{align-self:start}.login{max-width:400px}label{display:block;font-weight:600;font-size:14px}input:not([type=range]){width:100%;padding:11px;margin:7px 0 16px;border:1px solid #a5afa4;background:white;border-radius:3px;font:inherit}button{font:inherit;font-size:14px;font-weight:600;cursor:pointer;padding:9px 15px;border:1px solid #24392e;border-radius:3px;background:#24392e;color:white}button:disabled{opacity:.6;cursor:default}.plain{background:transparent;color:#334b3b;border-color:#b8c2b7}.danger{color:#892e20}.device{display:flex;align-items:center;justify-content:space-between;gap:8px;text-align:left;width:100%;margin:3px 0;color:inherit;background:transparent;border-color:transparent}.device[aria-pressed=true]{background:#e5edcf;border-color:#9eb970}.device strong,.name{overflow-wrap:anywhere}small{display:block;color:#526356;font-size:12px}.device small{white-space:nowrap}.volume{padding:22px;background:#e8efd9;margin:22px 0 30px;border-left:4px solid #7c9639}.volume output{font:42px Georgia,serif}.volume output small{display:inline}.volume input{display:block;width:100%;margin:20px 0;accent-color:#405d31}.pair code{display:block;font-size:17px;overflow-wrap:anywhere;user-select:all;margin-bottom:8px}.alert,.notice{padding:14px;background:#f7e6da;color:#793323}.notice{background:#e1edd1;color:#34542d}p{line-height:1.6}ul{margin:0;padding:0;list-style:none}li{padding:12px 0;border-top:1px solid #d4dbce}li strong{font-size:14px}li span{font-size:13px}button:focus-visible,input:focus-visible{outline:3px solid #65892c;outline-offset:3px}@media(max-width:700px){.layout{grid-template-columns:1fr}header{align-items:flex-start}.account{justify-content:flex-end}.account span{overflow-wrap:anywhere}}
</style>
