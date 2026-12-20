/* ── Pi Agent 异步对话客户端（浏览器版）
 * 只向 C 后端发送用户登录 token，不传递模型密钥。
 * 封装：权限预检查 GET /api/v1/ai/access、异步提交 POST /api/v1/chat、
 *       轮询 GET /api/v1/chat/{job_id}、取消 DELETE /api/v1/chat/{job_id}
 */
window.PiChatClient = (() => {
  class PiChatError extends Error {
    constructor(message, { code = 'NETWORK_ERROR', status = 0, jobId, payload, idempotencyKey } = {}) {
      super(message);
      this.name = 'PiChatError';
      this.code = code;
      this.status = status;
      this.jobId = jobId;
      this.payload = payload;
      this.idempotencyKey = idempotencyKey;
      /* 供 api.js 的 withFallback 判断是否需要回退到离线演示数据 */
      this.networkError = code === 'NETWORK_ERROR';
    }
  }

  /** 页面预检查；POST 仍会重新核验权限，不能用缓存结果作为授权依据。
   * teacher 路由模式下 `question_id` 为必填（缺失后端返回 400 QUESTION_REQUIRED），
   * 响应除 `ai_access` 外还带 `teacher_id`、`reason_code`、`quota`。
   * @param {Object} opts
   * @param {string} opts.token - 登录 token
   * @param {number} opts.questionId - 当前题目 id（teacher 路由模式必填）
   * @param {string} [opts.baseUrl=''] - 例如 http://localhost:8000，空字符串表示相对路径
   * @param {AbortSignal} [opts.signal]
   */
  async function getPiAiAccess({ token, questionId, baseUrl = '', signal } = {}) {
    let query = '';
    if (questionId !== undefined && questionId !== null) {
      if (!Number.isInteger(questionId) || questionId <= 0 || questionId > 2147483647) {
        throw new PiChatError('题目 id 不合法，无法查询 AI 权限', { code: 'INVALID_REQUEST', status: 400 });
      }
      query = '?question_id=' + questionId;
    }
    let response;
    try {
      response = await fetch(baseUrl.replace(/\/$/, '') + '/api/v1/ai/access' + query, {
        headers: { Authorization: 'Bearer ' + token },
        signal,
      });
    } catch {
      throw new PiChatError('无法查询 AI 使用权限，请重试', { code: 'NETWORK_ERROR' });
    }
    let body;
    try {
      body = await response.json();
    } catch {
      throw new PiChatError('权限响应格式不正确', { code: 'INVALID_RESPONSE', status: response.status });
    }
    if (!response.ok) {
      throw new PiChatError(body.error ?? '查询权限失败',
        { code: body.code ?? 'HTTP_ERROR', status: response.status, payload: body });
    }
    const access = body.ai_access;
    if (!access ||
        !['active', 'not_granted', 'revoked', 'expired'].includes(access.status) ||
        access.allowed !== (access.status === 'active') ||
        !(access.expires_at === null || typeof access.expires_at === 'string')) {
      throw new PiChatError('权限响应格式不正确', { code: 'INVALID_RESPONSE', status: response.status });
    }
    /* 统一成扁平结果：页面既要 status/allowed，也要 reason_code 与 quota */
    return {
      allowed: access.allowed,
      status: access.status,
      expires_at: access.expires_at,
      teacher_id: body.teacher_id,
      reason_code: body.reason_code,
      quota: body.quota,
    };
  }

  /** 提交 AI 任务并轮询直到完成/失败/取消/超时。
   * @returns {Promise<Object>} 最终任务对象（含 reply、conversation_id）
   */
  async function sendPiChat({ questionId, message, conversationId, parentNodeId, token,
                              mode, studentAnswer, idempotencyKey,
                              baseUrl = '', onStatus = () => {}, signal,
                              pollMs = 800, timeoutMs = 45000 }) {
    if (!Number.isInteger(questionId) || questionId <= 0 || questionId > 2147483647 ||
        typeof message !== 'string' || !message.trim() || Array.from(message).length > 4000 ||
        message.includes('\0')) {
      throw new PiChatError('请输入有效题目和 1–4000 字的问题', { code: 'INVALID_REQUEST', status: 400 });
    }
    if ((mode !== undefined && !['solve', 'hint', 'review'].includes(mode)) ||
        (studentAnswer !== undefined && (typeof studentAnswer !== 'string' || !studentAnswer.trim() ||
          Array.from(studentAnswer).length > 4000 || studentAnswer.includes('\0'))) ||
        (mode !== undefined && ((mode === 'review') !== (studentAnswer !== undefined)))) {
      throw new PiChatError('请检查教学模式和学生作答；错因分析需要提供作答', { code: 'INVALID_REQUEST', status: 400 });
    }

    if (parentNodeId !== undefined &&
        (!Number.isInteger(parentNodeId) || parentNodeId <= 0)) {
      throw new PiChatError('分支节点 id 不合法', { code: 'INVALID_REQUEST', status: 400 });
    }
    /* 分叉必须挂在已有会话上，否则后端无法校验归属。 */
    if (parentNodeId !== undefined && !conversationId) {
      throw new PiChatError('分叉需要先有会话', { code: 'INVALID_REQUEST', status: 400 });
    }

    const controller = new AbortController();
    let localTimeout = false;
    let jobId;
    const abort = () => controller.abort();
    signal?.addEventListener('abort', abort, { once: true });
    if (signal?.aborted) controller.abort();
    const timer = setTimeout(() => { localTimeout = true; controller.abort(); }, timeoutMs);

    const headers = { Authorization: 'Bearer ' + token, 'Content-Type': 'application/json' };
    if (!idempotencyKey && globalThis.crypto?.getRandomValues) {
      const bytes=globalThis.crypto.getRandomValues(new Uint8Array(16));
      bytes[6]=(bytes[6]&15)|64; bytes[8]=(bytes[8]&63)|128;
      const hex=Array.from(bytes,b=>b.toString(16).padStart(2,'0')).join('');
      idempotencyKey=`${hex.slice(0,8)}-${hex.slice(8,12)}-${hex.slice(12,16)}-${hex.slice(16,20)}-${hex.slice(20)}`;
    }
    if (idempotencyKey) {
      if (!/^[0-9a-f]{8}-[0-9a-f]{4}-4[0-9a-f]{3}-[89ab][0-9a-f]{3}-[0-9a-f]{12}$/.test(idempotencyKey)) {
        clearTimeout(timer); signal?.removeEventListener('abort',abort);
        throw new PiChatError('幂等请求标识不合法',{code:'INVALID_REQUEST',status:400});
      }
      headers['Idempotency-Key']=idempotencyKey;
    }
    const prefix = baseUrl.replace(/\/$/, '') + '/api/v1/chat';

    async function request(url, method = 'GET', body) {
      let response;
      try {
        response = await fetch(url, {
          method,
          headers,
          signal: controller.signal,
          body: body === undefined ? undefined : JSON.stringify(body),
        });
      } catch (error) {
        if (controller.signal.aborted) {
          throw new PiChatError(localTimeout ? '等待解答超时' : '已取消解答',
            { code: localTimeout ? 'CLIENT_TIMEOUT' : 'CLIENT_CANCELLED', jobId });
        }
        throw new PiChatError('网络连接失败，可以稍后查询该任务', { jobId, idempotencyKey });
      }
      let result;
      try {
        result = await response.json();
      } catch {
        throw new PiChatError('后端响应格式不正确', { code: 'INVALID_RESPONSE', status: response.status, jobId });
      }
      if (!response.ok) {
        throw new PiChatError(result.error ?? '请求失败',
          { code: result.code ?? 'HTTP_ERROR', status: response.status, jobId, payload: result });
      }
      return result;
    }

    function wait(ms) {
      return new Promise((resolve, reject) => {
        const cancel = () => {
          clearTimeout(handle);
          controller.signal.removeEventListener('abort', cancel);
          reject(new PiChatError(localTimeout ? '等待解答超时' : '已取消解答',
            { code: localTimeout ? 'CLIENT_TIMEOUT' : 'CLIENT_CANCELLED', jobId }));
        };
        const handle = setTimeout(() => {
          controller.signal.removeEventListener('abort', cancel);
          resolve();
        }, ms);
        controller.signal.addEventListener('abort', cancel, { once: true });
        if (controller.signal.aborted) cancel();
      });
    }

    try {
      const created = await request(prefix, 'POST', {
        question_id: questionId,
        message,
        ...(conversationId ? { conversation_id: conversationId } : {}),
        ...(parentNodeId ? { parent_node_id: parentNodeId } : {}),
        ...(mode !== undefined ? { mode } : {}),
        ...(studentAnswer !== undefined ? { student_answer: studentAnswer } : {}),
      });
      jobId = created.job_id;
      if (typeof jobId !== 'string' || !/^[0-9a-f-]{36}$/.test(jobId)) {
        throw new PiChatError('后端没有返回任务标识', { code: 'INVALID_RESPONSE' });
      }
      onStatus(created);
      for (;;) {
        const job = await request(prefix + '/' + jobId);
        onStatus(job);
        if (job.status === 'succeeded') return job;
        if (job.status === 'failed') {
          throw new PiChatError(job.error ?? '解答失败', { code: job.code, status: job.http_status, jobId });
        }
        if (job.status === 'cancelled') throw new PiChatError('已取消解答', { code: 'CLIENT_CANCELLED', jobId });
        if (!['queued', 'running'].includes(job.status)) {
          throw new PiChatError('任务状态不正确', { code: 'INVALID_RESPONSE', jobId });
        }
        await wait(pollMs);
      }
    } catch (error) {
      if (controller.signal.aborted && jobId) {
        /* 取消使用独立短超时；原信号已中止，不能继续用它发送 DELETE。 */
        try {
          await fetch(prefix + '/' + jobId, { method: 'DELETE', headers, signal: AbortSignal.timeout(1500) });
        } catch {
          /* 网络断开时服务端总时限仍会停止任务。 */
        }
      }
      throw error;
    } finally {
      clearTimeout(timer);
      signal?.removeEventListener('abort', abort);
    }
  }

  return { PiChatError, getPiAiAccess, sendPiChat };
})();
