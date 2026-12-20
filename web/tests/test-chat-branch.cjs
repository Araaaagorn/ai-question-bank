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

  console.log(`结果：${pass} 通过 / ${fail} 失败`);
  process.exit(fail === 0 ? 0 : 1);
})();
