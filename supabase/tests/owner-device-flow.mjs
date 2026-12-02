import assert from 'node:assert/strict';
import { randomUUID } from 'node:crypto';
import { execFileSync } from 'node:child_process';

const settings = JSON.parse(execFileSync('supabase', ['status', '-o', 'json'], { encoding: 'utf8', stdio: ['ignore', 'pipe', 'inherit'] }));
const api = new URL(settings.API_URL);
assert.ok(['localhost', '127.0.0.1'].includes(api.hostname), 'This fixture requires a local Supabase instance');
assert.ok(settings.ANON_KEY && settings.SERVICE_ROLE_KEY, 'Missing local Supabase keys');

async function post(path, body, token = settings.ANON_KEY, key = settings.ANON_KEY) {
  const response = await fetch(new URL(path, api), {
    method: 'POST', headers: { apikey: key, Authorization: `Bearer ${token}`, 'Content-Type': 'application/json' }, body: JSON.stringify(body),
  });
  if (!response.ok) throw new Error(`${path}: HTTP ${response.status}`);
  const bodyText = await response.text();
  return bodyText ? JSON.parse(bodyText) : null;
}
async function owner() {
  const email = `${randomUUID()}@example.test`;
  const password = randomUUID();
  await post('/auth/v1/admin/users', { email, password, email_confirm: true }, settings.SERVICE_ROLE_KEY, settings.SERVICE_ROLE_KEY);
  const { access_token } = await post('/auth/v1/token?grant_type=password', { email, password });
  assert.ok(access_token);
  return access_token;
}
const rpc = (name, args, jwt) => post(`/rest/v1/rpc/${name}`, args, jwt);
const [alice, bob] = await Promise.all([owner(), owner()]);
const { pairing_token } = await rpc('create_pairing_v2', { p_label: 'Simulated speaker' }, alice);
const { device_id, device_token } = await rpc('claim_pairing_v2', { p_pairing_token: pairing_token, p_capabilities: ['volume_set'] });
const device = { p_device_id: device_id, p_device_token: device_token };
assert.ok((await rpc('list_devices_v2', {}, alice)).some(row => row.device_id === device_id));
assert.deepEqual(await rpc('list_devices_v2', {}, bob), []);
const args = { p_device_id: device_id, p_request_id: randomUUID(), p_command: 'volume_set', p_payload: { level: 37 } };
await assert.rejects(rpc('send_command_v2', args, bob), /HTTP 403/);
const [first, retry] = await Promise.all([rpc('send_command_v2', args, alice), rpc('send_command_v2', args, alice)]);
assert.equal(first.command_id, retry.command_id);
const polls = await Promise.all([rpc('poll_command_v2', device), rpc('poll_command_v2', device)]);
const deliveries = polls.filter(Boolean);
assert.equal(deliveries.length, 1);
assert.equal(deliveries[0].command_id, first.command_id);
assert.deepEqual(deliveries[0].payload, args.p_payload);
const receipt = { ...device, p_command_id: first.command_id, p_status: 'succeeded' };
for (let attempt = 0; attempt < 2; ++attempt) assert.equal((await rpc('ack_command_v2', receipt)).status, 'succeeded');
const history = await rpc('list_commands_v2', { p_device_id: device_id }, alice);
assert.equal(history.length, 1);
assert.equal(history[0].status, 'succeeded');
await rpc('revoke_device_v2', { p_device_id: device_id }, alice);
await assert.rejects(rpc('poll_command_v2', device), /HTTP 40[13]/);
console.log('Passed local Auth and PostgREST two-owner device lifecycle.');
