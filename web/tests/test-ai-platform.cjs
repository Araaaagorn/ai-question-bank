const assert=require('node:assert/strict');
const fs=require('node:fs');
const path=require('node:path');
const vm=require('node:vm');
const html=fs.readFileSync(path.join(__dirname,'../index.html'),'utf8');
const elements=new Map();
function element(id='') {
  const classes=new Set();
  const el={id,textContent:'',disabled:false,children:[],events:{},
    classList:{add:x=>classes.add(x),remove:x=>classes.delete(x),toggle:(x,v)=>v?classes.add(x):classes.delete(x),contains:x=>classes.has(x)},
    append(...nodes){this.children.push(...nodes);},replaceChildren(...nodes){this.children=nodes;},setAttribute(){},addEventListener(type,fn){this.events[type]=fn;}};
  let value='';Object.defineProperty(el,'value',{get:()=>value,set:v=>{value=String(v);}});return el;
}
for(const [,id] of html.matchAll(/\bid="([^"]+)"/g)) {assert(!elements.has(id),'duplicate HTML id '+id);elements.set(id,element(id));}
const required=['page-ai-platform','aiConfigQuestion','aiConfigModel','aiMonitorSummary','aiModerationList','aiPlatformNavBtn','aiAdminNavBtn'];
required.forEach(id=>assert(elements.has(id)));
let user={role:'student'},lastNavigation='',calls=[],replies=[],intervals=0;
const context=vm.createContext({document:{getElementById:id=>elements.get(id),querySelectorAll:()=>[],createElement:()=>element()},
  API:{getUser:()=>user,getToken:()=> 'test-user-token'},navigate:value=>{lastNavigation=value;},
  setInterval:()=>++intervals,clearInterval(){},fetch:async(url,options)=>{
    calls.push({url,...options});const response=replies.shift();assert(response,'unexpected request '+url);
    return {ok:response.status===undefined||response.status===200,json:async()=>response.body};
  }});
vm.runInContext(fs.readFileSync(path.join(__dirname,'../js/ai-platform.js'),'utf8'),context);
const page=vm.runInContext('AiPlatformPage',context);
(async()=>{
  await page.show('#ai-admin'); assert.equal(lastNavigation,'#questions');assert.equal(calls.length,0);
  user={role:'teacher'}; replies.push({body:{temperature:0,max_tokens:512,model:'selected',version:2}},{body:{mode:'warn'}});
  await page.show('#ai-settings');assert.equal(elements.get('aiConfigTemperature').value,'0');assert.equal(elements.get('aiDuplicateMode').value,'warn');
  elements.get('aiConfigQuestion').value='42';elements.get('aiConfigProvider').value='deepseek';
  replies.push({body:{}});await page.saveSettings({preventDefault(){}});
  const saved=calls.at(-1);assert.equal(saved.url,'/api/v1/questions/42/ai-config');
  const payload=JSON.parse(saved.body);assert.equal(payload.temperature,0);assert.equal(payload.model,'selected');assert(!('api_key' in payload));
  assert.equal(saved.headers.Authorization,'Bearer test-user-token');
  user={role:'admin'};replies.push({body:{ai:{calls_24h:1,latency_avg_ms_24h:2,error_rate_24h:0,queued:0,running:0,dead_letters:0},instances:[],alerts:[],statistics_scope:'durable_jobs'}},
    {body:{reviews:[{id:1,submission_id:2,attempt:3,status:'pending'}]}},{body:{version:'test',storage:'environment_read_only'}});
  await page.show('#ai-admin');assert.equal(intervals,1);assert.equal(elements.get('aiModerationList').children.length,1);
  assert(elements.get('aiMonitorSummary').textContent.includes('1 次'));
  page.hide();assert(elements.get('page-ai-platform').classList.contains('hidden'));
  const chatContext=vm.createContext({window:{},AbortController,setTimeout,clearTimeout,fetch:async()=>{throw new Error('lost response');}});
  vm.runInContext(fs.readFileSync(path.join(__dirname,'../js/pi-chat-client.js'),'utf8'),chatContext);
  const id='11111111-1111-4111-8111-111111111111';
  await assert.rejects(chatContext.window.PiChatClient.sendPiChat({questionId:1,message:'test',token:'test-user-token',idempotencyKey:id}),error=>error.idempotencyKey===id);
  console.log('PASS AI platform: role guards, zero temperature, own question settings, no key, admin monitor/review, lifecycle');
})().catch(error=>{console.error(error);process.exitCode=1;});
