/* 用真实页面事件测试刷新、并发和服务器未确认转赠，各标签页共享持久状态。 */
const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
const vm = require('node:vm');
const src = ['utils.js', 'usage.js'].map(f => fs.readFileSync(path.join(__dirname,'../js',f),'utf8')).join('\n');
const saved = new Map(), held = new Set(), posts = [], ledger = new Map();
const event = {preventDefault() {}};
const locks = {
  async request(key, options, work) {
    assert.equal(options.ifAvailable, true);
    if (held.has(key)) return work(null);
    held.add(key);
    try { return await work({name:key}); } finally { held.delete(key); }
  }
};
const localStorage = {
  getItem:key => saved.get(key) ?? null,
  setItem:(key, value) => saved.set(key, value)
};
let now = Date.parse('2026-12-24T15:59:58Z');
let reset = Date.parse('2026-12-24T16:00:00Z') / 1000;
let enabled = true, remaining = 12, next, identity = 0;
function response(data, status = 200) {
  return {ok:status < 400, status, json:async () => data};
}
function accept(body, id) {
  const key = id + '/' + body.idempotency_key;
  if (ledger.has(key)) return response({donation:ledger.get(key)});
  if (body.expires_at !== reset) return response({code:'DONATION_EXPIRED'}, 409);
  const donation = {...body, id:ledger.size + 1};
  ledger.set(key, donation);
  return response({donation}, 201);
}
function tab(id = 3, config = {}) {
  const nodes = new Map(), listeners = {};
  function el(key) {
    return {
      classList:{add(){}, remove(){}}, append(){}, replaceChildren(){ nodes.clear(); },
      value:key === 'donateTeacher' ? '42' : '2',
      set innerHTML(text) {
        this.html = text;
        if (key === 'donateAction') {
          for (const k of ['donateForm','donateAmount','donateTeacher','donateSubmit','donateRetry']) nodes.delete(k);
        }
        for (const [, name] of text.matchAll(/\bid="([^"]+)"/g)) nodes.set(name, el(name));
      }
    };
  }
  const get = key => key === 'navbar' ? el() : nodes.get(key);
  const auth = {id,token:'token-' + id};
  const ctx = vm.createContext({
    localStorage, navigator:{locks}, location:{hash:'#usage'}, confirm:()=>true,
    window:{addEventListener:(key, fn) => listeners[key] = fn, app:{endSession(){ auth.token = null; }}},
    Date:class extends Date { static now() { return now; } },
    crypto:{getRandomValues:bytes => bytes.fill(++identity)},
    document:{body:el(),createElement:()=>el(),querySelectorAll:()=>[],getElementById:get},
    API:{getUser:()=>({id:auth.id,role:'student'}),getToken:()=>auth.token},
    async fetch(url, {method,headers,body}) {
      if (url === '/api/v1/ai/quotas') return response({teacher_mode:true,donations_enabled:enabled});
      if (url === '/api/v1/me/quota') return response({
        reset_at:new Date(reset*1000).toISOString(),
        teachers:[{teacher_id:42,name:'教师',remaining,call_count:0,donated:0,limit:12}]
      });
      if (url === '/api/v1/donations' && method === 'GET') return response({donations:[]});
      assert.equal(method, 'POST');
      assert.equal(url, '/api/v1/donations');
      assert.equal(headers.Authorization, 'Bearer ' + auth.token);
      const fields = JSON.parse(body);
      const savedBody = JSON.parse(saved.get('aqb.donation.v1.' + auth.id));
      assert.deepEqual(savedBody, {student_id:auth.id,...fields}, '请求发出前必须持久化完整原载荷');
      posts.push(fields);
      const handler = next || accept;
      next = null;
      return handler(fields, auth.id);
    },
    ...config
  });
  const page = vm.runInContext(src + '\nUsagePage', ctx);
  return {get,auth,show:page.show,hide:page.hide,submit:()=>get('donateForm').onsubmit(event),
    retry:()=>get('donateRetry').onclick(),changed:key=>listeners.storage({key})};
}

(async()=>{
  const original = tab(), stale = tab();
  await original.show();
  await stale.show();
  next = (body, id) => { accept(body, id); throw new TypeError('response lost'); };
  await original.submit();
  const first = posts[0];
  assert.equal(ledger.size, 1);
  assert.equal(first.expires_at, reset);
  assert.equal(first.teacher_id, 42);
  assert.equal(first.amount, 2);
  assert.match(first.idempotency_key, /^[0-9a-f]{32}$/);
  assert(!original.get('donateForm') && original.get('donateRetry'));
  assert.doesNotMatch([...saved.values()].join(''), /token-|教师/);
  original.hide();

  // 新标签页、刷新、同一学生重新登录。转赠已扣完余额、功能关闭也可找回原流水。
  remaining = 0; enabled = false;
  const a = tab(), b = tab();
  a.auth.token = 'reauthenticated';
  await a.show();
  await b.show();
  assert.equal(posts.length, 1, '加载页面不会自动重放');
  assert(a.get('donateRetry') && b.get('donateRetry'));
  let release;
  next = (body, id) => new Promise(resolve => { release = () => resolve(accept(body, id)); });
  const inflight = a.retry();
  await a.retry();
  await b.retry();
  assert.equal(posts.length, 2, '本页和其他标签的并发点击都不应新建请求');
  assert.deepEqual(posts[1], first);
  release();
  await inflight;
  assert.equal(ledger.size, 1);
  assert.match(a.get('usageStatus').textContent, /流水号 #1/);
  assert(!a.get('donateRetry'));
  assert.doesNotMatch([...saved.values()].join(''), /amount|teacher_id/);
  remaining = 12; enabled = true;
  await stale.submit();
  await b.retry();
  assert.equal(posts.length, 2, '延迟的空表单或旧重试均不得发起新赠');

  await a.show();
  await a.submit();
  assert.notEqual(posts[2].idempotency_key, first.idempotency_key, '已确认后同一载荷可作为新转赠');
  assert.equal(ledger.size, 2);
  next = () => response({code:'DONATION_INSUFFICIENT_QUOTA'}, 400);
  await a.submit();
  assert(a.get('donateForm') && !a.get('donateRetry'), '明确拒绝后允许新转赠');
  assert.match(a.get('usageStatus').textContent, /不足/);

  next = () => response({code:'QUOTA_UNAVAILABLE'}, 503);
  await a.submit();
  const unknown = posts.at(-1);
  assert.notEqual(unknown.idempotency_key, posts.at(-2).idempotency_key);
  const other = tab(4);
  await other.show();
  assert(other.get('donateForm') && !other.get('donateRetry'), '其他学生看不到上一位学生的待确认转赠');
  a.auth.id = 4;
  await a.retry();
  assert.equal(posts.at(-1), unknown, '身份变化阻止重放');
  a.auth.id = 3;
  next = () => response({donation:{id:99, teacher_id:7, amount:2, expires_at:reset}});
  await a.retry();
  assert(a.get('donateRetry'), '内容不符的回执不可当作成功');
  assert.deepEqual(posts.at(-1), unknown);
  next = () => response({code:'UNAUTHORIZED'}, 401);
  await a.retry();
  assert.equal(a.auth.token, null);

  // 午夜前未落库，午夜后按旧键核对。即使页面加载后跨日也不能新建转赠。
  now += 3000; reset += 86400;
  const after = tab();
  await after.show();
  assert.match(after.get('donateAction').html, /核对已到期请求/);
  await after.retry();
  assert.deepEqual(posts.at(-1), unknown);
  assert.equal(ledger.size, 2);
  assert.match(after.get('usageStatus').textContent, /已到期/);
  const count = posts.length;
  await other.submit();
  assert.equal(posts.length, count, '午夜前打开的表单须先刷新');
  next = (body,id) => { accept(body,id); throw new Error('lost'); };
  await after.submit();
  const committed = posts.at(-1);
  now += 86400000; reset += 86400;
  await after.show();
  await after.retry();
  assert.deepEqual(posts.at(-1), committed);
  assert.match(after.get('usageStatus').textContent, /流水号 #3/);
  assert.equal(ledger.size, 3, '跨日重试只返回原流水');

  const blocked = tab(5,{localStorage:{getItem:()=>null, setItem(){throw new Error('blocked');}}});
  const before = posts.length;
  await blocked.show();
  await blocked.submit();
  assert.equal(posts.length, before, '无法保存到本机时禁止提交');
  const noLock = tab(5, {navigator:{}});
  await noLock.show();
  assert(!noLock.get('donateSubmit'));
  assert.match(noLock.get('donateAction').textContent, /HTTPS/);
  saved.set('aqb.donation.v1.4', '{bad data');
  await other.show();
  assert(!other.get('donateSubmit') && !other.get('donateRetry'));
  console.log('PASS 转赠响应丢失、刷新、同键重试、跨账号和多标签并发、跨日、浏览器受限');
})().catch(error => {console.error(error);process.exitCode=1;});
