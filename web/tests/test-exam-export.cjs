/* 试卷导出前端验证：api 层（导出/策略契约与回退）+ 浏览页 UI 行为
 * 加载真实 web/js/{utils,api,exams}.js + stub fetch/DOM */
const fs = require('fs');
const path = require('path');
const webJs = (f) => fs.readFileSync(path.join(__dirname, '..', 'js', f), 'utf8');

let pass = 0, fail = 0;
function check(name, cond, detail) {
  if (cond) { pass++; console.log('PASS', name); }
  else { fail++; console.log('FAIL', name, detail === undefined ? '' : detail); }
}
const tick = () => new Promise((r) => setTimeout(r, 0));

/* ════════ Part A：api.js 导出契约 ════════ */
(async () => {
  /* A1: 真实 403 EXPORT_FORBIDDEN 原样抛出，不被 mock 掩盖 */
  globalThis.fetch = async () => ({
    ok: false, status: 403,
    json: async () => ({ error: '该试卷不允许导出', code: 'EXPORT_FORBIDDEN' })
  });
  eval(webJs('api.js') + ';globalThis.__API = API;');
  globalThis.__API.setAuth('t', { id: 3, username: 's', name: 's', role: 'student' });
  try {
    await globalThis.__API.exportExam(1, 'pdf', {});
    check('A1 真实 403 导出抛出', false, '未抛出');
  } catch (e) {
    check('A1 真实 403 导出抛出且 code=EXPORT_FORBIDDEN', e.code === 'EXPORT_FORBIDDEN' && e.status === 403, e.code + '/' + e.status);
  }

  /* A2: 网络错误 → 回退 mock（markdown 内容含题干与文件名） */
  globalThis.fetch = async () => { throw new TypeError('Failed to fetch'); };
  eval(webJs('api.js') + ';globalThis.__API = API;');
  globalThis.__API.setAuth('t', { id: 2, role: 'teacher' });
  const md = await globalThis.__API.exportExam(1, 'markdown', {});
  const text = await md.blob.text();
  check('A2a 网络错误回退 mock 导出', !!md.filename && md.filename === 'exam-1.md', md.filename);
  check('A2b markdown 含试卷名与题干', text.includes('期中数学测验') && text.includes('解方程'), text.slice(0, 60));

  /* A3: 开关语义（options=false 时无选项行；answers=false 无答案） */
  const noOpt = await globalThis.__API.exportExam(1, 'markdown', { options: false, answers: false, analysis: false });
  const noText = await noOpt.blob.text();
  check('A3a options=false 不输出选项', !/^\s+- A\./m.test(noText) && !noText.includes('- A. 2'), noText.slice(0, 80));
  check('A3b answers=false 不输出答案', !noText.includes('答案：'), noText.slice(0, 80));

  /* A4: 非法格式 */
  try {
    await globalThis.__API.exportExam(1, 'word', {});
    check('A4 非法格式被拒', false, '未抛出');
  } catch (e) {
    check('A4 非法格式被拒且 400', e.status === 400 && e.code === 'EXPORT_UNSUPPORTED_FORMAT', e.status + '/' + e.code);
  }

  /* A5: 策略默认值与读写 */
  const policy = await globalThis.__API.exportPolicy(1);
  check('A5a 策略默认 allow_export/allow_answers', policy.export_policy.allow_export === true && policy.export_policy.allow_answers === true);
  check('A5b capabilities 四格式且 ai_answer=true（E1 已接入）', Array.isArray(policy.capabilities.formats) && policy.capabilities.formats.length === 4 && policy.capabilities.ai_answer === true);

  const updated = await globalThis.__API.updateExportPolicy(1, { allow_export: false });
  check('A5c PUT 部分更新（仅 allow_export）', updated.export_policy.allow_export === false && updated.export_policy.allow_answers === true);

  /* A6: 策略生效——非归属方导出被拒（teacher id=2 是卷主，换 student） */
  globalThis.__API.setAuth('t', { id: 3, role: 'student' });
  try {
    await globalThis.__API.exportExam(1, 'markdown', {});
    check('A6 非归属方导出被策略拒绝', false, '未抛出');
  } catch (e) {
    check('A6 非归属方导出被策略拒绝且 403', e.status === 403 && e.code === 'EXPORT_FORBIDDEN', e.status + '/' + e.code);
  }

  /* A7: student 不可写策略；非布尔被拒 */
  try {
    await globalThis.__API.updateExportPolicy(1, { allow_export: true });
    check('A7a student 写策略被拒', false, '未抛出');
  } catch (e) {
    check('A7a student 写策略被拒且 403', e.status === 403, e.status);
  }
  globalThis.__API.setAuth('t', { id: 2, role: 'teacher' });
  try {
    await globalThis.__API.updateExportPolicy(1, { allow_export: 'yes' });
    check('A7b 非布尔值被拒', false, '未抛出');
  } catch (e) {
    check('A7b 非布尔值被拒且 400', e.status === 400, e.status);
  }

  await partB();
})();

/* ════════ Part B：浏览页 UI 行为 ════════ */
async function partB() {
  delete globalThis.window;
  const elements = new Map();
  function makeEl(id) {
    const classes = new Set();
    const el = {
      id, value: '', textContent: '', innerHTML: '', disabled: false, checked: false,
      href: '', download: '',
      children: [],
      classList: {
        add: (c) => classes.add(c), remove: (c) => classes.delete(c),
        toggle: (c, f) => { const on = f === undefined ? !classes.has(c) : !!f; if (on) classes.add(c); else classes.delete(c); },
        contains: (c) => classes.has(c)
      },
      isHidden: () => classes.has('hidden'),
      appendChild: (child) => { el.children.push(child); return child; },
      addEventListener: () => {}, click: () => {}, remove: () => {}
    };
    return el;
  }
  globalThis.document = {
    readyState: 'loading',
    getElementById: (id) => { if (!elements.has(id)) elements.set(id, makeEl(id)); return elements.get(id); },
    querySelectorAll: () => [],
    createElement: () => makeEl('dyn'),
    body: makeEl('body'),
    addEventListener: () => {}
  };
  const downloads = [];
  globalThis.window = {
    location: { hash: '' }, addEventListener: () => {},
    URL: {
      createObjectURL: (blob) => { downloads.push(blob); return 'blob:mock-' + downloads.length; },
      revokeObjectURL: () => {}
    }
  };

  let currentUser = null;
  let exportCall = null;
  let policyCall = null;
  let putPolicy = null;
  globalThis.API = {
    getToken: () => 'tok',
    getUser: () => currentUser,
    setAuth: () => {}, clearAuth: () => {},
    exams: () => Promise.resolve({ exams: [] }),
    examDetail: (id) => Promise.resolve({ id: Number(id), name: '期中卷', description: '', status: 'active', teacher_id: 2, questions: [] }),
    exportExam: (id, format, opts) => { exportCall = { id, format, opts }; return Promise.resolve({ blob: new Blob(['x']), filename: 'exam-' + id + '.md' }); },
    exportPolicy: (id) => { policyCall = id; return Promise.resolve({ export_policy: { allow_export: true, allow_answers: true }, capabilities: { formats: ['pdf', 'markdown', 'latex', 'docx'], ai_answer: true } }); },
    updateExportPolicy: (id, payload) => { putPolicy = { id, payload }; return Promise.resolve({ export_policy: payload, capabilities: { formats: [], ai_answer: true } }); }
  };
  globalThis.ChatPage = { show() {}, resetConversations() {} };
  globalThis.AuthPage = { show() {} };
  globalThis.RegisterPage = { show() {} };
  globalThis.TeacherApiPage = { show() {} };
  globalThis.QuestionSubmitPage = { show() {} };
  globalThis.ReviewPage = { show() {} };
  globalThis.ExamFormPage = { show() {} };
  globalThis.navigate = () => {};

  eval(webJs('utils.js') + webJs('exams.js') + webJs('app.js')
    + ';globalThis.__VP = ExamViewPage;');
  const VP = globalThis.__VP;
  const el = (id) => elements.get(id) || globalThis.document.getElementById(id);

  /* B1: student 浏览——导出区可见、策略区隐藏 */
  currentUser = { id: 3, role: 'student' };
  VP.show(1);
  await tick(); await tick();
  check('B1a 导出区对 student 可见', !el('examExportSection').isHidden());
  check('B1b 策略区对 student 隐藏', el('examPolicySection').isHidden());
  check('B1c student 读取导出策略', policyCall === 1, 'policyCall=' + policyCall);
  const readPolicy = globalThis.API.exportPolicy;
  const blockedPolicy = { export_policy: { allow_export: false, allow_answers: true } };
  const answers = ['examExportAnswers', 'examExportAnalysis', 'examExportAI'];
  globalThis.API.exportPolicy = async () => ({ export_policy: { allow_export: true, allow_answers: false } });
  await VP.load();
  check('B1d 禁止答案时三项取消勾选并锁定', answers.every(id => el(id).disabled && !el(id).checked));
  check('B1e 学生仍可导出题目和选项且看到原因', !el('examExportBtn').disabled &&
    !el('examExportOptions').disabled && /仅允许/.test(el('examExportMsg').textContent));
  await VP.export();
  check('B1f 下载参数主动排除答案、解析和 AI', exportCall && ['answers', 'analysis', 'ai'].every(k => exportCall.opts[k] === false));
  exportCall = null;
  globalThis.API.exportPolicy = async () => blockedPolicy;
  await VP.load();
  await VP.export();
  await VP.savePolicy();
  check('B1g 禁止导出时显示原因且不发请求', el('examExportBtn').disabled && el('examExportFormat').disabled &&
    /未开放/.test(el('examExportMsg').textContent) && exportCall === null && putPolicy === null);
  globalThis.API.exportPolicy = async () => { throw new Error('网络异常'); };
  await VP.load();
  check('B1h 读取失败时拒绝下载且提示重试', el('examExportBtn').disabled && /重试/.test(el('examExportMsg').textContent));
  let settle;
  globalThis.API.exportPolicy = () => new Promise(resolve => { settle = resolve; });
  VP.show(2);
  await tick();
  check('B1i 读取期间禁用导出', el('examExportBtn').disabled);
  globalThis.API.exportPolicy = readPolicy;
  VP.show(1);
  await tick();
  settle(blockedPolicy);
  await tick();
  check('B1j 旧卷迟到响应无法覆盖当前策略', !el('examExportBtn').disabled && el('examExportAnswers').checked);

  /* B2: 归属 teacher 浏览——策略区可见并填充 */
  currentUser = { id: 2, role: 'teacher' };
  VP.show(1);
  await tick(); await tick(); await tick();
  check('B2a 策略区对归属 teacher 可见', !el('examPolicySection').isHidden());
  check('B2b 策略默认勾选', el('examPolicyAllowExport').checked === true);

  /* B3: 导出按钮 → 调 API → 触发下载 */
  downloads.length = 0;
  el('examExportFormat').value = 'pdf';
  el('examExportOptions').checked = true;
  el('examExportAnswers').checked = false;
  el('examExportAI').checked = true; /* E1：AI 解答开关（批次 3） */
  await VP.export();
  check('B3a 导出调用 API.exportExam(1, pdf)', exportCall && exportCall.id === 1 && exportCall.format === 'pdf', JSON.stringify(exportCall));
  check('B3b 开关传参正确（answers=false）', exportCall.opts.answers === false, JSON.stringify(exportCall.opts));
  check('B3b2 AI 解答开关传参（ai=true）', exportCall.opts.ai === true, JSON.stringify(exportCall.opts));
  check('B3c 触发浏览器下载', downloads.length === 1, 'downloads=' + downloads.length);
  check('B3d 成功提示含文件名', /exam-1\.pdf/.test(el('examExportMsg').textContent) || /exam-1\.md/.test(el('examExportMsg').textContent), el('examExportMsg').textContent);

  /* B4: 保存策略 → PUT */
  el('examPolicyAllowExport').checked = false;
  await VP.savePolicy();
  check('B4 保存策略调用 PUT', putPolicy && putPolicy.id === 1 && putPolicy.payload.allow_export === false, JSON.stringify(putPolicy));
  globalThis.API.exportPolicy = async () => blockedPolicy;
  await VP.load();
  check('B4b 关闭非归属方导出不影响卷主', !el('examPolicyAllowExport').checked && !el('examExportBtn').disabled);
  currentUser = { id: 3, role: 'student' };
  globalThis.API.exportPolicy = readPolicy;
  await VP.load();
  check('B4c 从卷主切回学生隐藏策略编辑器', el('examPolicySection').isHidden() && el('examPolicySaveBtn').disabled);

  /* B5: 导出失败（403）显示文案 */
  globalThis.API.exportExam = () => Promise.reject({ status: 403, code: 'EXPORT_FORBIDDEN', message: '该试卷不允许导出' });
  await VP.export();
  check('B5 403 显示友好文案', /不允许导出/.test(el('examExportMsg').textContent), el('examExportMsg').textContent);
  check('B5b 权限收紧后锁定导出', el('examExportBtn').disabled);

  console.log('\n结果：' + pass + ' 通过 / ' + fail + ' 失败');
  process.exit(fail ? 1 : 0);
}
