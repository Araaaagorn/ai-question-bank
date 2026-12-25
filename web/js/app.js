/* ── 主应用：路由 + 页面切换 ── */
const $ = (id) => document.getElementById(id);

/* 简易 hash 路由 */
function navigate(hash) {
  if (window.location.hash === hash) route();
  else window.location.hash = hash;
}

function route() {
  const hash = window.location.hash || '#login';
  if (typeof UsagePage !== 'undefined') UsagePage.hide();
  if (typeof AiPlatformPage !== 'undefined') AiPlatformPage.hide();

  /* 注册页只在 #register 下显示，其余路由统一隐藏 */
  $('page-register').classList.add('hidden');
  /* 试卷三页与批量导出页同理，只在对应路由下显示 */
  ['page-exams', 'page-exam', 'page-exam-form', 'page-exports'].forEach((id) => {
    const el = $(id);
    if (el) el.classList.add('hidden');
  });
  /* 教师 AI 配置页同理，只在 #teacher-api 下显示 */
  $('page-teacher-api').classList.add('hidden');
  $('teacherApiKey').value = '';
  /* 个人中心（C4）同样集中隐藏 */
  const mePage = $('page-me');
  if (mePage) mePage.classList.add('hidden');
  /* 题目表单页同理，只在 #question-form/ 下显示；
   * 集中隐藏可避免每个页面的 show() 都要枚举新页面。 */
  $('page-question-form').classList.add('hidden');
  /* 投稿页与审核页同理 */
  $('page-question-submit').classList.add('hidden');
  $('page-review').classList.add('hidden');
  /* 切换页面时清空账号表单、审计结果和弹窗。 */
  if (typeof AccountsPage !== 'undefined') AccountsPage.hide();
  if (hash === '#register') {
    RegisterPage.show();
    return;
  }

  // 检查是否已登录
  const token = API.getToken();

  if (hash === '#login' || hash === '' || hash === '#') {
    AuthPage.show();
    return;
  }

  // 以下页面需要登录
  if (!token) {
    navigate('#login');
    return;
  }

  // 更新导航栏用户信息
  const user = API.getUser();
  document.querySelectorAll?.('#navbar a[href]')?.forEach(link => {
    if (link.getAttribute('href') === hash) link.setAttribute('aria-current', 'page');
    else link.removeAttribute('aria-current');
  });
  $('userInfo').textContent = user ? (user.name || user.username) : '';
  /* 「AI 配置」入口只对教师显示：该接口对 student/admin 一律 403 */
  $('teacherApiNavBtn').classList.toggle('hidden', !(user && user.role === 'teacher'));
  /* 教师与管理员保留直接建题入口。只有教师可以处理投稿。 */
  $('questionSubmitNavBtn').classList.toggle('hidden', !user);
  $('questionSubmitNavBtn').textContent = user && user.role === 'student' ? '投稿' : '建题';
  $('questionSubmitNavBtn').href = user?.role === 'student' ? '#question-submit' : '#question-form/new';
  $('mySubmissionsNavBtn').classList.toggle('hidden', user?.role !== 'student');
  $('reviewNavBtn').classList.toggle('hidden', !(user && (user.role === 'teacher' || user.role === 'admin')));
  const admin = user && user.role === 'admin';
  if ($('aiPlatformNavBtn')) $('aiPlatformNavBtn').classList.toggle('hidden', user?.role !== 'teacher');
  if ($('aiAdminNavBtn')) $('aiAdminNavBtn').classList.toggle('hidden', !admin);
  if ((hash === '#ai-settings' || hash === '#ai-admin') && typeof AiPlatformPage !== 'undefined') {
    AiPlatformPage.show(hash); return;
  }
  $('adminUsersNavBtn').classList.toggle('hidden', !admin);
  $('auditLogsNavBtn').classList.toggle('hidden', !admin);

  const submissionRoute = /^#(question-submit|submissions|review)(?:\/([1-9]\d*))?$/.exec(hash);
  if (submissionRoute) {
    const [, page, rawId] = submissionRoute;
    const id = rawId ? Number(rawId) : null;
    if (rawId && !Number.isSafeInteger(id)) return navigate('#questions');
    if (page === 'question-submit') {
      if (user?.role === 'student') QuestionSubmitPage.show({ targetId: id });
      else navigate('#question-form/new');
    } else {
      ReviewPage.show({ mine: page === 'submissions', id });
    }
    return;
  }

  if (hash === '#usage') {
    UsagePage.show();
  } else if (hash === '#me') {
    MePage.show();
  } else if (hash === '#profile' || hash === '#admin-users' || hash === '#audit-logs') {
    AccountsPage.show(hash);
  } else if (hash === '#questions') {
    QuestionsPage.show();
  } else if (hash.startsWith('#chat/')) {
    const id = hash.split('/')[1];
    ChatPage.show(id);
  } else if (hash.startsWith('#question-form/')) {
    const id = hash.split('/').slice(1).join('/');
    QuestionFormPage.show(id);
  } else if (hash === '#exams') {
    ExamsPage.show();
  } else if (hash === '#exports') {
    ExportsPage.show();
  } else if (hash.startsWith('#exam-form/')) {
    ExamFormPage.show(hash.split('/').slice(1).join('/'));
  } else if (hash.startsWith('#exam/')) {
    ExamViewPage.show(hash.split('/')[1]);
  } else if (hash === '#teacher-api') {
    TeacherApiPage.show();
  } else {
    navigate('#questions');
  }
}

/* ── 全局函数（HTML onclick 调用） ── */
window.app = {
  login(e) {
    return AuthPage.handleLogin(e);
  },

  register(e) {
    return RegisterPage.handleRegister(e);
  },

  logout() {
    // 尝试调用后端退出 API，然后清除本地状态
    API.logout().catch((err) => {
      console.warn('[APP] 登出请求失败：', err);
    });
    window.app.endSession();
  },

  /* 改密或会话失效时无需再提交登出请求。 */
  endSession() {
    API.clearAuth();
    /* 切换用户必须清空会话映射，避免复用上一个用户的 conversation_id */
    ChatPage.resetConversations();
    navigate('#login');
  },

  sendChat() {
    ChatPage.sendMessage();
  },

  renderChatTree() {
    ChatPage.renderTree();
  },

  toggleChatTree() {
    ChatPage.toggleTree();
  },

  cancelChat() {
    ChatPage.cancel();
  },

  reloadQuestions() {
    QuestionsPage.reload();
  },

  retryDetail() {
    ChatPage.retryDetail();
  },

  /* ── 试卷 ── */
  openExams() {
    navigate('#exams');
  },

  openExports() {
    navigate('#exports');
  },

  reloadExports() {
    ExportsPage.load();
  },

  reloadExams() {
    ExamsPage.load();
  },

  openExam(id) {
    navigate('#exam/' + id);
  },

  editExam() {
    const hash = window.location.hash || '';
    const id = hash.split('/')[1];
    if (id) navigate('#exam-form/' + id);
  },

  reloadExam() {
    ExamViewPage.load();
  },

  newExam() {
    navigate('#exam-form/new');
  },

  reloadExamForm() {
    ExamFormPage.load();
  },

  saveExam(e) {
    return ExamFormPage.save(e);
  },

  toggleExamStatus() {
    return ExamFormPage.toggleStatus();
  },

  deleteExam() {
    return ExamFormPage.remove();
  },

  examAdd() {
    ExamFormPage.add();
  },

  examMove(index, delta) {
    ExamFormPage.move(index, delta);
  },

  examRemove(index) {
    ExamFormPage.removeItem(index);
  },

  examSetScore(index, value) {
    ExamFormPage.setScore(index, value);
  },

  saveExamArrange() {
    return ExamFormPage.saveArrange();
  },

  openTeacherApi() {
    navigate('#teacher-api');
  },

  reloadTeacherApi() {
    TeacherApiPage.load();
  },

  saveTeacherApi(e) {
    return TeacherApiPage.save(e);
  },

  toggleTeacherApi() {
    return TeacherApiPage.toggle();
  },

  navigate
};

/* ── 支持回车发送 ── */
document.addEventListener('DOMContentLoaded', async () => {
  $('chatInput').addEventListener('keydown', (e) => {
    if (e.key === 'Enter' && !e.shiftKey) {
      e.preventDefault();
      ChatPage.sendMessage();
    }
  });

  // 仅在应用脚本可用且通过站点访问时显示登录表单。
  if (!['http:', 'https:'].includes(window.location.protocol)) return;
  // 刷新受保护页面时先核对会话，避免重启后继续显示已失效的角色入口。
  const token = API.getToken();
  let notice = '';
  if (token && !['', '#', '#login', '#register'].includes(window.location.hash)) {
    $('startupNotice').textContent = '正在确认登录状态…';
    try {
      const { user } = await API.me();
      if (API.getToken() === token) API.setAuth(token, user);
    } catch (err) {
      if (API.getToken() === token) {
        API.clearAuth();
        window.history.replaceState(null, '', '#login');
        notice = err.status === 401 ? '登录已失效，请重新登录。' : '无法确认登录状态，请检查服务连接后重新登录。';
      }
    }
  }
  $('startupNotice').hidden = true;
  $('appRoot').hidden = false;
  route();
  if (notice) {
    $('loginError').textContent = notice;
    $('loginError').classList.remove('hidden');
  }
});

/* 初始化完成前不显示缓存的身份。 */
window.addEventListener('hashchange', () => {
  if (!$('appRoot').hidden) route();
});
