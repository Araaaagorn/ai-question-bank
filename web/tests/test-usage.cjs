/* 使用真实 UsagePage、模拟认证接口和下载节点，不暴露内部报表函数。 */
const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
const vm = require('node:vm');

const nodes = new Map();
const requests = [], downloads = [], blobs = [], revoked = [];
function element(id = '') {
  return {
    id, value: id === 'limitScope' ? 'teacher' : '',
    classList: {add() {}, remove() {}, toggle() {}},
    append() {}, remove() {}, querySelector: () => ({}),
    replaceChildren() { for (const key of nodes.keys()) if (key !== 'navbar') nodes.delete(key); },
    click() { downloads.push(this.download); },
    set innerHTML(value) {
      for (const [, key] of value.matchAll(/\bid="([^"]+)"/g)) nodes.set(key, element(key));
    }
  };
}
nodes.set('navbar', element('navbar'));
let user = {id: 2, role: 'teacher'}, token = 'test-session';
const stats = {
  total_calls: 1700,
  by_day: [{day:'2026-12-24', calls:1700}],
  by_student: [{student_id:81, calls:1700}],
  by_teacher: [{teacher_id:92, calls:1700}],
  note:'not-for-download'
};
const now = {own:1, tokens:10002, pending:0, micros:20004};
const responses = {
  '/ai/quotas': {teacher_mode:true, daily:20, reserve:4096, unit_price:2, today:[now], rules:[]},
  '/teacher/ai-usage': stats, '/admin/usage-stats': stats,
  '/donations': {donations:[{id:876543,student_id:8,teacher_id:2,created_at:1,amount:2,used:0}]},
  '/teacher/donation-usage': {usage:[]}, '/me/quota': {teachers:[]}
};
const ctx = vm.createContext({
  Blob, location:{hash:'#usage'}, window:{addEventListener() {}},
  Date:class extends Date { static now() { return Date.parse('2026-12-23T16:01:00Z'); } },
  document:{body:element(), getElementById:id=>nodes.get(id), createElement:()=>element(), querySelectorAll:()=>[]},
  URL:{createObjectURL(blob) { blobs.push(blob); return 'blob:' + blobs.length; }, revokeObjectURL:url=>revoked.push(url)},
  API:{getUser:()=>user, getToken:()=>token},
  fetch:async (url, opts) => {
    assert.equal(opts.headers.Authorization, 'Bearer ' + token);
    const endpoint = url.slice('/api/v1'.length);
    assert(responses[endpoint], endpoint);
    requests.push(endpoint);
    return {ok:true,json:async()=>responses[endpoint]};
  }
});
for (const file of ['utils.js','usage.js'])
  vm.runInContext(fs.readFileSync(path.join(__dirname,'../js',file),'utf8'),ctx);
const page = vm.runInContext('UsagePage', ctx);
const button = () => nodes.get('usageExportCsv');

(async () => {
  await page.show();
  assert.deepEqual(requests, ['/ai/quotas','/teacher/ai-usage','/donations','/teacher/donation-usage']);
  const previous = button();
  previous.onclick();
  assert.equal(requests.length, 4);
  assert.equal(downloads[0], 'ai-usage-teacher-2026-12-24.csv');
  assert.equal(blobs[0].type, 'text/csv;charset=utf-8');
  const bytes = Buffer.from(await blobs[0].arrayBuffer());
  assert.equal(bytes.subarray(0,3).toString('hex'), 'efbbbf');
  const teacher = bytes.subarray(3).toString('utf8');
  assert(teacher.endsWith('\r\n'));
  assert(teacher.trim().split('\r\n').every(line => line.split(',').length === 6));
  assert(teacher.includes('"本教师","按学生汇总","","81","1700","次"'));
  assert(teacher.includes('"今日参考金额","2026-12-24","","0.020004","元"'));
  assert(teacher.includes('"今日待核对","2026-12-24","","0","次"'));
  assert(!/教师 ID|按教师汇总|"92"|876543|not-for-download|test-session/.test(teacher));

  token = 'new-session'; previous.onclick();
  token = 'test-session'; user = {id:7,role:'teacher'}; previous.onclick();
  user = {id:2,role:'admin'}; previous.onclick();
  assert.equal(downloads.length, 1, '切换登录信息后拒绝旧页面下载');
  requests.length = 0;
  now.tokens = null; now.micros = null;
  stats.by_day.push({day:' =2+2',calls:'@SUM(1)'},{day:'\r\n"=1"',calls:'-1+3'});
  stats.by_teacher.push({teacher_id:'\t+3',calls:'=4'});
  await page.show();
  assert.deepEqual(requests, ['/ai/quotas','/admin/usage-stats']);
  button().onclick();
  assert.equal(downloads[1], 'ai-usage-admin-2026-12-24.csv');
  const admin = await blobs[1].text();
  assert(admin.includes('"全站","按教师汇总","","92","1700","次"'));
  assert(admin.includes('"今日参考金额","2026-12-24","","","元"'));
  assert(!/学生 ID|按学生汇总|"81"|=|@|\+|\t/.test(admin));
  assert.deepEqual(revoked, ['blob:1','blob:2']);

  requests.length = 0;
  user = {id:3,role:'student'};
  await page.show();
  assert.deepEqual(requests, ['/ai/quotas','/me/quota','/donations']);
  assert(!button(), '学生页面没有报表导出按钮');
  user = {id:2,role:'teacher'}; previous.onclick();
  assert.equal(downloads.length, 2, '离开原页面后旧按钮失效');
  console.log('PASS 用量 CSV 角色范围、会话、日期和数值、UTF-8 BOM、公式过滤及下载生命周期');
})().catch(err => { console.error(err); process.exitCode = 1; });
