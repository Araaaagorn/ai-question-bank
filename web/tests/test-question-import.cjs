/* 纯 Node 验证真实 API 包装、筛选参数、预览确认边界和角色切换。 */
const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
const vm = require('node:vm');
const read = name => fs.readFileSync(path.join(__dirname, '..', 'js', name + '.js'), 'utf8');
const els = new Map();
const get = id => {
  if (!els.has(id)) {
    const classes = new Set();
    els.set(id, {
      classList: {
        add: key => classes.add(key), remove: key => classes.delete(key),
        contains: key => classes.has(key)
      },
      value: '', innerHTML: '', appendChild() {}, focus() {}
    });
  }
  return els.get(id);
};

const context = vm.createContext({
  URLSearchParams, TextEncoder, TextDecoder, console,
  document: {
    getElementById: get,
    createElement(name) {
      assert.equal(name, 'dialog');
      return {
        setAttribute() {}, querySelector: sel => get(sel.slice(1)),
        showModal() { this.open = true; }, close() { this.open = false; }, remove() {}
      };
    }
  },
  window: { location: { protocol: 'https:' }, addEventListener() {}, removeEventListener() {} }
});
const api = vm.runInContext(['utils', 'api', 'question-import', 'questions'].map(read).join('\n') +
  '\n({API, QuestionsPage})', context);
const { API, QuestionsPage: page } = api;
const calls = [];
const tick = () => new Promise(resolve => setImmediate(resolve));
const row = {
  id: 8, content: '<img src=x>', type: 'short_answer', answer: '8',
  knowledge_points: ['指数'], tags: ['<script>'], difficulty: 2
};
context.fetch = async (url, opts) => {
  assert.equal(opts.headers.Authorization, 'Bearer test');
  calls.push({ url, body: opts.body && JSON.parse(opts.body) });
  if (opts.method === 'GET') return { ok: true, json: async () => ({ questions: [row], total: 30 }) };
  assert.equal(url, '/api/v1/questions/import');
  const preview = JSON.parse(opts.body).dry_run;
  return { ok: true, json: async () => ({
    dry_run: preview, imported: 1, failed: 1,
    results: [{ index: 1, status: 'ok', ...(preview ? { question: row } : { question_id: row.id }) },
              { index: 2, status: 'error', reason: '<script>示例' }]
  }) };
};

(async () => {
  API.setAuth('test', { id: 2, role: 'teacher' });
  page.show();
  await tick();
  assert.match(get('questionsList').innerHTML, /qImportOpen/);
  assert.doesNotMatch(get('questionsList').innerHTML, /<img|<script>/);
  row.can_edit = false;
  await page.reload();
  assert.doesNotMatch(get('questionsList').innerHTML, /QuestionsPage\.(edit|remove)/);
  row.can_edit = true;
  get('qKeyword').value = 'x + y';
  get('qTags').value = '基础， 新题';
  get('qPageSize').value = '20';
  get('qSort').value = '-id';
  await page.search();
  await page.go(2);
  const query = new URL(calls.at(-1).url, 'https://localhost').searchParams;
  assert.equal(query.get('keyword'), 'x + y');
  assert.equal(query.get('tags'), '基础,新题');
  assert.equal(query.get('page_size'), '20');
  assert.equal(query.get('page'), '2');
  page.startImport();
  assert.equal(get('qImportText').value, '', '默认不预置题目');
  get('qImportText').value = '## 测试题\n答案：8';
  get('qImportFormat').value = 'markdown';
  get('qImportText').oninput();
  assert.equal(get('qImportConfirm').disabled, true);
  await get('qImportPreview').onclick();
  assert.equal(calls.at(-1).body.dry_run, true);
  assert.doesNotMatch(get('qImportResults').innerHTML, /<img|<script>/);
  assert.equal(get('qImportConfirm').disabled, false);
  const count = calls.length;
  get('qImportText').value += '\n新原文';
  await get('qImportConfirm').onclick();
  assert.equal(calls.length, count, '修改预览后禁止直接写库');
  assert.equal(get('qImportConfirm').disabled, true);
  await get('qImportPreview').onclick();
  await Promise.all([get('qImportConfirm').onclick(), get('qImportConfirm').onclick()]);
  await tick();
  assert.equal(calls.filter(call => call.body?.dry_run === false).length, 1);
  assert.match(get('questionsList').innerHTML, /已导入 1 题，题号 8/);
  assert.match(get('questionsList').innerHTML, /第 2 题未导入/);
  API.setAuth('test', { id: 3, role: 'student' });
  page.show();
  await tick();
  assert.doesNotMatch(get('questionsList').innerHTML, /qImportOpen/);
  context.fetch = async () => { throw new Error('offline'); };
  await assert.rejects(API.importQuestions({}), {networkError: true});
  console.log('PASS 题库筛选、标签转义、导入预览与防止重复提交');
})().catch(error => { console.error(error); process.exitCode = 1; });
