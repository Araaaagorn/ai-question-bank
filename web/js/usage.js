/* 与个人中心分开，避免教师或管理员的统计请求进入学生页面。 */
const UsagePage = (() => {
  const $ = id => document.getElementById(id);
  const page = document.createElement('div');
  page.id = 'page-usage';
  page.className = 'page hidden';
  document.body.append(page);
  let generation = 0;
  let currentToken = null;
  const errors = {
    DONATION_INSUFFICIENT_QUOTA: '可转赠次数不足，请刷新余额。',
    DONATIONS_DISABLED: '当前未开启转赠。',
    DONATION_EXPIRED: '原请求已到期，未创建转赠，请核对今日余额。',
    QUOTA_TARGET_UNAVAILABLE: '对象不存在、已停用或不属于当前教师。',
    QUOTA_PRICE_REQUIRED: '未配置统一参考价，请留空参考预算。',
    INVALID_REQUEST: '请检查编号、次数或预算范围。',
    TEACHER_MODE_REQUIRED: '当前是平台授权模式，无法修改教师额度。',
    IDEMPOTENCY_CONFLICT: '此操作已提交，请刷新后核对转赠流水。',
    FORBIDDEN: '当前账号无权执行此操作。'
  };
  async function request(path, method = 'GET', data) {
    const token = currentToken;
    if (!token || API.getToken() !== token) throw new Error('登录状态已改变，请重新登录。');
    const response = await fetch('/api/v1' + path, {
      method, cache: 'no-store',
      signal: path === '/donations' && method === 'POST' ? globalThis.AbortSignal?.timeout?.(30000) : undefined,
      headers: { Authorization: 'Bearer ' + token, 'Content-Type': 'application/json' },
      body: data ? JSON.stringify(data) : undefined
    });
    if (response.status === 401) {
      if (location.hash === '#usage' && API.getToken() === token) window.app.endSession();
      throw new Error('登录已过期。');
    }
    const result = await response.json();
    if (!response.ok) throw Object.assign(new Error(errors[result.code] || result.error || '操作失败，请刷新后重试。'),
      {status:response.status, code:result.code});
    return result;
  }
  const scopeName = {teacher: '教师默认（每人）', student: '学生例外', question: '题目共享', pool: '教师总上限'};
  const time = seconds => new Date(seconds * 1000).toLocaleString('zh-CN', {timeZone:'Asia/Shanghai', hour12:false});
  const count = n => n == null ? '—' : n.toLocaleString('zh-CN');
  const money = n => n == null ? '—' : '¥' + (n / 1000000).toFixed(6);
  function table(headers, rows) {
    if (!rows.length) return '<p class="usage-empty">暂无记录</p>';
    return '<div class="usage-table"><table><thead><tr>' +
      headers.map(h => '<th>' + escapeHtml(h) + '</th>').join('') +
      '</tr></thead><tbody>' + rows.map(row => '<tr>' + row.map(cell =>
        '<td>' + escapeHtml(cell) + '</td>').join('') + '</tr>').join('') + '</tbody></table></div>';
  }
  function fields(opts, admin) {
    const scopes = admin ? ['pool'] : ['teacher', 'student', 'question'];
    return '<section class="account-card"><h3>每日额度</h3>' +
      '<form id="limitForm" class="account-row"><label>范围<select id="limitScope">' +
      scopes.map(s => '<option value="' + s + '">' + scopeName[s] + '</option>').join('') +
      '</select></label><label id="limitTargetLabel"><span>对象 ID</span>' +
      '<input type="number" min="1" max="2147483647" id="limitTarget"></label>' +
      '<label>次数<input id="limitCalls" type="number" min="1" max="10000" value="' + opts.daily + '" required></label>' +
      '<label>Token 上限<input id="limitTokens" type="number" min="' + opts.reserve + '" max="1000000000" placeholder="可选"></label>' +
      '<label>参考预算（分）<input id="limitCents" type="number" min="1" max="100000000" ' +
      (opts.unit_price ? 'placeholder="可选"' : 'placeholder="未设参考价" disabled') + '></label>' +
      '<button class="btn btn-primary" id="limitSave">保存规则</button></form>' +
      '<p>上海时间 00:00 重置。' + (admin ? '教师总上限覆盖其本人和所有学生。' :
        '学生例外替代教师默认规则。教师本人优先使用当日转赠。题目上限、管理员总上限同时生效。') +
      '每次预留 ' + count(opts.reserve) + ' Token，收到用量后按实际值核算。' +
      (opts.unit_price ? '统一参考价为每百万 Token ' + count(opts.unit_price) + ' 元。' : '') +
      '</p><div id="limitRules"></div></section>';
  }
  function renderRules(rules, admin, epoch) {
    const box = $('limitRules');
    if (!rules.length) {
      box.innerHTML = '<p class="usage-empty">未设置额外规则，使用系统默认额度。</p>';
      return;
    }
    box.innerHTML = table(['教师 ID','范围','对象 ID','次数','Token','参考预算（分）','操作'],
      rules.map(r => [r.teacher_id,scopeName[r.scope],r.target_id || '—',r.calls,
        count(r.tokens || null),count(r.cents || null),'']));
    box.querySelectorAll('tbody tr').forEach((row,i) => {
      const r = rules[i];
      const cell = row.lastElementChild;
      if (admin !== (r.scope === 'pool')) { cell.textContent = '只读'; return; }
      const remove = document.createElement('button');
      remove.className = 'btn btn-sm btn-secondary';
      remove.textContent = '移除';
      remove.onclick = () => {
        if (confirm('确认移除此规则？当天已用记录会保留。'))
          save(remove, '/ai/quotas', 'PUT', {scope:r.scope,target_id:r.target_id,
            teacher_id:r.teacher_id,reset:true}, '规则已移除。', epoch);
      };
      cell.append(remove);
    });
  }
  function report(opts, stats, admin) {
    const now = opts.today[0];
    const metrics = [['累计学生净扣次',count(stats.total_calls)],['今日教师自用',count(now.own)],
      ['今日已核 Token',count(now.tokens)],['今日参考金额',money(now.micros)],['今日待核对',count(now.pending)]];
    return '<section class="account-card"><div class="usage-metrics">' +
      metrics.map(([title,value]) => '<div>' + title + '<strong>' + escapeHtml(value) + '</strong></div>').join('') +
      '</div><p>统计' + (admin ? '全部教师' : '本教师') + '的教师 API。转赠和已释放预扣不计入学生调用。无用量回执或参考价时显示「—」。参考金额仅用于预算管理。</p>' +
      '<button id="usageExportCsv" type="button" class="btn btn-sm btn-secondary">导出用量 CSV</button></section>';
  }
  /* 只取当前视图展示的统计。外部值仅允许非负整数和 ISO 日期，
   * 无效值留空，避免把文本或电子表格公式带入文件。 */
  function reportCsv(now, stats, admin, day) {
    const number = v => Number.isSafeInteger(v) && v >= 0 ? v : '';
    const date = v => typeof v === 'string' && /^\d{4}-\d{2}-\d{2}$/.test(v) ? v : '';
    const scope = admin ? '全站' : '本教师';
    const peers = admin ? stats.by_teacher : stats.by_student;
    const rows = [
      ['统计范围','统计项目','上海日期',admin ? '教师 ID' : '学生 ID','统计值','单位'],
      [scope,'累计学生净扣次','','',number(stats.total_calls),'次'],
      [scope,'今日教师自用',day,'',number(now.own),'次'],
      [scope,'今日已核 Token',day,'',number(now.tokens),'Token'],
      [scope,'今日参考金额',day,'',number(now.micros) === '' ? '' : (now.micros / 1000000).toFixed(6),'元'],
      [scope,'今日待核对',day,'',number(now.pending),'次']
    ];
    for (const d of stats.by_day.slice().reverse())
      rows.push([scope,'每日学生净扣次',date(d.day),'',number(d.calls),'次']);
    for (const p of peers)
      rows.push([scope,admin ? '按教师汇总' : '按学生汇总','',number(admin ? p.teacher_id : p.student_id),number(p.calls),'次']);
    const cell = v => '"' + String(v).replace(/"/g, '""') + '"';
    return '\uFEFF' + rows.map(row => row.map(cell).join(',')).join('\r\n') + '\r\n';
  }
  function bindExport(now, stats, user, epoch) {
    const {id,role} = user;
    if (role !== 'teacher' && role !== 'admin') return;
    const day = new Date(Date.now() + 8 * 3600000).toISOString().slice(0,10);
    $('usageExportCsv').onclick = () => {
      const active = API.getUser();
      if (epoch !== generation || !currentToken || API.getToken() !== currentToken ||
          active?.role !== role || active.id !== id || location.hash !== '#usage') return;
      const blob = new Blob([reportCsv(now, stats, role === 'admin', day)], {type:'text/csv;charset=utf-8'});
      const a = document.createElement('a');
      a.download = 'ai-usage-' + role + '-' + day + '.csv';
      a.href = URL.createObjectURL(blob);
      try {
        document.body.append(a);
        a.click();
        $('usageStatus').textContent = '已请求下载 ' + a.download + '。更新数据请先刷新。';
      } finally {
        a.remove();
        URL.revokeObjectURL(a.href);
      }
    };
  }
  function trend(stats, admin) {
    const byPeer = admin ? stats.by_teacher : stats.by_student;
    return '<section class="account-card usage-columns"><div><h3>每日学生净扣次</h3>' +
      table(['日期','次数'], stats.by_day.slice().reverse().map(d => [d.day,count(d.calls)])) +
      '</div><div><h3>按' + (admin ? '教师' : '学生') + '汇总</h3>' +
      table([admin ? '教师 ID' : '学生 ID','次数'], byPeer.map(o => [o.teacher_id || o.student_id,count(o.calls)])) +
      '</div></section>';
  }
  function giftForm(teachers) {
    return '<section class="account-card"><h3>转赠今日 AI 次数</h3><div id="donateAction"></div></section>' +
      '<section class="account-card"><h3>今日个人额度</h3>' + table(['教师','上限','个人调用','已转赠','剩余'],
        teachers.map(t => [(t.name || '教师') + ' #' + t.teacher_id,t.limit,t.call_count,t.donated,t.remaining])) + '</section>';
  }

  // 每个学生同一时间只允许一笔待确认转赠。确认后留下版本标记，阻止旧标签页拿空表单再发一笔。
  const giftSlot = id => 'aqb.donation.v1.' + id;
  function readPending(raw, studentId) {
    if (raw === null || /^done:[a-f0-9]{32}$/.test(raw)) return null;
    const {student_id,teacher_id,amount,expires_at,idempotency_key} = JSON.parse(raw);
    if (student_id !== studentId || !Number.isSafeInteger(teacher_id) || teacher_id <= 0 ||
        !Number.isSafeInteger(amount) || amount < 1 || amount > 10000 ||
        !Number.isSafeInteger(expires_at) || expires_at <= 0 || !Number.isFinite(new Date(expires_at * 1000).getTime()) ||
        typeof idempotency_key !== 'string' || !/^[a-f0-9]{32}$/.test(idempotency_key)) throw new Error('无效的转赠记录');
    return {teacher_id,amount,expires_at,idempotency_key};
  }
  // 已进入业务判定且明确被拒，才可以结束这笔操作。登录过期、网络错误或服务端异常均保留原键。
  const rejectedGift = {
    INVALID_REQUEST: 400, DONATION_INSUFFICIENT_QUOTA: 400, DONATIONS_DISABLED: 403,
    QUOTA_TARGET_UNAVAILABLE: 404, IDEMPOTENCY_CONFLICT: 409, DONATION_EXPIRED: 409
  };
  async function postGift(slot, studentId, snapshot, body, active) {
    return navigator.locks.request(slot, {ifAvailable: true}, async lock => {
      if (!active()) return;
      if (!lock) return {message:'另一页面正在确认转赠，请稍后刷新。'};
      if (localStorage.getItem(slot) !== snapshot) return {refresh:true, message:'转赠状态已变更，请核对最新流水。'};
      if (!body.idempotency_key) {
        if (Date.now() >= body.expires_at * 1000) return {refresh:true, message:'已跨过上海午夜，请重新核对今日余额。'};
        body.idempotency_key = Array.from(crypto.getRandomValues(new Uint8Array(16)),
          n => n.toString(16).padStart(2,'0')).join('');
        snapshot = JSON.stringify({student_id:studentId, ...body});
        localStorage.setItem(slot, snapshot);
        if (localStorage.getItem(slot) !== snapshot) throw new Error('转赠记录未保存');
      }
      if (!active()) return;
      let message;
      try {
        const {donation} = await request('/donations', 'POST', body);
        if (!Number.isSafeInteger(donation?.id) || donation.id <= 0 || donation.teacher_id !== body.teacher_id ||
            donation.amount !== body.amount || donation.expires_at !== body.expires_at) throw new Error('转赠回执不匹配');
        message = '已确认转赠 ' + body.amount + ' 次，流水号 #' + donation.id + '。';
      } catch (err) {
        if (!err.status || rejectedGift[err.code] !== err.status)
          return {message:'尚未确认转赠结果，请在当前浏览器重试原请求。'};
        message = err.message;
      }
      if (localStorage.getItem(slot) === snapshot) localStorage.setItem(slot, 'done:' + body.idempotency_key);
      return {refresh:true, message};
    });
  }
  function bindDonation(opts, data, studentId, epoch) {
    const slot = giftSlot(studentId);
    const box = $('donateAction');
    if (!Number.isSafeInteger(studentId) || studentId < 1) {
      box.textContent = '无法核实学生账号，请重新登录。';
      return;
    }
    const active = () => generation === epoch && location.hash === '#usage' && currentToken &&
      currentToken === API.getToken() && API.getUser()?.role === 'student' && API.getUser().id === studentId;
    const reset = Math.floor(Date.parse(data.reset_at) / 1000);
    let snapshot, pending;
    try {
      snapshot = localStorage.getItem(slot);
      pending = readPending(snapshot, studentId);
    } catch {
      box.textContent = '无法读取本机转赠记录，已暂停转赠。请检查浏览器存储并核对流水。';
      return;
    }
    if (!pending && !opts.donations_enabled) { box.textContent = '当前站点未开启转赠。'; return; }
    if (!globalThis.navigator?.locks?.request || !Number.isSafeInteger(reset)) {
      box.textContent = '转赠需要支持 Web Locks 的浏览器和有效的额度日期。请通过 HTTPS 或 localhost 访问并刷新。';
      return;
    }
    async function submit(button, body, prompt) {
      if (button.disabled || !active() || !confirm(prompt)) return;
      button.disabled = true;
      if (!pending) $('donateTeacher').disabled = $('donateAmount').disabled = true;
      $('usageStatus').textContent = '正在确认转赠…';
      let result;
      try {
        result = await postGift(slot, studentId, snapshot, body, active);
      } catch {
        if (active()) {
          $('usageStatus').textContent = '无法安全保存转赠状态，已暂停。请检查浏览器存储并核对流水。';
          box.textContent = '请在核对后刷新页面。';
        }
        return;
      }
      if (!active() || !result) return;
      if (result.refresh) return show(result.message);
      $('usageStatus').textContent = result.message;
      bindDonation(opts, data, studentId, epoch);
    }
    if (pending) {
      const expired = pending.expires_at < reset;
      const detail = '向教师 #' + pending.teacher_id + ' 转赠 ' + pending.amount +
        ' 次（上海时间 ' + time(pending.expires_at) + ' 到期）';
      const label = expired ? '核对已到期请求' : '重试原转赠';
      box.innerHTML = '<p>待确认：' + escapeHtml(detail) + '。' +
        (expired ? '只核对原流水，不会动用今天的额度。' : '已成功的请求不会重复扣减。若此前未成功，本次将提交原转赠。') +
        '</p><button class="btn btn-primary" type="button" id="donateRetry">' + label + '</button>';
      const retry = $('donateRetry');
      retry.onclick = () => submit(retry, pending, label + '：' + detail + '？');
      return;
    }
    const eligible = data.teachers.filter(t => t.remaining > 0);
    if (!eligible.length) {
      box.textContent = '暂无可转赠次数。教师需要先启用 AI 配置，学生当天还需有个人剩余额度。';
      return;
    }
    box.innerHTML = '<form class="account-row" id="donateForm"><label>接收教师<select id="donateTeacher">' +
      eligible.map(t => '<option value="' + t.teacher_id + '">' + escapeHtml(t.name || '教师') +
        ' #' + t.teacher_id + ' · 可转赠 ' + t.remaining + ' 次</option>').join('') +
      '</select></label><label>转赠次数<input type="number" min="1" id="donateAmount" value="1" required></label>' +
      '<button class="btn btn-primary" id="donateSubmit">确认转赠</button></form>' +
      '<p>仅转赠该教师名下的个人剩余次数，提交后无法撤销。接收教师本人可使用，上海时间午夜失效。无需付款或提供 API 密钥。</p>';
    const teacher = $('donateTeacher'), amount = $('donateAmount'), button = $('donateSubmit');
    teacher.onchange = () => { amount.max = eligible.find(t => t.teacher_id === Number(teacher.value)).remaining; };
    teacher.onchange();
    $('donateForm').onsubmit = event => {
      event.preventDefault();
      const body = {teacher_id:Number(teacher.value), amount:Number(amount.value), expires_at:reset};
      return submit(button, body, '确认新转赠给教师 #' + body.teacher_id + '，共 ' + body.amount + ' 次当日额度？提交后不可撤销。');
    };
  }
  function gifts(log, usage, student) {
    const ledger = '<section class="account-card"><h3>' + (student ? '发出' : '收到') + '的转赠</h3>' +
      table(['流水号',student ? '教师 ID' : '学生 ID','转赠时间','次数','已用','状态'],log.donations.map(g =>
        [g.id,student ? g.teacher_id : g.student_id,time(g.created_at),g.amount,g.used,
         g.used === g.amount ? '已用完' : g.expired ? '已到期' : '可用 ' + (g.amount - g.used) + ' 次'])) + '</section>';
    return ledger + (student ? '' : '<section class="account-card"><h3>转赠消费明细</h3>' +
      table(['扣次编号','转赠流水号','题号','时间','状态'],usage.usage.map(r =>
        [r.charge_id,r.donation_id,r.question_id,time(r.created_at),r.released ? '已释放' : '扣减 1 次'])) + '</section>');
  }
  async function save(button, path, method, body, message, epoch) {
    button.disabled = true;
    try {
      await request(path, method, body);
      if (generation === epoch) show(message);
    } catch (e) {
      if (generation === epoch) {
        $('usageStatus').textContent = e.message;
        button.disabled = false;
      }
    }
  }
  function bindRules(opts, admin, epoch) {
    if (!$('limitForm')) return;
    const scopeChanged = () => {
      const scope = $('limitScope').value;
      $('limitTargetLabel').classList.toggle('hidden', scope === 'teacher');
      $('limitTarget').disabled = scope === 'teacher';
      $('limitTarget').required = scope !== 'teacher';
      $('limitTargetLabel').querySelector('span').textContent = ({student:'学生',question:'题目',pool:'教师'}[scope] || '对象') + ' ID';
    };
    $('limitScope').onchange = scopeChanged;
    scopeChanged();
    $('limitForm').onsubmit = e => {
      e.preventDefault();
      const data = {scope:$('limitScope').value,calls:Number($('limitCalls').value)};
      if (data.scope !== 'teacher') data[admin ? 'teacher_id' : 'target_id'] = Number($('limitTarget').value);
      if ($('limitTokens').value) data.tokens = Number($('limitTokens').value);
      if ($('limitCents').value) data.cents = Number($('limitCents').value);
      save($('limitSave'),'/ai/quotas','PUT',data,'规则已保存，下次提交生效。',epoch);
    };
    renderRules(opts.rules,admin,epoch);
  }
  function hide() {
    generation++;
    currentToken = null;
    page.classList.add('hidden');
    page.replaceChildren();
  }
  async function show(message = '') {
    hide();
    currentToken = API.getToken();
    const epoch = generation;
    const user = API.getUser(), student = user?.role === 'student', admin = user?.role === 'admin';
    document.querySelectorAll('.page').forEach(el => el.classList.add('hidden'));
    $('navbar').classList.remove('hidden');
    page.classList.remove('hidden');
    page.innerHTML = '<div class="container"><div class="chat-header"><a class="btn btn-sm btn-secondary" href="#questions">← 题库</a>' +
      '<h2>' + (admin ? '全局额度与用量' : '额度与用量') + '</h2><button id="usageReload" class="btn btn-sm btn-secondary">刷新</button>' +
      '</div><div role="status" id="usageStatus">正在查询…</div><div id="usageBody"></div></div>';
    $('usageReload').onclick = () => show();
    try {
      const [opts,data,log,usage] = await Promise.all([
        request('/ai/quotas'),request(student ? '/me/quota' : admin ? '/admin/usage-stats' : '/teacher/ai-usage'),
        admin ? null : request('/donations'),student || admin ? null : request('/teacher/donation-usage')]);
      if (epoch !== generation || currentToken !== API.getToken() || user?.id !== API.getUser()?.id ||
          user?.role !== API.getUser()?.role) return;
      $('usageStatus').textContent = opts.teacher_mode ? message : '当前采用平台授权模式，教师额度设置和转赠不可用。下方保留历史记录。';
      $('usageBody').innerHTML = student ? giftForm(data.teachers) + gifts(log,null,true) :
        report(opts,data,admin) + (opts.teacher_mode ? fields(opts,admin) : '') +
        (admin ? '' : gifts(log,usage,false)) + trend(data,admin);
      if (student) bindDonation(opts, data, user.id, epoch);
      else {
        bindExport(opts.today[0], data, user, epoch);
        bindRules(opts, admin, epoch);
      }
    } catch (e) {
      if (epoch === generation) $('usageStatus').textContent = message + e.message + ' 请检查服务连接后刷新。';
    }
  }
  window.addEventListener('storage', event => {
    if (currentToken && (event.key === 'token' || event.key === null) && currentToken !== API.getToken()) {
      hide();
      ChatPage.resetConversations();
      navigate('#login');
    } else if (currentToken && currentToken === API.getToken() && location.hash === '#usage' &&
               API.getUser()?.role === 'student' && event.key === giftSlot(API.getUser().id)) {
      show('转赠状态已变更，请核对最新流水。');
    }
  });
  return {hide,show};
})();
