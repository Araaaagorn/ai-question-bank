/* 所有业务请求均由当前站点的服务端处理，浏览器仅保存登录状态。 */
const API = (() => {
  const BASE = '/api/v1';
  const EXPORT_FORMATS = { pdf: 'pdf', markdown: 'md', latex: 'tex', docx: 'docx' };

  /* 浏览器禁用 localStorage 时，登录状态只保留至刷新。 */
  const memoryStore = {};

  function storeGet(key) {
    try {
      return localStorage.getItem(key);
    } catch (e) {
      return Object.prototype.hasOwnProperty.call(memoryStore, key) ? memoryStore[key] : null;
    }
  }

  function storeSet(key, value) {
    try {
      localStorage.setItem(key, value);
    } catch (e) {
      memoryStore[key] = value;
    }
  }

  function storeDel(key) {
    try {
      localStorage.removeItem(key);
    } catch (e) {
      delete memoryStore[key];
    }
  }

  /** 获取存储的 token */
  function getToken() {
    return storeGet('token');
  }

  /** 获取当前用户信息 */
  function getUser() {
    const raw = storeGet('user');
    if (!raw) return null;
    try {
      return JSON.parse(raw);
    } catch (e) {
      return null;
    }
  }

  /** 保存登录状态 */
  function setAuth(token, user) {
    storeSet('token', token);
    storeSet('user', JSON.stringify(user));
  }

  /** 清除登录状态 */
  function clearAuth() {
    storeDel('token');
    storeDel('user');
  }

  function networkError(message) {
    return Object.assign(new Error(message), { networkError: true });
  }

  async function send(method, path, payload) {
    if (typeof window !== 'undefined' && window.location.protocol === 'file:') {
      throw networkError('请打开管理员提供的站点网址。');
    }
    const token = getToken();
    const headers = { 'Content-Type': 'application/json' };
    if (token && path !== '/auth/login' && path !== '/auth/register') headers.Authorization = 'Bearer ' + token;
    const opts = { method, headers, cache: 'no-store', body: JSON.stringify(payload) };
    let response;
    try {
      response = await fetch(BASE + path, opts);
    } catch {
      throw networkError(method === 'GET' ? '无法连接服务器，请检查网络后重试。' :
        '未收到服务器确认，请恢复连接并核对结果后再重试。');
    }
    if (!response.ok) {
      let data;
      try { data = await response.json(); } catch { /* 代理错误页可能没有 JSON。 */ }
      const error = new Error(data?.error || ('请求失败 (' + response.status + ')'));
      error.status = response.status;
      error.code = data?.code;
      error.details = data;
      throw error;
    }
    return response;
  }

  async function request(method, path, payload) {
    const response = await send(method, path, payload);
    let data;
    try { data = await response.json(); } catch { /* 在下方统一处理格式错误。 */ }
    if (!data || typeof data !== 'object' || Array.isArray(data)) {
      throw new Error('服务器响应格式错误，请检查服务地址并核对结果。');
    }
    return data;
  }

  async function session(path, payload) {
    const data = await request(payload ? 'POST' : 'GET', path, payload);
    if ((payload && (typeof data.token !== 'string' || !data.token)) ||
        !Number.isSafeInteger(data.user?.id) || data.user.id <= 0 ||
        !['admin', 'teacher', 'student'].includes(data.user.role) ||
        (path === '/auth/register' && data.user.role !== 'student')) {
      throw new Error('未收到有效登录信息，请重新登录。');
    }
    return data;
  }

  async function teacherConfiguration(method, payload) {
    const { api } = await request(method, '/teacher/ai-api', payload);
    if (typeof api?.configured !== 'boolean' || (method !== 'GET' && !api.configured) ||
        (api.configured && typeof api.enabled !== 'boolean')) {
      throw new Error('未收到有效的教师配置，请重新查询后核对。');
    }
    return api;
  }

  /** 解析 Content-Disposition 的导出文件名：优先 filename*（RFC 5987），
   *  兜底 ASCII filename（exam-{id}.{ext}）。 */
  function parseExportFilename(disposition) {
    if (!disposition) return null;
    const star = /filename\*=(?:UTF-8|utf-8)''([^;]+)/.exec(disposition);
    if (star) {
      try { return decodeURIComponent(star[1]); } catch (e) { /* 编码异常则回退 */ }
    }
    const plain = /filename="([^"]+)"/.exec(disposition);
    return plain ? plain[1] : null;
  }

  async function download(path, defaultFilename) {
    const response = await send('GET', path);
    // 反向代理的登录页及错误页不能当作试卷下载。
    const mime = response.headers.get('Content-Type') || '';
    if (/^(text\/html|application\/json)\b/i.test(mime)) {
      throw new Error('服务器未返回试卷文件，请确认登录状态和服务地址。');
    }
    const filename = parseExportFilename(response.headers.get('Content-Disposition')) || defaultFilename;
    return { blob: await response.blob(), filename };
  }

  function adminList(path, filters) {
    const query = new URLSearchParams();
    for (const [key, value] of Object.entries(filters)) {
      if (value != null && value !== '') query.set(key, value);
    }
    return request('GET', path + '?' + query);
  }

  return {
    getToken,
    getUser,
    setAuth,
    clearAuth,

    login(username, password) {
      return session('/auth/login', { username, password });
    },

    register(username, password, confirmPassword) {
      return session('/auth/register', { username, password, confirm_password: confirmPassword });
    },

    logout() {
      return request('POST', '/auth/logout');
    },

    me() {
      return session('/auth/me');
    },

    /* docs/accounts.md：账号变更和审计均只接受服务端真实结果。 */
    profile() {
      return request('GET', '/me/profile');
    },

    updateProfile(name, { avatar, subject, bio } = {}) {
      return request('PUT', '/me/profile', { name, avatar, subject, bio });
    },

    changePassword(payload) {
      return request('PUT', '/me/password', payload);
    },

    adminUsers(filters) {
      return adminList('/admin/users', filters);
    },

    createUser(payload) {
      return request('POST', '/admin/users', payload);
    },

    adminUser(id) {
      return request('GET', '/admin/users/' + encodeURIComponent(id));
    },

    updateUser(id, change) {
      return request('PATCH', '/admin/users/' + encodeURIComponent(id), change);
    },

    resetUserPassword(id, password) {
      return request('PUT', '/admin/users/' + encodeURIComponent(id) + '/password',
        { new_password: password });
    },

    auditLogs(filters) {
      return adminList('/admin/audit-logs', filters);
    },

    /** 题库维护及试卷授权 */
    importQuestions(payload) {
      return request('POST', '/questions/import', payload);
    },
    searchQuestions(params) {
      return request('GET', '/questions?' + new URLSearchParams(params));
    },
    aiAnswer(id) {
      return request('GET', '/questions/' + id + '/ai-answer');
    },
    publishAiAnswer(id, body) {
      return request('PUT', '/questions/' + id + '/ai-answer', body);
    },
    revokeAiAnswer(id, version, revision) {
      const query = new URLSearchParams({question_version: version, revision});
      return request('DELETE', '/questions/' + id + '/ai-answer?' + query);
    },
    questions({ status } = {}) {
      const query = status === undefined ? '' : '?status=' + encodeURIComponent(status);
      return request('GET', '/questions' + query);
    },

    reviewQuestion(id, action) {
      return request('POST', '/questions/' + id + '/review', { action });
    },

    submissionTeachers() {
      return request('GET', '/submission-teachers');
    },
    submissionPolicy() {
      return request('GET', '/teacher/submission-policy');
    },
    setSubmissionPolicy(policy) {
      return request('PUT', '/teacher/submission-policy', policy);
    },
    submissionTarget(id) {
      return request('GET', '/questions/' + id + '?include_version=1');
    },
    submissions({ page, status, studentId }) {
      const query = new URLSearchParams({ page, page_size: 20 });
      if (status) query.set('status', status);
      if (studentId) query.set('student_id', studentId);
      return request('GET', '/submissions?' + query);
    },
    submission(id) {
      return request('GET', '/submissions/' + id);
    },
    createSubmission(payload) {
      return request('POST', '/submissions', payload);
    },
    resubmit(id, payload) {
      return request('PUT', '/submissions/' + id, payload);
    },
    withdrawSubmission(id, attempt, status) {
      /* 同一轮内驳回也会改变状态。不能让旧的待审页直接删掉刚下发的意见。 */
      const expected = new URLSearchParams({ attempt, status });
      return request('DELETE', '/submissions/' + id + '?' + expected);
    },
    reviewSubmission(id, payload) {
      return request('POST', '/submissions/' + id + '/review', payload);
    },

    questionDetail(id, { includeVersion = false } = {}) {
      return request('GET', '/questions/' + id + (includeVersion ? '?include_version=1' : ''));
    },

    aiAccess(questionId) {
      const id = questionId == null ? undefined : Number(questionId);
      return PiChatClient.getPiAiAccess({ token: getToken(), questionId: id });
    },

    teacherAiApi() {
      return teacherConfiguration('GET');
    },

    saveTeacherAiApi(payload) {
      return teacherConfiguration('PUT', payload);
    },

    setTeacherAiApiEnabled(enabled) {
      return teacherConfiguration('PATCH', { enabled });
    },

    /** 试卷列表 GET /exams（admin 全部 / teacher 本人 / student 仅 active） */
    exams() {
      return request('GET', '/exams').then((body) => body.exams || []);
    },

    /** 试卷详情 GET /exams/{id}（含内联题目，按 position 升序） */
    examDetail(id) {
      return request('GET', '/exams/' + id).then((body) => body.exam);
    },

    /** 新建试卷 POST /exams（仅 name / description） */
    createExam(payload) {
      return request('POST', '/exams', payload).then((body) => body.exam);
    },

    /** 修改元数据 PUT /exams/{id}（部分更新） */
    updateExam(id, payload) {
      return request('PUT', '/exams/' + id, payload).then((body) => body.exam);
    },

    /** 状态切换 PATCH /exams/{id}（active / archived） */
    setExamStatus(id, status) {
      return request('PATCH', '/exams/' + id, { status: status }).then((body) => body.exam);
    },

    /** 整体替换题目编排 PUT /exams/{id}/questions（数组顺序即 position） */
    replaceExamQuestions(id, questions) {
      return request('PUT', '/exams/' + id + '/questions', { questions: questions }).then((body) => body.exam);
    },

    /** 删除试卷 DELETE /exams/{id}（不受 archived 限制） */
    deleteExam(id) {
      return request('DELETE', '/exams/' + id);
    },

    /** 导出试卷 GET /exams/{id}/export/{format}，返回 {blob, filename} 供前端下载。
     *  走独立 fetch（非 request()）：响应是文件而非 JSON；携带 token。
     *  opts: { options, answers, analysis, ai }（false 关闭，默认开前三项、ai 默认关；
     *  E1 已接入：ai=1 渲染 qdata 授权副本，按题缺失输出占位，docs/export.md §3.1/§8.2） */
    exportExam(id, format, opts) {
      const o = opts || {};
      const enabled = (v) => v === false ? '0' : '1';
      const query = 'options=' + enabled(o.options) +
        '&answers=' + enabled(o.answers) +
        '&analysis=' + enabled(o.analysis) +
        '&ai=' + (o.ai === true ? '1' : '0');
      return download('/exams/' + id + '/export/' + encodeURIComponent(format) + '?' + query,
        'exam-' + id + '.' + (EXPORT_FORMATS[format] || 'bin'));
    },

    /** 读取导出策略 GET /exams/{id}/export-policy（有可见性者可读） */
    exportPolicy(id) {
      return request('GET', '/exams/' + id + '/export-policy');
    },

    /** 更新导出策略 PUT /exams/{id}/export-policy（仅创建者/管理员） */
    updateExportPolicy(id, payload) {
      return request('PUT', '/exams/' + id + '/export-policy', payload);
    },

    /** 创建批量导出作业 POST /exports（契约 §9.2），返回 {export_job}。 */
    createExportJob(payload) {
      return request('POST', '/exports', payload);
    },

    /** 查询作业进度 GET /exports/{job_id}（轮询即推进，§9.3）。 */
    getExportJob(jobId) {
      return request('GET', '/exports/' + encodeURIComponent(jobId));
    },

    /** 失败卷重试 POST /exports/{job_id}/retry；examIds 为空数组/null 时重试全部失败卷。 */
    retryExportJob(jobId, examIds) {
      const body = Array.isArray(examIds) && examIds.length > 0 ? { exam_ids: examIds } : undefined;
      return request('POST', '/exports/' + encodeURIComponent(jobId) + '/retry', body);
    },

    /** 下载某卷文件 GET /exports/{job_id}/files/{exam_id}，返回 {blob, filename}。
     *  与单卷导出同样走独立 fetch：响应是文件而非 JSON；携带 token。 */
    downloadExportJobFile(jobId, examId) {
      return download('/exports/' + encodeURIComponent(jobId) + '/files/' + encodeURIComponent(examId),
        'exam-' + examId + '.bin');
    },

    chat(opts) {
      const { questionId, message, conversationId, parentNodeId, mode, studentAnswer, onStatus, signal } = opts || {};
      return PiChatClient.sendPiChat({
        questionId, message, conversationId, parentNodeId, token: getToken(),
        mode, studentAnswer, onStatus, signal
      });
    },

    /** 对话节点树 GET /conversations/{id}/nodes（C3） */
    conversationNodes(id) {
      return request('GET', '/conversations/' + encodeURIComponent(id) + '/nodes');
    },

    /** 推荐标记 PUT /conversation-nodes/{id}（C3） */
    recommendNode(id, value) {
      return request('PUT', '/conversation-nodes/' + encodeURIComponent(id), { is_recommended: !!value });
    },

    /** 本人额度 GET /me/quota（C1/C4） */
    myQuota() {
      return request('GET', '/me/quota');
    },

    /** 本人学习记录与投稿 GET /me/activity（C4） */
    myActivity() {
      return request('GET', '/me/activity');
    },

    /** 通知列表 GET /notifications（C5） */
    notifications() {
      return request('GET', '/notifications');
    },

    /** 标记已读 POST /notifications/read（C5） */
    markNotifications(payload) {
      return request('POST', '/notifications/read', payload);
    },

    /** 新增题目 POST /questions（仅 teacher/admin，student 403） */
    createQuestion(payload) {
      return request('POST', '/questions', payload);
    },

    /** 修改题目 PUT /questions/{id} */
    updateQuestion(id, payload) {
      return request('PUT', '/questions/' + id, payload);
    },

    /** 删除题目 DELETE /questions/{id} */
    deleteQuestion(id) {
      return request('DELETE', '/questions/' + id);
    }
  };
})();
