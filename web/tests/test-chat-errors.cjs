/* T3-C 前端适配验证：chat.js 对 429（nginx 限流）与 5xx（网关错误）的文案
 * 加载真实 web/js/{utils,chat}.js + DOM/API stub，经 sendMessage 的错误路径触发 */
const fs = require('fs');
const path = require('path');
const webJs = (f) => fs.readFileSync(path.join(__dirname, '..', 'js', f), 'utf8');

let pass = 0, fail = 0;
function check(name, cond, detail) {
  if (cond) { pass++; console.log('PASS', name); }
  else { fail++; console.log('FAIL', name, detail === undefined ? '' : detail); }
}
const tick = () => new Promise((r) => setTimeout(r, 0));

(async () => {
  const elements = new Map();
  function makeEl(id) {
    const classes = new Set();
    const el = {
      id, value: '', textContent: '', innerHTML: '', disabled: false,
      children: [],
      classList: {
        add: (c) => classes.add(c), remove: (c) => classes.delete(c),
        toggle: (c, f) => { const on = f === undefined ? !classes.has(c) : !!f; if (on) classes.add(c); else classes.delete(c); },
        contains: (c) => classes.has(c)
      },
      isHidden: () => classes.has('hidden'),
      appendChild: (child) => { el.children.push(child); return child; },
      addEventListener: () => {},
      scrollIntoView: () => {},
      remove: () => {}
    };
    return el;
  }
  globalThis.document = {
    readyState: 'loading',
    getElementById: (id) => { if (!elements.has(id)) elements.set(id, makeEl(id)); return elements.get(id); },
    querySelectorAll: () => [],
    createElement: () => makeEl('dyn'),
    addEventListener: () => {}
  };
  globalThis.window = { location: { hash: '' }, addEventListener: () => {} };

  let currentUser = { id: 3, username: 'student', name: '李同学', role: 'student' };
  let chatError = null;
  globalThis.API = {
    getToken: () => 'tok',
    getUser: () => currentUser,
    setAuth: () => {}, clearAuth: () => {},
    logout: () => Promise.resolve({}),
    questionDetail: () => Promise.resolve({ question: {
      id: 1, content: '题干', analysis: '', answer: 'A',
      knowledge_points: [], type: 'single_choice', options: [{ label: 'A', text: '1' }]
    } }),
    aiAccess: () => Promise.resolve({ status: 'active', allowed: true, expires_at: null, reason_code: null, quota: null }),
    isOfflineDemo: () => false,
    isChatMocked: () => false,
    chat: () => chatError ? Promise.reject(chatError) : Promise.resolve({ reply: 'ok', conversation_id: 'c1' })
  };
  globalThis.PiChatClient = { sendPiChat: () => chatError ? Promise.reject(chatError) : Promise.resolve({ reply: 'ok' }) };
  globalThis.navigate = () => {};

  /* chat.js 与 utils.js 拼接一次 eval（浏览器多 script 共享作用域语义） */
  eval(webJs('utils.js') + webJs('chat.js') + ';globalThis.__ChatPage = ChatPage;');
  const ChatPage = globalThis.__ChatPage;

  /* 辅助：进入题目 1 的对话页并发送一条消息，收集系统消息文本 */
  async function sendAndCollect(err) {
    chatError = err;
    const cm = globalThis.document.getElementById('chatMessages'); /* 惰性创建 */
    cm.children = [];
    ChatPage.show(1);
    await tick(); await tick();
    elements.get('chatInput').value = '测试消息';
    await ChatPage.sendMessage();
    await tick(); await tick();
    return elements.get('chatMessages').children.map((c) => c.textContent || '').join('\n');
  }

  /* 1. 429：nginx 限流命中 */
  let text = await sendAndCollect({ status: 429, message: 'too many requests', code: 'HTTP_ERROR' });
  check('429 → 提示请求过于频繁', text.includes('请求过于频繁'), text.slice(-120));
  check('429 → 不显示原始英文错误', !text.includes('too many requests'), text.slice(-120));

  /* 2. 502/504：网关错误 */
  text = await sendAndCollect({ status: 502, message: 'Bad Gateway', code: 'HTTP_ERROR' });
  check('502 → 提示服务暂时不可用并带状态码', text.includes('服务暂时不可用（网关 502）'), text.slice(-120));

  text = await sendAndCollect({ status: 504, message: 'Gateway Timeout', code: 'HTTP_ERROR' });
  check('504 → 同样走网关文案', text.includes('服务暂时不可用（网关 504）'), text.slice(-120));

  /* 3. 回归：原有错误分支不受影响 */
  text = await sendAndCollect({ status: 0, message: '网络连接失败', code: 'NETWORK_ERROR' });
  check('无状态码错误 → 原文案保留（对话失败）', text.includes('对话失败'), text.slice(-120));
  text = await sendAndCollect({ status: 401, message: '未登录', code: 'UNAUTHORIZED' });
  check('401 → 登录过期文案不变', text.includes('登录已过期'), text.slice(-120));
  text = await sendAndCollect({ code: 'AI_QUOTA_EXCEEDED', message: '配额用尽', payload: null });
  check('配额错误文案不变', text.includes('今日 AI 提问次数已用完'), text.slice(-120));

  console.log('\n结果：' + pass + ' 通过 / ' + fail + ' 失败');
  process.exit(fail ? 1 : 0);
})();
