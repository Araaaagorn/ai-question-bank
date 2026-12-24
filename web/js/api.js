/* ── API 客户端 ──
 *
 * 两种运行模式，自动切换，调用方无需关心：
 *
 *   1. 在线模式：页面由 C 后端托管（http://host:8000），正常请求 /api/v1/*
 *   2. 离线演示模式：直接双击 index.html（file:// 协议）或后端未启动时，
 *      浏览器会禁止 fetch 并抛 TypeError: Failed to fetch。此时自动回退到
 *      内置演示数据，保证登录 → 题目列表 → 对话页整条链路可完整演示。
 *
 * 离线数据严格对齐 docs/auth.md（三个 demo 账号）与 docs/questions.md（5 道固定题）。
 */
const API = (() => {
  const BASE = '/api/v1';

  /* file:// 协议下 fetch 必然失败，直接判定为离线，省去一次无谓请求 */
  const OFFLINE_PROTOCOL =
    (typeof window !== 'undefined') && window.location.protocol === 'file:';

  /* ── 存储：file:// 下 localStorage 可能受限，降级到内存 ── */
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

  /** 判断异常是否属于「后端不可达」——这类错误应回退到演示数据 */
  function isUnreachable(err) {
    if (!err) return false;
    if (err.networkError) return true;
    const msg = String(err.message || '');
    return msg.indexOf('Failed to fetch') !== -1 ||
           msg.indexOf('NetworkError') !== -1 ||
           msg.indexOf('Load failed') !== -1;   // Safari 的措辞
  }

  /** 判断异常是否属于「接口尚未实现」——例如 chat 接口还没上线时的 404 */
 function isNotImplemented(err) {
   if (!err) return false;
   /* 优先按 HTTP 状态码判断，比匹配错误文案可靠：
    *   404 接口不存在 / 405 方法不允许 / 501 服务端未实现该方法
    * 注意不含 500：那是后端真实故障，必须暴露出来，不能被演示数据掩盖。 */
   if (err.status === 404 || err.status === 405 || err.status === 501) {
     return true;
   }
   const msg = String(err.message || '');
   return msg.indexOf('api not found') !== -1 ||
          msg.indexOf('404') !== -1 ||
          msg.indexOf('405') !== -1 ||
          msg.indexOf('501') !== -1 ||
          msg.indexOf('Not Found') !== -1 ||
          msg.indexOf('method not allowed') !== -1 ||
          msg.indexOf('Unsupported method') !== -1;
 }

  /** 通用 fetch 封装 */
  async function request(method, path, body) {
    const url = BASE + path;
    const headers = { 'Content-Type': 'application/json' };
    const token = getToken();
    if (token) {
      headers['Authorization'] = 'Bearer ' + token;
    }
    const opts = { method, headers };
    if (body !== undefined) {
      opts.body = JSON.stringify(body);
    }

    let res;
    try {
      res = await fetch(url, opts);
    } catch (netErr) {
      /* 网络层失败：file:// 协议、后端没启动、连接被拒。
       * 打上标记，让上层决定是回退演示数据还是直接报错。 */
      const wrapped = new Error(netErr && netErr.message ? netErr.message : '网络请求失败');
      wrapped.networkError = true;
      throw wrapped;
    }

    /* 响应体可能不是 JSON（例如反向代理返回 HTML 错误页），单独兜住 */
    let data;
    try {
      data = await res.json();
    } catch (e) {
      data = {};
    }

    if (!res.ok) {
      /* 把状态码与业务错误码挂到异常上：status 供 isNotImplemented 精确判断，
       * code 供页面按后端契约（如 docs/exams.md §8 的 EXAM_*）映射文案并自愈。 */
      const err = new Error(data.error || ('请求失败 (' + res.status + ')'));
      err.status = res.status;
      err.code = data.code;
      err.details = data;
      throw err;
    }
    return data;
  }

  /** 对话接口是否真的回退到了演示数据（http:// 下也会发生，因为后端
   *  /api/v1/chat 尚未实现会返回 404）。页面据此提示，避免把内置回复
   *  当成真实 AI 输出展示。 */
  let chatMocked = false;

  /* 教师 AI API 配置的离线演示状态（仅内存，刷新即失效） */
  let mockTeacherApi = { configured: false };

  /** 统一回退包装：真实请求失败且属于可回退错误时，改用演示数据 */
  async function withFallback(realCall, mockCall, onFallback) {
    if (OFFLINE_PROTOCOL) {
      if (onFallback) onFallback();
      return mockCall();
    }
    try {
      return await realCall();
    } catch (e) {
      if (isUnreachable(e) || isNotImplemented(e)) {
        if (onFallback) onFallback();
        return mockCall();
      }
      throw e;
    }
  }

  /** 写接口 / 业务资源（题目、试卷）专用回退：仅「后端不可达 / file:// 离线」时才用演示数据。
   *  与 withFallback 的区别：不把 404/405/501 视为「未实现」——题目写接口与试卷接口
   *  均已在后端上线，404（不存在）、403（越权）、409（已归档）属于真实业务错误，
   *  必须原样抛给页面，不能被演示数据掩盖。 */
  async function withOfflineFallback(realCall, mockCall) {
    if (OFFLINE_PROTOCOL) return mockCall();
    try {
      return await realCall();
    } catch (e) {
      if (isUnreachable(e)) return mockCall();
      throw e;
    }
  }

  /* ══════════════════════════════════════════════════════════
   *  离线演示数据
   *  账号来源：docs/auth.md 第 4 节
   *  题目来源：docs/questions.md 第 1 节（5 道固定题）
   * ══════════════════════════════════════════════════════════ */

  const MOCK_USERS = [
    { username: 'admin',   password: 'admin123',   id: 1, name: '系统管理员', role: 'admin' },
    { username: 'teacher', password: 'teacher123', id: 2, name: '张老师',     role: 'teacher' },
    { username: 'student', password: 'student123', id: 3, name: '李同学',     role: 'student' }
  ];

  const MOCK_QUESTIONS = [
    {
      id: 1,
      content: '解方程：2x + 3 = 11，x 的值是多少？',
      options: [
        { label: 'A', text: '2' },
        { label: 'B', text: '3' },
        { label: 'C', text: '4' },
        { label: 'D', text: '5' }
      ],
      answer: 'C',
      analysis: '两边减去 3 得到 2x = 8，再除以 2，得到 x = 4。',
      knowledge_points: ['一元一次方程', '等式性质'],
      type: 'single_choice'
    },
    {
      id: 2,
      content: '求函数 f(x) = x² 的导数 f\'(x)。',
      options: [
        { label: 'A', text: '2x' },
        { label: 'B', text: 'x' },
        { label: 'C', text: 'x²' },
        { label: 'D', text: '2x²' }
      ],
      answer: 'A',
      analysis: '由幂函数求导公式 (xⁿ)\' = n·xⁿ⁻¹，得 f\'(x) = 2x。',
      knowledge_points: ['导数', '幂函数求导'],
      type: 'single_choice'
    },
    {
      id: 3,
      content: '求极限 lim(x→0) sin(x)/x 的值。',
      options: [
        { label: 'A', text: '0' },
        { label: 'B', text: '1' },
        { label: 'C', text: '∞' },
        { label: 'D', text: '不存在' }
      ],
      answer: 'B',
      analysis: '这是第一个重要极限，弧度制下 x→0 时 sin(x)/x → 1。',
      knowledge_points: ['极限', '重要极限'],
      type: 'single_choice'
    },
    {
      id: 4,
      content: '质量为 2 kg 的物体产生 3 m/s² 的加速度，所受合力是多少？',
      options: [
        { label: 'A', text: '5 N' },
        { label: 'B', text: '1.5 N' },
        { label: 'C', text: '6 N' },
        { label: 'D', text: '9 N' }
      ],
      answer: 'C',
      analysis: '由牛顿第二定律 F = ma = 2 × 3 = 6 N。',
      knowledge_points: ['牛顿第二定律', '力学'],
      type: 'single_choice'
    },
    {
      id: 5,
      content: 'C 语言中 sizeof(char) 的值是多少？',
      options: [
        { label: 'A', text: '1' },
        { label: 'B', text: '2' },
        { label: 'C', text: '4' },
        { label: 'D', text: '8' }
      ],
      answer: 'A',
      analysis: 'C 标准规定 sizeof(char) 恒为 1，单位是字节而非位。',
      knowledge_points: ['C语言', 'sizeof'],
      type: 'single_choice'
    }
  ];

  const MOCK_REPLIES = {
    1: '根据一元一次方程的解法：\n\n步骤 1：将常数项移到等号右边\n2x = 11 - 3\n2x = 8\n\n步骤 2：两边同时除以系数\nx = 8 ÷ 2\nx = 4\n\n所以 x = 4，选择 C 选项。',
    2: '根据幂函数求导公式 (x^n)\' = n·x^(n-1)：\n\nf(x) = x^2\nf\'(x) = 2·x^(2-1) = 2x\n\n所以答案为 f\'(x) = 2x，选择 A 选项。',
    3: '这是微积分中非常重要的第一个重要极限。\n\n在弧度制下，当 x → 0 时，sin(x)/x → 1。\n\n直观理解：当角度很小时，正弦值约等于弧度值，比值趋近于 1。\n\n所以选择 B 选项。',
    4: '根据牛顿第二定律：\n\n公式：F = ma\n其中 m = 2 kg，a = 3 m/s²\n\nF = 2 × 3 = 6 N\n\n所以所受合力为 6 N，选择 C 选项。',
    5: '在 C 语言中：\n\n· C 标准明确规定 sizeof(char) 的值为 1\n· 这个 "1" 是指 1 个字节（byte）\n· 一个字节有多少位由 CHAR_BIT 宏定义（通常为 8）\n· 但 sizeof 返回的是字节数，不是位数\n\n所以答案为 A 选项。'
  };

  /** 演示数据也模拟网络延迟，让加载态可见，避免界面闪跳 */
  function delay(ms) {
    return new Promise((resolve) => setTimeout(resolve, ms));
  }

  function mockLogin(username, password) {
    return delay(400).then(() => {
      const hit = MOCK_USERS.filter((u) => u.username === username)[0];
      /* 对齐 docs/auth.md：用户名不存在与密码错误统一返回 401，防枚举 */
      if (!hit || hit.password !== password) {
        throw new Error('用户名或密码错误');
      }
      return {
        token: 'demo-offline-token-' + Date.now(),
        user: { id: hit.id, username: hit.username, name: hit.name, role: hit.role }
      };
    });
  }

  /* 离线注册：校验规则与 docs/auth.md 2.1 的 400/409 契约保持一致。
   * 注册成功写回 MOCK_USERS，保证离线模式下新账号可以立即登录。 */
  function mockRegister(payload) {
    return delay(400).then(() => {
      const username = String(payload.username || '').trim();
      const password = String(payload.password || '');
      const confirm = String(payload.confirm_password || '');
      const role = String(payload.role || 'student');

      if (!username) {
        throw new Error('用户名不能为空');
      }
      if (password !== confirm) {
        throw new Error('两次输入的密码不一致');
      }
      if (password.length < 8 || !/[A-Za-z]/.test(password) || !/[0-9]/.test(password)) {
        throw new Error('密码至少 8 位，且必须包含字母和数字');
      }
      if (role !== 'student') {
        throw new Error('仅支持自助注册学生账号');
      }
      if (MOCK_USERS.filter((u) => u.username === username).length > 0) {
        const err = new Error('用户名已存在');
        err.status = 409;
        throw err;
      }

      const user = {
        id: MOCK_USERS.length + 1,
        username: username,
        name: username,
        role: role,
        password: password
      };
      MOCK_USERS.push(user);
      return {
        token: 'demo-offline-token-' + Date.now(),
        user: { id: user.id, username: user.username, name: user.name, role: user.role }
      };
    });
  }

  function mockQuestions() {
    return delay(300).then(() => ({
      /* 对齐 #28 契约：默认仅返回 active */
      questions: MOCK_QUESTIONS.filter((q) => q.status !== 'pending' && q.status !== 'rejected').slice()
    }));
  }

  function mockQuestionsByStatus(status) {
    return delay(300).then(() => {
      /* pending/rejected 仅 teacher/admin 可查（student 403），非法值 400 */
      const user = getUser();
      const role = user ? user.role : null;
      if (role !== 'teacher' && role !== 'admin') {
        const err = new Error('仅教师和管理员可查看审核队列');
        err.status = 403;
        throw err;
      }
      if (status !== 'pending' && status !== 'rejected' && status !== 'active') {
        const err = new Error('status 仅支持 active/pending/rejected');
        err.status = 400;
        throw err;
      }
      return { questions: MOCK_QUESTIONS.filter((q) => (q.status || 'active') === status).slice() };
    });
  }

  function mockReviewQuestion(id, action) {
    return delay(300).then(() => {
      /* 4745589 契约收口：POST /review 仅 teacher（admin 403——可看队列不可审） */
      const user = getUser();
      const role = user ? user.role : null;
      if (role !== 'teacher') {
        const err = new Error('仅教师可以审核题目');
        err.status = 403;
        throw err;
      }
      if (action !== 'approve' && action !== 'reject') {
        const err = new Error('action 仅支持 approve 或 reject');
        err.status = 400;
        throw err;
      }
      const num = parseInt(id, 10);
      const hit = MOCK_QUESTIONS.filter((q) => q.id === num)[0];
      if (!hit) {
        const err = new Error('question not found');
        err.status = 404;
        throw err;
      }
      if ((hit.status || 'active') !== 'pending') {
        const err = new Error('该题目不在待审核状态');
        err.status = 409;
        throw err;
      }
      hit.status = action === 'approve' ? 'active' : 'rejected';
      return { question: hit };
    });
  }

  function mockQuestionDetail(id) {
    return delay(300).then(() => {
      const num = parseInt(id, 10);
      const hit = MOCK_QUESTIONS.filter((q) => q.id === num)[0];
      if (!hit) {
        /* 对齐 docs/questions.md 的 404 契约 */
        throw new Error('question not found');
      }
      return { question: hit };
    });
  }

  /* ── 题目写接口的离线演示 ──
   * 契约：docs/questions.md（POST/PUT/DELETE 仅 teacher/admin，student 403） */

  function ensureWritableRole() {
    const user = getUser();
    if (user && user.role === 'student') {
      const err = new Error('学生无权新增/修改/删除题目');
      err.status = 403;
      throw err;
    }
  }

  function validateQuestionPayload(payload) {
    const { content, type, answer, options, knowledge_points } = payload;
    if (!content || !content.trim()) throw new Error('content 为必填非空字段');
    if (type !== 'single_choice' && type !== 'short_answer') {
      throw new Error('type 仅支持 single_choice 或 short_answer');
    }
    if (!answer || !answer.trim()) throw new Error('answer 为必填非空字段');
    if (type === 'single_choice') {
      if (!Array.isArray(options) || options.length === 0) {
        throw new Error('单选题至少需要 1 个选项');
      }
      const labels = options.map((o) => o.label).filter(Boolean);
      if (!labels.includes(answer)) {
        throw new Error('answer 必须是某个选项的 label');
      }
      for (const o of options) {
        if (!o.label || !o.label.trim() || !o.text || !o.text.trim()) {
          throw new Error('每个选项需包含非空的 label 与 text');
        }
      }
    } else if (options && options.length !== 0) {
      throw new Error('简答题 options 必须为空数组');
    }
    if (knowledge_points && !Array.isArray(knowledge_points)) {
      throw new Error('knowledge_points 必须为数组');
    }
  }

  function mockCreateQuestion(payload) {
    return delay(300).then(() => {
      /* #28 契约：POST 对任意登录角色开放——
       * student 提交进待审核队列（pending），teacher/admin 直接生效（active）。 */
      validateQuestionPayload(payload);
      const user = getUser();
      const role = user ? user.role : 'student';
      const id = Math.max(...MOCK_QUESTIONS.map((q) => q.id), 0) + 1;
      const question = {
        id,
        content: payload.content,
        type: payload.type,
        options: payload.type === 'single_choice'
          ? (payload.options || []).map((o) => ({ label: o.label, text: o.text }))
          : [],
        answer: payload.answer,
        analysis: payload.analysis || '',
        knowledge_points: Array.isArray(payload.knowledge_points)
          ? payload.knowledge_points.filter((k) => typeof k === 'string')
          : [],
        status: role === 'student' ? 'pending' : 'active'
      };
      MOCK_QUESTIONS.push(question);
      return { question };
    });
  }

  function mockUpdateQuestion(id, payload) {
    return delay(300).then(() => {
      ensureWritableRole();
      const num = parseInt(id, 10);
      const idx = MOCK_QUESTIONS.findIndex((q) => q.id === num);
      if (idx === -1) throw new Error('question not found');
      const merged = { ...MOCK_QUESTIONS[idx] };
      ['content', 'type', 'answer', 'analysis'].forEach((k) => {
        if (Object.prototype.hasOwnProperty.call(payload, k)) merged[k] = payload[k];
      });
      if (payload.options !== undefined) {
        /* 用合并后的 type 判断：部分更新可能不带 type，
         * 此时不应因 payload.type 缺失而把已有选项误清空为 []。 */
        merged.options = merged.type === 'single_choice'
          ? (payload.options || []).map((o) => ({ label: o.label, text: o.text }))
          : [];
      }
      if (payload.knowledge_points !== undefined) {
        merged.knowledge_points = Array.isArray(payload.knowledge_points)
          ? payload.knowledge_points.filter((k) => typeof k === 'string')
          : [];
      }
      validateQuestionPayload(merged);
      MOCK_QUESTIONS[idx] = merged;
      return { question: merged };
    });
  }

  function mockDeleteQuestion(id) {
    return delay(300).then(() => {
      ensureWritableRole();
      const num = parseInt(id, 10);
      const idx = MOCK_QUESTIONS.findIndex((q) => q.id === num);
      if (idx === -1) throw new Error('question not found');
      MOCK_QUESTIONS.splice(idx, 1);
      return { status: 'ok' };
    });
  }

  /* ── 试卷演示数据（对齐 docs/exams.md 的试卷对象与错误码） ── */
  let examSeq = 3;
  const MOCK_EXAMS = [
    {
      id: 1,
      name: '期中数学测验',
      description: '覆盖一元一次方程与导数',
      teacher_id: 2,
      status: 'active',
      created_at: 1760000000,
      updated_at: 1760000000,
      questions: [{ question_id: 1, position: 1, score: 5 }, { question_id: 2, position: 2, score: 10 }]
    },
    {
      id: 2,
      name: '物理随堂小测',
      description: '牛顿第二定律',
      teacher_id: 2,
      status: 'archived',
      created_at: 1760001000,
      updated_at: 1760001000,
      questions: [{ question_id: 4, position: 1, score: 8 }]
    }
  ];

  function examError(status, code, message) {
    const err = new Error(message);
    err.status = status;
    err.code = code;
    return err;
  }

  function currentRole() {
    const user = getUser();
    return user ? user.role : null;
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

  function findExam(id) {
    const num = parseInt(id, 10);
    return MOCK_EXAMS.filter((item) => item.id === num)[0] || null;
  }

  function visibleExam(id) {
    const exam = findExam(id);
    /* archived 对 student 一律 404，不泄露存在性 */
    if (!exam || (currentRole() === 'student' && exam.status !== 'active')) {
      throw examError(404, 'EXAM_NOT_FOUND', '试卷不存在');
    }
    return exam;
  }

  function writableExam(id) {
    if (currentRole() === 'student') throw examError(403, 'EXAM_FORBIDDEN', '学生无权修改试卷');
    const exam = findExam(id);
    if (!exam) throw examError(404, 'EXAM_NOT_FOUND', '试卷不存在');
    if (exam.status === 'archived') throw examError(409, 'EXAM_ARCHIVED', '试卷已归档，不能编辑');
    return exam;
  }

  /* ── 导出与导出策略的离线演示 ──
   * 契约：docs/export.md v1.0。mock 说明：pdf/docx 在离线演示中生成带正确
   * 扩展名的纯文本占位（前端无渲染库），仅演示交互流程；markdown/latex
   * 生成真实可读文本。策略对齐 §4：GET 可见者可读、PUT 仅归属方（创建者/admin）。 */

  const EXPORT_FORMATS = { pdf: 'pdf', markdown: 'md', latex: 'tex', docx: 'docx' };
  const MOCK_EXPORT_POLICIES = {}; /* exam id → {allow_export, allow_answers} */

  function isExamOwner(exam) {
    const user = getUser();
    if (!user || !exam) return false;
    return user.role === 'admin' || Number(exam.teacher_id) === Number(user.id);
  }

  function exportPolicyOf(exam) {
    const saved = MOCK_EXPORT_POLICIES[exam.id];
    return {
      allow_export: saved ? saved.allow_export : true,
      allow_answers: saved ? saved.allow_answers : true
    };
  }

  function mockExportExam(id, format, opts) {
    return delay(300).then(() => {
      if (!EXPORT_FORMATS[format]) {
        throw examError(400, 'EXPORT_UNSUPPORTED_FORMAT', '不支持的导出格式');
      }
      const exam = visibleExam(id);
      const policy = exportPolicyOf(exam);
      if (!isExamOwner(exam) && !policy.allow_export) {
        throw examError(403, 'EXPORT_FORBIDDEN', '该试卷不允许导出');
      }
      /* allow_answers=false 时非归属方的 answers/analysis 被静默忽略（§3.3） */
      const isOwner = isExamOwner(exam);
      const withAnswers = opts.answers && (isOwner || policy.allow_answers);
      const withAnalysis = opts.analysis && (isOwner || policy.allow_answers);
      const withAI = opts.ai && (isOwner || policy.allow_answers); /* E1：AI 解答同策略（§8.2） */
      const lines = ['# ' + (exam.name || '试卷'), ''];
      (exam.questions || []).forEach((entry, i) => {
        const q = MOCK_QUESTIONS.filter((item) => item.id === entry.question_id)[0] || {};
        lines.push((i + 1) + '. ' + (q.content || '（缺失题目）'));
        if (opts.options && Array.isArray(q.options)) {
          q.options.forEach((o) => lines.push('   - ' + o.label + '. ' + o.text));
        }
        if (withAnswers) lines.push('   答案：' + (q.answer || ''));
        if (withAnalysis) lines.push('   解析：' + (q.analysis || ''));
        if (withAI) lines.push('   AI 解答：（暂无已授权的 AI 解答）'); /* 演示数据无授权副本，占位对齐 §8.1 */
      });
      const text = (format === 'pdf' || format === 'docx')
        ? '【离线演示占位内容，真实文件由服务端渲染】\n\n' + lines.join('\n')
        : lines.join('\n');
      const ext = EXPORT_FORMATS[format];
      return {
        blob: new Blob([text], { type: 'text/plain' }),
        filename: 'exam-' + exam.id + '.' + ext
      };
    });
  }

  function mockExportPolicy(id) {
    return delay(200).then(() => {
      const exam = visibleExam(id);
      return {
        export_policy: exportPolicyOf(exam),
        capabilities: { formats: Object.keys(EXPORT_FORMATS), ai_answer: true }
      };
    });
  }

  function mockUpdateExportPolicy(id, payload) {
    return delay(250).then(() => {
      const exam = findExam(id);
      if (!exam) throw examError(404, 'EXPORT_NOT_FOUND', '试卷不存在');
      if (!isExamOwner(exam)) {
        throw examError(403, 'EXPORT_FORBIDDEN', '仅创建者与管理员可修改导出策略');
      }
      const keys = Object.keys(payload || {});
      if (keys.length === 0) {
        throw examError(400, 'EXPORT_INVALID_REQUEST', '至少提供一个策略字段');
      }
      for (const k of keys) {
        if (k !== 'allow_export' && k !== 'allow_answers') {
          throw examError(400, 'EXPORT_INVALID_REQUEST', '未知字段：' + k);
        }
        if (typeof payload[k] !== 'boolean') {
          throw examError(400, 'EXPORT_INVALID_REQUEST', '策略字段必须为布尔值');
        }
      }
      const current = exportPolicyOf(exam);
      const next = {
        allow_export: keys.includes('allow_export') ? payload.allow_export : current.allow_export,
        allow_answers: keys.includes('allow_answers') ? payload.allow_answers : current.allow_answers
      };
      MOCK_EXPORT_POLICIES[exam.id] = next;
      return {
        export_policy: next,
        capabilities: { formats: Object.keys(EXPORT_FORMATS), ai_answer: true }
      };
    });
  }

  /* ── 批量导出作业的离线演示（契约 §9；「轮询即推进」按每次 GET 推进一步） ── */

  const MOCK_EXPORT_JOBS = {}; /* job_id → 内部作业状态（items 含全部字段） */
  let mockJobSeq = 1;

  function jobPublicStatus(job) {
    const terminal = job.items.every((it) =>
      it.status === 'succeeded' || it.status === 'failed' || it.status === 'not_found');
    const started = job.items.some((it) => it.status !== 'pending');
    return terminal ? 'completed' : (started ? 'processing' : 'pending');
  }

  function jobView(job) {
    return {
      job_id: job.job_id,
      status: jobPublicStatus(job),
      format: job.format,
      options: Object.assign({}, job.options),
      created_at: job.created_at,
      expires_at: job.expires_at,
      items: job.items.map((it) => ({
        exam_id: it.exam_id, status: it.status, claimed_at: it.claimed_at,
        filename: it.filename, bytes: it.bytes, code: it.code
      }))
    };
  }

  function mockCreateExportJob(payload) {
    return delay(300).then(() => {
      const p = payload || {};
      if (!Array.isArray(p.exam_ids) || p.exam_ids.length < 1 || p.exam_ids.length > 20) {
        throw examError(400, 'EXPORT_INVALID_REQUEST', 'exam_ids 必须为 1–20 个');
      }
      for (const id of p.exam_ids) {
        if (!Number.isSafeInteger(id) || id <= 0) {
          throw examError(400, 'EXPORT_INVALID_REQUEST', 'exam_ids 必须为正整数');
        }
      }
      if (!EXPORT_FORMATS[p.format]) {
        throw examError(400, 'EXPORT_UNSUPPORTED_FORMAT', '不支持的导出格式');
      }
      for (const k of ['options', 'answers', 'analysis', 'ai']) {
        if (p[k] !== undefined && typeof p[k] !== 'boolean') {
          throw examError(400, 'EXPORT_INVALID_REQUEST', '选项字段必须为布尔值');
        }
      }
      /* 逐卷判定（§9.2）：不可见 → not_found；非归属方被策略禁止 → failed。 */
      const seen = {};
      const items = [];
      for (const id of p.exam_ids) {
        if (seen[id]) continue;
        seen[id] = true;
        const exam = findExam(id);
        const item = { exam_id: id, status: 'pending', claimed_at: 0, filename: '', bytes: 0, code: '' };
        if (!exam || (currentRole() === 'student' && exam.status !== 'active')) {
          item.status = 'not_found';
        } else {
          const policy = exportPolicyOf(exam);
          if (!isExamOwner(exam) && !policy.allow_export) {
            item.status = 'failed';
            item.code = 'EXPORT_FORBIDDEN';
          }
        }
        items.push(item);
      }
      const jobId = 'job-' + (mockJobSeq++) + '-' + Date.now().toString(16);
      const job = {
        job_id: jobId,
        created_by: getUser() ? getUser().id : 0,
        format: p.format,
        options: {
          options: p.options !== false,
          answers: p.answers !== false,
          analysis: p.analysis !== false,
          ai: p.ai === true
        },
        created_at: Math.floor(Date.now() / 1000),
        expires_at: Math.floor(Date.now() / 1000) + 24 * 3600,
        items
      };
      MOCK_EXPORT_JOBS[jobId] = job;
      return { export_job: jobView(job) };
    });
  }

  function mockGetExportJob(jobId) {
    return delay(200).then(() => {
      const job = MOCK_EXPORT_JOBS[jobId];
      if (!job) throw examError(404, 'EXPORT_JOB_NOT_FOUND', '导出作业不存在或已过期');
      /* 轮询即推进（§9.3 演示）：每次 GET 认领一个 pending 卷渲染为 succeeded。 */
      const item = job.items.filter((it) => it.status === 'pending')[0];
      if (item) {
        const exam = findExam(item.exam_id);
        const ext = EXPORT_FORMATS[job.format] || 'bin';
        const text = (job.format === 'pdf' || job.format === 'docx')
          ? '【离线演示占位内容，真实文件由服务端渲染】\n' + (exam ? exam.name : '试卷')
          : '# ' + (exam ? exam.name : '试卷');
        item.status = 'succeeded';
        item.claimed_at = Math.floor(Date.now() / 1000);
        item.filename = 'exam-' + item.exam_id + '.' + ext;
        item.bytes = text.length;
        item.blobText = text;
      }
      return { export_job: jobView(job) };
    });
  }

  function mockRetryExportJob(jobId, examIds) {
    return delay(250).then(() => {
      const job = MOCK_EXPORT_JOBS[jobId];
      if (!job) throw examError(404, 'EXPORT_JOB_NOT_FOUND', '导出作业不存在或已过期');
      const subset = Array.isArray(examIds) && examIds.length > 0 ? examIds : null;
      job.items.forEach((it) => {
        if (it.status !== 'failed') return;
        if (subset && !subset.includes(it.exam_id)) return;
        it.status = 'pending';
        it.claimed_at = 0;
        it.filename = '';
        it.bytes = 0;
        it.code = '';
      });
      return { export_job: jobView(job) };
    });
  }

  function mockDownloadExportJobFile(jobId, examId) {
    return delay(200).then(() => {
      const job = MOCK_EXPORT_JOBS[jobId];
      if (!job) throw examError(404, 'EXPORT_JOB_NOT_FOUND', '导出作业不存在或已过期');
      const item = job.items.filter((it) => it.exam_id === parseInt(examId, 10))[0];
      if (!item) throw examError(404, 'EXPORT_NOT_FOUND', '该卷不在作业中');
      if (item.status !== 'succeeded') {
        throw examError(409, 'EXPORT_ITEM_NOT_READY', '该卷尚未生成完成');
      }
      return {
        blob: new Blob([item.blobText || '（离线演示）'], { type: 'text/plain' }),
        filename: item.filename || ('exam-' + examId + '.bin')
      };
    });
  }

  function inlineQuestions(exam) {
    return exam.questions.map((entry) => {
      const q = MOCK_QUESTIONS.filter((item) => item.id === entry.question_id)[0] || {};
      return {
        question_id: entry.question_id,
        position: entry.position,
        score: entry.score,
        content: q.content || '',
        type: q.type || 'single_choice',
        options: Array.isArray(q.options) ? q.options.slice() : [],
        knowledge_points: Array.isArray(q.knowledge_points) ? q.knowledge_points.slice() : [],
        answer: q.answer || '',
        analysis: q.analysis || ''
      };
    });
  }

  function examDetailObject(exam) {
    return {
      id: exam.id,
      name: exam.name,
      description: exam.description,
      teacher_id: exam.teacher_id,
      status: exam.status,
      created_at: exam.created_at,
      updated_at: exam.updated_at,
      questions: inlineQuestions(exam)
    };
  }

  function examListItem(exam) {
    return {
      id: exam.id,
      name: exam.name,
      description: exam.description,
      teacher_id: exam.teacher_id,
      status: exam.status,
      created_at: exam.created_at,
      updated_at: exam.updated_at,
      question_count: exam.questions.length
    };
  }

  function validateExamMeta(patch, base) {
    const name = patch.name !== undefined ? patch.name : (base ? base.name : '');
    if (typeof name !== 'string' || !name.trim() || Array.from(name).length > 100) {
      throw examError(400, 'EXAM_INVALID_REQUEST', '试卷名称需为 1–100 个字符');
    }
    const description = patch.description !== undefined ? patch.description : (base ? base.description : '');
    if (typeof description !== 'string' || Array.from(description).length > 1000) {
      throw examError(400, 'EXAM_INVALID_REQUEST', '描述不能超过 1000 个字符');
    }
    return { name: name.trim(), description: description };
  }

  function validateScore(score) {
    const value = Number(score);
    if (!isFinite(value) || value <= 0 || value > 1000) {
      throw examError(400, 'EXAM_INVALID_REQUEST', '分值需大于 0 且不超过 1000');
    }
    return value;
  }

  function touchExam(exam) {
    exam.updated_at = Math.floor(Date.now() / 1000);
  }

  function mockExamList() {
    return delay(300).then(() => {
      const role = currentRole();
      const visible = MOCK_EXAMS.filter((exam) => role !== 'student' || exam.status === 'active');
      return { exams: visible.slice().sort((a, b) => a.id - b.id).map(examListItem) };
    });
  }

  function mockExamDetail(id) {
    return delay(250).then(() => ({ exam: examDetailObject(visibleExam(id)) }));
  }

  function mockExamCreate(payload) {
    return delay(250).then(() => {
      if (currentRole() === 'student') throw examError(403, 'EXAM_FORBIDDEN', '学生无权创建试卷');
      const meta = validateExamMeta(payload || {}, null);
      const now = Math.floor(Date.now() / 1000);
      const exam = {
        id: examSeq++,
        name: meta.name,
        description: meta.description,
        teacher_id: 2,
        status: 'active',
        created_at: now,
        updated_at: now,
        questions: []
      };
      MOCK_EXAMS.push(exam);
      return { exam: examDetailObject(exam) };
    });
  }

  function mockExamUpdate(id, payload) {
    return delay(250).then(() => {
      const exam = writableExam(id);
      const meta = validateExamMeta(payload || {}, exam);
      exam.name = meta.name;
      exam.description = meta.description;
      touchExam(exam);
      return { exam: examDetailObject(exam) };
    });
  }

  function mockExamStatus(id, status) {
    return delay(200).then(() => {
      if (currentRole() === 'student') throw examError(403, 'EXAM_FORBIDDEN', '学生无权修改试卷');
      if (status !== 'active' && status !== 'archived') {
        throw examError(400, 'EXAM_INVALID_REQUEST', '状态只能为 active 或 archived');
      }
      const exam = findExam(id);
      if (!exam) throw examError(404, 'EXAM_NOT_FOUND', '试卷不存在');
      exam.status = status;
      touchExam(exam);
      return { exam: examDetailObject(exam) };
    });
  }

  function normalizeQuestions(list) {
    if (!Array.isArray(list)) throw examError(400, 'EXAM_INVALID_REQUEST', '题目列表格式不正确');
    if (list.length > 200) throw examError(400, 'EXAM_INVALID_REQUEST', '单卷题目不能超过 200 道');
    const seen = {};
    return list.map((item, index) => {
      const qid = parseInt(item.question_id, 10);
      if (!MOCK_QUESTIONS.some((q) => q.id === qid)) {
        throw examError(400, 'EXAM_INVALID_QUESTION', '引用了不存在的题目');
      }
      if (seen[qid]) throw examError(400, 'EXAM_INVALID_LAYOUT', '同一试卷内题目不能重复');
      seen[qid] = true;
      return { question_id: qid, position: index + 1, score: validateScore(item.score) };
    });
  }

  function mockExamReplaceQuestions(id, questions) {
    return delay(250).then(() => {
      const exam = writableExam(id);
      exam.questions = normalizeQuestions(questions);
      touchExam(exam);
      return { exam: examDetailObject(exam) };
    });
  }

  function mockExamDelete(id) {
    return delay(250).then(() => {
      if (currentRole() === 'student') throw examError(403, 'EXAM_FORBIDDEN', '学生无权删除试卷');
      const exam = findExam(id);
      if (!exam) throw examError(404, 'EXAM_NOT_FOUND', '试卷不存在');
      MOCK_EXAMS.splice(MOCK_EXAMS.indexOf(exam), 1);
      return { status: 'ok' };
    });
  }

  function mockChat(questionId, message, { mode, onStatus } = {}) {
    const modeLabel = { solve: '完整讲解', hint: '分层提示', review: '错因分析' }[mode] || '完整讲解';
    return delay(1200).then(() => {
      const base = MOCK_REPLIES[questionId] ||
        `这是题目 ${questionId} 的解答（演示模式）。\n\n你的问题：${message}\n\n后端对话接口尚未就绪，当前为前端内置的模拟回复。`;
      const created = {
        job_id: '00000000-0000-0000-0000-000000000000',
        conversation_id: '00000000-0000-0000-0000-000000000001',
        question_id: questionId,
        mode: mode || 'solve',
        status: 'succeeded',
        reply: base + '\n\n【演示模式】教学模式：' + modeLabel,
        model: 'mock'
      };
      if (typeof onStatus === 'function') onStatus(created);
      return created;
    });
  }

  function mockMe() {
    return delay(150).then(() => {
      const user = getUser();
      if (!user) throw new Error('未登录或 token 已过期');
      return { user: user };
    });
  }

  function adminList(path, filters) {
    const query = new URLSearchParams();
    for (const [key, value] of Object.entries(filters)) {
      if (value != null && value !== '') query.set(key, value);
    }
    return request('GET', path + '?' + query);
  }

  /* ── 对外接口（签名与在线模式完全一致） ── */
  return {
    getToken,
    getUser,
    setAuth,
    clearAuth,

    /** 当前是否处于离线演示模式，供页面提示使用 */
    isOfflineDemo() {
      return OFFLINE_PROTOCOL;
    },

    /** 对话回复是否来自内置演示数据（离线或后端 chat 接口未就绪时为 true） */
    isChatMocked() {
      return chatMocked;
    },

    /** 登录 POST /auth/login */
    login(username, password) {
      return withFallback(
        () => request('POST', '/auth/login', { username: username, password: password }),
        () => mockLogin(username, password)
      );
    },

    /** 注册 POST /auth/register（成功即自动登录，返回 token + user） */
    register(username, password, confirmPassword, role) {
      const payload = {
        username: username,
        password: password,
        confirm_password: confirmPassword
      };
      if (role) {
        payload.role = role;
      }
      return withFallback(
        () => request('POST', '/auth/register', payload),
        () => mockRegister(payload)
      );
    },

    /** 退出 POST /auth/logout（离线模式直接成功，本地状态由调用方清除） */
    logout() {
      return withFallback(
        () => request('POST', '/auth/logout'),
        () => delay(100).then(() => ({ status: 'ok' }))
      );
    },

    /** 获取当前用户 GET /auth/me */
    me() {
      return withFallback(() => request('GET', '/auth/me'), mockMe);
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

    /** 获取题目列表 GET /questions */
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
    questions(opts) {
      const status = opts && opts.status;
      if (status === undefined) {
        return withFallback(() => request('GET', '/questions'), mockQuestions);
      }
      /* 审核队列：真实 403/400 不回退演示数据（见 withOfflineFallback 注释） */
      return withOfflineFallback(
        () => request('GET', '/questions?status=' + encodeURIComponent(status)),
        () => mockQuestionsByStatus(status)
      );
    },

    /** 审核题目 POST /questions/{id}/review（仅 teacher；仅 pending 可审） */
    reviewQuestion(id, action) {
      return withOfflineFallback(
        () => request('POST', '/questions/' + id + '/review', { action: action }),
        () => mockReviewQuestion(id, action)
      );
    },

    /* 投稿及审核必须使用同一在线数据源。网络异常不能伪造成功或回退到同号演示题。 */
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

    /** 已删除题目返回真实 404。在线编辑时，即使断网也不能用同号演示题填充表单。 */
    questionDetail(id, { includeVersion = false } = {}) {
      const read = () => request('GET', '/questions/' + id + (includeVersion ? '?include_version=1' : ''));
      if (includeVersion && !OFFLINE_PROTOCOL) return read();
      return withOfflineFallback(read, () => mockQuestionDetail(id));
    },

    /** 查询 AI 使用权限 GET /ai/access（v1.2）
     * 后端返回 { ai_access: {...} }，这里提取内部对象 */
    /** AI 权限预检查 GET /ai/access?question_id=N
     * teacher 路由模式下 question_id 必填；返回含 status/allowed/reason_code/quota。 */
    aiAccess(questionId) {
      const id = questionId === undefined || questionId === null ? undefined : Number(questionId);
      return withFallback(
        () => PiChatClient.getPiAiAccess({ token: getToken(), questionId: id }),
        () => delay(150).then(() => ({
          status: 'active', allowed: true, expires_at: null, reason_code: null, quota: null
        }))
      );
    },

    /** 教师 AI API 配置：查询 GET /teacher/ai-api（仅 teacher，student/admin 为 403） */
    teacherAiApi() {
      return withFallback(
        () => request('GET', '/teacher/ai-api').then((body) => body.api || {}),
        () => delay(200).then(() => Object.assign({}, mockTeacherApi))
      );
    },

    /** 保存并启用 PUT /teacher/ai-api（提交即替换并启用，version 递增） */
    saveTeacherAiApi(payload) {
      return withFallback(
        () => request('PUT', '/teacher/ai-api', payload).then((body) => body.api || {}),
        () => delay(200).then(() => {
          const key = String(payload.api_key || '');
          mockTeacherApi = {
            configured: true,
            enabled: true,
            provider: 'deepseek',
            model: payload.model || 'deepseek-flash',
            masked_key: '****' + key.slice(-4),
            version: (mockTeacherApi.version || 0) + 1,
            updated_at: Math.floor(Date.now() / 1000)
          };
          return Object.assign({}, mockTeacherApi);
        })
      );
    },

    /** 启停 PATCH /teacher/ai-api（未配置时后端 404） */
    setTeacherAiApiEnabled(enabled) {
      return withFallback(
        () => request('PATCH', '/teacher/ai-api', { enabled: enabled }).then((body) => body.api || {}),
        () => delay(150).then(() => {
          if (!mockTeacherApi.configured) {
            const err = new Error('尚未配置 AI API');
            err.status = 404;
            throw err;
          }
          mockTeacherApi = Object.assign({}, mockTeacherApi, {
            enabled: enabled,
            version: (mockTeacherApi.version || 0) + 1,
            updated_at: Math.floor(Date.now() / 1000)
          });
          return Object.assign({}, mockTeacherApi);
        })
      );
    },

    /* ── 试卷（F03）GET/POST/PUT/PATCH/DELETE /exams... 契约见 docs/exams.md ── */

    /** 试卷列表 GET /exams（admin 全部 / teacher 本人 / student 仅 active） */
    exams() {
      return withOfflineFallback(
        () => request('GET', '/exams').then((body) => body.exams || []),
        () => mockExamList().then((body) => body.exams)
      );
    },

    /** 试卷详情 GET /exams/{id}（含内联题目，按 position 升序） */
    examDetail(id) {
      return withOfflineFallback(
        () => request('GET', '/exams/' + id).then((body) => body.exam),
        () => mockExamDetail(id).then((body) => body.exam)
      );
    },

    /** 新建试卷 POST /exams（仅 name / description） */
    createExam(payload) {
      return withOfflineFallback(
        () => request('POST', '/exams', payload).then((body) => body.exam),
        () => mockExamCreate(payload).then((body) => body.exam)
      );
    },

    /** 修改元数据 PUT /exams/{id}（部分更新） */
    updateExam(id, payload) {
      return withOfflineFallback(
        () => request('PUT', '/exams/' + id, payload).then((body) => body.exam),
        () => mockExamUpdate(id, payload).then((body) => body.exam)
      );
    },

    /** 状态切换 PATCH /exams/{id}（active / archived） */
    setExamStatus(id, status) {
      return withOfflineFallback(
        () => request('PATCH', '/exams/' + id, { status: status }).then((body) => body.exam),
        () => mockExamStatus(id, status).then((body) => body.exam)
      );
    },

    /** 整体替换题目编排 PUT /exams/{id}/questions（数组顺序即 position） */
    replaceExamQuestions(id, questions) {
      return withOfflineFallback(
        () => request('PUT', '/exams/' + id + '/questions', { questions: questions }).then((body) => body.exam),
        () => mockExamReplaceQuestions(id, questions).then((body) => body.exam)
      );
    },

    /** 删除试卷 DELETE /exams/{id}（不受 archived 限制） */
    deleteExam(id) {
      return withOfflineFallback(
        () => request('DELETE', '/exams/' + id),
        () => mockExamDelete(id)
      );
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
      const url = BASE + '/exams/' + id + '/export/' + encodeURIComponent(format) + '?' + query;
      return withOfflineFallback(
        async () => {
          const headers = {};
          const token = getToken();
          if (token) headers['Authorization'] = 'Bearer ' + token;
          const res = await fetch(url, { headers });
          if (!res.ok) {
            let data = {};
            try { data = await res.json(); } catch (e) { /* 非 JSON 错误体 */ }
            const err = new Error(data.error || ('导出失败 (' + res.status + ')'));
            err.status = res.status;
            err.code = data.code;
            throw err;
          }
          const blob = await res.blob();
          const filename = parseExportFilename(res.headers.get('Content-Disposition')) ||
            ('exam-' + id + '.' + (EXPORT_FORMATS[format] || 'bin'));
          return { blob, filename };
        },
        () => mockExportExam(id, format, {
          options: o.options !== false,
          answers: o.answers !== false,
          analysis: o.analysis !== false,
          ai: o.ai === true
        })
      );
    },

    /** 读取导出策略 GET /exams/{id}/export-policy（有可见性者可读） */
    exportPolicy(id) {
      return withOfflineFallback(
        () => request('GET', '/exams/' + id + '/export-policy'),
        () => mockExportPolicy(id)
      );
    },

    /** 更新导出策略 PUT /exams/{id}/export-policy（仅创建者/管理员） */
    updateExportPolicy(id, payload) {
      return withOfflineFallback(
        () => request('PUT', '/exams/' + id + '/export-policy', payload),
        () => mockUpdateExportPolicy(id, payload)
      );
    },

    /** 创建批量导出作业 POST /exports（契约 §9.2），返回 {export_job}。 */
    createExportJob(payload) {
      return withOfflineFallback(
        () => request('POST', '/exports', payload),
        () => mockCreateExportJob(payload)
      );
    },

    /** 查询作业进度 GET /exports/{job_id}（轮询即推进，§9.3）。 */
    getExportJob(jobId) {
      return withOfflineFallback(
        () => request('GET', '/exports/' + encodeURIComponent(jobId)),
        () => mockGetExportJob(jobId)
      );
    },

    /** 失败卷重试 POST /exports/{job_id}/retry；examIds 为空数组/null 时重试全部失败卷。 */
    retryExportJob(jobId, examIds) {
      const body = Array.isArray(examIds) && examIds.length > 0 ? { exam_ids: examIds } : undefined;
      return withOfflineFallback(
        () => request('POST', '/exports/' + encodeURIComponent(jobId) + '/retry', body),
        () => mockRetryExportJob(jobId, examIds)
      );
    },

    /** 下载某卷文件 GET /exports/{job_id}/files/{exam_id}，返回 {blob, filename}。
     *  与单卷导出同样走独立 fetch：响应是文件而非 JSON；携带 token。 */
    downloadExportJobFile(jobId, examId) {
      return withOfflineFallback(
        async () => {
          const headers = {};
          const token = getToken();
          if (token) headers['Authorization'] = 'Bearer ' + token;
          const res = await fetch(BASE + '/exports/' + encodeURIComponent(jobId) +
            '/files/' + encodeURIComponent(examId), { headers });
          if (!res.ok) {
            let data = {};
            try { data = await res.json(); } catch (e) { /* 非 JSON 错误体 */ }
            const err = new Error(data.error || ('下载失败 (' + res.status + ')'));
            err.status = res.status;
            err.code = data.code;
            throw err;
          }
          const blob = await res.blob();
          const filename = parseExportFilename(res.headers.get('Content-Disposition')) ||
            ('exam-' + examId + '.bin');
          return { blob, filename };
        },
        () => mockDownloadExportJobFile(jobId, examId)
      );
    },

    /** 发送对话 POST /chat（v1.2 异步任务，自动轮询）
     * opts: { questionId, message, conversationId, mode, studentAnswer, onStatus, signal } */
    chat(opts) {
      const { questionId, message, conversationId, parentNodeId, mode, studentAnswer, onStatus, signal } = opts || {};
      /* 聊天接口已上线：404/409 是真实的会话过期或分支冲突，不能被演示数据掩盖，
       * 只有网络不可达（file:// 或后端未启动）才回退。 */
      return withOfflineFallback(
        () => PiChatClient.sendPiChat({
          questionId, message, conversationId, parentNodeId, token: getToken(),
          mode, studentAnswer, onStatus,
          signal
        }),
        () => { chatMocked = true; return mockChat(questionId, message, { mode, onStatus }); }
      );
    },

    /** 对话节点树 GET /conversations/{id}/nodes（C3） */
    conversationNodes(id) {
      return withOfflineFallback(
        () => request('GET', '/conversations/' + encodeURIComponent(id) + '/nodes'),
        () => ({ conversation_id: id, nodes: [], edges: [] })
      );
    },

    /** 推荐标记 PUT /conversation-nodes/{id}（C3） */
    recommendNode(id, value) {
      return withOfflineFallback(
        () => request('PUT', '/conversation-nodes/' + encodeURIComponent(id), { is_recommended: !!value }),
        () => ({ id, is_recommended: !!value })
      );
    },

    /** 本人额度 GET /me/quota（C1/C4） */
    myQuota() {
      return withOfflineFallback(
        () => request('GET', '/me/quota'),
        () => ({ limit: 20, reset_at: '', timezone: 'Asia/Shanghai', teachers: [] })
      );
    },

    /** 本人学习记录与投稿 GET /me/activity（C4） */
    myActivity() {
      return withOfflineFallback(
        () => request('GET', '/me/activity'),
        () => ({ questions: [], submissions: [], ai_calls_today: 0 })
      );
    },

    /** 通知列表 GET /notifications（C5） */
    notifications() {
      return withOfflineFallback(
        () => request('GET', '/notifications'),
        () => ({ items: [], unread: 0 })
      );
    },

    /** 标记已读 POST /notifications/read（C5） */
    markNotifications(payload) {
      return withOfflineFallback(
        () => request('POST', '/notifications/read', payload),
        () => ({ updated: 0 })
      );
    },

    /** 新增题目 POST /questions（仅 teacher/admin，student 403） */
    createQuestion(payload) {
      return withOfflineFallback(
        () => request('POST', '/questions', payload),
        () => mockCreateQuestion(payload)
      );
    },

    /** 修改题目 PUT /questions/{id} */
    updateQuestion(id, payload) {
      const write = () => request('PUT', '/questions/' + id, payload);
      if (payload.version !== undefined) return write();
      return withOfflineFallback(write, () => mockUpdateQuestion(id, payload));
    },

    /** 删除题目 DELETE /questions/{id} */
    deleteQuestion(id) {
      return withOfflineFallback(
        () => request('DELETE', '/questions/' + id),
        () => mockDeleteQuestion(id)
      );
    }
  };
})();
