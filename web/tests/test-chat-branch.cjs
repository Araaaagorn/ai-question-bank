/* C1/C3 前端：回复计量、额度刷新与对话树渲染/搜索。 */
const fs = require('fs');
const path = require('path');
const webJs = (f) => fs.readFileSync(path.join(__dirname, '..', 'js', f), 'utf8');

let pass = 0, fail = 0;
function check(name, cond, detail) {
  if (cond) { pass++; console.log('PASS', name); }
  else { fail++; console.log('FAIL', name, detail === undefined ? '' : detail); }
}
const tick = () => new Promise((r) => setTimeout(r, 0));

function makeEl(id) {
  const classes = new Set();
  const el = {
    id, value: '', textContent: '', disabled: false, children: [], style: {}, dataset: {},
    classList: {
      add: (c) => classes.add(c), remove: (c) => classes.delete(c),
      toggle: (c, f) => { const on = f === undefined ? !classes.has(c) : !!f; if (on) classes.add(c); else classes.delete(c); },
      contains: (c) => classes.has(c)
    },
    appendChild(child) { el.children.push(child); return child; },
    replaceChildren(...nodes) { el.children = nodes; },
    addEventListener: () => {},
    setAttribute(name, value) { el[name] = value; },
    scrollIntoView: () => {},
    remove: () => { el.removed = true; },
    isHidden: () => classes.has('hidden'),
    text: () => (el.textContent || '') + ' ' + el.children.map(c => (c.text ? c.text() : c.textContent || '')).join(' ')
  };
  let html = '';
  Object.defineProperty(el, 'innerHTML', {
    get: () => html,
    set: (value) => { html = value; if (value === '') el.children = []; }
  });
  return el;
}

(async () => {
  const elements = new Map();
  globalThis.window = { location: { hash: '#chat/1' } };
  globalThis.document = {
    readyState: 'loading',
    getElementById: (id) => { if (!elements.has(id)) elements.set(id, makeEl(id)); return elements.get(id); },
    querySelectorAll: () => [],
    createElement: () => makeEl('dyn'),
    addEventListener: () => {}
  };
  globalThis.navigate = () => {};

  const tree = {
    conversation_id: '11111111-1111-4111-8111-111111111111',
    question_id: 1,
    mode: 'solve',
    nodes: [
      { id: 1, parent_id: null, role: 'user', content: '第一问', status: 'succeeded',
        job_id: 'j1', is_recommended: false, created_at: 1, awaiting_reply: false },
      { id: 2, parent_id: 1, role: 'assistant', content: '第一答：详细过程', status: 'succeeded',
        job_id: 'j1', is_recommended: true, created_at: 2 }
    ],
    edges: [{ parent_id: 1, child_id: 2 }]
  };
  let recommended = null;

  globalThis.API = {
    getToken: () => 'tok',
    getUser: () => ({ id: 3, name: '李同学', role: 'student' }),
    isOfflineDemo: () => false,
    isChatMocked: () => false,
    questionDetail: () => Promise.resolve({ question: {
      id: 1, content: '题干', analysis: '', answer: 'A', knowledge_points: [], type: 'single_choice',
      options: [{ label: 'A', text: '1' }]
    } }),
    aiAccess: () => Promise.resolve({ status: 'active', allowed: true, expires_at: null,
                                     teacher_id: 2, reason_code: null,
                                     quota: { applies: true, limit: 20, used: 3, remaining: 17,
                                              reset_at: '2026-12-20T00:00:00Z' } }),
    chat: () => Promise.resolve({
      reply: '这是回答', conversation_id: tree.conversation_id, job_id: 'j1', status: 'succeeded',
      model: 'mock-model',
      usage: { input_tokens: 120, output_tokens: 30, model_calls: 1, tool_calls: 0 }
    }),
    conversationNodes: () => Promise.resolve(tree),
    recommendNode: (id, value) => { recommended = { id, value }; return Promise.resolve({ id, is_recommended: value }); },
    myQuota: () => Promise.resolve({
      limit: 20, reset_at: '2026-12-20T00:00:00Z', timezone: 'Asia/Shanghai',
      teachers: [{ teacher_id: 2, name: '张老师', limit: 20, used: 3, remaining: 17,
                   reset_at: '2026-12-20T00:00:00Z' }]
    })
  };

  eval(webJs('utils.js') + webJs('chat.js') + ';globalThis.__ChatPage = ChatPage;');
  const ChatPage = globalThis.__ChatPage;

  ChatPage.show(1);
  await tick(); await tick();
  elements.get('chatInput').value = '第一问';
  await ChatPage.sendMessage();
  await tick(); await tick(); await tick();

  const messages = elements.get('chatMessages').text();
  check('回复展示模型与 Token', messages.includes('模型：mock-model') &&
        messages.includes('输入 120 / 输出 30 tokens'), messages);
  check('回复展示调用次数', messages.includes('模型调用 1 次'), messages);

  const quota = elements.get('chatQuota');
  check('发送后刷新额度', !quota.isHidden() && quota.textContent.includes('剩余 17'), quota.textContent);
  check('权限条同步剩余额度', elements.get('aiAccessStatus').textContent.includes('今日剩余 17/20'),
        elements.get('aiAccessStatus').textContent);

  const body = elements.get('chatTreeBody');
  check('对话树渲染两个节点', body.children.length === 2, String(body.children.length));
  check('推荐标记可见', body.text().includes('★推荐'), body.text());
  check('树状态提示节点数', elements.get('chatTreeStatus').textContent.includes('共 2 个节点'),
        elements.get('chatTreeStatus').textContent);

  elements.get('chatTreeSearch').value = '不存在的关键词';
  ChatPage.renderTree();
  check('搜索无结果时有明确提示', body.text().includes('没有匹配'), body.text());

  elements.get('chatTreeSearch').value = '';
  ChatPage.renderTree();
  check('清空搜索恢复全部节点', body.children.length === 2, String(body.children.length));

  ChatPage.toggleTree();
  check('折叠后隐藏树主体', body.classList.contains('hidden'));
  ChatPage.toggleTree();
  check('展开后恢复显示', !body.classList.contains('hidden'));

  check('学生看不到导出授权', !body.text().includes('复制到授权草稿'));
  const branch = {
    ...tree, mode: 'review',
    nodes: tree.nodes.concat([
      { id: 3, role: 'user', status: 'succeeded', parent_id: 2, content: '第二问' },
      { id: 4, role: 'assistant', status: 'succeeded', parent_id: 3, content: '第二答' },
      { id: 5, role: 'user', status: 'succeeded', parent_id: 1, content: '并列追问' }
    ])
  };
  const originalChat = API.chat, originalTree = API.conversationNodes;
  ChatPage.resetConversations();
  let restore;
  API.conversationNodes = () => new Promise(resolve => { restore = resolve; });
  window.location.hash = '#chat/1/' + tree.conversation_id + '/1';
  ChatPage.show(1);
  await tick();
  check('恢复时不允许提前发送', elements.get('chatSendBtn').disabled && elements.get('chatMode').disabled);
  restore(branch);
  await tick();
  check('恢复原教学模式并显示全部历史消息', elements.get('chatMode').value === 'review' &&
        !elements.get('studentAnswerInput').isHidden() && elements.get('chatMessages').text().includes('第二答'));
  check('默认从选中问题的助手回复继续', elements.get('chatForkHint').textContent.includes('第一答'));
  check('消息区定位到所选回复', elements.get('chatMessages').children.some(
    node => node.dataset.nodeId === '2' && node.classList.contains('msg-flash')));
  const collapse = id => body.children.find(row => row.dataset.nodeId === String(id))
    .children.find(item => item.className?.includes('chat-tree-branch-toggle'));
  collapse(2).onclick();
  check('折叠仅隐藏子孙，保留并列分支', body.children.length === 3 && body.text().includes('并列追问') &&
        !body.text().includes('第二问') && collapse(2)['aria-expanded'] === 'false');
  elements.get('chatTreeSearch').value = '第二答';
  ChatPage.renderTree();
  check('能搜索被折叠的后代', body.children.length === 1 && body.text().includes('第二答'));
  elements.get('chatTreeSearch').value = '';
  ChatPage.renderTree();
  check('清空搜索仍保持折叠', body.children.length === 3);
  collapse(2).onclick();
  check('节点展开恢复全部后代', body.children.length === 5);
  let sent;
  API.chat = async params => { sent = params; return originalChat(); };
  API.conversationNodes = async () => branch;
  elements.get('chatInput').value = '重新追问';
  elements.get('studentAnswerInput').value = '我的新作答';
  await ChatPage.sendMessage();
  check('刷新后追问沿用原会话、模式、选中回复', sent.conversationId === tree.conversation_id &&
        sent.parentNodeId === 2 && sent.mode === 'review' && sent.studentAnswer === '我的新作答');
  elements.get('chatMode').value = 'solve';
  ChatPage.onModeChange();
  check('切换模式不串用分支', !body.text().includes('第一答') && elements.get('chatForkHint').isHidden());
  ChatPage.show(1);
  await tick();
  API.chat = async () => { throw Object.assign(new Error('已过期'), {code: 'CONVERSATION_NOT_FOUND'}); };
  elements.get('chatInput').value = '继续复习';
  elements.get('studentAnswerInput').value = '过程';
  await ChatPage.sendMessage();
  check('会话过期仍可复习，保留输入并清除失效分支', elements.get('chatMessages').text().includes('第二答') &&
        elements.get('chatInput').value === '继续复习' && elements.get('chatForkHint').isHidden());
  API.conversationNodes = async () => ({ ...branch, question_id: 2 });
  ChatPage.show(1);
  await tick();
  check('错题会话不回填消息', !elements.get('chatMessages').text().includes('第二答'));
  API.conversationNodes = () => new Promise(resolve => { restore = resolve; });
  ChatPage.show(1);
  ChatPage.resetConversations();
  restore(branch);
  await tick();
  check('登出后迟到的会话不会回填', !elements.get('chatMessages').text().includes('第二答'));
  window.location.hash = '#chat/1';
  API.conversationNodes = originalTree;
  API.chat = originalChat;
  ChatPage.resetConversations();
  let saved, revoked;
  API.getUser = () => ({id: 2, role: 'teacher'});
  API.questionDetail = async (id, options) => ({
    question: { id, version: options.includeVersion ? 3 : undefined, content: '题干' }
  });
  API.aiAnswer = async () => ({ question_version: 3, revision: 0, published: false, answer: '' });
  API.publishAiAnswer = async (id, payload) => {
    saved = {id, ...payload};
    return {question_version: 3, revision: 1, published: true, answer: payload.answer};
  };
  API.revokeAiAnswer = async (...args) => {
    revoked = args;
    return {question_version: 3, revision: 2, published: false, answer: ''};
  };
  ChatPage.show(1);
  await tick();
  elements.get('chatInput').value = '私密问题';
  await ChatPage.sendMessage();
  const text = elements.get('aiExportText');
  const copy = body.children[1].children.find(child => child.textContent === '复制到授权草稿');
  check('只有助手回复可复制，推荐不会自动发布',
        copy && !body.children[0].text().includes('复制到授权草稿') && !text.value && !saved);
  text.focus = () => {};
  copy.onclick();
  check('草稿只复制所选解答', text.value === '第一答：详细过程' && !saved);
  window.confirm = () => false;
  await elements.get('aiExportPublish').onclick();
  check('未确认时不发布', !saved);
  window.confirm = () => true;
  text.value = '审核后可公开的内容';
  await elements.get('aiExportPublish').onclick();
  check('仅上传审核稿和当前版本', saved.id === 1 && saved.confirm && saved.revision === 0 &&
        saved.question_version === 3 && saved.answer === text.value &&
        Object.keys(saved).length === 5 && !elements.get('aiExportRevoke').hidden);
  await elements.get('aiExportRevoke').onclick();
  check('撤销使用最新修订号并清空编辑框',
        String(revoked) === '1,3,1' && !text.value && elements.get('aiExportRevoke').hidden);
  let resolveOld;
  API.aiAnswer = () => new Promise(resolve => { resolveOld = resolve; });
  ChatPage.show(1);
  await tick();
  ChatPage.resetConversations();
  resolveOld({ question_version: 3, revision: 1, published: true, answer: '旧稿' });
  await tick();
  check('登出后迟到的授权内容不会回填', !text.value);

  console.log(`结果：${pass} 通过 / ${fail} 失败`);
  process.exit(fail === 0 ? 0 : 1);
})();
