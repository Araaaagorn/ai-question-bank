/* 个人中心（C4/C5）前端行为：额度、通知未读与局部失败降级。
 * 加载真实 web/js/me.js + DOM/API stub。 */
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
  const classes = new Set(['hidden']);
  const el = {
    id, value: '', textContent: '', innerHTML: '', href: '', onclick: null, children: [], style: {},
    classList: {
      add: (c) => classes.add(c), remove: (c) => classes.delete(c),
      toggle: (c, f) => { const on = f === undefined ? !classes.has(c) : !!f; if (on) classes.add(c); else classes.delete(c); },
      contains: (c) => classes.has(c)
    },
    appendChild(child) { el.children.push(child); return child; },
    replaceChildren(...nodes) { el.children = nodes; },
    isHidden: () => classes.has('hidden'),
    text: () => {
      const own = el.textContent || '';
      return own + el.children.map(c => (c.text ? c.text() : (c.textContent || ''))).join(' ');
    }
  };
  return el;
}

(async () => {
  const elements = new Map();
  globalThis.window = { location: { hash: '#me' } };
  globalThis.document = {
    getElementById: (id) => { if (!elements.has(id)) elements.set(id, makeEl(id)); return elements.get(id); },
    createElement: () => makeEl('dyn'),
    addEventListener: () => {}
  };

  let markCalls = [];
  let unread = 1;
  let activityFails = false;
  globalThis.API = {
    myQuota: () => Promise.resolve({
      limit: 20, reset_at: '2026-12-20T00:00:00Z', timezone: 'Asia/Shanghai',
      teachers: [{ teacher_id: 2, name: '张老师', model: 'mock', limit: 20, used: 3, remaining: 17,
                   reset_at: '2026-12-20T00:00:00Z', call_count: 3 }]
    }),
    notifications: () => Promise.resolve({
      unread,
      items: [{ id: 7, type: 'submission_review', title: '投稿已通过审核', content: '题目 #9',
                link: '/#submissions', is_read: unread === 0, created_at: 1766000000 }]
    }),
    myActivity: () => activityFails
      ? Promise.reject(Object.assign(new Error('历史库维护中'), { code: 'INTERNAL_ERROR' }))
      : Promise.resolve({
          questions: [{ node_id: 1, conversation_id: '11111111-1111-4111-8111-111111111111', question_id: 3, message: '第一问',
                        status: 'succeeded', has_reply: true, created_at: 1766000000 }],
          submissions: [{ id: 5, status: 'pending', content: '我的投稿', approved_question_id: 0,
                          target_question_id: 3, updated_at: 1766000000 }],
          ai_calls_today: 3
        }),
    markNotifications: (payload) => {
      markCalls.push(payload);
      if (payload.all || (payload.ids || []).includes(7)) unread = 0;
      return Promise.resolve({ updated: 1 });
    }
  };

  eval(webJs('me.js') + ';globalThis.__MePage = MePage;');
  const MePage = globalThis.__MePage;

  MePage.show();
  await tick(); await tick();

  const quota = elements.get('meQuota').text();
  check('额度卡片展示剩余次数', quota.includes('剩余 17'), quota);
  check('额度卡片展示重置时间', quota.includes('2026-12-20'), quota);
  check('未读角标显示 1', elements.get('meUnread').textContent === '1');

  const notices = elements.get('meNotifications').text();
  check('通知展示审核结果', notices.includes('投稿已通过审核'), notices);
  check('通知内容展示', notices.includes('题目 #9'), notices);

  const questions = elements.get('meQuestions').text();
  check('学习记录展示提问', questions.includes('第一问'), questions);
  check('复习链接保留题目、会话和提问节点', elements.get('meQuestions').children[1].href ===
        '#chat/3/11111111-1111-4111-8111-111111111111/1');
  check('投稿链接定位具体投稿', elements.get('meSubmissions').children[0].href === '#submissions/5');
  check('学习记录展示今日调用数', questions.includes('今日 AI 调用 3 次'), questions);
  check('投稿区展示本人投稿', elements.get('meSubmissions').text().includes('我的投稿'));

  await MePage.markAllRead();
  await tick(); await tick();
  check('全部已读调用 all:true', markCalls.some(c => c.all === true), JSON.stringify(markCalls));
  check('全部已读后角标隐藏', elements.get('meUnread').isHidden());
  check('全部已读后通知标记为已读', unread === 0);

  /* 历史不可用：只降级学习记录/投稿，额度与通知仍渲染 */
  activityFails = true;
  MePage.reload();
  await tick(); await tick();
  check('历史失败时额度仍可用', elements.get('meQuota').text().includes('剩余 17'));
  check('历史失败时通知仍可用', elements.get('meNotifications').text().includes('投稿已通过审核'));
  check('历史失败给出明确提示', elements.get('meQuestions').text().includes('暂时不可用'));
  check('不整体报错', elements.get('meError').isHidden());

  console.log(`结果：${pass} 通过 / ${fail} 失败`);
  process.exit(fail === 0 ? 0 : 1);
})();
