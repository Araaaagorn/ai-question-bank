import test from 'node:test';
import assert from 'node:assert/strict';
import { spawn, spawnSync } from 'node:child_process';
import { randomBytes } from 'node:crypto';
import { once } from 'node:events';
import { copyFileSync, mkdtempSync, rmSync } from 'node:fs';
import { createServer } from 'node:http';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { setTimeout as delay } from 'node:timers/promises';

const bundle = new URL('../dist/release/server.mjs', import.meta.url);
const env = { AI_SERVICE_TOKEN: randomBytes(32).toString('hex'), AI_SERVICE_PORT: '0' };

test('release rejects development mode instead of making unexpected paid calls', () => {
  const result = spawnSync(process.execPath, ['dist/release/server.mjs'], {
    env: { ...env, AI_MOCK: '1' }, timeout: 10000, encoding: 'utf8',
  });
  assert.equal(result.status, 1);
  assert.match(result.stderr, /AI_MOCK is unsupported/);
});

test('standalone release uses teacher credentials, bundled skills and the real HTTP adapter', { timeout: 20000 }, async t => {
  // This loopback test fixture is outside the build entrypoint and uses no paid key.
  const dir = mkdtempSync(join(tmpdir(), 'aqb-pi-release-'));
  const key = randomBytes(24).toString('hex');
  const entry = join(dir, 'server.mjs');
  copyFileSync(bundle, entry);
  let authorized = false;
  const upstream = createServer(async (req, res) => {
    const parts = [];
    for await (const chunk of req) parts.push(chunk);
    const text = Buffer.concat(parts).toString('utf8');
    authorized = req.headers.authorization === 'Bearer ' + key && req.url === '/v1/chat/completions'
      && text.includes('题库教学助手') && !text.includes(key);
    const packet = (delta, finish_reason) => 'data: ' + JSON.stringify({
      id: 'local', object: 'chat.completion.chunk', created: 1, model: 'local',
      choices: [{ index: 0, delta, finish_reason }],
    }) + '\n\n';
    res.writeHead(200, { 'Content-Type': 'text/event-stream' });
    res.end(packet({ role: 'assistant', content: 'ok' }, null) + packet({}, 'stop') + 'data: [DONE]\n\n');
  });
  upstream.listen(0, '127.0.0.1');
  await once(upstream, 'listening');
  const ai = spawn(process.execPath, [entry], {
    cwd: dir,
    env: { ...env, AI_API_BASE_URL: 'http://127.0.0.1:' + upstream.address().port + '/v1' },
    stdio: ['ignore', 'pipe', 'inherit'],
  });
  t.after(async () => {
    if (ai.exitCode === null && !ai.signalCode) {
      const stopped = once(ai, 'exit');
      ai.kill();
      await stopped;
    }
    upstream.close();
    upstream.closeAllConnections();
    rmSync(dir, { recursive: true, force: true });
  });
  const [line] = await Promise.race([once(ai.stdout, 'data'), once(ai, 'exit')]);
  assert.ok(Buffer.isBuffer(line), 'release failed to listen');
  const base = 'http://127.0.0.1:' + JSON.parse(line.toString()).port;
  assert.equal((await (await fetch(base + '/health')).json()).mode, 'real');
  const url = base + '/internal/v1/jobs';
  const headers = { Authorization: 'Bearer ' + env.AI_SERVICE_TOKEN, 'X-User-Id': '3', 'Content-Type': 'application/json' };
  const send = body => fetch(url, { method: 'POST', headers, body: JSON.stringify(body) });
  const request = { user_id: 3, message: '说明思路', question: {
    id: 1, type: 'short_answer', content: '检查请求', options: [], knowledge_points: [],
  } };
  assert.equal((await send(request)).status, 400, 'teacher key is mandatory');
  const created = await send({ ...request, execution: {
    teacher_id: 2, version: 1, api_key: key, model: 'local',
  } });
  assert.equal(created.status, 202);
  const { job_id } = await created.json();
  let job;
  for (let n = 0; n < 100; n++) {
    job = await (await fetch(url + '/' + job_id, { headers })).json();
    if (!['queued', 'running'].includes(job.status)) break;
    await delay(50);
  }
  assert.equal(job.status, 'succeeded');
  assert.equal(job.reply, 'ok');
  assert.ok(authorized && !JSON.stringify(job).includes(key));
});
