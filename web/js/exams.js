/* ── 试卷列表与浏览 ──
 *
 * 契约：docs/exams.md
 *   GET /api/v1/exams        列表（admin 全部 / teacher 本人 / student 仅 active）
 *   GET /api/v1/exams/{id}   详情（含内联题目，按 position 升序）
 *
 * 浏览页对 student 只读；teacher/admin 可进入编辑页。
 */
const ExamsPage = (() => {
  const $ = (id) => document.getElementById(id);

  const STATUS_LABEL = { active: '进行中', archived: '已归档' };

  function canEdit() {
    const user = API.getUser();
    return !!user && (user.role === 'teacher' || user.role === 'admin');
  }

  function show() {
    ['page-login', 'page-register', 'page-questions', 'page-chat', 'page-teacher-api',
      'page-exam', 'page-exam-form'].forEach((id) => {
      const el = $(id);
      if (el) el.classList.add('hidden');
    });
    $('navbar').classList.remove('hidden');
    $('page-exams').classList.remove('hidden');
    $('examsNewBtn').classList.toggle('hidden', !canEdit());
    load();
  }

  async function load() {
    $('examsError').classList.add('hidden');
    $('examsList').innerHTML = '';
    $('examsLoading').classList.remove('hidden');
    try {
      const exams = await API.exams();
      render(exams);
    } catch (e) {
      $('examsErrorText').textContent = '加载试卷失败：' + (e.message || '未知错误');
      $('examsError').classList.remove('hidden');
    } finally {
      $('examsLoading').classList.add('hidden');
    }
  }

  function formatTime(seconds) {
    if (!seconds) return '—';
    const date = new Date(seconds * 1000);
    return isNaN(date.getTime()) ? '—' : date.toLocaleString();
  }

  function render(exams) {
    const list = $('examsList');
    if (!exams || exams.length === 0) {
      list.innerHTML = '<p class="empty-state">暂无试卷</p>';
      return;
    }
    list.innerHTML = exams.map((exam) => {
      const safeId = parseInt(exam.id, 10);
      if (!isFinite(safeId) || safeId <= 0) return '';
      const status = exam.status === 'archived' ? 'archived' : 'active';
      return `
      <div class="q-card" onclick="app.openExam(${safeId})">
        <div class="q-card-title">${escapeHtml(exam.name || '')}</div>
        <div class="exam-sub">${escapeHtml(exam.description || '（无描述）')}</div>
        <div class="q-card-meta">
          <span class="q-tag status-${status}">${STATUS_LABEL[status]}</span>
          <span class="q-tag">${Number(exam.question_count) || 0} 道题</span>
          <span class="q-tag">更新于 ${escapeHtml(formatTime(exam.updated_at))}</span>
        </div>
      </div>`;
    }).join('');
  }

  return { show, load };
})();

/* ── 试卷浏览页（按 position 顺序展示内联题目） ── */
const ExamViewPage = (() => {
  const $ = (id) => document.getElementById(id);
  let currentId = null;
  let view = null;

  function active(v) {
    return v && v === view && v.token === API.getToken() &&
      !$('page-exam').classList.contains('hidden');
  }

  function canEdit() {
    const user = API.getUser();
    return !!user && (user.role === 'teacher' || user.role === 'admin');
  }

  /** 编辑入口按归属判定：admin 全量；teacher 仅本人试卷（docs/exams.md §3 teacher_id）。
   *  浏览页详情对学生/他人教师都可能 404，按钮必须等服务端数据再决定可见性。 */
  function canEditExam(exam) {
    if (!canEdit() || !exam) return false;
    const user = API.getUser();
    return user.role === 'admin' || Number(exam.teacher_id) === Number(user.id);
  }

  function show(examId) {
    currentId = parseInt(examId, 10);
    ['page-login', 'page-register', 'page-questions', 'page-chat', 'page-teacher-api',
      'page-exams', 'page-exam-form'].forEach((id) => {
      const el = $(id);
      if (el) el.classList.add('hidden');
    });
    $('navbar').classList.remove('hidden');
    $('page-exam').classList.remove('hidden');
    $('examQuestions').innerHTML = '';
    /* 先隐藏编辑按钮，等详情返回后按 teacher_id 判定，避免教师对他人试卷看到可点但 404 的入口 */
    $('examEditBtn').classList.add('hidden');
    load();
  }

  async function load() {
    const v = view = { id: currentId, token: API.getToken(), owner: false, ready: false };
    setExportControls(false, false, false);
    $('examExportBtn').textContent = '导出';
    $('examPolicySaveBtn').disabled = true;
    $('examExportMsg').classList.add('hidden');
    $('examError').classList.add('hidden');
    $('examLoading').classList.remove('hidden');
    /* 导出策略区先隐藏，等详情返回按归属判定（PUT 仅创建者/管理员，docs/export.md §4.2） */
    $('examPolicySection').classList.add('hidden');
    try {
      const exam = await API.examDetail(v.id);
      if (!active(v)) return;
      v.owner = canEditExam(exam);
      $('examEditBtn').classList.toggle('hidden', !v.owner);
      render(exam);
      $('examLoading').classList.add('hidden');
      await loadPolicy(v);
    } catch (e) {
      if (!active(v)) return;
      $('examErrorText').textContent = '加载试卷失败：' + (e.message || '未知错误');
      $('examError').classList.remove('hidden');
    } finally {
      if (active(v)) $('examLoading').classList.add('hidden');
    }
  }

  /* ── 导出与导出策略（docs/export.md） ── */

  function setExportControls(allowed, answers, ai) {
    $('examExportBtn').disabled = $('examExportFormat').disabled = !allowed;
    $('examExportOptions').disabled = !allowed;
    $('examExportOptions').checked = allowed;
    for (const id of ['examExportAnswers', 'examExportAnalysis', 'examExportAI']) {
      $(id).disabled = !allowed || !answers || (id === 'examExportAI' && !ai);
      $(id).checked = !$(id).disabled && id !== 'examExportAI';
    }
  }

  function exportHint(text, state = '') {
    const msg = $('examExportMsg');
    msg.textContent = text;
    msg.className = 'form-hint ' + state;
    msg.classList.toggle('hidden', !text);
  }

  /* 可浏览者均可读策略。只向归属方开放写入，并且等 GET 成功后再启用保存。 */
  async function loadPolicy(v) {
    exportHint('正在读取导出权限…');
    $('examPolicyMsg').classList.add('hidden');
    try {
      const data = await API.exportPolicy(v.id);
      if (!active(v)) return;
      const p = data?.export_policy;
      if (typeof p?.allow_export !== 'boolean' || typeof p?.allow_answers !== 'boolean')
        throw new Error('导出策略不完整');
      const ai = data.capabilities?.ai_answer !== false;
      v.allowed = v.owner || p.allow_export;
      v.answers = v.allowed && (v.owner || p.allow_answers);
      v.ready = true;
      setExportControls(v.allowed, v.answers, ai);
      v.hint = !v.allowed ? '出卷人未开放本卷导出，可在线浏览。' :
        !v.answers ? '本卷仅允许导出题目和选项，文件不含答案、解析和 AI 解答。' :
        !ai ? '当前站点未启用 AI 解答导出。' : '';
      exportHint(v.hint);
      if (v.owner) {
        $('examPolicySection').classList.remove('hidden');
        $('examPolicyAllowExport').checked = p.allow_export;
        $('examPolicyAllowAnswers').checked = p.allow_answers;
        $('examPolicySaveBtn').disabled = false;
      }
    } catch (e) {
      if (active(v)) exportHint('未能确认导出权限，请刷新页面后重试。' + (e.message || ''), 'is-error');
    }
  }

  function exportErrorMessage(err) {
    const code = err && err.code;
    if (code === 'EXPORT_FORBIDDEN') return '该试卷不允许导出';
    if (code === 'EXPORT_UNSUPPORTED_FORMAT') return '不支持的导出格式';
    if (code === 'EXPORT_NOT_FOUND') return '试卷不存在或不可导出';
    if (code === 'EXPORT_TOO_LARGE') return '导出内容过大（超过 8 MiB）';
    if (code === 'EXPORT_OPTION_UNSUPPORTED') return '该导出选项暂不支持';
    return (err && err.message) || '导出失败，请重试';
  }

  async function doExport() {
    const v = view;
    const btn = $('examExportBtn');
    if (!active(v) || !v.ready || !v.allowed || btn.disabled) return;
    btn.disabled = true;
    btn.textContent = '导出中...';
    try {
      const result = await API.exportExam(v.id, $('examExportFormat').value, {
        options: $('examExportOptions').checked,
        answers: v.answers && $('examExportAnswers').checked,
        analysis: v.answers && $('examExportAnalysis').checked,
        ai: v.answers && !$('examExportAI').disabled && $('examExportAI').checked
      });
      if (!active(v)) return;
      /* 触发浏览器下载（fetch 携带 token，不能用 <a href> 直链） */
      const url = window.URL.createObjectURL(result.blob);
      const a = document.createElement('a');
      a.href = url;
      a.download = result.filename;
      document.body.appendChild(a);
      a.click();
      a.remove();
      window.URL.revokeObjectURL(url);
      exportHint('已导出：' + result.filename + (v.hint ? '。' + v.hint : ''), 'is-ok');
    } catch (e) {
      if (!active(v)) return;
      if (e.code === 'EXPORT_FORBIDDEN' || e.code === 'EXPORT_NOT_FOUND') {
        v.allowed = false;
        setExportControls(false, false, false);
      }
      exportHint('导出失败：' + exportErrorMessage(e) + (v.allowed ? '' : '，请刷新页面查看最新权限。'), 'is-error');
    } finally {
      if (active(v)) {
        btn.disabled = !v.allowed;
        btn.textContent = '导出';
      }
    }
  }

  async function savePolicy() {
    const v = view;
    const btn = $('examPolicySaveBtn');
    if (!active(v) || !v.ready || !v.owner || btn.disabled) return;
    const msg = $('examPolicyMsg');
    msg.classList.add('hidden');
    btn.disabled = true;
    try {
      await API.updateExportPolicy(v.id, {
        allow_export: $('examPolicyAllowExport').checked,
        allow_answers: $('examPolicyAllowAnswers').checked
      });
      if (!active(v)) return;
      msg.textContent = '导出策略已保存';
      msg.className = 'form-hint is-ok';
    } catch (e) {
      if (!active(v)) return;
      msg.textContent = '保存失败：' + exportErrorMessage(e);
      msg.className = 'form-hint is-error';
    } finally {
      if (active(v)) {
        msg.classList.remove('hidden');
        btn.disabled = false;
      }
    }
  }

  function render(exam) {
    $('examTitle').textContent = exam.name || '试卷';
    const total = (exam.questions || []).reduce((sum, q) => sum + (Number(q.score) || 0), 0);
    $('examMeta').textContent = (exam.description || '（无描述）') +
      '；状态 ' + (exam.status === 'archived' ? '已归档' : '进行中') +
      '；共 ' + (exam.questions || []).length + ' 道题，合计 ' + total + ' 分';

    $('examQuestions').innerHTML = (exam.questions || []).map((q) => {
      const options = Array.isArray(q.options) && q.options.length > 0
        ? '<div class="q-options">' + q.options.map((opt) =>
          '<div class="q-opt-item"><span class="q-opt-label">' + escapeHtml(opt.label || '') + '</span>' +
          escapeHtml(opt.text || '') + '</div>').join('') + '</div>'
        : '<p class="q-opt-empty">（本题无选项）</p>';
      return `
      <div class="exam-question">
        <div class="exam-question-head">
          <span class="exam-pos">第 ${Number(q.position) || 0} 题</span>
          <span class="q-tag">${escapeHtml(String(q.score))} 分</span>
        </div>
        <p class="q-content">${escapeHtml(q.content || '')}</p>
        ${options}
        <details class="q-answer">
          <summary>查看答案与解析</summary>
          <p><strong>答案：</strong>${escapeHtml(q.answer || '（暂无）')}</p>
          <p><strong>解析：</strong>${escapeHtml(q.analysis || '（暂无）')}</p>
        </details>
      </div>`;
    }).join('') || '<p class="empty-state">该试卷还没有题目</p>';
  }

  return { show, load, export: doExport, savePolicy };
})();
