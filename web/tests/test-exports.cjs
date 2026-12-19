/* web/tests/test-exports.cjs —— 批量导出页与 api.js 作业契约（工作包 E 批次 3）
 *
 * 覆盖：
 *   C0  index.html 结构（页面/开关/导航/脚本引入，id 唯一）
 *   A   api.js 作业契约（POST/GET/retry/下载 + 错误码 + 离线演示状态机）
 *   B   ExportsPage 行为（选择、创建、轮询渲染、下载、重试、错误文案）
 */
const fs = require('fs');
const path = require('path');
const webJs = (f) => fs.readFileSync(path.join(__dirname, '..', 'js', f), 'utf8');

let pass = 0, fail = 0;
function check(name, cond, detail) {
  if (cond) { pass++; console.log('PASS', name); }
  else { fail++; console.log('FAIL', name, detail === undefined ? '' : detail); }
}
const tick = () => new Promise((r) => setTimeout(r, 0));

/* ════════ C0：index.html 结构 ════════ */
{
  const html = fs.readFileSync(path.join(__dirname, '..', 'index.html'), 'utf8');
  check('C0 批量导出页存在', /<div id="page-exports"/.test(html));
  check('C0 引入 exports.js', /src="\/js\/exports\.js"/.test(html));
  check('C0 导航含批量导出入口', /id="exportsNavBtn"/.test(html) && /app\.openExports\(\)/.test(html));
  check('C0 单卷导出含 AI 解答开关', /id="examExportAI"/.test(html));
  check('C0 批量页含 AI 解答开关', /id="exportsAI"/.test(html));
  check('C0 批量页四格式选项', ['pdf', 'markdown', 'latex', 'docx'].every((f) =>
    new RegExp('<option value="' + f + '"[^>]*>').test(html)));

  const ids = ['page-exports', 'exportsFormat', 'exportsOptions', 'exportsAnswers', 'exportsAnalysis',
    'exportsAI', 'exportsCreateBtn', 'exportsExamList', 'exportsJob', 'exportsJobTitle',
    'exportsRefreshBtn', 'exportsRetryBtn', 'exportsNewBtn', 'exportsJobMsg', 'exportsPickerMsg',
    'exportsLoading', 'exportsError', 'exportsErrorText', 'examExportAI', 'exportsNavBtn'];
  for (const id of ids) {
    const count = (html.match(new RegExp('id="' + id + '"', 'g')) || []).length;
    check('C0 id 唯一：' + id, count === 1, 'count=' + count);
  }
}

/* ════════ Part A：api.js 作业契约（真实 fetch mock） ════════ */
(async () => {
  let lastFetch = null;
  globalThis.fetch = async (url, opts) => {
    lastFetch = { url: String(url), opts: opts || {} };
    return {
      ok: true, status: 200,
      headers: { get: (h) => h === 'Content-Disposition' ? 'attachment; filename="exam-1.md"' : null },
      json: async () => ({ export_job: { job_id: 'f81d4fae', status: 'pending', items: [] } }),
      blob: async () => new Blob(['# mock'])
    };
  };
  eval(webJs('api.js') + ';globalThis.__API = API;');
  globalThis.__API.setAuth('t', { id: 2, username: 'teacher', name: '张老师', role: 'teacher' });
  const A = globalThis.__API;

  /* A1: 创建 → POST /exports，body 与解析 */
  const created = await A.createExportJob({ exam_ids: [1, 2], format: 'markdown', ai: true });
  check('A1a 创建调用 POST /exports', lastFetch.opts.method === 'POST' && /\/exports$/.test(lastFetch.url), lastFetch.url);
  check('A1b 请求体含 exam_ids 与 ai', JSON.parse(lastFetch.opts.body).exam_ids.join() === '1,2' &&
    JSON.parse(lastFetch.opts.body).ai === true, lastFetch.opts.body);
  check('A1c 解析 export_job', created.export_job && created.export_job.job_id === 'f81d4fae');

  /* A2: 查询 → GET /exports/{job_id} */
  await A.getExportJob('f81d4fae');
  check('A2 查询调用 GET /exports/{job_id}', lastFetch.opts.method === 'GET' && /\/exports\/f81d4fae$/.test(lastFetch.url), lastFetch.url);

  /* A3: 重试 body 语义（子集带 body；全部失败卷不带） */
  await A.retryExportJob('f81d4fae', [2]);
  check('A3a 子集重试带 exam_ids', JSON.parse(lastFetch.opts.body).exam_ids.join() === '2', lastFetch.opts.body);
  await A.retryExportJob('f81d4fae', null);
  check('A3b 全部重试无 body', lastFetch.opts.body === undefined, String(lastFetch.opts.body));

  /* A4: 下载 → 文件 fetch（带 token + 文件名解析） */
  const file = await A.downloadExportJobFile('f81d4fae', 1);
  check('A4a 下载调用 GET /exports/{job}/files/{exam}', /\/exports\/f81d4fae\/files\/1$/.test(lastFetch.url), lastFetch.url);
  check('A4b 下载携带 token', /Bearer t/.test(lastFetch.opts.headers.Authorization || ''), JSON.stringify(lastFetch.opts.headers));
  check('A4c 返回 blob 与文件名', file.filename === 'exam-1.md' && (await file.blob.text()) === '# mock');

  /* A5: 错误码透传（409 未就绪 / 404 作业不存在） */
  globalThis.fetch = async () => ({
    ok: false, status: 409,
    json: async () => ({ error: '该卷尚未生成完成', code: 'EXPORT_ITEM_NOT_READY' }),
    blob: async () => new Blob()
  });
  try {
    await A.downloadExportJobFile('f81d4fae', 2);
    check('A5 409 抛出且 code 正确', false, '未抛出');
  } catch (e) {
    check('A5 409 抛出且 code 正确', e.status === 409 && e.code === 'EXPORT_ITEM_NOT_READY', e.status + '/' + e.code);
  }

  /* A6: 断网回退离线演示：创建 → 轮询推进 → 下载（状态机） */
  globalThis.fetch = async () => { throw new TypeError('Failed to fetch'); };
  eval(webJs('api.js') + ';globalThis.__API = API;');
  globalThis.__API.setAuth('t', { id: 2, role: 'teacher' });
  const B = globalThis.__API;
  const job = (await B.createExportJob({ exam_ids: [1, 2], format: 'markdown', answers: false, ai: true })).export_job;
  check('A6a 离线创建返回作业视图', job.job_id && job.status === 'pending' && job.items.length === 2, JSON.stringify(job));
  check('A6b 选项快照归一化', job.options.answers === false && job.options.ai === true, JSON.stringify(job.options));
  const step1 = (await B.getExportJob(job.job_id)).export_job;
  check('A6c 第一次轮询推进一卷', step1.items.filter((it) => it.status === 'succeeded').length === 1, JSON.stringify(step1.items));
  const step2 = (await B.getExportJob(job.job_id)).export_job;
  check('A6d 第二次轮询后作业完成', step2.status === 'completed' &&
    step2.items.every((it) => it.status === 'succeeded'), JSON.stringify(step2.items));
  const offlineFile = await B.downloadExportJobFile(job.job_id, 1);
  check('A6e 离线下载返回文件', offlineFile.filename === 'exam-1.md' && (await offlineFile.blob.text()).length > 0, offlineFile.filename);

  /* A7: 离线校验（空列表 / 非法格式） */
  try {
    await B.createExportJob({ exam_ids: [], format: 'markdown' });
    check('A7a 空 exam_ids 被拒', false, '未抛出');
  } catch (e) {
    check('A7a 空 exam_ids 被拒', e.status === 400 && e.code === 'EXPORT_INVALID_REQUEST', e.code);
  }
  try {
    await B.createExportJob({ exam_ids: [1], format: 'doc' });
    check('A7b 非法格式被拒', false, '未抛出');
  } catch (e) {
    check('A7b 非法格式被拒', e.status === 400 && e.code === 'EXPORT_UNSUPPORTED_FORMAT', e.code);
  }

  await partB();
})();

/* ════════ Part B：ExportsPage 行为（DOM stub + API stub） ════════ */
async function partB() {
  const elements = new Map();
  function makeEl(id) {
    const classes = new Set(['hidden']);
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
  const checks = []; /* .export-exam-check 复选框池（querySelectorAll 返回） */
  globalThis.document = {
    readyState: 'loading',
    getElementById: (id) => { if (!elements.has(id)) elements.set(id, makeEl(id)); return elements.get(id); },
    querySelectorAll: (sel) => sel === '.export-exam-check' ? checks.slice() : [],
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

  let currentUser = { id: 2, role: 'teacher' };
  let createCall = null;
  let getCall = null;
  let retryCall = null;
  let downloadCall = null;
  let pollCount = 0;
  globalThis.API = {
    getToken: () => 'tok',
    getUser: () => currentUser,
    exams: () => Promise.resolve([
      { id: 1, name: '期中数学测验', description: '', status: 'active', question_count: 2 },
      { id: 2, name: '物理随堂小测', description: '', status: 'archived', question_count: 1 }
    ]),
    createExportJob: (payload) => {
      createCall = payload;
      return Promise.resolve({
        export_job: {
          job_id: 'ab12cd34ef56', status: 'pending', format: payload.format,
          options: {}, items: [
            { exam_id: 1, status: 'pending' },
            { exam_id: 2, status: 'pending' }
          ]
        }
      });
    },
    getExportJob: (jobId) => {
      getCall = jobId; pollCount++;
      return Promise.resolve({
        export_job: {
          job_id: jobId, status: 'completed', format: 'markdown',
          options: {}, items: [
            { exam_id: 1, status: 'succeeded', filename: 'exam-1.md', bytes: 128 },
            { exam_id: 2, status: 'failed', code: 'EXPORT_FORBIDDEN' }
          ]
        }
      });
    },
    retryExportJob: (jobId, examIds) => {
      retryCall = { jobId, examIds };
      return Promise.resolve({ export_job: { job_id: jobId, status: 'pending', items: [{ exam_id: 2, status: 'pending' }] } });
    },
    downloadExportJobFile: (jobId, examId) => {
      downloadCall = { jobId, examId };
      return Promise.resolve({ blob: new Blob(['# 期中数学测验']), filename: 'exam-1.md' });
    }
  };

  eval(webJs('utils.js') + webJs('exports.js') + ';globalThis.__EP = ExportsPage;');
  const EP = globalThis.__EP;
  const el = (id) => elements.get(id) || globalThis.document.getElementById(id);

  /* B1: show → 页面可见、加载试卷列表 */
  EP.show();
  await tick(); await tick();
  check('B1a 批量导出页可见', !el('page-exports').isHidden());
  check('B1b 渲染试卷勾选列表', /期中数学测验/.test(el('exportsExamList').innerHTML) &&
    /物理随堂小测/.test(el('exportsExamList').innerHTML), el('exportsExamList').innerHTML);

  /* B2: 未勾选 → 提示且不调用 API */
  createCall = null;
  await EP.create();
  check('B2a 未勾选提示至少一份', /至少一份/.test(el('exportsPickerMsg').textContent), el('exportsPickerMsg').textContent);
  check('B2b 未勾选不创建作业', createCall === null, JSON.stringify(createCall));

  /* B3: 勾选两卷 + 选项 → 创建载荷正确（含 ai） */
  checks.length = 0;
  checks.push({ checked: true, value: '1' }, { checked: true, value: '2' });
  el('exportsFormat').value = 'markdown';
  el('exportsOptions').checked = true;
  el('exportsAnswers').checked = false;
  el('exportsAnalysis').checked = true;
  el('exportsAI').checked = true;
  await EP.create();
  check('B3a 创建载荷 exam_ids 升序', createCall && createCall.exam_ids.join() === '1,2', JSON.stringify(createCall));
  check('B3b 创建载荷含格式与开关', createCall && createCall.format === 'markdown' &&
    createCall.options === true && createCall.answers === false &&
    createCall.analysis === true && createCall.ai === true, JSON.stringify(createCall));
  check('B3c 切换到作业视图', el('exportsPicker').isHidden() && !el('exportsJob').isHidden());
  check('B3d 作业标题含 job_id 前缀', /ab12cd34/.test(el('exportsJobTitle').textContent), el('exportsJobTitle').textContent);

  /* B4: 轮询渲染 → succeeded 项可下载、failed 项可重试 */
  await EP.refresh();
  check('B4a 查询走当前 job_id', getCall === 'ab12cd34ef56', getCall);
  check('B4b 渲染成功项与失败项', /已生成/.test(el('exportsItems').innerHTML) &&
    /失败/.test(el('exportsItems').innerHTML) &&
    /策略禁止导出/.test(el('exportsItems').innerHTML), el('exportsItems').innerHTML);
  check('B4c 完成态提示且重试全部可见', /已完成/.test(el('exportsJobMsg').textContent) && !el('exportsRetryBtn').isHidden());
  downloads.length = 0;
  await EP.download(1);
  check('B4d 下载调用 API 并触发浏览器下载', downloadCall && downloadCall.examId === 1 && downloads.length === 1,
    JSON.stringify(downloadCall) + ' downloads=' + downloads.length);
  check('B4e 下载成功提示含文件名', /exam-1\.md/.test(el('exportsJobMsg').textContent), el('exportsJobMsg').textContent);

  /* B5: 重试（单项子集 / 全部失败卷） */
  retryCall = null;
  await EP.retryItem(2);
  check('B5a 单卷重试带子集', retryCall && retryCall.jobId === 'ab12cd34ef56' &&
    retryCall.examIds && retryCall.examIds.join() === '2', JSON.stringify(retryCall));
  retryCall = null;
  await EP.retryAll();
  check('B5b 全部重试无子集', retryCall && retryCall.examIds === null, JSON.stringify(retryCall));

  /* B6: 查询 404 → 友好文案 */
  globalThis.API.getExportJob = () => Promise.reject({ status: 404, code: 'EXPORT_JOB_NOT_FOUND', message: '导出作业不存在或已过期' });
  await EP.refresh();
  check('B6 404 显示友好文案', /不存在或已过期/.test(el('exportsJobMsg').textContent), el('exportsJobMsg').textContent);

  /* B7: reset → 回到选择视图 */
  EP.reset();
  check('B7 重置回到选择视图', !el('exportsPicker').isHidden() && el('exportsJob').isHidden());

  console.log('\n结果：' + pass + ' 通过 / ' + fail + ' 失败');
  process.exit(fail ? 1 : 0);
}
