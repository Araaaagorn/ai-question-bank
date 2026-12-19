/* ── 批量导出页（工作包 E2，契约 docs/export.md §9） ──
 *
 *   POST /api/v1/exports                       创建作业（1–20 卷，统一格式与选项）
 *   GET  /api/v1/exports/{job_id}              查询进度（轮询即推进，§9.3）
 *   POST /api/v1/exports/{job_id}/retry        失败卷重试（无 body 全部 / exam_ids 子集）
 *   GET  /api/v1/exports/{job_id}/files/{exam_id}  下载该卷文件（下载时卷级复核）
 *
 * 任何登录角色都可创建；逐卷判定（不可见/策略禁止）由服务端完成，
 * 页面只呈现 items 的 status / code / filename / bytes。
 */
const ExportsPage = (() => {
  const $ = (id) => document.getElementById(id);

  /* 轮询间隔：GET 即推进（服务端短事务内认领渲染），2 秒足够平滑 */
  const POLL_INTERVAL_MS = 2000;

  let currentJob = null; /* job_id */
  let pollTimer = null;

  const ITEM_LABEL = {
    pending: '待处理', running: '渲染中', succeeded: '已生成',
    failed: '失败', not_found: '不存在'
  };
  const JOB_LABEL = { pending: '待处理', processing: '进行中', completed: '已完成' };

  const CODE_HINT = {
    EXPORT_FORBIDDEN: '策略禁止导出',
    EXPORT_NOT_FOUND: '试卷不可见',
    EXPORT_ITEM_NOT_READY: '尚未生成',
    EXPORT_STORE_FAILED: '存储读写失败'
  };

  function itemLabel(st) {
    return ITEM_LABEL[st] || st;
  }

  function jobErrorMessage(err) {
    const code = err && err.code;
    if (code === 'EXPORT_JOB_NOT_FOUND') return '导出作业不存在或已过期';
    if (code === 'EXPORT_FORBIDDEN') return '该试卷不允许导出';
    if (code === 'EXPORT_ITEM_NOT_READY') return '该卷尚未生成完成';
    if (code === 'EXPORT_NOT_FOUND') return '试卷不存在或不可导出';
    if (code === 'EXPORT_INVALID_REQUEST') return '请求参数不合法';
    if (code === 'EXPORT_TOO_LARGE') return '导出内容过大（超过 8 MiB）';
    return (err && err.message) || '操作失败，请重试';
  }

  function show() {
    ['page-login', 'page-register', 'page-questions', 'page-chat', 'page-teacher-api',
      'page-exams', 'page-exam', 'page-exam-form'].forEach((id) => {
      const el = $(id);
      if (el) el.classList.add('hidden');
    });
    $('navbar').classList.remove('hidden');
    $('page-exports').classList.remove('hidden');
    reset();
    loadExams();
  }

  function reset() {
    stopPoll();
    currentJob = null;
    $('exportsPicker').classList.remove('hidden');
    $('exportsJob').classList.add('hidden');
    $('exportsJobMsg').classList.add('hidden');
    $('exportsRetryBtn').classList.add('hidden');
    $('exportsItems').innerHTML = '';
  }

  async function loadExams() {
    $('exportsError').classList.add('hidden');
    $('exportsExamList').innerHTML = '';
    $('exportsLoading').classList.remove('hidden');
    try {
      const exams = await API.exams();
      renderPicker(exams);
    } catch (e) {
      $('exportsErrorText').textContent = '加载试卷失败：' + (e.message || '未知错误');
      $('exportsError').classList.remove('hidden');
    } finally {
      $('exportsLoading').classList.add('hidden');
    }
  }

  /* 选择列表：勾选卡片本身不进入详情（避免与 onclick 跳转冲突）。 */
  function renderPicker(exams) {
    const list = $('exportsExamList');
    if (!exams || exams.length === 0) {
      list.innerHTML = '<p class="empty-state">暂无可导出的试卷</p>';
      return;
    }
    list.innerHTML = exams.map((exam) => {
      const safeId = parseInt(exam.id, 10);
      if (!isFinite(safeId) || safeId <= 0) return '';
      const status = exam.status === 'archived' ? 'archived' : 'active';
      return `
      <div class="q-card">
        <label class="radio-label export-pick">
          <input type="checkbox" class="export-exam-check" value="${safeId}" />
          <span class="q-card-title">${escapeHtml(exam.name || '')}</span>
          <span class="q-tag status-${status}">${status === 'archived' ? '已归档' : '进行中'}</span>
          <span class="q-tag">${Number(exam.question_count) || 0} 道题</span>
        </label>
      </div>`;
    }).join('');
  }

  function selectedIds() {
    return Array.from(document.querySelectorAll('.export-exam-check'))
      .filter((box) => box.checked)
      .map((box) => parseInt(box.value, 10))
      .filter((id) => isFinite(id) && id > 0);
  }

  async function create() {
    const btn = $('exportsCreateBtn');
    const msg = $('exportsPickerMsg');
    const ids = selectedIds();
    if (ids.length < 1) {
      msg.textContent = '请先勾选至少一份试卷';
      msg.className = 'form-hint is-error';
      return;
    }
    if (ids.length > 20) {
      msg.textContent = '一次最多导出 20 份试卷';
      msg.className = 'form-hint is-error';
      return;
    }
    btn.disabled = true;
    btn.textContent = '创建中...';
    try {
      const body = {
        exam_ids: ids,
        format: $('exportsFormat').value,
        options: $('exportsOptions').checked,
        answers: $('exportsAnswers').checked,
        analysis: $('exportsAnalysis').checked,
        ai: $('exportsAI').checked
      };
      const data = await API.createExportJob(body);
      const job = data && data.export_job;
      if (!job || !job.job_id) throw new Error('响应缺少 export_job');
      currentJob = job.job_id;
      $('exportsPicker').classList.add('hidden');
      $('exportsJob').classList.remove('hidden');
      renderJob(job);
      startPoll();
    } catch (e) {
      msg.textContent = '创建失败：' + jobErrorMessage(e);
      msg.className = 'form-hint is-error';
    } finally {
      btn.disabled = false;
      btn.textContent = '创建导出作业';
    }
  }

  async function refresh() {
    if (!currentJob) return;
    try {
      const data = await API.getExportJob(currentJob);
      renderJob(data && data.export_job);
    } catch (e) {
      stopPoll();
      const msg = $('exportsJobMsg');
      msg.textContent = '查询失败：' + jobErrorMessage(e);
      msg.className = 'form-hint is-error';
      msg.classList.remove('hidden');
    }
  }

  function startPoll() {
    stopPoll();
    pollTimer = setTimeout(async () => {
      await refresh();
      /* refresh 失败或作业完成时已停轮询；否则继续 */
      if (pollTimer !== null) startPoll();
    }, POLL_INTERVAL_MS);
  }

  function stopPoll() {
    if (pollTimer !== null) {
      clearTimeout(pollTimer);
      pollTimer = null;
    }
  }

  function renderJob(job) {
    if (!job) return;
    const items = Array.isArray(job.items) ? job.items : [];
    const status = job.status || 'pending';
    $('exportsJobTitle').textContent = '导出作业 ' + String(job.job_id || '').slice(0, 8) +
      ' · ' + (JOB_LABEL[status] || status);

    const msg = $('exportsJobMsg');
    if (status === 'completed') {
      stopPoll();
      msg.textContent = '作业已完成，文件 24 小时内可下载';
      msg.className = 'form-hint is-ok';
      msg.classList.remove('hidden');
    } else {
      msg.classList.add('hidden');
    }

    const hasFailed = items.some((it) => it.status === 'failed');
    $('exportsRetryBtn').classList.toggle('hidden', !hasFailed);

    $('exportsItems').innerHTML = items.map((it) => {
      const id = parseInt(it.exam_id, 10);
      const st = it.status;
      let meta = '<span class="q-tag">' + escapeHtml(itemLabel(st)) + '</span>';
      if (st === 'failed' && it.code) {
        meta += '<span class="q-tag">' + escapeHtml(CODE_HINT[it.code] || it.code) + '</span>';
      }
      if (st === 'succeeded') {
        meta += '<span class="q-tag">' + escapeHtml(it.filename || ('exam-' + id + '.bin')) + '</span>';
        if (Number(it.bytes) > 0) meta += '<span class="q-tag">' + Number(it.bytes) + ' 字节</span>';
      }
      const download = st === 'succeeded'
        ? '<button class="btn btn-sm btn-primary" onclick="ExportsPage.download(' + id + ')">下载</button>'
        : '';
      const retry = st === 'failed'
        ? '<button class="btn btn-sm btn-secondary" onclick="ExportsPage.retryItem(' + id + ')">重试此卷</button>'
        : '';
      return `
      <div class="q-card">
        <div class="q-card-title">试卷 #${Number(it.exam_id) || 0}</div>
        <div class="q-card-meta">${meta}</div>
        <div class="export-item-actions">${download}${retry}</div>
      </div>`;
    }).join('');
  }

  /* 下载走独立 fetch（携带 token，不能用 <a href> 直链） */
  async function download(examId) {
    const msg = $('exportsJobMsg');
    msg.classList.add('hidden');
    try {
      const result = await API.downloadExportJobFile(currentJob, examId);
      const url = window.URL.createObjectURL(result.blob);
      const a = document.createElement('a');
      a.href = url;
      a.download = result.filename;
      document.body.appendChild(a);
      a.click();
      a.remove();
      window.URL.revokeObjectURL(url);
      msg.textContent = '已下载：' + result.filename;
      msg.className = 'form-hint is-ok';
      msg.classList.remove('hidden');
    } catch (e) {
      msg.textContent = '下载失败：' + jobErrorMessage(e);
      msg.className = 'form-hint is-error';
      msg.classList.remove('hidden');
    }
  }

  async function retryAll() {
    await retry(null);
  }

  async function retryItem(examId) {
    await retry([examId]);
  }

  async function retry(examIds) {
    if (!currentJob) return;
    const msg = $('exportsJobMsg');
    msg.classList.add('hidden');
    try {
      const data = await API.retryExportJob(currentJob, examIds);
      renderJob(data && data.export_job);
      startPoll();
    } catch (e) {
      msg.textContent = '重试失败：' + jobErrorMessage(e);
      msg.className = 'form-hint is-error';
      msg.classList.remove('hidden');
    }
  }

  return { show, reset, load: loadExams, create, refresh, download, retryAll, retryItem };
})();
