/* 工作包 A：加载真实页面脚本，模拟 DOM 和 HTTP 服务，覆盖请求体、权限和乱序响应。 */
const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
const vm = require('node:vm');
const read = (file) => fs.readFileSync(path.join(__dirname, '..', file), 'utf8');
const html = read('index.html');
const elements = new Map();
const listeners = {};
const requests = [];
const replies = [];
const event = { preventDefault() {} };
const tick = () => new Promise((resolve) => setImmediate(resolve));
let resets = 0;

function el(id) {
  const element = elements.get(id);
  assert.ok(element, 'index.html 缺失 #' + id);
  return element;
}

for (const [tag, kind, id] of html.matchAll(/<(\w+)\b[^>]*\bid="([^"]+)"[^>]*>/g)) {
  assert.ok(!elements.has(id), '重复 ID ' + id);
  const classes = new Set((tag.match(/class="([^"]+)"/)?.[1] || '').split(' '));
  elements.set(id, {
    kind, value: '', textContent: '', innerHTML: '', disabled: false,
    classList: {
      add: (name) => classes.add(name), remove: (name) => classes.delete(name),
      toggle: (name, on) => on ? classes.add(name) : classes.delete(name),
      contains: (name) => classes.has(name)
    },
    focus() {}, addEventListener() {},
    close() { this.open = false; }, showModal() { this.open = true; }
  });
}
const accountHtml = html.slice(html.indexOf('id="page-accounts"'), html.indexOf('id="page-questions"'));
const controls = [...accountHtml.matchAll(/\bid="([^"]+)"/g)].map((m) => el(m[1]));
el('page-accounts').querySelectorAll = (selector) => controls.filter((input) =>
  selector === 'form' ? input.kind === 'form' : ['input', 'select', 'button'].includes(input.kind));
for (const [, form, body] of accountHtml.matchAll(/<form\b[^>]*id="([^"]+)"[^>]*>([\s\S]*?)<\/form>/g)) {
  el(form).reset = () => {
    for (const [, id] of body.matchAll(/<(?:input|select)\b[^>]*id="([^"]+)"/g)) el(id).value = '';
  };
}
/* 模拟 textContent 覆盖旧表格节点的行为。 */
Object.defineProperty(el('accountTable'), 'textContent', {
  set(text) { this.innerHTML = text; }
});

const context = {
  document: { getElementById: el, addEventListener() {} },
  window: {
    location: { protocol: 'http:', hash: '' },
    addEventListener(type, fn) { listeners[type] = fn; },
    alert() {}, confirm: () => true
  },
  ChatPage: { resetConversations() { resets++; } },
  QuestionsPage: { show() {} },
  URLSearchParams,
  async fetch(path, opts) {
    requests.push({ path, method: opts.method, token: opts.headers.Authorization,
      body: opts.body && JSON.parse(opts.body) });
    if (!replies.length) throw new Error('意外请求 ' + path);
    return replies.shift();
  }
};
const scripts = ['api', 'auth', 'utils', 'accounts', 'app'].map((name) => {
  const src = '/js/' + name + '.js';
  assert.ok(html.includes('src="' + src + '"'), '未引入 ' + src);
  return read(src);
});
vm.runInNewContext(scripts.join('\n') + '\nthis.api = API; this.page = AccountsPage;', context);
const { api, page, window } = context;
const hidden = (id) => el(id).classList.contains('hidden');
const last = () => requests.at(-1);
const response = (body, status) => ({ ok: status < 400, status, json: async () => body });
const reply = (body, status = 200) => replies.push(response(body, status));
function pending() {
  let send;
  replies.push(new Promise((resolve) => { send = (body, status = 200) => resolve(response(body, status)); }));
  return send;
}
async function route(hash) {
  window.location.hash = hash;
  listeners.hashchange();
  await tick();
}
function checkRequest(method, path, body, token = 'admin-token') {
  assert.deepEqual(last(), { method, path: '/api/v1' + path, token: 'Bearer ' + token, body });
}

const admin = { id: 1, username: 'root', name: '管理者', role: 'admin', status: 'active', created_at: 0 };
const student = { id: 3, username: 's', name: '同学<script>', role: 'student', status: 'active', created_at: 123 };
const list = { users: [admin, student], total: 22, page: 1, page_size: 20 };
const password = 'example' + 1234;

async function profile() {
  await route('#profile');
  assert.equal(window.location.hash, '#login');
  api.setAuth('student-token', student);
  await route('#audit-logs');
  assert.ok(hidden('adminUsersNavBtn') && hidden('auditLogsNavBtn') && hidden('auditFilter'));
  assert.match(el('accountErrorText').textContent, /仅管理员/);
  await route('#admin-users');
  assert.ok(hidden('usersPanel'));
  await page.retry();
  await page.detail(3);
  api.setAuth('demo-offline-token-1', admin);
  await route('#admin-users');
  assert.match(el('accountErrorText').textContent, /在线登录/);
  await page.retry();
  assert.equal(requests.length, 0);
  api.setAuth('student-token', student);
  reply({ user: student });
  await route('#profile');
  checkRequest('GET', '/me/profile', undefined, 'student-token');
  assert.equal(el('profileName').value, student.name);
  assert.match(el('profileSummary').textContent, /学生/);

  el('profileName').value = '名'.repeat(51);
  await page.saveName(event);
  assert.equal(requests.length, 1);
  const name = '😀'.repeat(50);
  el('profileName').value = '  ' + name + ' ';
  reply({ user: { ...student, name } });
  await page.saveName(event);
  checkRequest('PUT', '/me/profile', { name }, 'student-token');
  assert.equal(el('userInfo').textContent, name);
  assert.equal(api.getUser().name, name);
  assert.equal(el('profileAvatar').value, 'books');
  el('profileAvatar').value = 'rocket';
  page.previewAvatar();
  assert.equal(el('profileAvatarPreview').textContent, '🚀');
  el('profileSubject').value = ' 数学 ';
  el('profileBio').value = '字'.repeat(161);
  await page.saveName(event);
  assert.equal(requests.length, 2);
  const extras = { avatar: 'rocket', subject: '数学', bio: '<img>我的目标' };
  el('profileBio').value = extras.bio;
  reply({ user: { ...student, name, ...extras } });
  await page.saveName(event);
  checkRequest('PUT', '/me/profile', { name, ...extras }, 'student-token');
  assert.equal(el('profileBio').value, extras.bio);
  assert.equal(el('profileBio').innerHTML, '');
  assert.ok(!('bio' in api.getUser()) && !('subject' in api.getUser()) && !('avatar' in api.getUser()));
  el('profileBio').value = '';
  reply({user: {...student, name, ...extras, bio: ''}});
  await page.saveName(event);
  checkRequest('PUT', '/me/profile', {name, bio: ''}, 'student-token');

  el('oldPassword').value = 'old';
  el('newPassword').value = password;
  await page.changePassword(event);
  assert.match(el('passwordMsg').textContent, /不一致/);
  assert.equal(requests.length, 4);
  el('passwordConfirm').value = password;
  reply({ code: 'INVALID_OLD_PASSWORD' }, 401);
  await page.changePassword(event);
  assert.match(el('passwordMsg').textContent, /当前密码不正确/);
  assert.equal(api.getToken(), 'student-token');
  assert.equal(el('oldPassword').value + el('newPassword').value + el('passwordConfirm').value, '');

  el('oldPassword').value = 'current';
  el('newPassword').value = el('passwordConfirm').value = password;
  reply({ status: 'ok' });
  await page.changePassword(event);
  checkRequest('PUT', '/me/password', {
    old_password: 'current', new_password: password, confirm_password: password
  }, 'student-token');
  assert.equal(api.getToken(), null);
  assert.equal(window.location.hash, '#login');
  assert.equal(resets, 1);
  console.log('PASS: 权限、个人资料、Unicode 边界、改密和失效会话');
}

async function users() {
  api.setAuth('admin-token', admin);
  reply(list);
  await route('#admin-users');
  checkRequest('GET', '/admin/users?page=1&page_size=20');
  assert.ok(!hidden('adminUsersNavBtn') && !hidden('auditLogsNavBtn'));
  assert.ok(el('accountPrev').disabled && !el('accountNext').disabled);
  assert.match(el('accountTable').innerHTML, /同学&lt;script&gt;/);
  el('userRole').value = 'student';
  el('userStatus').value = 'active';
  el('userKeyword').value = 'a&b';
  reply(list);
  await page.search(event);
  checkRequest('GET', '/admin/users?keyword=a%26b&role=student&status=active&page=1&page_size=20');
  el('userKeyword').value = '未提交';
  reply(list);
  await page.turn(1);
  checkRequest('GET', '/admin/users?keyword=a%26b&role=student&status=active&page=2&page_size=20');
  assert.ok(!el('accountPrev').disabled && el('accountNext').disabled);

  el('createUsername').value = ' trainer ';
  el('createName').value = '王老师';
  el('createRole').value = 'teacher';
  el('createPassword').value = el('createConfirm').value = password;
  const complete = pending();
  const saving = page.createUser(event);
  const count = requests.length;
  await page.createUser(event);
  assert.equal(requests.length, count, '重复点击只应提交一次');
  checkRequest('POST', '/admin/users', { username: 'trainer', name: '王老师', role: 'teacher',
    password, confirm_password: password });
  assert.equal(el('createPassword').value + el('createConfirm').value, '');
  complete({}, 409);
  await saving;
  assert.match(el('createMsg').textContent, /已存在/);
  el('createPassword').value = el('createConfirm').value = password;
  reply({ user: { username: 'trainer', id: 4 } }, 201);
  reply(list);
  await page.createUser(event);
  assert.match(el('createMsg').textContent, /trainer/);
  assert.equal(api.getToken(), 'admin-token');

  reply({ user: admin });
  await page.detail(1);
  assert.ok(hidden('userOps') && !hidden('selfHint'));
  assert.ok(hidden('freezeUser') && hidden('disablePermanently'));
  page.closeDetail();
  const stale = pending();
  const old = page.detail(1);
  page.closeDetail();
  reply({ user: student });
  await page.detail(3);
  stale({ user: admin });
  await old;
  checkRequest('GET', '/admin/users/3');
  assert.ok(!hidden('userOps') && el('userDialog').open);
  assert.match(el('userSummary').textContent, /同学/);
  assert.ok(!hidden('freezeUser') && hidden('disablePermanently'));
  const beforeCancel = requests.length;
  window.confirm = () => false;
  await page.freezeUser();
  assert.equal(requests.length, beforeCancel);
  window.confirm = () => true;
  for (const permanent of [false, true]) {
    reply({ user: { ...student, status: 'disabled', frozen_until: 1900000000 } });
    reply(list);
    await page.freezeUser();
    assert.deepEqual(requests.at(-2).body, { freeze_hours: 24 });
    assert.match(el('userSummary').textContent, /临时冻结至 .+/);
    assert.ok(hidden('freezeUser') && !hidden('disablePermanently'));
    assert.equal(el('toggleUser').textContent, '立即解冻');
    if (permanent) {
      reply({ user: { ...student, status: 'disabled' } });
      reply(list);
      await page.disablePermanently();
      assert.deepEqual(requests.at(-2).body, { status: 'disabled' });
      assert.ok(hidden('freezeUser') && hidden('disablePermanently'));
      assert.match(el('userSummary').textContent, /已禁用/);
    }
    reply({ user: student });
    reply(list);
    await page.toggleUser();
    assert.deepEqual(requests.at(-2).body, { status: 'active' });
    assert.ok(!hidden('freezeUser') && hidden('disablePermanently'));
  }

  for (const change of [{ status: 'disabled' }, { status: 'active' }, { role: 'teacher' }]) {
    reply({ user: { ...student, ...change } });
    reply(list);
    el('detailRole').value = 'teacher';
    if (change.role) await page.changeRole();
    else await page.toggleUser();
    assert.deepEqual(requests.at(-2), { method: 'PATCH', path: '/api/v1/admin/users/3',
      body: change, token: 'Bearer admin-token' });
    assert.match(el('detailMsg').textContent, /已更新/);
  }
  el('resetPassword').value = el('resetConfirm').value = password;
  reply({ status: 'ok' });
  await page.resetPassword(event);
  checkRequest('PUT', '/admin/users/3/password', { new_password: password });
  assert.equal(el('resetPassword').value + el('resetConfirm').value, '');
  assert.match(el('detailMsg').textContent, /密码已重置/);
  page.closeDetail();
  reply({}, 404);
  await page.detail(3);
  assert.match(el('detailMsg').textContent, /不存在/);
  page.closeDetail();
  console.log('PASS: 用户筛选、分页、创建、防重、详情、冻结、解冻、永久禁用、启停、角色、重置密码');
}

async function audit() {
  assert.match(html, /<option value="exports">批量导出<\/option>/);
  reply({ logs: [], total: 0 });
  await route('#audit-logs');
  checkRequest('GET', '/admin/audit-logs?page=1&page_size=20');
  assert.match(el('accountTable').innerHTML, /没有符合条件/);
  el('auditModule').value = 'exports';
  reply({ logs: [], total: 0 });
  await page.search(event);
  checkRequest('GET', '/admin/audit-logs?module=exports&page=1&page_size=20');
  const start = '2026-01-01T10:00:00';
  const seconds = Date.parse(start) / 1000;
  el('auditActor').value = '3';
  el('auditModule').value = 'ai';
  el('auditAction').value = 'usage';
  el('auditFrom').value = start;
  el('auditTo').value = '2026-01-01T09:00:00';
  const count = requests.length;
  await page.search(event);
  assert.equal(requests.length, count);
  assert.match(el('accountErrorText').textContent, /开始时间/);
  el('auditTo').value = start;
  const stale = pending();
  const first = page.search(event);
  checkRequest('GET', '/admin/audit-logs?actor_id=3&module=ai&action=usage&from=' + seconds +
    '&to=' + seconds + '&page=1&page_size=20');
  const audits = { logs: [{ id: 1, module: 'auth', action: '<img>', result: 'failure',
    request_id: 'request-x', created_at: 5, actor_id: null, input_tokens: 0, output_tokens: 1 }], total: 21 };
  el('auditModule').value = 'auth';
  reply(audits);
  await page.search(event);
  stale({ logs: [], total: 0 });
  await first;
  assert.match(el('accountTable').innerHTML, /&lt;img&gt;.*失败.*request-x.*<td>0<\/td>/);
  reply(audits);
  await page.turn(1);
  assert.match(last().path, /module=auth.*page=2/);
  assert.ok(el('accountNext').disabled);
  reply({}, 403);
  await page.search(event);
  assert.match(el('accountErrorText').textContent, /无权/);
  assert.ok(hidden('accountResults') && hidden('auditFilter'));
  assert.equal(el('accountTable').innerHTML, '');
  reply(audits);
  await route('#audit-logs');
  const finish = pending();
  const old = page.search(event);
  api.setAuth('other', student);
  listeners.storage({ key: 'token' });
  finish({}, 401);
  await old;
  assert.equal(api.getToken(), 'other', '旧会话的 401 不能清除新会话');
  assert.equal(el('accountTable').innerHTML, '');
  reply({user: {...student, avatar: 'owl', subject: '数学', bio: '仅当前用户'}});
  await route('#profile');
  assert.equal(el('profileAvatarPreview').textContent, '🦉');
  const finishProfile = pending();
  const saving = page.saveName(event);
  api.setAuth('another-account', admin);
  listeners.storage({key: 'token'});
  finishProfile({user: {...student, avatar: 'star', bio: '迟到的内容'}});
  await saving;
  assert.equal(api.getToken(), 'another-account');
  assert.equal(el('profileBio').value + el('profileSubject').value + el('profileAvatarPreview').textContent, '');
  reply({}, 401);
  await route('#profile');
  assert.equal(window.location.hash, '#login');
  assert.equal(api.getToken(), null);
  console.log('PASS: 审计筛选、时间范围、分页、转义、乱序返回、跨会话隔离和错误处理');
}

(async () => {
  await profile();
  await users();
  await audit();
  assert.equal(replies.length, 0);
})().catch((err) => { console.error(err); process.exitCode = 1; });
