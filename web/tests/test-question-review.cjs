/* #28 前端验证：投稿/审核契约、回退策略、页面行为、路由集成 */
const fs = require('fs');
const path = require('path');
const webJs = (f) => fs.readFileSync(path.join(__dirname, '..', 'js', f), 'utf8');

let pass = 0, fail = 0;
function check(name, cond, detail) {
  if (cond) { pass++; console.log('PASS', name); }
  else { fail++; console.log('FAIL', name, detail === undefined ? '' : detail); }
}
const tick = () => new Promise((r) => setTimeout(r, 0));

/* ════════ Part 0：index.html 静态检查 ════════ */
{
  const html = fs.readFileSync(path.join(__dirname, '..', 'index.html'), 'utf8');
  const ids = [...html.matchAll(/\bid="([^"]+)"/g)].map((m) => m[1]);
  const seen = new Set();
  const dup = [];
  for (const id of ids) { if (seen.has(id)) dup.push(id); seen.add(id); }
  check('C0 index.html 无重复 id', dup.length === 0, '重复: ' + dup.join(','));
  for (const need of ['page-question-submit', 'page-review', 'questionSubmitNavBtn', 'reviewNavBtn',
    'qsContent', 'qsAnswer', 'qsAnalysis', 'qsKnowledge', 'qsOptionsContainer',
    'reviewTabPending', 'reviewTabRejected', 'reviewList', 'mySubmissionsNavBtn', 'reviewTabApproved',
    'reviewAllow', 'reviewRequire', 'qsTeacher', 'qsContext', 'qsComment', 'reviewPager']) {
    check('C0 元素 #' + need + ' 存在且唯一', ids.filter((x) => x === need).length === 1);
  }
}

/* ════════ Part A：api.js 契约与回退 ════════ */
(async () => {
  /* A1: 真实 403（student 查审核队列）原样抛出，不被 mock 掩盖 */
  globalThis.fetch = async () => ({ ok: false, status: 403, json: async () => ({ error: '仅教师和管理员可查看', code: 'FORBIDDEN' }) });
  eval(webJs('api.js') + ';globalThis.__API = API;');
  globalThis.__API.setAuth('t', { id: 3, username: 's', name: 's', role: 'student' });
  try {
    await globalThis.__API.questions({ status: 'pending' });
    check('A1 student 查队列 403 抛出', false, '未抛出');
  } catch (e) {
    check('A1 student 查队列 403 抛出且 status=403', e.status === 403, 'status=' + e.status);
  }

  /* A2: 真实 409（审核非 pending）原样抛出 */
  globalThis.fetch = async () => ({ ok: false, status: 409, json: async () => ({ error: '该题目不在待审核状态', code: 'QUESTION_NOT_PENDING' }) });
  eval(webJs('api.js') + ';globalThis.__API = API;');
  globalThis.__API.setAuth('t', { id: 2, role: 'teacher' });
  try {
    await globalThis.__API.reviewQuestion(1, 'approve');
    check('A2 审核 409 抛出', false, '未抛出');
  } catch (e) {
    check('A2 审核 409 抛出且 status=409', e.status === 409, 'status=' + e.status);
  }

  /* A3: 网络不可达 → 回退 mock */
  globalThis.fetch = async () => { throw new TypeError('Failed to fetch'); };
  eval(webJs('api.js') + ';globalThis.__API = API;');
  globalThis.__API.setAuth('t', { id: 2, role: 'teacher' });
  const list = await globalThis.__API.questions({ status: 'pending' });
  check('A3 网络错误回退 mock 队列', list && Array.isArray(list.questions), JSON.stringify(list).slice(0, 50));

  /* A4: 离线投稿契约：student → pending；teacher → active */
  globalThis.window = { location: { protocol: 'file:' } };
  eval(webJs('api.js') + ';globalThis.__API = API;');
  globalThis.__API.setAuth('t', { id: 3, role: 'student' });
  const submitted = await globalThis.__API.createQuestion({
    content: '学生投稿题', type: 'single_choice',
    options: [{ label: 'A', text: '1' }, { label: 'B', text: '2' }],
    answer: 'A', analysis: '', knowledge_points: ['投稿']
  });
  check('A4a 离线 student 投稿 → pending', submitted.question.status === 'pending', 'status=' + submitted.question.status);
  const activeList = await globalThis.__API.questions();
  check('A4b pending 题不出现在默认列表', !activeList.questions.some((q) => q.id === submitted.question.id));

  globalThis.__API.setAuth('t', { id: 2, role: 'teacher' });
  const created = await globalThis.__API.createQuestion({
    content: '教师建的题', type: 'short_answer', options: [], answer: '略', analysis: '', knowledge_points: []
  });
  check('A4c 离线 teacher 新增 → active', created.question.status === 'active', 'status=' + created.question.status);

  /* A5: 离线队列权限 */
  globalThis.__API.setAuth('t', { id: 3, role: 'student' });
  try {
    await globalThis.__API.questions({ status: 'pending' });
    check('A5a 离线 student 查队列被拒', false, '未抛出');
  } catch (e) {
    check('A5a 离线 student 查队列被拒且 403', e.status === 403, 'status=' + e.status);
  }
  globalThis.__API.setAuth('t', { id: 2, role: 'teacher' });
  const pending = await globalThis.__API.questions({ status: 'pending' });
  check('A5b teacher 待审队列含投稿题', pending.questions.some((q) => q.id === submitted.question.id));

  /* A6: 审核状态机 */
  const approved = await globalThis.__API.reviewQuestion(submitted.question.id, 'approve');
  check('A6a approve → active', approved.question.status === 'active', 'status=' + approved.question.status);
  try {
    await globalThis.__API.reviewQuestion(submitted.question.id, 'approve');
    check('A6b 重复审核被拒', false, '未抛出');
  } catch (e) {
    check('A6b 重复审核被拒且 409', e.status === 409, 'status=' + e.status);
  }

  /* 待审题必须由 student 投稿产生（teacher 建的直接 active） */
  globalThis.__API.setAuth('t', { id: 3, role: 'student' });
  const rej = await globalThis.__API.createQuestion({
    content: '将被驳回的题', type: 'short_answer', options: [], answer: 'x', analysis: '', knowledge_points: []
  });
  check('A6c student 投稿进入待审', rej.question.status === 'pending', 'status=' + rej.question.status);
  globalThis.__API.setAuth('t', { id: 2, role: 'teacher' });
  const rejected = await globalThis.__API.reviewQuestion(rej.question.id, 'reject');
  check('A6d 旧接口 reject → rejected', rejected.question.status === 'rejected');
  const rejectedList = await globalThis.__API.questions({ status: 'rejected' });
  check('A6d rejected 队列可见该题', rejectedList.questions.some((q) => q.id === rej.question.id));

  /* A7: 非法 action */
  try {
    await globalThis.__API.reviewQuestion(submitted.question.id, 'maybe');
    check('A7 非法 action 被拒', false, '未抛出');
  } catch (e) {
    check('A7 非法 action 被拒且 400', e.status === 400, 'status=' + e.status);
  }

  /* A8: 4745589 契约收口——admin 可查队列但不可审（POST /review 仅 teacher） */
  globalThis.__API.setAuth('t', { id: 3, role: 'student' });
  const adminPending = await globalThis.__API.createQuestion({
    content: 'admin 视角的待审题', type: 'short_answer', options: [], answer: 'x',
    analysis: '', knowledge_points: []
  });
  check('A8 前置 student 投稿进入待审', adminPending.question.status === 'pending');
  globalThis.__API.setAuth('t', { id: 1, role: 'admin' });
  const adminList = await globalThis.__API.questions({ status: 'pending' });
  check('A8a admin 可查看审核队列', Array.isArray(adminList.questions) && adminList.questions.length > 0);
  try {
    await globalThis.__API.reviewQuestion(adminPending.question.id, 'approve');
    check('A8b admin 审核被拒', false, '未抛出');
  } catch (e) {
    check('A8b admin 审核被拒且 403', e.status === 403, 'status=' + e.status);
  }

  await partB();
})();

/* ════════ Part B：页面行为 + 路由 ════════ */
async function partB() {
  delete globalThis.window;
  const elements = new Map();
  function makeEl(id) {
    const classes = new Set();
    const el = {
      id, value: '', textContent: '', disabled: false,
      children: [],
      classList: {
        add: (c) => classes.add(c), remove: (c) => classes.delete(c),
        toggle: (c, f) => { const on = f === undefined ? !classes.has(c) : !!f; if (on) classes.add(c); else classes.delete(c); },
        contains: (c) => classes.has(c)
      },
      isHidden: () => classes.has('hidden'),
      appendChild: (child) => { el.children.push(child); return child; },
      setAttribute(name, value) { el[name] = value; },
      focus() {},
      addEventListener: () => {}
    };
    let _innerHTML = '';
    Object.defineProperty(el, 'innerHTML', {
      get: () => _innerHTML,
      set: (v) => { _innerHTML = v; if (v === '') el.children.length = 0; }
    });
    return el;
  }
  globalThis.document = {
    readyState: 'loading',
    getElementById: (id) => { if (!elements.has(id)) elements.set(id, makeEl(id)); return elements.get(id); },
    querySelectorAll: () => [],
    createElement: () => makeEl('dyn'),
    addEventListener: () => {}
  };
  globalThis.window = { location: { hash: '' }, addEventListener: () => {} };

  globalThis.confirm = () => true;
  eval(webJs('api.js') + ';globalThis.API = API;');
  const as = (id, role) => API.setAuth('token-' + id, { id, role });
  const calls = [];
  const last = () => calls[calls.length - 1];
  const pending = {
    id: 7, student_id: 3, status: 'pending', attempt: 2,
    type: 'short_answer', content: '<script>x</script> 学生投稿题',
    knowledge_points: ['一元一次方程'], options: [], answer: '1', analysis: '解析'
  };
  const approved = { ...pending, status: 'approved', approved_question_id: 55, owner_teacher_id: 2 };
  const original = { id: 55, version: 5, type: 'short_answer', content: '<img>原题', answer: '2' };
  const suggestion = {
    ...pending, target_question_id: 55, base_question_version: 4, base_question: original,
    status: 'rejected', reviewer_id: 2, review_comment: '<b>请更正</b>'
  };
  let rows = [pending], detail = pending;
  let nextResponse = null;
  const ok = (payload) => ({ ok: true, status: 200, json: async () => payload });
  const failOnce = (status, code) => {
    nextResponse = () => ({ ok: false, status, json: async () => ({ error: '失败', code }) });
  };
  globalThis.fetch = async (url, opts) => {
    const path = url.replace('/api/v1/', '');
    const body = opts.body && JSON.parse(opts.body);
    const method = opts.method;
    calls.push({ path, method, body, auth: opts.headers.Authorization });
    if (nextResponse) {
      const send = nextResponse;
      nextResponse = null;
      return send();
    }
    if (path === 'questions' || path.startsWith('questions?')) return ok({ questions: [original], total: 1 });
    if (path === 'questions/55?include_version=1') return ok({ question: original });
    if (path === 'submission-teachers') return ok({ teachers: [
      { id: 2, display_name: '<img>老师', allow_submission: true, require_review: false },
      { id: 6, username: '老师乙', allow_submission: false, require_review: true }
    ] });
    if (path === 'teacher/submission-policy') return ok(body || { allow_submission: true, require_review: true });
    if (path.startsWith('submissions?')) {
      const page = Number(new URLSearchParams(path.split('?')[1]).get('page'));
      return ok({ submissions: rows, total: 21, page, page_size: 20 });
    }
    if (path === 'submissions/7' && method === 'GET') return ok({ submission: detail });
    if (path === 'submissions/7' && method === 'PUT') return ok({ submission: { ...pending, attempt: 3 } });
    if (/^submissions\/7\?attempt=2&status=(pending|rejected)$/.test(path) && method === 'DELETE') return ok({ status: 'ok' });
    if (path === 'submissions' && method === 'POST') return ok({ submission: body.target_teacher_id ? approved : pending });
    if (path === 'submissions/7/review' && method === 'POST') {
      return ok({ submission: body.action === 'approve' ? approved : suggestion });
    }
    throw new Error('未预期的请求 ' + method + ' ' + path);
  };
  globalThis.ChatPage = { show() {}, resetConversations() {}, sendMessage() {}, cancel() {} };
  globalThis.AuthPage = { show() {}, handleLogin() {} };
  globalThis.RegisterPage = { show() {}, handleRegister() {} };
  globalThis.TeacherApiPage = { show() {}, load() {}, save() {}, toggle() {} };
  eval(webJs('utils.js') + webJs('questions.js') + webJs('question-submit.js') + webJs('review.js') + webJs('app.js')
    + ';globalThis.__route = route; globalThis.__QS = QuestionSubmitPage; globalThis.__RP = ReviewPage;');
  const el = (id) => document.getElementById(id);
  const qs = globalThis.__QS;
  const rp = globalThis.__RP;
  const goto = async (hash) => {
    window.location.hash = hash;
    globalThis.__route();
    await tick();
  };
  const html = () => el('reviewList').innerHTML;
  const message = () => el('questionSubmitMsg').innerHTML;

  as(3, 'student');
  await goto('#questions');
  check('B1 学生可投稿、查看本人投稿、选择原题，审核入口隐藏',
    !el('questionSubmitNavBtn').isHidden() && !el('mySubmissionsNavBtn').isHidden() &&
    el('reviewNavBtn').isHidden() && el('questionsList').innerHTML.includes('#question-submit/55'));
  await goto('#review');
  check('B2 学生直达审核路由不可查看', el('reviewList').innerHTML === '' && /仅教师/.test(el('reviewErrorText').textContent));

  await goto('#question-submit');
  const menu = el('qsTeacher').innerHTML;
  check('B3 目标教师、公共队列、关闭策略及姓名转义', menu.includes('公共队列') && menu.includes('自动通过')
    && menu.includes('"6" disabled') && menu.includes('&lt;img&gt;'));
  el('qsContent').value = '我的题';
  el('qsAnswer').value = 'A';
  const beforeSubmit = calls.length;
  await Promise.all([qs.submit(), qs.submit()]);
  check('B4 公共队列只提交一次，不指定教师', calls.length === beforeSubmit + 1 && last().path === 'submissions' &&
    !('target_teacher_id' in last().body) && /等待教师审核/.test(message()));
  await goto('#question-submit');
  el('qsTeacher').value = '2';
  await qs.submit();
  check('B5 指定教师自动通过显示入库链接', last().body.target_teacher_id === 2 &&
    message().includes('自动通过') && message().includes('#chat/55'));
  await goto('#question-submit/55');
  check('B6 原题预填并展示版本', el('qsContent').value === original.content &&
    el('qsTeacherGroup').isHidden() && el('qsContext').innerHTML.includes('v5'));
  el('qsContent').value = '修正的题';
  failOnce(409, 'SUBMISSION_VERSION_CONFLICT');
  await qs.submit();
  check('B7 建议快照原题版本，冲突保留草稿', last().body.target_question_id === 55 &&
    last().body.base_question_version === 5 && !('target_teacher_id' in last().body) &&
    el('qsContent').value === '修正的题' && /版本/.test(el('questionSubmitError').textContent));
  nextResponse = () => { throw new TypeError('Failed to fetch'); };
  await qs.submit();
  check('B8 写请求断网不伪造成功', !el('questionSubmitError').isHidden() &&
    el('questionSubmitMsg').isHidden() && !el('questionSubmitBtn').disabled);

  const duplicate = (code = 'DUPLICATE_WARNING') => {
    const safety = { candidates: [{question_id: 55, content: '<img>相似题', score: 0.92}] };
    if (code === 'DUPLICATE_WARNING') safety.confirmation = 'one-time-token';
    nextResponse = () => ({ ok: false, status: 409, json: async () => ({code, safety}) });
  };
  const panel = () => el('questionSubmitForm').children.find(item => item.id === 'qsDuplicatePanel');
  duplicate('DUPLICATE_BLOCKED');
  await qs.submit();
  const blockedCount = calls.length;
  await qs.confirmDuplicate();
  check('B9 禁止重复时只有转义后的候选，无法确认绕过', panel().innerHTML.includes('92%') &&
    panel().innerHTML.includes('&lt;img&gt;') && !panel().innerHTML.includes('qsConfirmDuplicate') &&
    calls.length === blockedCount);
  qs.editDuplicate();
  duplicate();
  await qs.submit();
  check('B10 警告显示候选和确认入口，令牌不入 DOM', !panel().isHidden() &&
    panel().innerHTML.includes('qsConfirmDuplicate') && !panel().innerHTML.includes('one-time-token'));
  const beforeChanged = calls.length;
  el('qsContent').value = '修改后的题';
  await qs.confirmDuplicate();
  check('B11 内容变化不能重放旧确认', calls.length === beforeChanged &&
    !el('questionSubmitBtn').disabled && el('questionSubmitError').textContent.includes('查重'));
  duplicate();
  await qs.submit();
  const beforeConfirm = calls.length;
  await Promise.all([qs.confirmDuplicate(), qs.confirmDuplicate()]);
  check('B12 只发送一次确认，携带原题版本与一次性凭据', calls.length === beforeConfirm + 1 &&
    last().body.duplicate_confirmation === 'one-time-token' && last().body.target_question_id === 55 &&
    last().body.base_question_version === 5 && panel().isHidden());
  await goto('#question-submit');
  el('qsTeacher').value = '2';
  duplicate();
  await qs.submit();
  failOnce(409, 'DUPLICATE_CONFIRMATION_INVALID');
  await qs.confirmDuplicate();
  check('B13 过期确认允许重新查重且保留目标教师', last().body.target_teacher_id === 2 &&
    !el('questionSubmitBtn').disabled && el('questionSubmitError').textContent.includes('过期'));
  failOnce(422, 'CONTENT_BLOCKED');
  await qs.submit();
  check('B14 安全拦截显示未保存，不重用上次凭据', !last().body.duplicate_confirmation &&
    el('questionSubmitError').textContent.includes('未保存'));
  nextResponse = () => ok({submission: {...pending, moderation_status: 'pending'}});
  await qs.submit();
  check('B15 需要复核时不显示自动通过', /等待内容复核/.test(message()) && !/自动通过/.test(message()));

  rows = [pending, approved, suggestion];
  await goto('#submissions');
  check('C1 我的投稿不传 student_id，展示各状态、驳回意见、题目链接', last().path === 'submissions?page=1&page_size=20' &&
    last().auth === 'Bearer token-3' && /待审核/.test(html()) && /已通过/.test(html()) && /已驳回/.test(html()) &&
    html().includes('&lt;b&gt;请更正') && !html().includes('<script>') && html().includes('#chat/55'));
  await rp.move(1);
  check('C2 分页请求及页码', last().path.includes('page=2') && el('reviewNext').disabled && !el('reviewPrev').disabled);
  let resolveOld;
  nextResponse = () => new Promise((resolve) => { resolveOld = resolve; });
  const slow = rp.switchStatus('rejected');
  rows = [approved];
  await rp.switchStatus('approved');
  resolveOld(ok({ submissions: [suggestion], total: 1, page: 1, page_size: 20 }));
  await slow;
  check('C3 慢响应不覆盖最新筛选结果', /已通过/.test(html()) && !/已驳回/.test(html()));
  detail = approved;
  await goto('#submissions/7');
  check('C4 通过后不可撤回或重提', !html().includes('withdraw()') && !html().includes('edit()'));
  detail = suggestion;
  await goto('#submissions/7');
  check('C5 驳回可重提，展示意见和字段差异', html().includes('edit()') && html().includes('withdraw()') &&
    html().includes('changed') && html().includes('&lt;img&gt;原题') && !html().includes('<b>'));
  await rp.edit();
  check('C6 重新加载原题当前版本并保留上次建议', last().path === 'questions/55?include_version=1' &&
    el('qsContext').innerHTML.includes('原题已更新') && el('qsContent').value === suggestion.content);
  duplicate();
  await qs.submit();
  await qs.confirmDuplicate();
  check('C7 PUT 携带最新版本和轮次，不改归属及审核字段', last().method === 'PUT' && last().path === 'submissions/7' &&
    last().body.duplicate_confirmation === 'one-time-token' &&
    last().body.base_question_version === 5 && last().body.attempt === 2 &&
    !('target_teacher_id' in last().body || 'target_question_id' in last().body || 'review_comment' in last().body) &&
    message().includes('第 3 轮'));
  detail = pending;
  await goto('#submissions/7');
  check('C8 待审只可撤回', html().includes('withdraw()') && !html().includes('edit()'));
  failOnce(409, 'SUBMISSION_ALREADY_REVIEWED');
  await rp.withdraw();
  check('C9a 旧页撤回附带待审状态，竞争失败后不显示成功', last().method === 'DELETE' &&
    last().path === 'submissions/7?attempt=2&status=pending' && !el('reviewError').isHidden() && el('reviewMsg').isHidden());
  detail = suggestion;
  await rp.load();
  check('C9b 刷新后能读取刚下发的审核意见', html().includes('请更正'));
  await rp.withdraw();
  check('C9c 驳回后按最新状态撤回，成功后隐藏详情', last().method === 'DELETE' &&
    last().path === 'submissions/7?attempt=2&status=rejected' &&
    !html().includes('withdraw()') && /已撤回/.test(el('reviewMsg').textContent));
  failOnce(404, 'SUBMISSION_NOT_FOUND');
  await goto('#submissions/7');
  check('C10 他人或已撤回详情 404 无离线回退', !el('reviewError').isHidden() && !html());

  as(2, 'teacher');
  rows = [pending];
  await goto('#review');
  check('D1 教师可查队列、个人策略、建题，学生入口隐藏', !el('reviewNavBtn').isHidden() &&
    !el('questionSubmitNavBtn').isHidden() && el('mySubmissionsNavBtn').isHidden() &&
    !el('reviewPolicy').isHidden() && el('reviewRequire').checked &&
    html().includes('&lt;script&gt;') && html().includes('#review/7'));
  el('reviewRequire').checked = false;
  await rp.savePolicy();
  check('D2 PUT 保存教师策略', last().path === 'teacher/submission-policy' && last().method === 'PUT' &&
    last().body.allow_submission === true && last().body.require_review === false);
  el('reviewStudent').value = '3';
  await rp.filterStudent();
  check('D3 状态与学生筛选', last().path.includes('status=pending&student_id=3'));
  detail = { ...pending, moderation_status: 'pending' };
  await goto('#review/7');
  const beforeWait = calls.length;
  await rp.review('approve');
  check('D4 等待内容复核不允许操作', !html().includes('ReviewPage.review') &&
    html().includes('需先通过') && calls.length === beforeWait);
  detail = { ...pending, moderation_status: 'approved' };
  await goto('#review/7');
  check('D4b 已复核允许审核，不可直接修改内容', html().includes('ReviewPage.review') && !html().includes('ReviewPage.edit()'));
  detail = { ...pending, student_id: 2 };
  await goto('#review/7');
  check('D4c 角色变更后不可自审', html().includes('不能审核自己') && !html().includes('ReviewPage.review'));
  detail = pending;
  await goto('#review/7');
  check('D5 教师可审核或修改后通过', html().includes('通过') && html().includes('驳回') && html().includes('修改后通过'));
  el('reviewComment').value = '';
  await rp.review('reject');
  check('D6 驳回提示填写意见', /驳回意见/.test(el('reviewErrorText').textContent));
  el('reviewComment').value = '请更正';
  await rp.review('reject');
  check('D7 驳回携带意见和轮次', last().path === 'submissions/7/review' &&
    last().body.action === 'reject' && last().body.comment === '请更正' && last().body.attempt === 2 && html().includes('已驳回'));
  await goto('#review/7');
  el('reviewComment').value = '更正答案';
  await rp.edit();
  el('qsAnswer').value = '4';
  await qs.submit();
  check('D8 修改后通过为同一审核请求', last().path === 'submissions/7/review' && last().method === 'POST' &&
    last().body.question.answer === '4' && last().body.comment === '更正答案' && last().body.action === 'approve');
  await goto('#review/7');
  failOnce(409, 'SUBMISSION_ALREADY_REVIEWED');
  const beforeReview = calls.length;
  await Promise.all([rp.review('approve'), rp.review('approve')]);
  check('D9 重复点击只审核一次，409 可刷新', calls.length === beforeReview + 1 &&
    el('reviewErrorText').textContent.includes('已处理') && !el('reviewError').isHidden());
  await rp.load();
  await rp.review('approve');
  check('D10 普通通过无修改载荷，显示题目链接', !('question' in last().body) && html().includes('#chat/55'));

  as(1, 'admin');
  await goto('#review');
  check('E1 管理员可见队列但不可配置策略', !el('reviewNavBtn').isHidden() &&
    el('reviewPolicy').isHidden() && html().includes('学生投稿题') && !html().includes('查看并审核'));
  await goto('#review/7');
  const beforeAdmin = calls.length;
  await rp.review('approve');
  check('E2 管理员详情只读，直接调用也不发送审核', html().includes('仅教师可执行') &&
    !html().includes('ReviewPage.review(') && beforeAdmin === calls.length);
  detail = { ...pending, moderation_status: 'pending' };
  await goto('#review/7');
  check('E2b 管理员可从投稿跳到复核入口', html().includes('#ai-admin') && html().includes('刷新复核状态'));
  await goto('#questions');
  check('E3 跨页后编辑器和详情均隐藏', el('page-review').isHidden() && el('page-question-submit').isHidden());
  console.log('\n结果：' + pass + ' 通过 / ' + fail + ' 失败');
  process.exit(fail ? 1 : 0);
}
