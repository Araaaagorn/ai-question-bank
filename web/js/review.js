/* #submissions 为学生本人投稿，#review 为教师和管理员队列。详情按需读取原题快照。 */
const ReviewPage = (() => {
  const $ = (id) => document.getElementById(id);
  const labels = { pending: '待审核', approved: '已通过', rejected: '已驳回' };
  const validId = (id) => Number.isSafeInteger(id) && id > 0;
  let view;

  function errorMessage(e) {
    if (e.networkError) return '网络异常，请先在列表核实结果后再试。';
    return ({
      SUBMISSION_CLOSED: '该教师已关闭投稿。',
      DUPLICATE_WARNING: '发现相似题目，请重新提交并核对候选。',
      DUPLICATE_BLOCKED: '教师已禁止重复投稿，请修改后重试。',
      DUPLICATE_CONFIRMATION_INVALID: '查重确认已过期或内容有变，请重新提交并查重。',
      DUPLICATE_UNAVAILABLE: '查重服务暂不可用，稿件未保存，请稍后重试。',
      CONTENT_BLOCKED: '内容未通过安全检查，稿件未保存，请修改后再提交。',
      MODERATION_UNAVAILABLE: '安全检查暂不可用，稿件未保存，请稍后重试。',
      MODERATION_PENDING: '内容复核尚未完成，请稍后刷新。',
      SUBMISSION_VERSION_CONFLICT: '原题版本已变更，请重新核对原题。教师可驳回这份建议，让学生按最新版本重提。',
      SUBMISSION_ALREADY_REVIEWED: '该投稿已处理，请刷新查看最新状态。',
      SUBMISSION_NOT_EDITABLE: '仅已驳回的投稿允许重提。'
    })[e.code] || e.message || '请求失败，请重试。';
  }

  function active(state) {
    return state === view && state.token === API.getToken() &&
      !$('page-review').classList.contains('hidden');
  }

  function canReview(s) {
    const user = API.getUser();
    return user?.role === 'teacher' && user.id !== s.student_id && s.status === 'pending' &&
      (!s.target_teacher_id || user.id === s.target_teacher_id) &&
      (!s.moderation_status || s.moderation_status === 'approved');
  }

  function show({ mine = false, id = null } = {}) {
    const token = API.getToken();
    if (!token) return navigate('#login');
    const role = API.getUser()?.role;
    $('navbar').classList.remove('hidden');
    $('page-review').classList.remove('hidden');
    for (const page of ['login', 'register', 'questions', 'chat', 'question-submit']) {
      $('page-' + page).classList.add('hidden');
    }
    const allowed = mine ? role === 'student' : role === 'teacher' || role === 'admin';
    const previous = view?.token === token && view.mine === mine && (view.id || id);
    view = {
      mine, id, token, allowed, role,
      query: previous ? view.query : { page: 1, status: mine ? '' : 'pending', studentId: '' }
    };
    $('reviewTitle').textContent = id ? '投稿详情' : mine ? '我的投稿' : '审核学生投稿';
    $('reviewBack').href = id ? (mine ? '#submissions' : '#review') : '#questions';
    $('reviewBack').textContent = id ? '返回列表' : '返回题库';
    $('reviewFilters').classList.toggle('hidden', !!id || !allowed);
    $('reviewStudentFilter').classList.toggle('hidden', mine);
    $('reviewStudent').value = view.query.studentId;
    $('reviewPolicy').classList.toggle('hidden', !!id || role !== 'teacher' || !allowed);
    $('reviewPolicy').open = false;
    if (!id && allowed && role === 'teacher') policy();
    return load();
  }

  function showError(message) {
    $('reviewErrorText').textContent = message;
    $('reviewError').classList.remove('hidden');
  }

  async function load() {
    const state = view;
    const { mine, id, query } = state;
    const request = state.request = {};
    const current = () => active(state) && state.request === request;
    state.detail = null;
    $('reviewError').classList.add('hidden');
    $('reviewMsg').classList.add('hidden');
    $('reviewPager').classList.add('hidden');
    $('reviewLoading').classList.add('hidden');
    $('reviewList').innerHTML = '';
    if (!state.allowed || !active(state)) {
      showError(mine ? '仅学生可以查看本人投稿' : '仅教师或管理员可以查看审核队列');
      return;
    }
    for (const tab of ['All', 'Pending', 'Approved', 'Rejected']) {
      $('reviewTab' + tab).classList.toggle('active', (query.status || 'all') === tab.toLowerCase());
    }
    $('reviewLoading').classList.remove('hidden');
    try {
      if (id) {
        const { submission } = await API.submission(id);
        if (current()) renderDetail(submission);
      } else {
        const result = await API.submissions(query);
        if (!current()) return;
        const lastPage = Math.max(1, Math.ceil(result.total / result.page_size));
        if (!result.submissions.length && query.page > lastPage) {
          query.page = lastPage;
          return load();
        }
        renderList(result);
      }
    } catch (e) {
      if (current()) showError(errorMessage(e));
    } finally {
      if (current()) $('reviewLoading').classList.add('hidden');
    }
  }

  function switchStatus(status) {
    view.query.status = status;
    view.query.page = 1;
    return load();
  }

  function filterStudent() {
    if (view.mine) return;
    const value = $('reviewStudent').value;
    if (value && !validId(Number(value))) return showError('请填写有效的学生编号。');
    view.query.studentId = value ? String(Number(value)) : '';
    return switchStatus(view.query.status);
  }

  function move(delta) {
    view.query.page = Math.max(1, view.query.page + delta);
    return load();
  }

  /* 自动通过时没有审核人，原题归属不随审核人变化。 */
  function summary(s) {
    const status = labels[s.status] || '未知状态';
    const target = validId(s.target_question_id)
      ? `原题 #${s.target_question_id} · v${Number(s.base_question_version)}` : '新题';
    const route = validId(s.target_teacher_id) ? `指定教师 #${s.target_teacher_id}` : '公共队列';
    const reviewer = validId(s.reviewer_id) ? `审核教师 #${s.reviewer_id}`
      : s.status === 'approved' ? '自动通过' : '';
    const details = [route, reviewer, validId(s.owner_teacher_id) ? `归属 #${s.owner_teacher_id}` : ''];
    if (s.moderation_status) details.push('内容复核' + (s.moderation_status === 'pending' ? '中' :
      labels[s.moderation_status] || '中'));
    const link = validId(s.approved_question_id)
      ? `<a href="#chat/${s.approved_question_id}">查看入库题目 #${s.approved_question_id}</a>` : '';
    return `<div class="submission-meta">
      <span class="q-tag">${status}</span>
      <span>${target}</span>
      <span>学生 #${Number(s.student_id)} · 第 ${Number(s.attempt)} 轮</span>
      <span>${details.filter(Boolean).join(' · ')}</span>${link}
    </div>` + (s.review_comment ? `<p class="submission-comment">审核意见　${escapeHtml(s.review_comment)}</p>` : '');
  }

  function renderList({ submissions, total, page, page_size }) {
    const path = view.mine ? '#submissions/' : '#review/';
    $('reviewList').innerHTML = submissions.length
      ? submissions.filter((s) => validId(s.id)).map((s) =>
          `<article class="q-card">
            <a class="q-card-title" href="${path}${s.id}">#${s.id}　${escapeHtml(s.content)}</a>
            ${summary(s)}
            <a href="${path}${s.id}">${!view.mine && canReview(s) ? '查看并审核' : '查看详情'}</a>
          </article>`).join('')
      : '<p class="empty-state">暂无符合条件的投稿</p>';
    $('reviewCount').textContent = `共 ${total} 条 · 第 ${page} / ${Math.max(1, Math.ceil(total / page_size))} 页`;
    $('reviewPrev').disabled = page <= 1;
    $('reviewNext').disabled = page * page_size >= total;
    $('reviewPager').classList.toggle('hidden', !total);
  }

  /* 以字段作对照，换行及选项顺序保留。重提时也用此表展示最新原题。 */
  function comparison(base, proposed) {
    const fields = [
      ['题型', (q) => q.type === 'single_choice' ? '选择题' : '简答题'],
      ['题干', (q) => q.content],
      ['选项', (q) => (q.options || []).map((o) => o.label + '. ' + o.text).join('\n')],
      ['答案', (q) => q.answer],
      ['解析', (q) => q.analysis],
      ['知识点', (q) => (q.knowledge_points || []).join('，')]
    ];
    const header = '<th scope="col">字段</th>' + (base ? '<th scope="col">原题</th>' : '') +
      (proposed ? '<th scope="col">投稿内容</th>' : '');
    const rows = fields.map(([field, read]) => {
      const values = [base, proposed].filter(Boolean).map((q) => read(q) || '');
      const changed = values.length === 2 && values[0] !== values[1];
      const cells = values.map((value) => `<td>${escapeHtml(value || '—')}</td>`).join('');
      return `<tr${changed ? ' class="changed"' : ''}><th scope="row">${field}${changed ? ' *' : ''}</th>${cells}</tr>`;
    }).join('');
    return `<table class="submission-diff"><thead><tr>${header}</tr></thead><tbody>${rows}</tbody></table>` +
      (base && proposed ? '<p class="submission-hint">* 表示与原题不同的字段</p>' : '');
  }

  function renderDetail(s) {
    let actions = '';
    if (view.mine && (s.status === 'pending' || s.status === 'rejected')) {
      if (s.status === 'rejected') actions += '<button class="btn btn-primary" onclick="ReviewPage.edit()">修改并重提</button>';
      actions += '<button class="btn btn-danger" onclick="ReviewPage.withdraw()">撤回投稿</button>';
    } else if (!view.mine && canReview(s)) {
      const editButton = s.moderation_status
        ? '<span class="submission-hint">已复核的内容如需修改，请驳回重提。</span>'
        : '<button class="btn btn-secondary" onclick="ReviewPage.edit()">修改后通过</button>';
      actions = `<div class="form-group">
        <label for="reviewComment">审核意见</label>
        <textarea id="reviewComment" rows="2" placeholder="驳回时请说明修改建议"></textarea>
      </div>
      <button class="btn btn-primary" onclick="ReviewPage.review('approve')">通过</button>
      ${editButton}
      <button class="btn btn-danger" onclick="ReviewPage.review('reject')">驳回</button>`;
    } else if (!view.mine && s.status === 'pending') {
      actions = view.role === 'admin' ? '仅教师可执行审核操作。' +
        (s.moderation_status === 'pending' ? '<a href="#ai-admin">前往内容安全复核</a>' : '')
        : s.student_id === API.getUser().id ? '不能审核自己的投稿。' : '需先通过本轮内容复核。';
    }
    if (s.status === 'pending' && s.moderation_status === 'pending') {
      actions += '<p class="submission-hint">管理员复核通过后，仍需教师审核。</p>' +
        '<button type="button" class="btn btn-sm btn-secondary" onclick="ReviewPage.load()">刷新复核状态</button>';
    }
    view.detail = s;
    $('reviewList').innerHTML = `<article class="question-detail">
      <strong>投稿 #${Number(s.id)}</strong>${summary(s)}
      ${comparison(s.base_question, s)}
      <fieldset id="reviewActions">${actions}</fieldset>
    </article>`;
  }

  function edit() {
    const s = view.detail;
    if (!s || !active(view) || view.busy) return;
    if (view.mine ? s.status !== 'rejected' : !canReview(s) || s.moderation_status) return;
    return QuestionSubmitPage.show({ submission: s, comment: view.mine ? '' : $('reviewComment').value });
  }

  async function review(action) {
    const state = view;
    const s = state.detail;
    if (!s || !active(state) || state.busy || state.mine || !canReview(s)) return;
    const comment = $('reviewComment').value.trim();
    if (action === 'reject' && !comment) return showError('请填写驳回意见。');
    if (Array.from(comment).length > 1000) return showError('审核意见限 1000 字。');
    await perform(() => API.reviewSubmission(s.id, { action, comment, attempt: s.attempt }));
  }

  async function withdraw() {
    const s = view.detail;
    if (!s || !active(view) || view.busy || !view.mine || !['pending', 'rejected'].includes(s.status)) return;
    if (confirm('撤回后投稿将被删除，确定撤回？')) {
      await perform(() => API.withdrawSubmission(s.id, s.attempt, s.status), true);
    }
  }

  async function perform(send, withdrawing = false) {
    const state = view;
    const request = state.request;
    state.busy = true;
    $('reviewActions').disabled = true;
    $('reviewError').classList.add('hidden');
    try {
      const result = await send();
      if (!active(state) || request !== state.request) return;
      if (withdrawing) {
        state.detail = null;
        $('reviewList').innerHTML = '<a href="#submissions">返回我的投稿</a>';
        $('reviewMsg').textContent = '投稿已撤回。';
      } else {
        renderDetail(result.submission);
        $('reviewMsg').textContent = '审核结果已保存。';
      }
      $('reviewMsg').classList.remove('hidden');
    } catch (e) {
      if (!active(state) || request !== state.request) return;
      showError(errorMessage(e));
      $('reviewActions').disabled = false;
    } finally {
      state.busy = false;
    }
  }

  async function policy(payload) {
    const state = view;
    if (!active(state) || state.role !== 'teacher' || state.id) return;
    const fields = $('reviewPolicyFields');
    const msg = $('reviewPolicyMsg');
    fields.disabled = true;
    msg.textContent = payload ? '保存中…' : '加载中…';
    try {
      const result = payload ? await API.setSubmissionPolicy(payload) : await API.submissionPolicy();
      if (!active(state)) return;
      $('reviewAllow').checked = result.allow_submission;
      $('reviewRequire').checked = result.require_review;
      msg.classList.remove('is-error');
      msg.textContent = payload ? '设置已保存。' : '';
      fields.disabled = false;
    } catch (e) {
      if (!active(state)) return;
      msg.classList.add('is-error');
      msg.textContent = errorMessage(e) + ' 请重新打开审核页获取当前设置。';
    }
  }

  function savePolicy() {
    if ($('reviewPolicyFields').disabled) return;
    return policy({ allow_submission: $('reviewAllow').checked, require_review: $('reviewRequire').checked });
  }

  return { show, load, switchStatus, filterStudent, move, review, withdraw, edit, savePolicy,
    summary, comparison, errorMessage, canReview };
})();
