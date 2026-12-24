/* ── 对话页（题目详情 + AI 对话） ──
 *
 * 接入 Pi Agent v1.2 异步任务：
 *   - 进入页面时查询 AI 授权状态（GET /api/v1/ai/access）
 *   - 发送时 POST /api/v1/chat 得到 job_id，轮询 GET /api/v1/chat/{job_id}
 *   - 支持取消（DELETE /api/v1/chat/{job_id}）
 *   - 支持追问：同一题目同一模式下复用 conversation_id
 *   - 支持三种模式：solve / hint / review
 */
const ChatPage = (() => {
  const $ = (id) => document.getElementById(id);
  let currentQuestionId = null;
  let currentMode = 'solve';
  let chatMockNoticeShown = false;

  /* conversation_id 按 "题目 + 模式" 隔离保存，支持同题追问 */
  const conversations = new Map();

  /* 当前正在进行的任务控制器 */
  let activeController = null;
  let activeJobId = null;

  /* AI 权限状态 */
  let aiAccess = null;
  let accessEpoch = 0;

  /* C3：分支状态。forkParentId 非空时，下一条提问从该节点分叉。 */
  let forkParentId = null;
  let treeNodes = [];
  let treeConversationId = null;
  let treeHidden = false;
  const collapsedNodes = new Set();
  let treeEpoch = 0;
  let restoring = false;
  let detailEpoch = 0;
  let copyToExport = null;

  /* ── UI 辅助 ── */
  function getModeLabel(mode) {
    return { solve: '完整讲解', hint: '分层提示', review: '错因分析' }[mode] || mode;
  }

  function setSendEnabled(enabled) {
    $('chatSendBtn').disabled = !enabled;
  }

  function setCancelVisible(visible) {
    const btn = $('chatCancelBtn');
    if (visible) btn.classList.remove('hidden');
    else btn.classList.add('hidden');
  }

  function setInputsEnabled(enabled) {
    $('chatInput').disabled = !enabled;
    $('chatMode').disabled = !enabled;
    $('studentAnswerInput').disabled = !enabled;
  }

  function renderAiAccess() {
    const el = $('aiAccessStatus');
    if (!aiAccess) {
      el.classList.add('hidden');
      return;
    }
    el.classList.remove('hidden');
    const statusMap = {
      active: { cls: 'status-active', text: 'AI 权限已启用' },
      not_granted: { cls: 'status-denied', text: '尚未获得 AI 使用权限，请联系平台负责人' },
      revoked: { cls: 'status-denied', text: 'AI 使用权限已撤销，请联系平台负责人' },
      expired: { cls: 'status-denied', text: 'AI 使用权限已到期，请联系平台负责人' },
    };
    /* teacher 路由模式下后端用 reason_code 说明不可用原因，比笼统的 not_granted 更有用 */
    const reasonMap = {
      AI_API_NOT_CONFIGURED: '该题所属教师尚未配置 AI API，请联系任课教师',
      AI_API_DISABLED: '该题所属教师的 AI API 已停用，请联系任课教师',
      AI_QUOTA_EXCEEDED: '今日 AI 次数或预算不足',
      AI_TEACHER_ONLY: '教师只能使用自己的 AI 配置',
      QUESTION_NOT_FOUND: '题目不存在或已删除',
      AI_CREDENTIALS_UNAVAILABLE: 'AI 配置暂时不可用，请稍后重试',
      AI_API_UNAVAILABLE: 'AI 服务暂时不可用，请稍后重试',
    };
    const info = (aiAccess.status !== 'active' && reasonMap[aiAccess.reason_code])
      ? { cls: 'status-denied', text: reasonMap[aiAccess.reason_code] }
      : (statusMap[aiAccess.status] || { cls: 'status-denied', text: 'AI 权限状态未知' });
    el.className = 'ai-access-status ' + info.cls;
    let text = info.text;
    if (aiAccess.expires_at) {
      text += '（到期：' + aiAccess.expires_at + '）';
    }
    /* 学生配额：applies=false 表示当前角色不计次，不展示 */
    const quota = aiAccess.quota;
    if (quota && quota.applies) {
      text += '；今日剩余 ' + quota.remaining + '/' + quota.limit + ' 次';
      if (quota.reset_at) {
        text += '（' + quota.reset_at + ' 重置）';
      }
    }
    el.textContent = text;
  }

  async function refreshAiAccess(silent) {
    const epoch = ++accessEpoch;
    try {
      const next = await API.aiAccess(currentQuestionId);
      if (epoch !== accessEpoch) return null;
      aiAccess = next;
    } catch (e) {
      if (epoch !== accessEpoch) return null;
      if (!silent) {
        addMessage('system', 'AI 权限查询失败：' + (e.message || '未知错误'));
      }
      aiAccess = { status: 'not_granted', allowed: false, expires_at: null };
    }
    renderAiAccess();
    setSendEnabled(!restoring && !activeController && (aiAccess.allowed || API.isOfflineDemo()));
    return aiAccess;
  }

  /* ── 页面生命周期 ── */
  function show(questionId) {
    /* 切题前先中止上一个活动任务：否则迟到的成功回调会把回复追加到新题目
     * 的聊天区，并把 conversation_id 写进新题目的会话键。 */
    if (activeController) {
      activeController.abort();
      activeController = null;
      activeJobId = null;
    }
    currentQuestionId = parseInt(questionId, 10);
    aiAccess = null;
    setSendEnabled(false);
    $('page-login').classList.add('hidden');
    $('navbar').classList.remove('hidden');
    $('page-questions').classList.add('hidden');
    $('page-chat').classList.remove('hidden');

    // 重置
    $('chatMessages').innerHTML = '';
    chatMockNoticeShown = false;
    $('chatInput').value = '';
    $('studentAnswerInput').value = '';
    $('detailLoading').classList.remove('hidden');
    $('detailError').classList.add('hidden');
    $('detailContent').classList.add('hidden');
    $('aiAccessStatus').classList.add('hidden');
    setCancelVisible(false);
    /* 旧任务被 abort 后不会走 finally 恢复 UI，这里必须重新放开输入态，
     * 否则「提问后立刻切题」会让新题的输入框一直禁用。 */
    setInputsEnabled(true);
    /* 分支面板按会话隔离：换题必须清空，否则会把上一题的节点带过来。 */
    resetTree();
    setQuotaText('');

    // 默认模式
    currentMode = 'solve';
    $('chatMode').value = currentMode;
    syncReviewInput();
    updateUserInfo();
    loadQuestionDetail(currentQuestionId);

    /* 个人中心的深链接仅用于选择会话，归属及教学模式由服务端的节点树决定。 */
    const link = /^#chat\/([1-9]\d*)\/([0-9a-f]{8}(?:-[0-9a-f]{4}){3}-[0-9a-f]{12})\/([1-9]\d*)$/i.exec(window.location.hash);
    if (link && Number(link[1]) === currentQuestionId) {
      loadTree(link[2], { restore: true, nodeId: Number(link[3]) });
    } else {
      addMessage('system', '请在下方输入你的问题，AI 将为你解答这道题。');
      const existing = conversations.get(getConversationKey());
      if (existing) loadTree(existing, { restore: true });
    }

    /* 离线演示时明确告知 */
    if (typeof API !== 'undefined' && API.isOfflineDemo && API.isOfflineDemo()) {
      addMessage('system', '⚠ 离线演示模式：数据来自前端内置演示集，未连接后端，回复不是真实 AI 生成。');
    }

    // 查询 AI 权限（非阻塞）
    refreshAiAccess(true);
  }

  function updateUserInfo() {
    const user = API.getUser();
    $('userInfo').textContent = user ? (user.name || user.username) + ' (' + (user.role === 'admin' ? '管理员' : user.role === 'teacher' ? '老师' : '学生') + ')' : '';
  }

  async function loadQuestionDetail(id) {
    const epoch = ++detailEpoch;
    clearExportEditor();
    const canPublish = API.getUser()?.role === 'teacher' && !API.isOfflineDemo?.() &&
                       typeof API.aiAnswer === 'function';
    /* 重试时先复位到加载态 */
    $('detailError').classList.add('hidden');
    $('detailContent').classList.add('hidden');
    $('detailLoading').classList.remove('hidden');
    try {
      const data = await API.questionDetail(id, { includeVersion: canPublish });
      if (epoch !== detailEpoch) return;
      const q = data.question;
      renderDetail(q);
      $('chatQuestionTitle').textContent = '题目 #' + q.id;
      if (canPublish && q.version) loadExportEditor(q, epoch);
    } catch (e) {
      if (epoch !== detailEpoch) return;
      $('detailLoading').classList.add('hidden');
      $('detailErrorText').textContent = '加载题目失败：' + (e.message || '未知错误');
      $('detailError').classList.remove('hidden');
    }
  }

  function clearExportEditor() {
    copyToExport = null;
    $('aiExportEditor')?.remove();
  }

  /* 与对话树隔离的公开稿。仅在教师主动选择时复制一段回复，提交前再次确认。 */
  async function loadExportEditor(q, epoch) {
    let state;
    try {
      state = await API.aiAnswer(q.id);
      if (epoch !== detailEpoch) return;
      if (state.question_version !== q.version) throw new Error('题目有更新，请刷新后核对');
    } catch (e) {
      if (epoch === detailEpoch && e.status !== 403) {
        addMessage('system', '加载导出授权失败：' + e.message);
      }
      return;
    }
    const editor = document.createElement('details');
    editor.id = 'aiExportEditor';
    editor.className = 'q-answer';
    editor.innerHTML = `
      <summary>AI 解答导出授权</summary>
      <p>所有引用本题的试卷都可按各自策略导出此解答。请先核对内容并移除个人信息。</p>
      <div class="form-group">
        <label for="aiExportText">公开解答</label>
        <textarea id="aiExportText" rows="4" placeholder="填写审核后的解答，或从自己的对话树复制一条助手回复"></textarea>
      </div>
      <div class="chat-tree-head">
        <button type="button" id="aiExportPublish" class="btn btn-sm btn-primary">授权导出</button>
        <button type="button" id="aiExportRevoke" class="btn btn-sm btn-secondary">撤销授权</button>
        <span id="aiExportStatus" role="status" class="chat-tree-status"></span>
      </div>`;
    $('detailContent').appendChild(editor);
    const input = $('aiExportText'), status = $('aiExportStatus');
    const publish = $('aiExportPublish'), revoke = $('aiExportRevoke');
    function sync() {
      input.value = state.answer;
      publish.textContent = state.published ? '更新授权解答' : '授权导出';
      revoke.hidden = !state.published;
      status.textContent = '题目第 ' + q.version + ' 版 · ' +
        (state.published ? '已授权导出' : '未授权');
    }
    async function save(remove) {
      if (epoch !== detailEpoch || input.disabled) return;
      const answer = input.value.trim();
      if (!remove && (!answer || new TextEncoder().encode(answer).length > 32768)) {
        status.textContent = '请输入非空解答，最多 32 KiB';
        return;
      }
      if (!window.confirm(remove ? '撤销此题的导出授权？已下载的副本无法召回。' :
          '确认已移除私密信息，并允许引用本题的试卷按导出策略公开此解答？')) return;
      input.disabled = publish.disabled = revoke.disabled = true;
      try {
        state = remove ? await API.revokeAiAnswer(q.id, q.version, state.revision) :
          await API.publishAiAnswer(q.id, { question_version: q.version, revision: state.revision,
                                           confirm: true, answer });
        if (epoch === detailEpoch) sync();
      } catch (e) {
        status.textContent = e.message || '授权操作失败，请稍后重试';
      } finally {
        input.disabled = publish.disabled = revoke.disabled = false;
      }
    }
    publish.onclick = () => save(false);
    revoke.onclick = () => save(true);
    input.oninput = () => { status.textContent = '草稿尚未发布'; };
    copyToExport = (content) => {
      if (epoch !== detailEpoch || input.disabled) return;
      if (input.value !== state.answer && !window.confirm('覆盖当前未发布的草稿？')) return;
      editor.open = true;
      input.value = content;
      input.oninput();
      input.focus();
    };
    sync();
    renderTree();
  }

  function renderDetail(q) {
    $('detailLoading').classList.add('hidden');
    $('detailContent').classList.remove('hidden');

    $('qContent').textContent = q.content;

    // 选项
    const optsEl = $('qOptions');
    if (Array.isArray(q.options) && q.options.length > 0) {
      optsEl.innerHTML = q.options.map(opt =>
        `<div class="q-opt-item"><span class="q-opt-label">${escapeHtml(opt.label)}.</span>${escapeHtml(opt.text)}</div>`
      ).join('');
    } else {
      optsEl.innerHTML = '<p class="q-opt-empty">（本题为简答/填空类型，无选项）</p>';
    }

    // 类型标签
    const typeMap = { 'single_choice': '选择题', 'short_answer': '简答题' };
    $('qType').textContent = typeMap[q.type] || q.type;

    // 知识点
    const kps = Array.isArray(q.knowledge_points) ? q.knowledge_points : [];
    $('qKnowledge').textContent = kps.length > 0 ? kps.join('、') : '';

    // 答案 & 解析
    $('qAnswer').textContent = q.answer || '（暂无）';
    $('qAnalysis').textContent = q.analysis || '（暂无）';
    if (typeof renderMathText === 'function') {
      ['qContent', 'qAnswer', 'qAnalysis'].forEach(id => renderMathText($(id), $(id).textContent));
    }
  }

  /* ── 模式切换 ── */
  function onModeChange() {
    const newMode = $('chatMode').value;
    if (newMode === currentMode || restoring || activeController) return;
    currentMode = newMode;
    syncReviewInput();
    resetTree();
    $('chatMessages').innerHTML = '';
    const existing = conversations.get(getConversationKey());
    if (existing) loadTree(existing, { restore: true });
    else addMessage('system', '已切换为「' + getModeLabel(currentMode) + '」模式，将开启新对话。');
  }

  function syncReviewInput() {
    const input = $('studentAnswerInput');
    if (currentMode === 'review') {
      input.classList.remove('hidden');
    } else {
      input.classList.add('hidden');
    }
  }

  /* ── 对话管理 ── */
  function getConversationKey() {
    return currentQuestionId + ':' + currentMode;
  }

  /* key 可显式传入：异步回调里必须用发送时的快照键，不能用当前页面的键 */
  function setConversationId(id, key) {
    conversations.set(key || getConversationKey(), id);
  }

  /** 登出 / 切换用户时清空会话映射，避免复用上一个用户的 conversation_id */
  function resetConversations() {
    conversations.clear();
    ++accessEpoch;
    aiAccess = null;
    ++detailEpoch;
    clearExportEditor();
    resetTree();
    $('chatMessages').innerHTML = '';
    currentQuestionId = null;
    currentMode = 'solve';
    if (activeController) {
      activeController.abort();
      activeController = null;
      activeJobId = null;
    }
  }

  /* ── 发送消息 ── */
  async function sendMessage() {
    const input = $('chatInput');
    const text = input.value.trim();
    if (!text || !currentQuestionId || activeController || restoring) return;

    if (!aiAccess || !aiAccess.allowed) {
      if (!await refreshAiAccess(false) || activeController) return;
      if (!aiAccess || !aiAccess.allowed) {
        addMessage('system', '当前无法使用 AI 解答，请先申请 AI 使用权限。');
        return;
      }
    }

    const studentAnswer = currentMode === 'review' ? $('studentAnswerInput').value.trim() : undefined;
    if (currentMode === 'review' && !studentAnswer) {
      addMessage('system', '错因分析模式需要填写你的作答或过程。');
      return;
    }

    input.value = '';
    if (currentMode === 'review') $('studentAnswerInput').value = '';
    addMessage('user', text + (studentAnswer ? '\n（我的作答：' + studentAnswer + '）' : ''));

    const loadingId = addMessage('loading', 'AI 正在排队...');
    setSendEnabled(false);
    setInputsEnabled(false);
    setCancelVisible(true);

    /* 快照本次请求所属的题目/模式/会话键，供异步回调写回时使用 */
    const askedQuestionId = currentQuestionId;
    const askedMode = currentMode;
    const conversationKey = getConversationKey();
    const conversationId = conversations.get(conversationKey) || null;
    const askedParent = forkParentId;

    const myController = new AbortController();
    activeController = myController;

    try {
      const result = await API.chat({
        questionId: askedQuestionId,
        message: text,
        conversationId: conversationId,
        parentNodeId: askedParent || undefined,
        mode: askedMode,
        studentAnswer: studentAnswer,
        signal: myController.signal,
        onStatus: (job) => {
          updateLoadingText(loadingId, job);
        }
      });

      /* 任务已被切题/登出中止：丢弃迟到结果，不污染当前页面 */
      if (activeController !== myController) return;

      removeMessage(loadingId);
      addMessage('ai', result.reply || '（无回复）');
      addMessage('meta', formatUsage(result));

      if (result.conversation_id) {
        setConversationId(result.conversation_id, conversationKey);
        treeConversationId = result.conversation_id;
      }
      /* 本次提问已被写入节点树；清掉 fork 选择，避免下一次误挂到同一父节点。 */
      if (currentQuestionId === askedQuestionId) {
        forkParentId = null;
        renderForkHint();
        if (treeConversationId) await loadTree(treeConversationId);
      }
      if (activeController !== myController) return;

      if (!chatMockNoticeShown && API.isChatMocked && API.isChatMocked()) {
        chatMockNoticeShown = true;
        addMessage('system', '⚠ 上面这条回复来自前端内置演示数据：后端 /api/v1/chat 尚未实现，不是真实 AI 生成。');
      }
    } catch (e) {
      if (activeController !== myController) return;
      removeMessage(loadingId);
      handleChatError(e, text, studentAnswer);
    } finally {
      /* 只有当前任务仍是自己时才恢复 UI，避免覆盖新任务的禁用状态 */
      if (activeController === myController) {
        await refreshQuotaLine();
      }
      if (activeController === myController) {
        activeController = null;
        activeJobId = null;
        setSendEnabled(aiAccess?.allowed || API.isOfflineDemo());
        setInputsEnabled(true);
        setCancelVisible(false);
      }
    }
  }

  function updateLoadingText(loadingId, job) {
    const el = document.getElementById(loadingId);
    if (!el) return;
    const statusMap = {
      queued: 'AI 正在排队...',
      running: 'AI 正在解答...',
      succeeded: '解答完成',
      failed: '解答失败',
      cancelled: '已取消'
    };
    el.textContent = statusMap[job.status] || 'AI 处理中...';
    activeJobId = job.job_id || activeJobId;
  }

  function handleChatError(e, text, studentAnswer) {
    let message = e.message || '未知错误';
    if (e.code === 'AI_ACCESS_REQUIRED' || e.code === 'AI_ACCESS_REVOKED' || e.code === 'AI_ACCESS_EXPIRED') {
      message = 'AI 权限不足：' + message + '。请刷新权限或联系平台负责人。';
    } else if (e.code === 'AI_QUOTA_EXCEEDED') {
      /* 配额用尽：按服务器 quota.reset_at 提示，不退出登录、不自动重发 */
      const quota = (e.payload && e.payload.quota) || (aiAccess && aiAccess.quota) || null;
      message = '今日 AI 提问次数已用完或可用预算不足';
      if (quota && quota.reset_at) {
        message += '，额度将于 ' + quota.reset_at + ' 重置';
      }
      message += '。';
    } else if (e.code === 'CLIENT_CANCELLED') {
      message = '已取消解答。';
    } else if (e.code === 'CLIENT_TIMEOUT') {
      message = '等待解答超时，请稍后重试。';
    } else if (e.status === 429) {
      /* nginx limit_req（T3-C）：客户端触发限流，稍候即可，无需人工介入 */
      message = '请求过于频繁，请稍等几秒再试。';
    } else if (e.status === 502 || e.status === 503 || e.status === 504) {
      /* nginx 代理层错误：后端不可达或过载（与后端自身的业务错误区分开） */
      message = '服务暂时不可用（网关 ' + e.status + '），请稍后重试。';
    } else if (['CONVERSATION_NOT_FOUND', 'JOB_NOT_FOUND', 'AI_CREDENTIAL_CHANGED',
                'CONVERSATION_MODE_MISMATCH', 'CONVERSATION_LIMIT'].includes(e.code)) {
      conversations.delete(getConversationKey());
      forkParentId = null;
      renderForkHint();
      renderTree();
      $('chatInput').value = text;
      if (studentAnswer) $('studentAnswerInput').value = studentAnswer;
      const reason = ['CONVERSATION_NOT_FOUND', 'JOB_NOT_FOUND'].includes(e.code)
        ? '该会话已过期' : message;
      addMessage('system', reason + '。历史仍可查阅，重新发送将开启新对话。');
      return;
    } else if (e.code === 'NODE_NOT_FOUND') {
      forkParentId = null;
      renderForkHint();
      message = '所选分支节点不存在或不属于当前会话，请重新选择。';
    } else if (e.code === 'CONVERSATION_TOO_LONG') {
      message = '该分支上下文过长，请从更近的节点继续追问。';
    } else if (e.status === 401 || e.code === 'UNAUTHORIZED') {
      message = '登录已过期，请重新登录。';
    }
    addMessage('system', '对话失败：' + message);
  }

  function cancel() {
    if (activeController) {
      activeController.abort();
    }
  }

  /* ── 消息管理 ── */
  let msgCounter = 0;
  function addMessage(type, text, nodeId) {
    const id = 'msg-' + (++msgCounter);
    const el = document.createElement('div');
    el.id = id;
    el.className = 'msg msg-' + type;
    el.textContent = text;
    if (type === 'ai' && typeof renderMathText === 'function') renderMathText(el, text);
    $('chatMessages').appendChild(el);
    if (nodeId) el.dataset.nodeId = String(nodeId);
    else el.scrollIntoView({ behavior: 'smooth', block: 'end' });
    return id;
  }

  function removeMessage(id) {
    const el = document.getElementById(id);
    if (el) el.remove();
  }

  /* ── C1 计量 ── */

  function formatUsage(result) {
    const usage = result && result.usage;
    if (!usage || typeof usage !== 'object') return '本次未提供计量信息（模型/Token）';
    const parts = [];
    parts.push('模型：' + (result.model || '未提供'));
    const input = Number(usage.input_tokens);
    const output = Number(usage.output_tokens);
    const calls = Number(usage.model_calls);
    parts.push('输入 ' + (Number.isFinite(input) ? input : '—') +
               ' / 输出 ' + (Number.isFinite(output) ? output : '—') + ' tokens');
    if (Number.isFinite(calls)) parts.push('模型调用 ' + calls + ' 次');
    if (Number.isFinite(Number(usage.tool_calls)) && Number(usage.tool_calls) > 0) {
      parts.push('工具调用 ' + Number(usage.tool_calls) + ' 次');
    }
    return parts.join(' · ');
  }

  function setQuotaText(text) {
    const el = $('chatQuota');
    if (!el) return;
    el.textContent = text;
    el.classList.toggle('hidden', !text);
  }

  async function refreshQuotaLine() {
    /* 个人中心仅显示各教师下的个人余额。此处需要题目、教师共享上限和预算共同校验。 */
    const access = await refreshAiAccess(true);
    if (!access) return;
    const quota = access.quota;
    setQuotaText(quota?.applies ? '本题今日剩余 ' + quota.remaining + ' 次' : '');
  }

  /* ── C3 对话树 ── */

  function resetTree() {
    ++treeEpoch;
    restoring = false;
    forkParentId = null;
    treeConversationId = null;
    treeNodes = [];
    collapsedNodes.clear();
    if (treeHidden) toggleTree();
    if ($('chatTreeSearch')) $('chatTreeSearch').value = '';
    renderTree();
    renderForkHint();
    const status = $('chatTreeStatus');
    if (status) status.textContent = '提问成功后自动加载本题对话树';
  }

  async function loadTree(conversationId, { restore = false, nodeId } = {}) {
    if (typeof API.conversationNodes !== 'function') return;
    const epoch = ++treeEpoch;
    const token = API.getToken?.();
    const isCurrent = () => epoch === treeEpoch && token === API.getToken?.();
    const statusEl = $('chatTreeStatus');
    if (restore) {
      restoring = true;
      setInputsEnabled(false);
      setSendEnabled(false);
      if (statusEl) statusEl.textContent = '正在读取历史会话…';
    }
    try {
      const data = await API.conversationNodes(conversationId);
      if (!isCurrent()) return;
      if (data.conversation_id !== conversationId || data.question_id !== currentQuestionId) {
        throw new Error('记录与当前题目或会话不匹配');
      }
      treeNodes = Array.isArray(data.nodes) ? data.nodes : [];
      treeConversationId = conversationId;
      if (restore) {
        if (!treeNodes.length) throw new Error('暂无可复习的消息');
        currentMode = ['hint', 'review'].includes(data.mode) ? data.mode : 'solve';
        $('chatMode').value = currentMode;
        syncReviewInput();
        setConversationId(conversationId);
        addMessage('system', '已恢复「' + getModeLabel(currentMode) + '」会话，以下按时间展示各分支消息。');
        treeNodes.forEach(node => {
          addMessage(node.role === 'assistant' ? 'ai' : 'user', node.content || '', node.id);
        });
        let selected = treeNodes.find(node => node.id === nodeId);
        if (selected?.status === 'succeeded') {
          const reply = treeNodes.find(node => node.parent_id === nodeId && node.role === 'assistant');
          selected = reply || selected;
          forkParentId = selected.id;
          renderForkHint(false);
        }
        locateNode(selected || treeNodes[treeNodes.length - 1]);
      }
      if (statusEl) {
        statusEl.textContent = treeNodes.length
          ? '共 ' + treeNodes.length + ' 个节点，点「分叉」可从该节点继续追问'
          : '暂无节点';
      }
      renderTree();
    } catch (e) {
      if (!isCurrent()) return;
      if (statusEl) statusEl.textContent = '加载对话树失败：' + (e.message || '未知错误');
      if (restore) {
        conversations.delete(getConversationKey());
        addMessage('system', '历史会话不可用，请返回个人中心重试，或在此开启新对话。');
      }
    } finally {
      if (restore && isCurrent()) {
        restoring = false;
        setInputsEnabled(true);
        setSendEnabled(!!aiAccess?.allowed || API.isOfflineDemo());
      }
    }
  }

  function renderTree() {
    const body = $('chatTreeBody');
    if (!body) return;
    body.innerHTML = '';
    if (!treeNodes.length) {
      const empty = document.createElement('p');
      empty.className = 'chat-tree-empty';
      empty.textContent = '本题还没有可展示的节点。';
      body.appendChild(empty);
      return;
    }
    const keyword = ($('chatTreeSearch') && $('chatTreeSearch').value || '').trim();
    const children = new Map();
    for (const node of treeNodes) {
      if (!children.has(node.parent_id)) children.set(node.parent_id, []);
      children.get(node.parent_id).push(node);
    }
    let shown = 0;
    /* 深度优先排列，让分支相邻。搜索临时穿透折叠，清空后保留原先的折叠状态。 */
    function visit(node, depth) {
      const descendants = children.get(node.id);
      const collapsed = collapsedNodes.has(node.id);
      if (!keyword || String(node.content || '').includes(keyword)) {
        renderRow(node, depth, descendants && !keyword, collapsed);
      }
      if (descendants && (keyword || !collapsed)) {
        descendants.forEach(child => visit(child, depth + 1));
      }
    }
    function renderRow(node, depth, canToggle, collapsed) {
      shown++;
      const row = document.createElement('div');
      row.className = 'chat-tree-row' + (node.role === 'assistant' ? ' assistant' : '') +
                      (node.is_recommended ? ' recommended' : '');
      row.style.marginLeft = Math.min(depth, 8) * 16 + 'px';
      row.dataset.nodeId = String(node.id);

      const label = document.createElement('span');
      label.className = 'chat-tree-label';
      const excerpt = String(node.content || '').replace(/\s+/g, ' ').slice(0, 42);
      label.textContent = (node.role === 'assistant' ? '助手' : '我') + '：' + excerpt +
        (node.is_recommended ? ' ★推荐' : '') + (node.awaiting_reply ? '（等待回复）' : '');
      row.appendChild(label);
      if (canToggle) {
        const toggle = document.createElement('button');
        toggle.className = 'btn btn-sm btn-secondary chat-tree-branch-toggle';
        toggle.textContent = collapsed ? '展开分支' : '折叠分支';
        toggle.setAttribute('aria-expanded', String(!collapsed));
        toggle.onclick = () => {
          if (collapsed) collapsedNodes.delete(node.id);
          else collapsedNodes.add(node.id);
          renderTree();
          body.querySelector?.('[data-node-id="' + node.id + '"] .chat-tree-branch-toggle')?.focus();
        };
        row.appendChild(toggle);
      }

      const jump = document.createElement('button');
      jump.className = 'btn btn-sm btn-secondary';
      jump.textContent = '定位';
      jump.onclick = () => locateNode(node);
      row.appendChild(jump);

      const fork = document.createElement('button');
      fork.className = 'btn btn-sm btn-secondary';
      fork.textContent = '分叉';
      fork.disabled = conversations.get(getConversationKey()) !== treeConversationId;
      fork.onclick = () => selectFork(node);
      row.appendChild(fork);

      if (node.role === 'assistant') {
        const star = document.createElement('button');
        star.className = 'btn btn-sm btn-secondary';
        star.textContent = node.is_recommended ? '取消推荐' : '设为推荐';
        star.onclick = () => toggleRecommend(node);
        row.appendChild(star);
        if (copyToExport && node.status === 'succeeded' && node.content) {
          const copy = document.createElement('button');
          copy.className = 'btn btn-sm btn-secondary ai-export-copy';
          copy.textContent = '复制到授权草稿';
          const copyDraft = copyToExport;
          copy.onclick = () => copyDraft(node.content);
          row.appendChild(copy);
        }
      }
      body.appendChild(row);
    }
    treeNodes.filter(node => !node.parent_id).forEach(root => visit(root, 0));
    if (!shown) {
      const empty = document.createElement('p');
      empty.className = 'chat-tree-empty';
      empty.textContent = '没有匹配「' + keyword + '」的节点。';
      body.appendChild(empty);
    }
  }

  function locateNode(node) {
    const target = String(node.content || '').trim().slice(0, 40);
    if (!target) return;
    const children = $('chatMessages').children || [];
    for (const child of children) {
      if (child.dataset?.nodeId ? child.dataset.nodeId === String(node.id) :
          (child.textContent || '').indexOf(target) !== -1) {
        child.scrollIntoView({ behavior: 'smooth', block: 'center' });
        child.classList.add('msg-flash');
        setTimeout(() => child.classList.remove('msg-flash'), 1200);
        return;
      }
    }
    addMessage('system', '该节点不在当前消息区（可能是关闭页面前的历史），已在树中定位。');
  }

  function selectFork(node) {
    forkParentId = node.id;
    renderForkHint();
  }

  function renderForkHint(focus = true) {
    const hint = $('chatForkHint');
    if (!hint) return;
    if (!forkParentId) {
      hint.classList.add('hidden');
      hint.textContent = '';
      return;
    }
    const parent = treeNodes.find(node => node.id === forkParentId);
    hint.classList.remove('hidden');
    hint.textContent = '将从「' + (parent ? String(parent.content || '').slice(0, 30) : '#' + forkParentId) +
      '」分叉（只继承根到该节点的上下文）。点这里取消。';
    hint.onclick = () => { forkParentId = null; renderForkHint(); };
    const input = $('chatInput');
    if (focus && input) input.focus();
  }

  async function toggleRecommend(node) {
    try {
      await API.recommendNode(node.id, !node.is_recommended);
      node.is_recommended = !node.is_recommended;
      renderTree();
    } catch (e) {
      addMessage('system', '推荐标记失败：' + (e.message || '未知错误'));
    }
  }

  function toggleTree() {
    treeHidden = !treeHidden;
    const body = $('chatTreeBody');
    const search = $('chatTreeSearch');
    if (body) body.classList.toggle('hidden', treeHidden);
    if (search) search.classList.toggle('hidden', treeHidden);
    const toggle = $('chatTreeToggle');
    if (toggle) toggle.textContent = treeHidden ? '展开' : '折叠';
  }

  return {
    show,
    sendMessage,
    cancel,
    renderTree,
    toggleTree,
    onModeChange,
    retryDetail: () => loadQuestionDetail(currentQuestionId),
    resetConversations
  };
})();

/* 模式切换事件 */
document.addEventListener('DOMContentLoaded', () => {
  const modeSelect = document.getElementById('chatMode');
  if (modeSelect) {
    modeSelect.addEventListener('change', () => {
      ChatPage.onModeChange && ChatPage.onModeChange();
    });
  }
});
