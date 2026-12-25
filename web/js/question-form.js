/* ── 题目表单页（新增 / 编辑） ── */
const QuestionFormPage = (() => {
  const $ = (id) => document.getElementById(id);
  let editor = null;
  let currentType = 'single_choice';

  function active(state) {
    return state === editor && state.token === API.getToken() &&
      !$('page-question-form').classList.contains('hidden');
  }

  function isTeacherOrAdmin() {
    const user = API.getUser();
    return user && (user.role === 'teacher' || user.role === 'admin');
  }

  function show(id) {
    if (!isTeacherOrAdmin()) {
      navigate('#questions');
      return;
    }
    /* 空/非法 id 不应请求 /questions/NaN，直接回题目列表 */
    if (id !== 'new') {
      if (!/^[1-9]\d*$/.test(id) || !Number.isSafeInteger(Number(id))) {
        navigate('#questions');
        return;
      }
    }
    $('page-login').classList.add('hidden');
    $('navbar').classList.remove('hidden');
    $('page-questions').classList.add('hidden');
    $('page-chat').classList.add('hidden');
    $('page-question-form').classList.remove('hidden');
    $('questionFormError').classList.add('hidden');
    editor = { id, token: API.getToken() };
    resetForm();
    if (id === 'new') {
      $('questionFormTitle').textContent = '新增题目';
      $('questionId').value = '';
      setType('single_choice');
    } else {
      $('questionFormTitle').textContent = '编辑题目';
      $('questionId').value = id;
      $('questionSaveBtn').disabled = true;
      loadQuestion(editor);
    }
  }

  function resetForm() {
    $('questionSaveBtn').disabled = false;
    $('questionSaveBtn').textContent = '保 存';
    $('qfContent').value = '';
    $('qfAnalysis').value = '';
    $('qfAnswer').value = '';
    $('qfKnowledge').value = '';
    $('qfDifficulty').value = '';
    $('qfTags').value = '';
    $('qOptionsContainer').innerHTML = '';
    currentType = 'single_choice';
    document.querySelectorAll('input[name="qType"]').forEach((el) => {
      el.checked = el.value === 'single_choice';
    });
  }

  function setType(type) {
    currentType = type;
    document.querySelectorAll('input[name="qType"]').forEach((el) => {
      el.checked = el.value === type;
    });
    const container = $('qOptionsContainer');
    if (type === 'single_choice') {
      $('qOptionsSection').classList.remove('hidden');
      if (container.children.length === 0) addOption('', '');
    } else {
      $('qOptionsSection').classList.add('hidden');
    }
  }

  function addOption(label, text) {
    const container = $('qOptionsContainer');
    const div = document.createElement('div');
    div.className = 'q-option-row';
    div.innerHTML = `<input type="text" class="q-opt-label-input" placeholder="label" value="${escapeHtml(label)}" />
      <input type="text" class="q-opt-text-input" placeholder="选项文本" value="${escapeHtml(text)}" />
      <button type="button" class="btn btn-sm btn-danger" onclick="QuestionFormPage.removeOption(this)">×</button>`;
    container.appendChild(div);
  }

  function removeOption(btn) {
    const row = btn.closest('.q-option-row');
    if (row) row.remove();
  }

  async function loadQuestion(state) {
    try {
      const { question: q } = await API.questionDetail(state.id, { includeVersion: true });
      if (!active(state)) return;
      if (!q || (q.version !== undefined && (!Number.isSafeInteger(q.version) || q.version <= 0))) {
        throw new Error('题目或版本无效，请重新加载。');
      }
      state.version = q.version;
      $('qfContent').value = q.content || '';
      $('qfAnalysis').value = q.analysis || '';
      $('qfAnswer').value = q.answer || '';
      $('qfKnowledge').value = (q.knowledge_points || []).join(', ');
      $('qfDifficulty').value = q.difficulty || '';
      $('qfTags').value = (q.tags || []).join(', ');
      const type = q.type === 'short_answer' ? 'short_answer' : 'single_choice';
      setType(type);
      const container = $('qOptionsContainer');
      container.innerHTML = '';
      if (type === 'single_choice' && Array.isArray(q.options)) {
        if (q.options.length === 0) addOption('', '');
        q.options.forEach((o) => addOption(o.label, o.text));
      }
      $('questionSaveBtn').disabled = false;
    } catch (e) {
      if (!active(state)) return;
      $('questionFormError').textContent = '加载题目失败：' + (e.message || '未知错误');
      $('questionFormError').classList.remove('hidden');
    }
  }

  function collectOptions() {
    const rows = document.querySelectorAll('#qOptionsContainer .q-option-row');
    const options = [];
    rows.forEach((row) => {
      const label = row.querySelector('.q-opt-label-input').value.trim();
      const text = row.querySelector('.q-opt-text-input').value.trim();
      if (label && text) options.push({ label, text });
    });
    return options;
  }

  function collectPayload() {
    const payload = {
      content: $('qfContent').value.trim(),
      analysis: $('qfAnalysis').value.trim(),
      answer: $('qfAnswer').value.trim(),
      type: currentType,
      knowledge_points: $('qfKnowledge').value.split(/[,，]/).map((s) => s.trim()).filter((s) => s)
    };
    const level = $('qfDifficulty').value;
    const tags = $('qfTags').value.split(/[,，]/).map((s) => s.trim()).filter(Boolean);
    if (level || editor.id !== 'new') payload.difficulty = level ? Number(level) : null;
    if (tags.length || editor.id !== 'new') payload.tags = [...new Set(tags)];
    if (currentType === 'single_choice') {
      payload.options = collectOptions();
    } else {
      payload.options = [];
    }
    return payload;
  }

  async function save() {
    const btn = $('questionSaveBtn');
    const state = editor;
    if (!state || !active(state) || btn.disabled) return;
    btn.disabled = true;
    btn.textContent = '保存中...';
    $('questionFormError').classList.add('hidden');
    try {
      const payload = collectPayload();
      if (state.id === 'new') {
        await API.createQuestion(payload);
      } else {
        if (state.version !== undefined) payload.version = state.version;
        await API.updateQuestion(state.id, payload);
      }
      if (active(state)) navigate('#questions');
    } catch (e) {
      if (!active(state)) return;
      $('questionFormError').textContent = e.status === 409
        ? '题目已更新，未覆盖新内容。请先复制当前修改，再重新打开题目核对。'
        : '保存失败：' + (e.message || '未知错误');
      $('questionFormError').classList.remove('hidden');
      btn.disabled = false;
      btn.textContent = '保 存';
    }
  }

  function cancel() {
    navigate('#questions');
  }

  function bindEvents() {
    document.querySelectorAll('input[name="qType"]').forEach((el) => {
      el.addEventListener('change', (e) => setType(e.target.value));
    });
    $('questionSaveBtn').addEventListener('click', save);
    $('questionCancelBtn').addEventListener('click', cancel);
  }

  if (typeof document !== 'undefined') {
    if (document.readyState === 'loading') {
      document.addEventListener('DOMContentLoaded', bindEvents);
    } else {
      bindEvents();
    }
  }

  return { show, addOption, removeOption };
})();
