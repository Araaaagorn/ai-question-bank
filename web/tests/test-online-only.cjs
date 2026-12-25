// Exercise the real browser adapters and startup code. Only the DOM and fetch are stubbed.
const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
const vm = require('node:vm');

const source = file => fs.readFileSync(path.join(__dirname, '..', file), 'utf8');
const scripts = ['pi-chat-client', 'api', 'auth', 'teacher-api', 'app']
  .map(name => source('js/' + name + '.js')).join('\n');
const nodes = new Map();
function el(id) {
  if (!nodes.has(id)) nodes.set(id, {
    value: '', textContent: '', hidden: id === 'appRoot',
    classList: { add() {}, remove() {}, toggle() {} },
    addEventListener() {}, focus() {}
  });
  return nodes.get(id);
}
const listeners = {};
const addEventListener = (name, fn) => { listeners[name] = fn; };
const location = { protocol: 'https:', hash: '#login' };
let protectedVisits = 0;
const ctx = {
  AbortController, URLSearchParams, setTimeout, clearTimeout,
  addEventListener, location, history: { replaceState(_, title, hash) { location.hash = hash; } },
  document: { getElementById: el, querySelectorAll: () => [], addEventListener },
  QuestionsPage: { show() { protectedVisits++; } },
  fetch: async () => { throw new TypeError('Network unavailable'); }
};
ctx.window = ctx;
const api = vm.runInNewContext(scripts + '\nAPI', ctx);
const response = (data, status = 200) => ({ ok: status === 200, status, json: async () => data });
const formEvent = { preventDefault() {} };

(async () => {
  const html = source('index.html');
  assert.match(html, /id="appRoot" hidden/);
  assert.doesNotMatch(html + scripts, /MOCK_(USERS|EXAMS|QUESTIONS)|demo-offline-token-|qImportSample|admin123|teacher123|student123/);
  const username = 'campus_owner';
  const password = 'X7'.repeat(30);
  const user = { id: 51, username, role: 'admin' };
  for (const action of [
    () => api.login(username, password), () => api.register(username, password, password),
    () => api.me(), () => api.teacherAiApi(), () => api.saveTeacherAiApi({ api_key: 'invalid' }),
    () => api.setTeacherAiApiEnabled(true), () => api.questions(), () => api.questionDetail(1),
    () => api.myQuota(), () => api.myActivity(), () => api.notifications(),
    () => api.exams(), () => api.examDetail(1), () => api.createExam({ name: 'offline' }),
    () => api.exportExam(1, 'pdf'), () => api.downloadExportJobFile('job', 1),
    () => api.aiAccess(1), () => api.chat({ questionId: 1, message: 'x', mode: 'solve' })
  ]) await assert.rejects(action, err => err.networkError === true);
  assert.equal(api.getToken(), null);
  assert.equal(api.getUser(), null);
  api.setAuth('session', { id: 8, role: 'teacher' });
  el('teacherApiKey').value = 'invalid';
  await ctx.app.saveTeacherApi(formEvent);
  assert.equal(el('teacherApiKey').value, '');
  assert.match(el('teacherApiMsg').textContent, /保存失败/);

  ctx.fetch = async () => response({});
  await assert.rejects(() => api.login(username, password), /有效登录/);
  await assert.rejects(() => api.teacherAiApi(), /有效的教师配置/);
  ctx.fetch = async () => response({ user, token: 'unexpected' });
  await assert.rejects(() => api.register(username, password, password), /有效登录/);

  const requests = [];
  ctx.fetch = async (url, opts) => {
    requests.push([url, opts.headers.Authorization, JSON.parse(opts.body)]);
    return response({ user: url.endsWith('register') ? { ...user, role: 'student' } : user, token: 'new' });
  };
  el('username').value = username;
  el('password').value = password;
  await ctx.app.login(formEvent);
  assert.equal(el('password').value, '');
  assert.equal(api.getUser().role, 'admin');
  assert.equal(location.hash, '#questions');
  await api.register(username, password, password, 'admin');
  assert.deepEqual(requests, [
    ['/api/v1/auth/login', undefined, { username, password }],
    ['/api/v1/auth/register', undefined, { username, password, confirm_password: password }]
  ]);

  ctx.fetch = async () => response({ error: 'unauthorized' }, 401);
  await listeners.DOMContentLoaded();
  assert.equal(protectedVisits, 0);
  assert.equal(api.getToken(), null);
  assert.equal(location.hash, '#login');
  assert.match(el('loginError').textContent, /失效/);
  api.setAuth('renewed', { id: 8, role: 'teacher' });
  location.hash = '#questions';
  ctx.fetch = async () => response({ user });
  await listeners.DOMContentLoaded();
  assert.equal(api.getUser().role, 'admin');
  assert.equal(protectedVisits, 1);

  let calls = 0;
  ctx.fetch = async () => { calls++; return response({ user }); };
  location.protocol = 'file:';
  el('appRoot').hidden = true;
  await listeners.DOMContentLoaded();
  listeners.hashchange();
  await assert.rejects(() => api.login(username, password), /站点网址/);
  assert.equal(el('appRoot').hidden, true);
  assert.equal(calls, 0);
  assert.equal(protectedVisits, 1);
  console.log('PASS: online-only API, account roles, startup session and direct file access');
})().catch(err => { console.error(err); process.exitCode = 1; });
