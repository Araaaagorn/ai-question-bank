/* ── 题目列表页 ── */
const QuestionsPage = (() => {
  const $ = (id) => document.getElementById(id);
  const types = { single_choice: '选择题', short_answer: '简答题' };
  const defaults = () => ({ page: 1, page_size: 10, sort: '-id' });
  let params = defaults();
  let sequence = 0;

  function canManage() {
    return ['teacher', 'admin'].includes(API.getUser()?.role);
  }

  function show() {
    $('page-login').classList.add('hidden');
    $('navbar').classList.remove('hidden');
    $('page-questions').classList.remove('hidden');
    $('page-chat').classList.add('hidden');
    reset();
  }

  function reset(notice = '') {
    params = defaults();
    return loadQuestions(notice);
  }

  function search() {
    const query = { page: 1, page_size: Number($('qPageSize').value), sort: $('qSort').value };
    for (const [id, key] of [['qKeyword', 'keyword'], ['qFilterType', 'type'],
      ['qDifficulty', 'difficulty'], ['qPoints', 'knowledge_point'], ['qTags', 'tags']]) {
      const value = $(id).value.trim();
      if (!value) continue;
      query[key] = ['tags', 'knowledge_point'].includes(key)
        ? value.split(/[,，]/).map(v => v.trim()).filter(Boolean).join(',') : value;
    }
    params = query;
    return loadQuestions();
  }

  function go(page) {
    params = { ...params, page };
    return loadQuestions();
  }

  async function loadQuestions(notice = '') {
    const request = ++sequence;
    const token = API.getToken();
    const active = () => request === sequence && API.getToken() === token &&
      !$('page-questions').classList.contains('hidden');
    $('questionsError').classList.add('hidden');
    $('questionsLoading').classList.remove('hidden');
    $('questionsList').innerHTML = '';
    try {
      const data = await API.searchQuestions(params);
      if (!active()) return;
      if (!Array.isArray(data.questions)) throw new Error('题库数据不完整，请重新加载。');
      const rows = data.questions;
      const total = data.total ?? rows.length;
      if (!rows.length && total > 0 && params.page > 1) return go(Math.ceil(total / params.page_size));
      $('questionsLoading').classList.add('hidden');
      render(rows, total, notice);
    } catch (e) {
      if (!active()) return;
      $('questionsLoading').classList.add('hidden');
      $('questionsErrorText').textContent = '加载失败：' + (e.message || '未知错误');
      $('questionsError').classList.remove('hidden');
      $('questionsList').innerHTML = toolbar();
    }
  }

  function select(id, title, key, items) {
    const options = items.map(([value, label]) =>
      `<option value="${value}"${params[key] === value ? ' selected' : ''}>${label}</option>`).join('');
    return `<select id="${id}" aria-label="${title}">${options}</select>`;
  }

  function toolbar() {
    const newButton = canManage() ? `<div class="qb-row">
      <button id="qImportOpen" class="btn btn-secondary" onclick="QuestionsPage.startImport()">批量导入</button>
      <button class="btn btn-primary" onclick="QuestionsPage.create()">+ 新增题目</button></div>` : '';
    return `<form class="qb-search" onsubmit="QuestionsPage.search();return false">
      <div class="qb-row">
        <input type="search" id="qKeyword" aria-label="关键词" placeholder="搜索题干或解析" value="${escapeHtml(params.keyword || '')}">
        ${select('qFilterType', '题型', 'type', [['', '全部题型'], ...Object.entries(types)])}
        <button type="submit" class="btn btn-primary" id="qSearch">搜索</button>
        <button type="button" class="btn btn-secondary" id="qReset" onclick="QuestionsPage.reset()">重置</button>
      </div>
      <div class="qb-row">
        <input id="qPoints" aria-label="知识点" placeholder="知识点，逗号分隔" value="${escapeHtml(params.knowledge_point || '')}">
        <input id="qTags" aria-label="标签" placeholder="标签，逗号分隔" value="${escapeHtml(params.tags || '')}">
        ${select('qDifficulty', '难度', 'difficulty', [['', '全部难度'], ...[1,2,3,4,5].map(n => [String(n), '难度 ' + n])])}
        ${select('qSort', '排序', 'sort', [['-id', '题号倒序'], ['id', '题号正序']])}
        ${select('qPageSize', '每页题数', 'page_size', [10,20,50,100].map(n => [n, n + ' 题/页']))}
      </div>
    </form><div class="qb-row qb-between"><span id="qTotal" role="status"></span>${newButton}</div>`;
  }

  function render(questions, total, notice) {
    const pages = Math.ceil(total / params.page_size);
    const pagination = pages > 1 ? `<div class="qb-row qb-pagination">
       <button class="btn btn-secondary" ${params.page <= 1 ? 'disabled' : ''} onclick="QuestionsPage.go(${params.page - 1})">上一页</button>
       第 ${params.page} / ${pages} 页
       <button class="btn btn-secondary" ${params.page >= pages ? 'disabled' : ''} onclick="QuestionsPage.go(${params.page + 1})">下一页</button>
     </div>` : '';
    const cards = questions.map(q => {
      const id = Number(q.id);
      if (!Number.isSafeInteger(id) || id <= 0) return '';
      const actions = canManage() && q.can_edit === false ? '' : canManage()
        ? `<button class="btn btn-sm btn-secondary" onclick="event.stopPropagation();QuestionsPage.edit(${id})">编辑</button>
           <button class="btn btn-sm btn-danger" onclick="event.stopPropagation();QuestionsPage.remove(${id})">删除</button>`
        : `<a class="btn btn-sm btn-secondary" href="#question-submit/${id}" onclick="event.stopPropagation()">建议修改</a>`;
      const badges = [types[q.type] || q.type, ...(q.knowledge_points || []),
        ...(q.tags || []).map(tag => '#' + tag)];
      if (q.difficulty) badges.push('难度 ' + q.difficulty);
      return `<div class="q-card" onclick="navigate('#chat/${id}')">
        <a class="q-card-title" href="#chat/${id}" onclick="event.stopPropagation()"><span>#${id}</span> ${escapeHtml(q.content)}</a>
        <div class="q-card-meta">${badges.map(b => `<span class="q-tag">${escapeHtml(b)}</span>`).join('')}</div>
        ${actions ? `<div class="q-card-actions">${actions}</div>` : ''}
      </div>`;
    }).join('');
    const filtered = ['keyword', 'type', 'difficulty', 'knowledge_point', 'tags'].some(key => params[key]);
    let empty = '没有匹配的题目，请调整筛选条件。';
    if (!filtered) {
      if (API.getUser()?.role === 'admin') {
        empty = '题库还是空的。请到<a href="#admin-users">用户管理</a>为教师创建账号，或直接新增、导入题目。';
      } else if (canManage()) {
        empty = '题库还是空的。请选择「新增题目」或「批量导入」，建立第一道题。';
      } else {
        empty = '题库暂无题目。你可以<a href="#question-submit">提交新题</a>，或等教师发布题目。';
      }
    }
    $('questionsList').innerHTML = toolbar() +
      (notice ? `<p class="qb-success" role="status">${escapeHtml(notice)}</p>` : '') +
      (cards || '<p class="empty-state">' + empty + '</p>') + pagination;
    $('qTotal').textContent = `共 ${total} 题` + (pages > 1 ? ` · 第 ${params.page} / ${pages} 页` : '');
  }

  function startImport() {
    if (canManage()) QuestionImport.open(reset);
  }

  function create() { navigate('#question-form/new'); }
  function edit(id) { navigate('#question-form/' + id); }

  async function remove(id) {
    if (!confirm('确定要删除这道题目吗？此操作不可恢复。')) return;
    const request = sequence;
    const token = API.getToken();
    try {
      await API.deleteQuestion(id);
      if (request === sequence && API.getToken() === token) loadQuestions();
    } catch (e) {
      if (request === sequence && API.getToken() === token) alert('删除失败：' + (e.message || '未知错误'));
    }
  }

  return { show, reload: loadQuestions, reset, search, go, startImport, create, edit, remove };
})();
