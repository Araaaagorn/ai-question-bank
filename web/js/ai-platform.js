/* M2/M4/M5/O2 views. Keys are never requested or rendered here. */
const AiPlatformPage = (() => {
  let epoch = 0;
  let timer;
  const $ = id => document.getElementById(id);
  async function api(path, method = 'GET', value) {
    const response = await fetch('/api/v1' + path, { method, cache: 'no-store',
      headers: { Authorization: 'Bearer ' + API.getToken(), 'Content-Type': 'application/json' },
      ...(value !== undefined ? { body: JSON.stringify(value) } : {}) });
    const data = await response.json();
    if (!response.ok) throw new Error(data.code || data.error || '请求失败');
    return data;
  }
  function node(tag, text, className) {
    const el = document.createElement(tag);
    if (text !== undefined) el.textContent = text;
    if (className) el.className = className;
    return el;
  }
  function message(text) { $('aiPlatformMessage').textContent = text; }
  function hide() { epoch++; clearInterval(timer); $('page-ai-platform')?.classList.add('hidden'); }
  function configPath() {
    const id = $('aiConfigQuestion').value.trim();
    if (id && !/^[1-9]\d*$/.test(id)) throw new Error('题号须为正整数');
    return id ? '/questions/' + id + '/ai-config' : '/teacher/ai-config';
  }
  async function loadSettings() {
    const active=epoch;
    try {
      const data = await api(configPath());
      if (active!==epoch) return;
      $('aiConfigModel').value = data.model || '';
      $('aiConfigProvider').value = data.provider || '';
      $('aiConfigTemperature').value = data.temperature ?? '';
      $('aiConfigTokens').value = data.max_tokens ?? '';
      $('aiConfigTemplate').value = data.template_id || '';
      $('aiConfigEnabled').value = data.enabled === undefined ? 'inherit' : String(data.enabled);
      message('已加载配置 v' + (data.version || 0) + '；空白字段继承上级默认值。');
    } catch (error) { if(active===epoch) message(error.message); }
  }
  async function saveSettings(event) {
    event.preventDefault();
    const payload = {};
    for (const [field, id] of [['model','aiConfigModel'],['provider','aiConfigProvider'],['template_id','aiConfigTemplate']]) {
      const text = $(id).value.trim(); if (text) payload[field] = text;
    }
    for (const [field, id] of [['temperature','aiConfigTemperature'],['max_tokens','aiConfigTokens']]) {
      if ($(id).value.trim()) payload[field] = Number($(id).value);
    }
    if ($('aiConfigEnabled').value !== 'inherit') payload.enabled = $('aiConfigEnabled').value === 'true';
    const button = $('aiConfigSave'); button.disabled = true;
    try { await api(configPath(), 'PUT', payload); message('配置已保存，下次解答生效。'); }
    catch (error) { message(error.message); }
    finally { button.disabled = false; }
  }
  async function saveDuplicate(event) {
    event.preventDefault();
    try { await api('/teacher/duplicate-policy', 'PUT', { mode: $('aiDuplicateMode').value }); message('查重策略已保存。'); }
    catch (error) { message(error.message); }
  }
  async function show(hash) {
    hide(); const active = epoch;
    const user = API.getUser(); const admin = user?.role === 'admin';
    const allowed = hash === '#ai-admin' ? admin : user?.role === 'teacher';
    if (!allowed) { navigate('#questions'); return; }
    document.querySelectorAll('.page').forEach(p => p.classList.add('hidden'));
    $('navbar').classList.remove('hidden'); $('page-ai-platform').classList.remove('hidden');
    $('aiTeacherSettings').classList.toggle('hidden', admin);
    $('aiAdminPanel').classList.toggle('hidden', !admin);
    message('');
    if (!admin) {
      $('aiConfigQuestion').value = '';
      await loadSettings();
      try { const data = await api('/teacher/duplicate-policy'); if (epoch === active) $('aiDuplicateMode').value = data.mode; }
      catch (error) { message(error.message); }
      return;
    }
    $('aiModerationDetail').replaceChildren();
    await Promise.all([loadMonitor(active), loadReviews(active)]);
    try { const config = await api('/admin/platform-config'); if (epoch === active) $('aiPlatformReadonly').textContent = JSON.stringify(config, null, 2); }
    catch (error) { message(error.message); }
    if (epoch === active) timer = setInterval(() => void loadMonitor(active), 5000);
  }
  async function loadMonitor(active = epoch) {
    try {
      const data = await api('/admin/health-stats'); if (active !== epoch) return;
      const stats = data.ai;
      $('aiMonitorSummary').textContent = `近24小时 ${stats.calls_24h} 次；平均延迟 ${Math.round(stats.latency_avg_ms_24h)} ms；错误率 ${(stats.error_rate_24h * 100).toFixed(1)}%；排队 ${stats.queued}；运行 ${stats.running}；失败队列 ${stats.dead_letters}`;
      const tbody = $('aiMonitorInstances'); tbody.replaceChildren();
      for (const item of data.instances) {
        const tr = node('tr');
        for (const value of [item.instance, item.service, item.alive ? '在线' : '离线', item.queued, item.running, item.uptime_s + 's']) tr.append(node('td', String(value)));
        tbody.append(tr);
      }
      $('aiMonitorAlerts').textContent = data.alerts.length ? data.alerts.map(a => a.fingerprint).join('；') : '无活动告警';
      $('aiMonitorScope').textContent = data.statistics_scope === 'durable_jobs' ? '统计持久化解答任务；轮询和健康检查不计次。' : '当前兼容 HTTP 模式；此统计仅包含持久化队列任务。';
    } catch (error) { if (active === epoch) message(error.message); }
  }
  async function loadReviews(active = epoch) {
    try {
      const data = await api('/admin/moderation-reviews'); if (active !== epoch) return;
      const list = $('aiModerationList'); list.replaceChildren();
      for (const review of data.reviews) {
        const card = node('div', undefined, 'card');
        card.append(node('p', `投稿 #${review.submission_id}，第 ${review.attempt} 轮，${review.status}`));
        const button = node('button', '查看本轮内容', 'btn btn-sm'); button.type = 'button';
        button.addEventListener('click', () => void reviewDetail(review.id)); card.append(button); list.append(card);
      }
      if (!data.reviews.length) list.append(node('p', '暂无安全复核记录。'));
    } catch (error) { if (active === epoch) message(error.message); }
  }
  async function reviewDetail(id) {
    const active = epoch;
    try {
      const data = await api('/admin/moderation-reviews/' + id); if (active !== epoch) return;
      const review = data.reviews[0];
      const host = $('aiModerationDetail'); host.replaceChildren();
      host.append(node('h3', `投稿 #${review.submission_id} 第 ${review.attempt} 轮`));
      host.append(node('pre', JSON.stringify(review.content, null, 2)));
      host.append(node('p', '安全复核通过后仍需教师审核；复核不能自动发布题目。'));
      const comment = node('textarea'); comment.maxLength = 1000; comment.placeholder = '复核意见'; comment.setAttribute('aria-label','复核意见'); host.append(comment);
      for (const [action, title] of [['approve','安全复核通过'],['reject','驳回本轮']]) {
        const button = node('button', title, 'btn btn-sm'); button.disabled = review.status !== 'pending';
        button.addEventListener('click', async () => {
          button.disabled = true;
          try {
            await api('/admin/moderation-reviews/' + id + '/resolve', 'POST', { action, attempt: review.attempt, comment: comment.value });
            message('本轮已处理。'); await loadReviews(active); host.replaceChildren();
          } catch (error) { message(error.message); button.disabled = false; }
        }); host.append(button);
      }
    } catch (error) { message(error.message); }
  }
  return { show, hide, loadSettings, saveSettings, saveDuplicate, loadReviews };
})();
