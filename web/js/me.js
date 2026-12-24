/* ── 个人中心（C4）：额度、通知、学习记录、投稿 ──
 *
 * 只渲染 /api/v1/me/* 与 /api/v1/notifications 返回的数据，前端不推断他人信息。
 * 三个面板各自独立渲染：任一接口失败只影响自己的区块，其余模块照常可用。
 */
const MePage = (() => {
  const $ = (id) => document.getElementById(id);
  let reloadEpoch = 0;

  const STATUS_LABELS = {
    pending: '待审核', approved: '已通过', rejected: '未通过',
    succeeded: '已回答', failed: '失败', cancelled: '已取消',
  };
  const NOTICE_LABELS = {
    submission_review: '审核结果', quota_warning: '额度提醒', system: '系统消息',
  };

  function formatTime(seconds) {
    const value = Number(seconds);
    if (!Number.isFinite(value) || value <= 0) return '';
    const date = new Date(value * 1000);
    return date.toLocaleString('zh-CN', { hour12: false });
  }

  function empty(text) {
    const p = document.createElement('p');
    p.className = 'me-empty';
    p.textContent = text;
    return p;
  }

  function show() {
    $('page-login').classList.add('hidden');
    $('navbar').classList.remove('hidden');
    $('page-questions').classList.add('hidden');
    $('page-chat').classList.add('hidden');
    ['meQuota', 'meNotifications', 'meQuestions', 'meSubmissions'].forEach(id => $(id).replaceChildren());
    $('meUnread').classList.add('hidden');
    $('page-me').classList.remove('hidden');
    reload();
  }

  async function reload() {
    const epoch = ++reloadEpoch;
    const token = API.getToken?.();
    $('meError').classList.add('hidden');
    $('meLoading').classList.remove('hidden');
    const results = await Promise.allSettled([
      API.myQuota(), API.notifications(), API.myActivity(),
    ]);
    if (epoch !== reloadEpoch || token !== API.getToken?.()) return;
    $('meLoading').classList.add('hidden');
    const [quota, notices, activity] = results;

    if (quota.status === 'fulfilled') renderQuota(quota.value);
    else $('meQuota').replaceChildren(empty('额度加载失败：' + errorText(quota.reason)));

    if (notices.status === 'fulfilled') renderNotifications(notices.value);
    else $('meNotifications').replaceChildren(empty('通知加载失败：' + errorText(notices.reason)));

    if (activity.status === 'fulfilled') renderActivity(activity.value);
    else {
      /* 历史暂不可用时给出提示，但不遮蔽额度与通知。 */
      $('meQuestions').replaceChildren(empty('学习记录暂时不可用：' + errorText(activity.reason)));
      $('meSubmissions').replaceChildren(empty('投稿记录暂时不可用：' + errorText(activity.reason)));
    }
    const failed = results.filter(item => item.status === 'rejected');
    if (failed.length === results.length) {
      $('meErrorText').textContent = '个人中心加载失败：' + errorText(failed[0].reason);
      $('meError').classList.remove('hidden');
    }
  }

  async function reloadQuota() {
    const token = API.getToken?.();
    try {
      const data = await API.myQuota();
      if (token === API.getToken?.()) renderQuota(data);
    } catch (e) {
      if (token !== API.getToken?.()) return;
      $('meQuota').replaceChildren(empty('额度刷新失败：' + errorText(e)));
    }
  }

  function errorText(error) {
    return (error && (error.message || error.error)) || '未知错误';
  }

  function renderQuota(data) {
    const box = $('meQuota');
    box.innerHTML = '';
    const teachers = Array.isArray(data && data.teachers) ? data.teachers : [];
    if (!teachers.length) {
      box.appendChild(empty('当前没有可用的教师 AI 配置，或你还未被分配额度。'));
      return;
    }
    teachers.forEach((teacher) => {
      const card = document.createElement('div');
      card.className = 'me-quota-card';

      const name = document.createElement('strong');
      name.textContent = teacher.name || ('教师 #' + teacher.teacher_id);
      card.appendChild(name);

      const used = document.createElement('p');
      used.textContent = '今日已用 ' + teacher.used + ' / ' + teacher.limit +
        '，剩余 ' + teacher.remaining + ' 次';
      card.appendChild(used);

      const reset = document.createElement('p');
      reset.className = 'me-muted';
      reset.textContent = teacher.reset_at
        ? '重置时间：' + teacher.reset_at + '（' + (data.timezone || 'Asia/Shanghai') + '）'
        : '重置时间未提供';
      card.appendChild(reset);

      const bar = document.createElement('div');
      bar.className = 'me-quota-bar';
      const fill = document.createElement('span');
      const percent = teacher.limit > 0 ? Math.min(100, Math.round(teacher.used * 100 / teacher.limit)) : 0;
      fill.style.width = percent + '%';
      if (percent >= 100) fill.classList.add('danger');
      else if (percent >= 80) fill.classList.add('warning');
      bar.appendChild(fill);
      card.appendChild(bar);

      box.appendChild(card);
    });
  }

  function renderNotifications(data) {
    const box = $('meNotifications');
    box.innerHTML = '';
    const unreadEl = $('meUnread');
    const unread = Number(data && data.unread) || 0;
    unreadEl.textContent = String(unread);
    unreadEl.classList.toggle('hidden', unread <= 0);

    const items = Array.isArray(data && data.items) ? data.items : [];
    if (!items.length) {
      box.appendChild(empty('暂无通知。'));
      return;
    }
    items.forEach((item) => {
      const row = document.createElement('div');
      row.className = 'me-notice' + (item.is_read ? '' : ' unread');

      const head = document.createElement('div');
      head.className = 'me-notice-head';
      const type = document.createElement('span');
      type.className = 'me-notice-type';
      type.textContent = NOTICE_LABELS[item.type] || item.type;
      head.appendChild(type);

      const title = document.createElement('strong');
      title.textContent = item.title || '';
      head.appendChild(title);

      const time = document.createElement('span');
      time.className = 'me-muted';
      time.textContent = formatTime(item.created_at);
      head.appendChild(time);
      row.appendChild(head);

      if (item.content) {
        const content = document.createElement('p');
        content.textContent = item.content;
        row.appendChild(content);
      }

      const actions = document.createElement('div');
      actions.className = 'me-notice-actions';
      if (item.link) {
        const link = document.createElement('a');
        link.className = 'btn btn-sm btn-secondary';
        link.href = item.link;
        link.textContent = '查看';
        actions.appendChild(link);
      }
      if (!item.is_read) {
        const read = document.createElement('button');
        read.className = 'btn btn-sm btn-secondary';
        read.textContent = '标为已读';
        read.onclick = () => markRead([item.id]);
        actions.appendChild(read);
      }
      row.appendChild(actions);
      box.appendChild(row);
    });
  }

  async function updateNotifications(payload) {
    const token = API.getToken?.();
    try {
      await API.markNotifications(payload);
      if (token !== API.getToken?.()) return;
      const data = await API.notifications();
      if (token === API.getToken?.()) renderNotifications(data);
    } catch (e) {
      if (token !== API.getToken?.()) return;
      $('meNotifications').appendChild(empty('标记已读失败：' + errorText(e)));
    }
  }

  const markRead = ids => updateNotifications({ ids });
  const markAllRead = () => updateNotifications({ all: true });

  function renderActivity(data) {
    const questions = Array.isArray(data && data.questions) ? data.questions : [];
    const submissions = Array.isArray(data && data.submissions) ? data.submissions : [];
    const qBox = $('meQuestions');
    const sBox = $('meSubmissions');
    qBox.innerHTML = '';
    sBox.innerHTML = '';

    const summary = document.createElement('p');
    summary.className = 'me-muted';
    summary.textContent = '今日 AI 调用 ' + (Number(data && data.ai_calls_today) || 0) + ' 次';
    qBox.appendChild(summary);

    if (!questions.length) qBox.appendChild(empty('还没有提问记录。'));
    questions.forEach((item) => {
      const row = document.createElement('a');
      row.className = 'me-activity-row';
      row.href = '#chat/' + item.question_id;
      if (item.conversation_id && item.node_id) {
        row.href += '/' + encodeURIComponent(item.conversation_id) + '/' + item.node_id;
      }
      const text = document.createElement('span');
      text.textContent = item.message || '（无内容）';
      row.appendChild(text);
      const state = document.createElement('span');
      state.className = 'me-muted';
      state.textContent = (STATUS_LABELS[item.status] || item.status) +
        ' · 题目 #' + item.question_id + ' · ' + formatTime(item.created_at) + ' · 复习会话';
      row.appendChild(state);
      qBox.appendChild(row);
    });

    if (!submissions.length) sBox.appendChild(empty('还没有投稿记录。'));
    submissions.forEach((item) => {
      const row = document.createElement('a');
      row.className = 'me-activity-row';
      row.href = '#submissions/' + item.id;
      const text = document.createElement('span');
      text.textContent = item.content || ('投稿 #' + item.id);
      row.appendChild(text);
      const state = document.createElement('span');
      state.className = 'me-muted';
      state.textContent = (STATUS_LABELS[item.status] || item.status) +
        (item.approved_question_id ? ' · 题目 #' + item.approved_question_id : '');
      row.appendChild(state);
      sBox.appendChild(row);
    });
  }

  return { show, reload, reloadQuota, markAllRead, markRead };
})();
