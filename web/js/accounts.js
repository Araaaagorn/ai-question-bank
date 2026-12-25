/* ── 个人中心、用户管理和审计（docs/accounts.md） ── */
const AccountsPage = (() => {
  const $ = (id) => document.getElementById(id);
  const titles = { '#profile': '个人中心', '#admin-users': '用户管理', '#audit-logs': '审计日志' };
  const roles = { student: '学生', teacher: '教师', admin: '管理员' };
  const avatars = new Map([['books', '📚'], ['seedling', '🌱'], ['rocket', '🚀'], ['star', '🌟'], ['owl', '🦉']]);
  const pageSize = 20;
  let view = null;

  /* 每次进入页面都创建新对象。迟到的响应不得写入其他页面或新会话。 */
  function active(v) {
    return v && v.allowed && view === v && window.location.hash === v.hash && API.getToken() === v.token;
  }

  function hide() {
    if (!view) return;
    clear();
    $('page-accounts').classList.add('hidden');
    view = null;
  }

  function clear() {
    view.allowed = false;
    view.target = null;
    view.profile = null;
    view.filters = {};
    $('userDialog').close();
    $('createUserPanel').open = false;
    $('page-accounts').querySelectorAll('form').forEach((form) => form.reset());
    $('page-accounts').querySelectorAll('button, input, select').forEach((el) => { el.disabled = false; });
    ['profilePanel', 'usersPanel', 'auditFilter', 'accountResults', 'accountError', 'accountLoading']
      .forEach((id) => $(id).classList.add('hidden'));
    ['accountTable', 'accountTotal', 'profileSummary', 'profileAvatarPreview', 'userSummary', 'nameMsg',
      'passwordMsg', 'createMsg', 'detailMsg', 'accountErrorText'].forEach((id) => { $(id).textContent = ''; });
  }

  function show(hash) {
    ['page-login', 'page-register', 'page-questions', 'page-chat'].forEach((id) => $(id).classList.add('hidden'));
    $('navbar').classList.remove('hidden');
    $('page-accounts').classList.remove('hidden');
    $('accountTitle').textContent = titles[hash];
    view = { token: API.getToken(), hash, allowed: false, page: 1, filters: {}, serial: 0, detailSerial: 0, target: null, busy: false };
    if (hash !== '#profile' && API.getUser()?.role !== 'admin') {
      return error('仅管理员可访问此页面', false);
    }
    if (API.isOfflineDemo() || view.token.startsWith('demo-offline-token-')) {
      return error('账号管理与审计需要连接服务器，请在线登录后使用。', false);
    }
    view.allowed = true;
    if (hash === '#admin-users') $('usersPanel').classList.remove('hidden');
    if (hash === '#audit-logs') $('auditFilter').classList.remove('hidden');
    return retry();
  }

  function message(id, text, failed = false) {
    $(id).className = 'form-hint ' + (failed ? 'is-error' : 'is-ok');
    $(id).textContent = text;
  }

  function error(text, retryable) {
    $('accountErrorText').textContent = text;
    $('accountRetry').classList.toggle('hidden', !retryable);
    $('accountError').classList.remove('hidden');
  }

  function endSession(reason) {
    window.app.endSession();
    window.alert(reason);
  }

  function report(err, id) {
    let text = err.message || '操作失败，请重试';
    if (err.code === 'INVALID_OLD_PASSWORD') text = '当前密码不正确';
    else if (err.status === 401) return endSession('登录已失效，请重新登录。');
    else if (err.status === 403) {
      /* 服务端拒绝访问时丢弃旧表格和表单，不能再用缓存的管理员身份操作。 */
      clear();
      return error('无权执行此操作', false);
    }
    else if (err.status === 404) text = '用户不存在，请重新查询';
    else if (err.status === 409) text = id === 'createMsg' ? '账号已存在' : '账号状态已变更或无法对自己执行此操作，请重新查看详情';
    else if (err.networkError) text = '网络连接失败，请检查连接后重试';
    else if (err.status >= 500) text = '服务器处理失败，请稍后重试';
    if (id) message(id, text, true);
    else error(text, true);
  }

  function formatTime(seconds) {
    return seconds ? new Date(seconds * 1000).toLocaleString() : '—';
  }

  function status(user) {
    if (user.status === 'disabled' && user.frozen_until) return '临时冻结至 ' + formatTime(user.frozen_until);
    return user.status === 'active' ? '已启用' : '已禁用';
  }

  function summary(user) {
    return [user.username, 'ID ' + user.id, roles[user.role], status(user), '创建时间 ' + formatTime(user.created_at)].join(' · ');
  }

  function previewAvatar() {
    $('profileAvatarPreview').textContent = avatars.get($('profileAvatar').value) || avatars.get('books');
  }

  function profile(user) {
    /* 附加资料仅在本次页面内存使用，不进入 localStorage 或其他账号页面。 */
    const { avatar, subject, bio, ...account } = user;
    API.setAuth(view.token, account);
    $('userInfo').textContent = user.name || user.username;
    $('profileSummary').textContent = summary(user);
    $('profileName').value = user.name;
    view.profile = { avatar: avatars.has(avatar) ? avatar : 'books', subject: subject || '', bio: bio || '' };
    $('profileAvatar').value = view.profile.avatar;
    $('profileSubject').value = view.profile.subject;
    $('profileBio').value = view.profile.bio;
    previewAvatar();
    $('profilePanel').classList.remove('hidden');
  }

  /* 分页沿用上一次提交的筛选快照。即使第二次查询先返回，旧结果也不会覆盖新结果。 */
  async function retry() {
    const v = view;
    if (!active(v)) return;
    const serial = ++v.serial;
    const latest = () => active(v) && serial === v.serial;
    $('accountError').classList.add('hidden');
    $('accountResults').classList.add('hidden');
    $('accountLoading').classList.remove('hidden');
    try {
      if (v.hash === '#profile') {
        const { user } = await API.profile();
        if (latest()) profile(user);
        return;
      }
      const users = v.hash === '#admin-users';
      const params = { ...v.filters, page: v.page, page_size: pageSize };
      const data = await (users ? API.adminUsers(params) : API.auditLogs(params));
      if (!latest()) return;
      const pages = Math.max(1, Math.ceil(data.total / pageSize));
      if (v.page > pages) {
        /* 操作后当前页可能已无符合筛选条件的用户。 */
        v.page = pages;
        return retry();
      }
      $('accountTable').innerHTML = users ? userTable(data.users) : logTable(data.logs);
      $('accountTotal').textContent = '共 ' + data.total + ' 条 · 第 ' + v.page + ' / ' + pages + ' 页';
      $('accountPrev').disabled = v.page <= 1;
      $('accountNext').disabled = v.page >= pages;
      $('accountResults').classList.remove('hidden');
    } catch (err) {
      if (latest()) report(err);
    } finally {
      if (latest()) $('accountLoading').classList.add('hidden');
    }
  }

  function turn(delta) {
    if (!active(view) || $(delta > 0 ? 'accountNext' : 'accountPrev').disabled) return;
    view.page += delta;
    return retry();
  }

  function timeFilter(id) {
    const date = $(id).value;
    return date ? Math.floor(new Date(date).getTime() / 1000) : null;
  }

  function search(e) {
    e.preventDefault();
    if (!active(view)) return;
    if (view.hash === '#admin-users') {
      view.filters = { keyword: $('userKeyword').value.trim(), role: $('userRole').value, status: $('userStatus').value };
    } else {
      const from = timeFilter('auditFrom');
      const to = timeFilter('auditTo');
      if (from != null && to != null && from > to) return error('开始时间不能晚于结束时间', false);
      view.filters = { actor_id: $('auditActor').value, module: $('auditModule').value,
        action: $('auditAction').value.trim(), from, to };
    }
    view.page = 1;
    return retry();
  }

  function table(headers, rows, userLinks = false) {
    if (!rows.length) return '<p class="empty-state">没有符合条件的记录</p>';
    const head = headers.map((h) => '<th scope="col">' + h + '</th>').join('');
    const body = rows.map((row) => {
      const values = row.map((value) => '<td>' + escapeHtml(value ?? '—') + '</td>').join('');
      const button = userLinks ? '<td><button type="button" class="btn btn-sm btn-secondary" data-id="' +
        escapeHtml(row[0]) + '" onclick="AccountsPage.detail(Number(this.dataset.id))">详情</button></td>' : '';
      return '<tr>' + values + button + '</tr>';
    }).join('');
    return '<table><thead><tr>' + head + '</tr></thead><tbody>' + body + '</tbody></table>';
  }

  function userTable(users) {
    return table(['ID', '账号', '显示名', '角色', '状态', '创建时间', '操作'], users.map((u) =>
      [u.id, u.username, u.name, roles[u.role], status(u), formatTime(u.created_at)]), true);
  }

  function logTable(logs) {
    return table(['ID', '时间', '操作人 ID', '模块', '操作', '目标 ID', '结果', '请求 ID', '输入 Token', '输出 Token'],
      logs.map((log) => [log.id, formatTime(log.created_at), log.actor_id, log.module, log.action,
        log.target_id, log.result === 'success' ? '成功' : '失败', log.request_id, log.input_tokens, log.output_tokens]));
  }

  /* 同一页面一次只允许一个写操作，避免连点创建、重复改密或相互冲突的状态变更。 */
  async function save(id, action) {
    const v = view;
    if (!active(v) || v.busy) return;
    v.busy = true;
    const controls = $('page-accounts').querySelectorAll('form button, form input, form select, #userOps button, #userOps select');
    controls.forEach((el) => { el.disabled = true; });
    message(id, '提交中…');
    try {
      await action(v);
    } catch (err) {
      if (active(v)) report(err, id);
    } finally {
      v.busy = false;
      if (active(v)) controls.forEach((el) => { el.disabled = false; });
    }
  }

  function checkName(name) {
    if (!name || [...name].length > 50) throw new Error('显示名须为 1–50 个字符');
  }

  function checkPassword(password, confirm) {
    if (password !== confirm) throw new Error('两次输入的密码不一致');
    if ([...password].length < 8 || !/[A-Za-z]/.test(password) || !/[0-9]/.test(password)) {
      throw new Error('密码至少 8 位，且必须包含字母和数字');
    }
  }

  function saveName(e) {
    e.preventDefault();
    return save('nameMsg', async (v) => {
      const name = $('profileName').value.trim();
      checkName(name);
      const values = { avatar: $('profileAvatar').value, subject: $('profileSubject').value.trim(),
                       bio: $('profileBio').value.trim() };
      if (!avatars.has(values.avatar)) throw new Error('请选择内置头像');
      if ([...values.subject].length > 50) throw new Error('关注学科最多 50 个字符');
      if ([...values.bio].length > 160) throw new Error('个人简介最多 160 个字符');
      const changes = Object.fromEntries(Object.entries(values).filter(([key, value]) => v.profile[key] !== value));
      const { user } = await API.updateProfile(name, changes);
      if (!active(v)) return;
      profile(user);
      message('nameMsg', '个人资料已保存');
    });
  }

  function changePassword(e) {
    e.preventDefault();
    return save('passwordMsg', async (v) => {
      const payload = { old_password: $('oldPassword').value, new_password: $('newPassword').value,
        confirm_password: $('passwordConfirm').value };
      checkPassword(payload.new_password, payload.confirm_password);
      $('passwordForm').reset();
      await API.changePassword(payload);
      /* 即使此时已切换页面，同一 token 也必须退出。不能清除后来登录的新会话。 */
      if (API.getToken() === v.token) endSession('密码已修改，请使用新密码重新登录。');
    });
  }

  function createUser(e) {
    e.preventDefault();
    return save('createMsg', async (v) => {
      const payload = { username: $('createUsername').value.trim(), role: $('createRole').value,
        password: $('createPassword').value, confirm_password: $('createConfirm').value };
      if (!payload.username) throw new Error('账号不能为空');
      const name = $('createName').value.trim();
      if (name) {
        checkName(name);
        payload.name = name;
      }
      checkPassword(payload.password, payload.confirm_password);
      $('createPassword').value = $('createConfirm').value = '';
      const { user } = await API.createUser(payload);
      if (!active(v)) return;
      $('createUserForm').reset();
      message('createMsg', '已创建账号 ' + user.username + '（ID ' + user.id + '）');
      v.page = 1;
      return retry();
    });
  }

  function renderDetail(user) {
    view.target = user;
    const self = user.id === API.getUser().id;
    $('userSummary').textContent = user.name + ' · ' + summary(user);
    $('userOps').classList.toggle('hidden', self);
    $('selfHint').classList.toggle('hidden', !self);
    $('detailRole').value = user.role;
    const enabled = user.status === 'active';
    $('freezeUser').classList.toggle('hidden', self || !enabled);
    $('disablePermanently').classList.toggle('hidden', self || enabled || !user.frozen_until);
    $('toggleUser').textContent = enabled ? '禁用账号' : user.frozen_until ? '立即解冻' : '启用账号';
    $('toggleUser').className = 'btn ' + (enabled ? 'btn-danger' : 'btn-secondary');
  }

  async function detail(id) {
    const v = view;
    if (!active(v) || v.busy || v.hash !== '#admin-users' || !Number.isSafeInteger(id)) return;
    $('userOps').classList.add('hidden');
    $('selfHint').classList.add('hidden');
    $('userSummary').textContent = '';
    $('userDialog').showModal();
    message('detailMsg', '加载中…');
    const serial = ++v.detailSerial;
    try {
      const { user } = await API.adminUser(id);
      if (!active(v) || serial !== v.detailSerial) return;
      renderDetail(user);
      message('detailMsg', '');
    } catch (err) {
      if (active(v) && serial === v.detailSerial) report(err, 'detailMsg');
    }
  }

  function closeDetail() {
    if (!view || view.busy) return;
    view.detailSerial++;
    view.target = null;
    $('resetForm').reset();
    $('userDialog').close();
  }

  function changeUser(change, label) {
    const user = view?.target;
    if (!user || user.id === API.getUser()?.id || !window.confirm('确认' + label + '（' + user.username + '）？')) return;
    return save('detailMsg', async (v) => {
      const result = await API.updateUser(user.id, change);
      if (!active(v)) return;
      renderDetail(result.user);
      message('detailMsg', '已更新用户信息');
      return retry();
    });
  }

  function changeRole() {
    const role = $('detailRole').value;
    if (role === view.target?.role) return message('detailMsg', '角色未改变');
    return changeUser({ role }, '将角色修改为' + roles[role]);
  }

  function toggleUser() {
    const enabled = view.target?.status === 'active';
    return changeUser({ status: enabled ? 'disabled' : 'active' }, $('toggleUser').textContent);
  }

  function freezeUser() {
    if (view?.target?.status === 'active') return changeUser({ freeze_hours: 24 }, '冻结账号 24 小时并结束所有会话');
  }

  function disablePermanently() {
    if (view?.target?.frozen_until) return changeUser({ status: 'disabled' }, '改为永久禁用，取消自动解冻');
  }

  function resetPassword(e) {
    e.preventDefault();
    const user = view?.target;
    if (!user || user.id === API.getUser()?.id) return;
    return save('detailMsg', async (v) => {
      const password = $('resetPassword').value;
      checkPassword(password, $('resetConfirm').value);
      if (!window.confirm('确认重置 ' + user.username + ' 的密码？')) return message('detailMsg', '');
      $('resetForm').reset();
      await API.resetUserPassword(user.id, password);
      if (active(v)) message('detailMsg', '密码已重置，该用户须重新登录');
    });
  }

  $('userDialog').addEventListener('cancel', (e) => {
    e.preventDefault();
    closeDetail();
  });
  window.addEventListener('storage', (e) => {
    if (view && (e.key === 'token' || e.key === null) && API.getToken() !== view.token) {
      hide();
      ChatPage.resetConversations();
      navigate('#login');
    }
  });

  return { show, hide, retry, search, turn, saveName, previewAvatar, changePassword, createUser, detail,
    closeDetail, changeRole, toggleUser, freezeUser, disablePermanently, resetPassword };
})();
