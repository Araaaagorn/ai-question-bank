import test from 'node:test';
import assert from 'node:assert/strict';
import { createServer } from 'node:http';
import { once } from 'node:events';
import { loadConfig } from '../src/config.js';
import { parseSubmission, type Submission } from '../src/contracts.js';
import { startAgent } from '../src/agent.js';
import { runConfig } from '../src/runtime.js';
import { reserveBudget } from '../src/budget.js';

const config = () => loadConfig({ AI_SERVICE_TOKEN: 'test-only-platform-token-1234567890', AI_MOCK: '1', AI_ROUTING_MODE: 'teacher' });
const request = (): Submission => ({ user_id: 3, question: { id: 1, content: '2+3=?', options: [], knowledge_points: [], type: 'short_answer' }, message: '解释',
  execution: { teacher_id: 2, version: 1, api_key: 'test-only-teacher-key-12345', model: 'base' },
  parameters: { provider: 'deepseek', model: 'selected', base_url: 'https://api.deepseek.com', temperature: 0.7, max_tokens: 512,
    template_id: 'teaching', template_text: 'Test trusted template', template_version: 1, config_version: 'test-1', teacher_version: 2, question_version: 3 } });

test('trusted request parameters are strict, per-request and absent from visible credentials', async () => {
  const first = parseSubmission(request()); const second = request(); second.parameters!.temperature = 0.2;
  assert.equal(runConfig(config(), first).temperature, 0.7);
  assert.equal(runConfig(config(), second).temperature, 0.2);
  assert.equal(runConfig(config(), first).maxOutputTokens, 512);
  assert.equal(runConfig(config(), first).model, 'selected');
  for (const p of [{ ...first.parameters, base_url: 'http://example.com' }, { ...first.parameters, temperature: 3 },
    { ...first.parameters, max_tokens: 1 }, { ...first.parameters, template_text: '' }, { ...first.parameters, api_key: 'bad' }]) {
    assert.throws(() => parseSubmission({ ...first, parameters: p }));
  }
  const done = await startAgent(runConfig(config(), first), first, [], { mode: 'solve' }).completion;
  assert(!JSON.stringify(done).includes(first.execution!.api_key));
});

test('model HTTP request uses configured temperature, max output and trusted template', async () => {
  let received: any;
  const server = createServer(async (req,res) => {
    const chunks: Buffer[] = []; for await (const chunk of req) chunks.push(chunk);
    received = JSON.parse(Buffer.concat(chunks).toString());
    res.writeHead(200, { 'Content-Type': 'text/event-stream' });
    res.end('data: ' + JSON.stringify({id:'test',choices:[{index:0,delta:{role:'assistant',content:'5'},finish_reason:'stop'}],usage:{prompt_tokens:8,completion_tokens:1}}) + '\n\ndata: [DONE]\n\n');
  });
  server.listen(0,'127.0.0.1'); await once(server,'listening');
  const address = server.address(); assert(address && typeof address==='object');
  const r=request(); r.parameters!.base_url=`http://127.0.0.1:${address.port}/v1`;
  try {
    const result=await startAgent(runConfig({...config(),mock:false},r),r,[],{mode:'solve'}).completion;
    assert.equal(result.model,'selected'); assert.equal(received.model,'selected');
    assert.equal(received.temperature,0.7); assert.equal(received.max_tokens ?? received.max_completion_tokens,512);
    assert(JSON.stringify(received.messages).includes('Test trusted template'));
    assert(!JSON.stringify(received.messages).includes(r.execution!.api_key));
  } finally { server.closeAllConnections(); await new Promise<void>(resolve=>server.close(()=>resolve())); }
});

test('B2 budget is read before atomic reservation; concurrent callers cannot overspend', async () => {
  const previous={ url:process.env.AI_BUDGET_URL, token:process.env.AI_BUDGET_TOKEN };
  let budget=10; const held=new Map<string,string>(); const calls:string[]=[];
  const server=createServer(async(req,res)=>{
    const chunks:Buffer[]=[]; for await(const chunk of req) chunks.push(chunk);
    const body=JSON.parse(Buffer.concat(chunks).toString()); calls.push(req.url!);
    res.setHeader('Content-Type','application/json');
    if(req.url==='/available') { res.end(JSON.stringify({available:budget})); return; }
    if(req.url==='/reserve') {
      if(held.has(body.request_id)) { res.end(JSON.stringify({reservation_id:held.get(body.request_id)})); return; }
      if(budget<body.maximum_amount) { res.statusCode=409; res.end('{}'); return; }
      budget-=body.maximum_amount; const id='reservation-'+body.request_id; held.set(body.request_id,id);
      res.end(JSON.stringify({reservation_id:id})); return;
    }
    res.statusCode=404; res.end('{}');
  });
  server.listen(0,'127.0.0.1'); await once(server,'listening');
  const address=server.address(); assert(address && typeof address==='object');
  process.env.AI_BUDGET_URL=`http://127.0.0.1:${address.port}`; process.env.AI_BUDGET_TOKEN='test-budget-token';
  const make=()=>{const r=request(); r.parameters!.cost_models=[{provider:'deepseek',model:'cheap',maximum_amount:6},{provider:'deepseek',model:'expensive',maximum_amount:12}]; return r;};
  try {
    const results=await Promise.allSettled([reserveBudget(make(),'one'),reserveBudget(make(),'two')]);
    assert.equal(results.filter(r=>r.status==='fulfilled').length,1); assert.equal(budget,4);
    assert.equal(calls[0],'/available');
    delete process.env.AI_BUDGET_URL;
    await assert.rejects(reserveBudget(make(),'three'),(e:any)=>e.code==='AI_BUDGET_UNAVAILABLE');
  } finally {
    if(previous.url===undefined) delete process.env.AI_BUDGET_URL; else process.env.AI_BUDGET_URL=previous.url;
    if(previous.token===undefined) delete process.env.AI_BUDGET_TOKEN; else process.env.AI_BUDGET_TOKEN=previous.token;
    server.closeAllConnections(); await new Promise<void>(resolve=>server.close(()=>resolve()));
  }
});
