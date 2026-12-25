// 用受控 Promise 模拟用户切换试卷时乱序到达的响应。
const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
const vm = require('node:vm');

function deferred() {
  let resolve, reject;
  const promise = new Promise((ok, fail) => { resolve = ok; reject = fail; });
  return { promise, resolve, reject };
}

const nodes = new Map();
function el(id) {
  if (!nodes.has(id)) {
    const classes = new Set();
    nodes.set(id, {
      value: '', disabled: false, querySelectorAll: () => [],
      classList: {
        add: c => classes.add(c), remove: c => classes.delete(c), contains: c => classes.has(c),
        toggle: (c, yes) => yes ? classes.add(c) : classes.delete(c)
      }
    });
  }
  return nodes.get(id);
}

const exam = id => ({
  id, name: '试卷 ' + id, status: 'active', questions: [{ question_id: 100 + id, score: 5 }]
});
const writes = [];
let token = 'a';
const API = {
  getUser: () => ({ role: 'teacher' }), getToken: () => token,
  questions: async () => ({ questions: [] }),
  examDetail: async id => exam(id),
  replaceExamQuestions: async (id, questions) => {
    writes.push([id, questions[0]?.question_id]);
    return { ...exam(id), questions };
  }
};
const location = { hash: '' };
const navigate = hash => { location.hash = hash; };
const window = { location, history: { replaceState: (_, title, hash) => navigate(hash) }, confirm: () => true };
const source = fs.readFileSync(path.join(__dirname, '../js/exam-form.js'), 'utf8');
const page = vm.runInNewContext(source + '\nExamFormPage', {
  API, document: { getElementById: el }, escapeHtml: String, window, navigate, app: { navigate }
});
function open(id) {
  navigate('#exam-form/' + id);
  return page.show(String(id));
}

(async () => {
  const first = deferred();
  API.examDetail = id => id === 5 ? first.promise : Promise.resolve(exam(id));
  const late = open(5);
  await open(6);
  first.resolve(exam(5));
  await late;
  assert.equal(el('examName').value, '试卷 6');
  await page.saveArrange();
  assert.deepEqual(writes, [[6, 106]]);

  const staleWrite = deferred();
  const replace = API.replaceExamQuestions;
  API.replaceExamQuestions = () => staleWrite.promise;
  const saving = page.saveArrange();
  assert.equal(el('examSaveBtn').disabled, true);
  const current = deferred();
  API.examDetail = () => current.promise;
  const loading = open(7);
  staleWrite.resolve(exam(6));
  await saving;
  assert.equal(el('examArrangeSaveBtn').disabled, true);
  API.replaceExamQuestions = replace;
  current.reject(new Error('断网'));
  await loading;
  await page.saveArrange();
  assert.equal(writes.length, 1);
  assert.equal(el('examArrangeSaveBtn').disabled, true);
  API.examDetail = async id => exam(id);
  await page.load();
  await page.saveArrange();
  assert.deepEqual(writes[1], [7, 107]);

  const delayed = deferred();
  API.createExam = () => delayed.promise;
  await open('new');
  el('examName').value = '新试卷';
  const creating = page.save();
  await open(8);
  delayed.resolve(exam(9));
  await creating;
  assert.equal(location.hash, '#exam-form/8');
  await page.saveArrange();
  assert.deepEqual(writes[2], [8, 108]);

  const staleError = deferred();
  API.updateExam = () => staleError.promise;
  const editing = page.save();
  await open(8);
  page.setScore(0, 20);
  staleError.reject(Object.assign(new Error('旧请求'), { code: 'EXAM_ARCHIVED' }));
  await editing;
  assert.match(el('examArrangeList').innerHTML, /value="20"/);
  token = 'b';
  await page.saveArrange();
  assert.equal(writes.length, 3);

  await open('new');
  el('examName').value = '新试卷';
  await page.save();
  assert.equal(location.hash, '#exam-form/9');
  assert.equal(el('examSaveBtn').disabled, false);
  API.setExamStatus = async (id, status) => ({ ...exam(id), status });
  await page.toggleStatus();
  assert.equal(el('examArrangeSaveBtn').disabled, true);
  await page.toggleStatus();
  assert.equal(el('examArrangeSaveBtn').disabled, false);
  console.log('PASS: exam editor ignores stale results and locks writes during load/save');
})().catch(error => { console.error(error); process.exitCode = 1; });
