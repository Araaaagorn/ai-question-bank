#!/usr/bin/env python3
"""Isolated acceptance: configuration, moderation, Streams, backup and alert transitions."""
import concurrent.futures
import http.server
import json
import os
from pathlib import Path
import secrets
import shutil
import socket
import sqlite3
import subprocess
import sys
import tempfile
import threading
import time
import urllib.error
import urllib.request
import uuid

ROOT = Path(__file__).resolve().parents[3]
SERVER = Path(os.environ.get('AQB_TEST_SERVER', str(ROOT / 'server/ai-question-bank-server')))
sys.path.insert(0, str(ROOT / 'scripts'))
from ai_backup import backup, checksum
from ai_restore import restore


def port():
    with socket.socket() as s:
        s.bind(('127.0.0.1', 0))
        return s.getsockname()[1]


def request(base, path, method='GET', body=None, token=None, headers=None):
    data = None if body is None else json.dumps(body, ensure_ascii=False).encode()
    h = {'Content-Type': 'application/json', **(headers or {})}
    if token:
        h['Authorization'] = 'Bearer ' + token
    req = urllib.request.Request(base + path, data=data, headers=h, method=method)
    try:
        response = urllib.request.build_opener(urllib.request.ProxyHandler({})).open(req, timeout=8)
    except urllib.error.HTTPError as e:
        response = e
    with response:
        return response.status, json.load(response)


def wait(base, path='/api/v1/health'):
    for _ in range(150):
        try:
            if request(base, path)[0] == 200:
                return
        except (OSError, ValueError):
            pass
        time.sleep(0.05)
    raise AssertionError('service did not start: ' + base)


def main():
    node = shutil.which('node')
    if not node or int(subprocess.check_output([node, '-p', 'process.versions.node.split(".")[0]'])) < 22:
        node = str(Path.home() / '.local/share/ai-question-bank/node/bin/node')
    redis_binary = os.environ.get('AQB_REDIS_SERVER') or shutil.which('redis-server')
    if not redis_binary:
        fallback = Path.home() / '.local/share/ai-question-bank/redis/usr/bin/redis-server'
        if fallback.exists():
            redis_binary = str(fallback)
    if not redis_binary:
        raise RuntimeError('Redis is required; install redis-server or set AQB_REDIS_SERVER')
    processes, handles = [], []
    with tempfile.TemporaryDirectory(prefix='aqb-platform-') as directory:
        temp = Path(directory)
        key, service = secrets.token_hex(32), secrets.token_urlsafe(32)
        base_env = {**os.environ, 'AQB_SKIP_ENV_FILE': '1', 'AI_TRANSPORT': 'streams', 'AI_ROUTING_MODE': 'teacher',
                    'AI_KEY_ENCRYPTION_KEY': key, 'AI_MASTER_KEY_ID': 'test-master-1', 'AI_SERVICE_TOKEN': service,
                    'AI_MOCK': '1', 'AI_MOCK_DELAY_MS': '30', 'AI_LEASE_SECONDS': '5', 'AI_STUDENT_DAILY_LIMIT': '100', 'AI_JOB_LIMIT':'4',
                    'DEMO_ADMIN_PW': 'admin123', 'DEMO_TEACHER_PW': 'teacher123', 'DEMO_STUDENT_PW': 'student123',
                    'DATABASE_PATH': str(temp / 'main.db'), 'WEB_ROOT': str(ROOT / 'web'),
                    'PATH': str(Path(node).parent) + ':' + os.environ.get('PATH', ''),
                    'LD_LIBRARY_PATH': str(Path.home() / '.local/share/ai-question-bank/redis/usr/lib/x86_64-linux-gnu')}
        config = {'version': 'test-config-1', 'defaults': {'temperature': 0.3, 'max_tokens': 2048, 'template_id': 'teaching'},
                  'providers': [{'id': 'deepseek', 'base_url': 'https://api.deepseek.com', 'models': ['deepseek-flash', 'teacher-model', 'question-model'], 'enabled': True}],
                  'templates': [{'id': 'teaching', 'version': 1, 'text': '可信教学模板'}],
                  'safety': {'mode': 'rules', 'block_terms': ['test-content-block'], 'flag_terms': ['test-content-flag']}, 'routing': {}}
        config_path = temp / 'platform.json'
        config_path.write_text(json.dumps(config), encoding='utf-8')
        base_env['AI_PLATFORM_CONFIG_FILE'] = str(config_path)
        cp, cp2, rp, pp, pp2 = [port() for _ in range(5)]
        base, second = f'http://127.0.0.1:{cp}', f'http://127.0.0.1:{cp2}'
        base_env['AI_CONTROL_URLS'] = base + ',' + second
        base_env['AI_REDIS_URL'] = f'redis://127.0.0.1:{rp}'
        def spawn(args, env=None, name='process'):
            log = open(temp / (name + '.log'), 'wb'); handles.append(log)
            proc = subprocess.Popen([str(a) for a in args], cwd=ROOT / 'server', env=env or base_env, stdout=log, stderr=log)
            processes.append(proc)
            return proc
        def internal(path, value=None):
            return request(base, '/internal/v1/' + path, 'POST', value or {}, service)
        def login(who, url=base):
            status, data = request(url, '/api/v1/auth/login', 'POST', {'username': who, 'password': who + '123'})
            assert status == 200, data
            return data['token']
        try:
            budget_state = {'available': 100, 'reservations': {}, 'finalized': set(), 'moderation_down': False}
            class Adapters(http.server.BaseHTTPRequestHandler):
                def do_POST(self):
                    value = json.loads(self.rfile.read(int(self.headers['Content-Length'])))
                    status, data = 200, {}
                    if self.path == '/available': data = {'available': budget_state['available']}
                    elif self.path == '/reserve':
                        key_id = value['request_id']
                        if key_id not in budget_state['reservations']:
                            if budget_state['available'] < value['maximum_amount']: status = 409
                            else:
                                budget_state['available'] -= value['maximum_amount']
                                budget_state['reservations'][key_id] = value
                        data = {'reservation_id': key_id}
                    elif self.path == '/finalize':
                        budget_state['finalized'].add(value['request_id']); data = {'finalized': True}
                    elif self.path == '/moderate':
                        if budget_state['moderation_down']: status = 503
                        else: data = {'decision': 'block' if 'test-content-block' in value['text'] else 'flag' if 'test-content-flag' in value['text'] else 'pass'}
                    elif self.path == '/semantic': data = {'matches': [{'question_id': 999999, 'score': 1}]}
                    else: status = 404
                    self.send_response(status); self.send_header('Content-Type','application/json'); self.end_headers()
                    self.wfile.write(json.dumps(data).encode())
                def log_message(self, *_): pass
            adapters = http.server.ThreadingHTTPServer(('127.0.0.1', 0), Adapters)
            threading.Thread(target=adapters.serve_forever, daemon=True).start()
            adapter_url = f'http://127.0.0.1:{adapters.server_port}'
            base_env['AI_BUDGET_URL'] = adapter_url
            config['routing'] = {'question_types': {'short_answer': {'model':'deepseek-flash'}},
                                 'cost_models': [{'provider':'deepseek','model':'deepseek-flash','maximum_amount':3}]}
            config['duplicate_search'] = {'url': adapter_url + '/semantic'}
            config_path.write_text(json.dumps(config), encoding='utf-8')
            redis_proc = spawn([redis_binary, '--port', str(rp), '--bind', '127.0.0.1', '--dir', temp,
                                '--appendonly', 'yes', '--appendfsync', 'always', '--save', ''], name='redis')
            c = spawn([SERVER], {**base_env, 'PORT': str(cp), 'INSTANCE_ID': 'c-a'}, 'c-a')
            wait(base)
            c2 = spawn([SERVER], {**base_env, 'PORT': str(cp2), 'INSTANCE_ID': 'c-b'}, 'c-b')
            wait(second)
            teacher, student, admin = login('teacher'), login('student'), login('admin')
            assert request(second, '/api/v1/auth/me', token=teacher)[0] == 200
            teacher_id = request(base, '/api/v1/auth/me', token=teacher)[1]['user']['id']
            fake_key = 'test-only-' + secrets.token_hex(16)
            assert request(base, '/api/v1/teacher/ai-api', 'PUT', {'api_key': fake_key, 'model': 'deepseek-flash'}, teacher)[0] == 200
            question = {'content': '计算测试唯一题：2 + 3 等于多少？', 'type': 'short_answer', 'answer': '5', 'analysis': '相加', 'options': [], 'knowledge_points': ['加法']}
            status, created = request(base, '/api/v1/questions', 'POST', question, teacher)
            assert status == 201, created
            qid = created['question']['id']
            imported_text='## 来自批量导入的计算题：8 + 9 = ?\n答案：17\n解析：相加\n知识点：加法'
            preview={'format':'markdown','text':imported_text,'dry_run':True}
            status,parsed=request(base,'/api/v1/questions/import','POST',preview,teacher)
            assert status==200 and parsed['imported']==1,parsed
            status,imported=request(base,'/api/v1/questions/import','POST',{**preview,'dry_run':False},teacher)
            assert status==201 and imported['imported']==1,imported
            imported_id=imported['results'][0]['question_id']
            assert request(base,'/api/v1/questions/import','POST',preview,student)[0]==403
            other={'username':'other_teacher','password':'otherteacher123','confirm_password':'otherteacher123','role':'teacher','name':'Other'}
            assert request(base,'/api/v1/admin/users','POST',other,admin)[0]==201
            status, other_login=request(base,'/api/v1/auth/login','POST',{'username':'other_teacher','password':'otherteacher123'})
            assert status==200
            other_token=other_login['token']
            assert request(base,f'/api/v1/questions/{qid}/ai-config','PUT',{'enabled':False},other_token)[0]==403
            assert request(base, '/api/v1/teacher/ai-config', 'PUT', {'model': 'teacher-model', 'temperature': 0.6}, student)[0] == 403
            assert request(base, '/api/v1/teacher/ai-config', 'PUT', {'model': 'teacher-model', 'temperature': 0.6, 'max_tokens': 1024}, teacher)[0] == 200
            path = f'/api/v1/questions/{qid}/ai-config'
            assert request(base, path, 'PUT', {'model': 'question-model', 'max_tokens': 512}, teacher)[0] == 200
            def submit(message='解释步骤', **extra):
                return request(base, '/api/v1/chat', 'POST', {'question_id': qid, 'message': message, **extra}, student)
            def sql(query, args=()):
                with sqlite3.connect(base_env['DATABASE_PATH'], timeout=5) as db:
                    return db.execute(query, args).fetchall()
            status, job = submit()
            assert status == 202, job
            saved = json.loads(sql('SELECT request FROM ai_jobs WHERE id=?', (job['job_id'],))[0][0])
            assert saved['parameters']['model'] == 'question-model'
            assert saved['parameters']['temperature'] == 0.6 and saved['parameters']['max_tokens'] == 512
            assert fake_key not in json.dumps(saved)
            before = sql('SELECT count(*) FROM ai_jobs')[0][0]
            sql("UPDATE ai_settings SET value='[]' WHERE scope='question' AND owner_id=?",(qid,))
            assert submit()[1]['code']=='AI_CONFIG_UNAVAILABLE'
            assert sql('SELECT count(*) FROM ai_jobs')[0][0]==before
            assert request(base, path, 'PUT', {'enabled': False}, teacher)[0] == 200
            assert submit()[0] == 403
            assert request(base, path, 'PUT', {}, teacher)[0] == 200
            assert submit('test-content-block')[0] == 422
            assert submit('test-content-flag')[0] == 422
            assert sql('SELECT count(*) FROM ai_jobs')[0][0] == before
            assert request(base, path, 'PUT', {'model': 'unavailable-model'}, teacher)[0] == 200
            assert submit()[1]['code'] == 'AI_MODEL_UNAVAILABLE'
            assert request(base, path, 'PUT', {}, teacher)[0] == 200
            # No workers yet: reject duplicate client submits atomically, one debit.
            identity = str(uuid.uuid4())
            body = {'question_id': qid, 'message': '同一请求'}
            with concurrent.futures.ThreadPoolExecutor(max_workers=8) as pool:
                responses = list(pool.map(lambda _: request(base, '/api/v1/chat', 'POST', body, student, {'Idempotency-Key': identity}), range(8)))
            assert all(s == 202 for s, _ in responses), responses
            assert len({v['job_id'] for _, v in responses}) == 1
            assert request(base, '/api/v1/chat', 'POST', {**body, 'message': '不同内容'}, student, {'Idempotency-Key': identity})[0] == 409
            assert request(base, '/api/v1/chat/' + job['job_id'], token=teacher)[0] == 404
            cancel_job=submit('取消前不调用模型')[1]
            used=sum(r[0] for r in sql('SELECT used FROM teacher_ai_usage'))
            assert request(base,'/api/v1/chat/'+cancel_job['job_id'],'DELETE',token=student)[1]['status']=='cancelled'
            assert request(base,'/api/v1/chat/'+cancel_job['job_id'],'DELETE',token=student)[0]==200
            assert sum(r[0] for r in sql('SELECT used FROM teacher_ai_usage'))==used-1
            fill=[submit('填满队列'+str(i))[1] for i in range(2)]
            used=sum(r[0] for r in sql('SELECT used FROM teacher_ai_usage'))
            assert submit('超出容量')[1]['code']=='AI_BUSY'
            assert sum(r[0] for r in sql('SELECT used FROM teacher_ai_usage'))==used
            for item in fill: assert request(base,'/api/v1/chat/'+item['job_id'],'DELETE',token=student)[0]==200
            # Moderation rounds, safety approval never auto-publishes, rejection and resubmit.
            flagged = {**question, 'content': 'test-content-flag 内容', 'target_teacher_id': teacher_id}
            assert request(base,'/api/v1/teacher/submission-policy','PUT',{'allow_submission':True,'require_review':False},teacher)[0]==200
            status, sub = request(base, '/api/v1/submissions', 'POST', flagged, student)
            assert status == 201, sub
            sid = sub['submission']['id']
            assert request(base, f'/api/v1/submissions/{sid}/review', 'POST', {'action': 'approve', 'attempt': 1}, teacher)[0] == 409
            status, reviews = request(base, '/api/v1/admin/moderation-reviews', token=admin)
            assert status == 200, reviews
            rid = next(r['id'] for r in reviews['reviews'] if r['submission_id'] == sid)
            assert request(base, f'/api/v1/admin/moderation-reviews/{rid}/resolve', 'POST', {'action': 'reject', 'attempt': 1, 'comment': '测试复核'}, student)[0] == 403
            assert request(base, f'/api/v1/admin/moderation-reviews/{rid}/resolve', 'POST', {'action': 'reject', 'attempt': 1, 'comment': '测试复核'}, admin)[0] == 200
            assert request(base, f'/api/v1/submissions/{sid}', 'PUT', {**flagged, 'attempt': 1}, student)[0] == 200
            assert request(base, f'/api/v1/admin/moderation-reviews/{rid}/resolve', 'POST', {'action': 'approve', 'attempt': 1, 'comment': '旧轮'}, admin)[0] == 409
            new = request(base, '/api/v1/admin/moderation-reviews', token=admin)[1]['reviews'][0]
            assert new['attempt'] == 2
            assert request(base, f"/api/v1/admin/moderation-reviews/{new['id']}/resolve", 'POST', {'action': 'approve', 'attempt': 2, 'comment': '通过安全复核'}, admin)[0] == 200
            assert request(base, f'/api/v1/submissions/{sid}', token=student)[1]['submission']['status'] == 'pending'
            assert request(base,'/api/v1/teacher/submission-policy','PUT',{'allow_submission':True,'require_review':True},teacher)[0]==200
            # Duplicate warning token is bound to this complete draft and one round.
            policy = '/api/v1/teacher/duplicate-policy'
            assert request(base, policy, 'PUT', {'mode': 'forbid'}, teacher)[0] == 200
            assert request(base, '/api/v1/submissions', 'POST', {**question, 'target_teacher_id': teacher_id}, student)[1]['code'] == 'DUPLICATE_BLOCKED'
            assert request(base, policy, 'PUT', {'mode': 'warn'}, teacher)[0] == 200
            dup = {**question, 'target_teacher_id': teacher_id}
            status, warning = request(base, '/api/v1/submissions', 'POST', dup, student)
            assert status == 409, warning
            confirmation = warning['safety']['confirmation']
            assert request(base, '/api/v1/submissions', 'POST', {**dup, 'answer': '6', 'duplicate_confirmation': confirmation}, student)[1]['code'] == 'DUPLICATE_CONFIRMATION_INVALID'
            status, accepted = request(base, '/api/v1/submissions', 'POST', {**dup, 'duplicate_confirmation': confirmation}, student)
            assert status == 201, accepted
            assert request(base, '/api/v1/submissions', 'POST', {**dup, 'duplicate_confirmation': confirmation}, student)[0] == 409
            # Worker-independent protocol validates recovery and fencing before real Redis consumers.
            assert internal('queue/claim', {'job_id': job['job_id']})[0] == 200
            old_lease = sql('SELECT lease FROM ai_jobs WHERE id=?', (job['job_id'],))[0][0]
            sql("UPDATE ai_jobs SET lease_until=strftime('%s','now')-1 WHERE id=?", (job['job_id'],))
            # Reads never acquire the writer or run maintenance. Expired leases
            # cannot be revived by a heartbeat/start/complete before the sweep.
            for operation in ['heartbeat','start','complete']:
                assert internal('queue/'+operation,{'job_id':job['job_id'],'lease':old_lease,'status':'failed','code':'AI_UPSTREAM_ERROR'})[0]==409
            assert sql('SELECT status FROM ai_jobs WHERE id=?',(job['job_id'],))[0][0]=='running'
            with sqlite3.connect(base_env['DATABASE_PATH'],timeout=5) as held_writer:
                held_writer.execute('BEGIN IMMEDIATE')
                state=request(base,'/api/v1/chat/'+job['job_id'],token=student)
                assert state[0]==200 and state[1]['status']=='running',state
            assert internal('queue/outbox')[0] == 200
            assert sql('SELECT status FROM ai_jobs WHERE id=?', (job['job_id'],))[0][0] == 'queued'
            assert internal('queue/heartbeat', {'job_id': job['job_id'], 'lease': old_lease})[0] == 409
            claim = internal('queue/claim', {'job_id': job['job_id']})[1]
            assert internal('queue/start', {'job_id': job['job_id'], 'lease': claim['lease']})[0] == 200
            sql("UPDATE ai_jobs SET lease_until=strftime('%s','now')-1 WHERE id=?", (job['job_id'],))
            internal('queue/outbox')
            assert sql('SELECT error_code FROM ai_jobs WHERE id=?', (job['job_id'],))[0][0] == 'AI_RESULT_UNKNOWN'
            large=submit('保存完整工具历史')[1]
            held=internal('queue/claim',{'job_id':large['job_id']})[1]
            assert internal('queue/start',{'job_id':large['job_id'],'lease':held['lease']})[0]==200
            result={'job_id':large['job_id'],'lease':held['lease'],'status':'succeeded',
                    'result':{'reply':'x'*60000,'model':'teacher-model','usage':{'input_tokens':10,'output_tokens':10,'model_calls':1,'tool_calls':0}},
                    'history':[{'role':'user','content':'history'*11000}]}
            oversized={**result,'history':[{'role':'user','content':'x'*(1024*1024)}]}
            rejected=internal('queue/complete',oversized)
            assert rejected[0]==400 and rejected[1]['code']=='INVALID_RESULT',rejected
            assert sql('SELECT rounds FROM ai_conversations WHERE id=?',(large['conversation_id'],))[0][0]==0
            assert internal('queue/complete',result)[0]==200
            assert internal('queue/complete',result)[0]==200
            assert sql('SELECT rounds FROM ai_conversations WHERE id=?',(large['conversation_id'],))[0][0]==1
            assert request(base,'/internal/v1/queue/complete','POST',result,student)[0]==413
            saved_history=sql('SELECT history FROM ai_conversations WHERE id=?',(large['conversation_id'],))[0][0]
            multibyte_history=json.dumps([{'role':'user','content':'中'*350000}],ensure_ascii=False,separators=(',',':'))
            assert len(multibyte_history)<1024*1024<len(multibyte_history.encode())
            sql('UPDATE ai_conversations SET history=? WHERE id=?',(multibyte_history,large['conversation_id']))
            assert submit('超过字节预算',conversation_id=large['conversation_id'])[1]['code']=='CONVERSATION_LIMIT'
            sql('UPDATE ai_conversations SET history=? WHERE id=?',(saved_history,large['conversation_id']))
            for pi_port, name in [(pp, 'pi-a'), (pp2, 'pi-b')]:
                spawn([node, ROOT / 'ai-service/dist/src/server.js'], {**base_env, 'AI_SERVICE_PORT': str(pi_port), 'INSTANCE_ID': name}, name)
                wait(f'http://127.0.0.1:{pi_port}', '/health')
            dispatcher = spawn([sys.executable, ROOT / 'scripts/ai_dispatcher.py'], name='dispatcher')
            def completed(item):
                for _ in range(200):
                    state = request(second, '/api/v1/chat/' + item['job_id'], token=student)[1]
                    if state.get('status') not in ('queued', 'running'):
                        return state
                    time.sleep(0.05)
                raise AssertionError('queue completion timeout')
            status,large_follow=submit('继续大于64KB的完整历史',conversation_id=large['conversation_id'])
            assert status==202,large_follow
            assert '第 2 轮' in completed(large_follow)['reply']
            continued_history=json.loads(sql('SELECT history FROM ai_conversations WHERE id=?',(large['conversation_id'],))[0][0])
            assert continued_history[0]['content']=='history'*11000
            status, first = submit()
            assert status == 202, first
            done = completed(first)
            assert done['status'] == 'succeeded', done
            assert fake_key not in json.dumps(done)
            # Any Pi worker can reconstruct full context from the shared database.
            status, follow = submit('再解释一次', conversation_id=done['conversation_id'])
            assert status == 202, follow
            assert '第 2 轮' in completed(follow)['reply']
            # C restart does not lose jobs, sessions or history.
            c.terminate(); c.wait(timeout=10)
            c = spawn([SERVER], {**base_env, 'PORT': str(cp), 'INSTANCE_ID': 'c-a'}, 'c-a-restart')
            wait(base)
            assert request(base, '/api/v1/chat/' + follow['job_id'], token=student)[1]['status'] == 'succeeded'
            redis_proc.terminate(); redis_proc.wait(timeout=10)
            status, queued = submit('Redis重启后完成')
            assert status == 202, queued
            redis_proc = spawn([redis_binary, '--port', str(rp), '--bind', '127.0.0.1', '--dir', temp, '--appendonly', 'yes', '--appendfsync', 'always', '--save', ''], name='redis-restart')
            assert completed(queued)['status'] == 'succeeded'
            imported_access=request(base,f'/api/v1/ai/access?question_id={imported_id}',token=student)
            assert imported_access[0]==200 and imported_access[1]['teacher_id']==teacher_id,imported_access
            status,imported_job=request(base,'/api/v1/chat','POST',{'question_id':imported_id,'message':'解释导入题目'},student)
            assert status==202 and completed(imported_job)['status']=='succeeded'
            # Cost selection uses B2 before model execution, then durable finalization.
            assert request(base, '/api/v1/teacher/ai-config', 'PUT', {}, teacher)[0] == 200
            status, cost_job = submit('按预算选模')
            assert status == 202, cost_job
            assert completed(cost_job)['status'] == 'succeeded'
            for _ in range(80):
                if cost_job['job_id'] in budget_state['finalized']: break
                time.sleep(0.05)
            assert budget_state['reservations'][cost_job['job_id']]['model'] == 'deepseek-flash'
            assert cost_job['job_id'] in budget_state['finalized']
            budget_state['available'] = 0
            used_before = sum(r[0] for r in sql('SELECT used FROM teacher_ai_usage'))
            status, denied = submit('预算不足')
            assert status == 202, denied
            denied_done = completed(denied)
            assert denied_done['code'] == 'AI_BUDGET_EXCEEDED', denied_done
            assert sql('SELECT provider_started FROM ai_jobs WHERE id=?',(denied['job_id'],))[0][0] == 0
            assert sum(r[0] for r in sql('SELECT used FROM teacher_ai_usage')) == used_before
            assert request(base, '/api/v1/teacher/ai-config', 'PUT', {'model':'teacher-model'}, teacher)[0] == 200
            # Main's net usage reporting agrees with transactional Streams debit/refund.
            net=sum(row[0] for row in sql('SELECT used FROM teacher_ai_usage WHERE teacher_id=?',(teacher_id,)))
            status,mine=request(base,'/api/v1/teacher/ai-usage',token=teacher)
            assert status==200 and mine['total_calls']==net,mine
            status,stats=request(second,'/api/v1/admin/usage-stats',token=admin)
            assert status==200 and stats['total_calls']==net,stats
            assert request(base,'/api/v1/teacher/ai-usage',token=other_token)[1]['total_calls']==0
            assert request(base,'/api/v1/teacher/ai-usage',token=student)[0]==403
            assert request(base,'/api/v1/admin/usage-stats',token=teacher)[0]==403
            # Exercise the actual route combination reported by review, with
            # independent pool connections while teacher configuration rotates.
            def rotate_key(_):
                status,data=request(base,'/api/v1/teacher/ai-api','PUT',{'api_key':fake_key,'model':'deepseek-flash'},teacher)
                assert status==200,data
            def submit_cancel(index):
                status,item=submit('并发锁序回归'+str(index))
                assert status==202,item
                cancelled=request(base,'/api/v1/chat/'+item['job_id'],'DELETE',token=student)
                assert cancelled[0]==200,cancelled
            with concurrent.futures.ThreadPoolExecutor(max_workers=3) as pool:
                futures=[]
                for index in range(8):
                    futures.extend([pool.submit(rotate_key,index),pool.submit(submit_cancel,index)])
                for future in futures: future.result(timeout=10)
            # Persistent alert transitions: repeated outage/backlog only emits once, then one recovery.
            for path in ['/api/v1/admin/health-stats', '/api/v1/admin/platform-config', '/api/v1/admin/moderation-reviews']:
                assert request(base, path, token=student)[0] == 403
            sample = {'instance': 'test-c', 'service': 'c', 'alive': True, 'queued': 0, 'running': 0, 'uptime_s': 10, 'boot_id': 'one'}
            assert internal('ops/samples', sample)[0] == 200
            for _ in range(3):
                assert internal('ops/samples', {**sample, 'alive': False})[0] == 200
            assert internal('ops/samples', {**sample, 'uptime_s': 0, 'boot_id': 'two'})[0] == 200
            for _ in range(3):
                assert internal('ops/samples', {**sample, 'queued': 100})[0] == 200
            assert internal('ops/samples', sample)[0] == 200
            notes = internal('ops/notifications')[1]['notifications']
            own = [v for v in notes if v['fingerprint'].startswith('test-c:')]
            assert len(own) == 4, own
            assert internal('ops/samples', {**sample, 'queued': -1})[0] == 400
            assert request(base, '/api/v1/admin/health-stats', token=admin)[1]['ai']['calls_24h'] >= 4
            received = []
            class Receiver(http.server.BaseHTTPRequestHandler):
                def do_POST(self):
                    data = json.loads(self.rfile.read(int(self.headers['Content-Length'])))
                    if data['event_id'] not in [v['event_id'] for v in received]:
                        received.append(data)
                    self.send_response(200); self.end_headers(); self.wfile.write(b'{}')
                def log_message(self, *_): pass
            receiver = http.server.ThreadingHTTPServer(('127.0.0.1', 0), Receiver)
            threading.Thread(target=receiver.serve_forever, daemon=True).start()
            for note in own:
                request(f'http://127.0.0.1:{receiver.server_port}', '/', 'POST', {k: v for k, v in note.items() if k != 'lease'})
                assert internal('ops/notified', {'event_id': note['event_id'], 'lease': note['lease']})[0] == 200
            assert len(received) == 4
            from ai_monitor import control_plane_alert
            old_monitor={name:os.environ.get(name) for name in ['AI_ALERT_WEBHOOK_URL','AI_MONITOR_STATE_DB']}
            os.environ['AI_ALERT_WEBHOOK_URL']=f'http://127.0.0.1:{receiver.server_port}/'
            os.environ['AI_MONITOR_STATE_DB']=str(temp/'monitor-state.sqlite3')
            try:
                for state in [False,True,True,False,False]: control_plane_alert(state)
                fallback=[v for v in received if v['fingerprint']=='control:unavailable']
                assert [v['state'] for v in fallback]==['firing','resolved']
            finally:
                for name,value in old_monitor.items():
                    if value is None: os.environ.pop(name,None)
                    else: os.environ[name]=value
            assert not [v for v in internal('ops/notifications')[1]['notifications'] if v['fingerprint'].startswith('test-c:')]
            receiver.shutdown(); receiver.server_close()
            # Online WAL snapshot with a concurrent writer, then isolated empty-directory recovery.
            stop = threading.Event()
            def writer():
                with sqlite3.connect(base_env['DATABASE_PATH'], timeout=5) as db:
                    db.execute('CREATE TABLE IF NOT EXISTS backup_load(n INTEGER)')
                    db.commit()
                    while not stop.is_set():
                        db.execute('INSERT INTO backup_load VALUES(1)'); db.commit(); time.sleep(0.002)
            thread = threading.Thread(target=writer); thread.start()
            previous = {k: os.environ.get(k) for k in ['AI_KEY_ENCRYPTION_KEY', 'AI_MASTER_KEY_ID']}
            os.environ['AI_KEY_ENCRYPTION_KEY'], os.environ['AI_MASTER_KEY_ID'] = key, 'test-master-1'
            checker = ROOT / 'server/credential-check'
            try:
                manifest = backup(base_env['DATABASE_PATH'], temp / 'backup', 'test-master-1', config_path, checker)
                original = checksum(temp / 'backup/database.sqlite3')
                try:
                    restore(temp / 'backup', temp / 'wrong', 'wrong-version', checker)
                    raise AssertionError('wrong master version accepted')
                except ValueError: pass
                assert not (temp / 'wrong').exists()
                os.environ['AI_KEY_ENCRYPTION_KEY'] = secrets.token_hex(32)
                try:
                    restore(temp / 'backup', temp / 'wrong-key', 'test-master-1', checker)
                    raise AssertionError('wrong key accepted')
                except ValueError: pass
                os.environ['AI_KEY_ENCRYPTION_KEY'] = key
                report = restore(temp / 'backup', temp / 'restored', 'test-master-1', checker)
                assert report['verified_credentials'] == 1
                assert checksum(temp / 'backup/database.sqlite3') == original
            finally:
                stop.set(); thread.join(timeout=5)
                for k, v in previous.items():
                    if v is None: os.environ.pop(k, None)
                    else: os.environ[k] = v
            restored_port = port(); restored_base = f'http://127.0.0.1:{restored_port}'
            restored_env = {**base_env, 'PORT': str(restored_port), 'DATABASE_PATH': str(temp / 'restored/database.sqlite3'),
                            'AI_PLATFORM_CONFIG_FILE': str(temp / 'restored/platform.json'), 'AI_TRANSPORT': 'http',
                            'AI_SERVICE_URL': f'http://127.0.0.1:{pp}'}
            spawn([SERVER], restored_env, 'restored-c')
            wait(restored_base)
            restored_teacher = login('teacher', restored_base)
            assert request(restored_base,'/api/v1/auth/me',token=teacher)[0]==401
            assert request(restored_base, f'/api/v1/questions/{qid}', token=restored_teacher)[0] == 200
            status, restored_job = request(restored_base, '/api/v1/chat', 'POST', {'question_id': qid, 'message': '恢复后的模拟调用'}, restored_teacher)
            assert status == 202, restored_job
            for _ in range(100):
                restored_done=request(restored_base,'/api/v1/chat/'+restored_job['job_id'],token=restored_teacher)[1]
                if restored_done.get('status') not in ('queued','running'): break
                time.sleep(0.05)
            assert restored_done['status']=='succeeded', restored_done
            # Independently unavailable moderation must reject before creating or charging a job.
            remote_config={**config,'version':'test-remote-1','safety':{'mode':'remote','url':adapter_url+'/moderate'}}
            remote_path=temp/'remote-platform.json'; remote_path.write_text(json.dumps(remote_config),encoding='utf-8')
            remote_port=port(); remote_base=f'http://127.0.0.1:{remote_port}'
            spawn([SERVER],{**restored_env,'PORT':str(remote_port),'AI_PLATFORM_CONFIG_FILE':str(remote_path)},'remote-moderation-c')
            wait(remote_base)
            remote_teacher=login('teacher',remote_base)
            budget_state['moderation_down']=True
            with sqlite3.connect(restored_env['DATABASE_PATH']) as db:
                previous_jobs=db.execute('SELECT count(*) FROM ai_jobs').fetchone()[0]
            assert request(remote_base,'/api/v1/chat','POST',{'question_id':qid,'message':'正常输入'},remote_teacher)[0]==503
            with sqlite3.connect(restored_env['DATABASE_PATH']) as db:
                assert db.execute('SELECT count(*) FROM ai_jobs').fetchone()[0]==previous_jobs
            budget_state['moderation_down']=False
            assert request(remote_base,'/api/v1/chat','POST',{'question_id':qid,'message':'test-content-block'},remote_teacher)[0]==422
            adapters.shutdown(); adapters.server_close()
            print('PASS: M2 config, M5 rounds, M4 duplicates, T3-B persistence/fencing/restarts, O2 alerts, O1 WAL restore')
        except BaseException:
            for log in temp.glob('*.log'):
                # Tests use only generated temporary secrets. Redact before displaying diagnostics.
                content = log.read_text(errors='replace')[-3000:]
                for secret in [key, service, locals().get('fake_key', '')]:
                    if secret: content = content.replace(secret, '<redacted>')
                print(log.name, content, file=sys.stderr)
            raise
        finally:
            for proc in reversed(processes):
                if proc.poll() is None:
                    proc.terminate()
            for proc in processes:
                try: proc.wait(timeout=8)
                except subprocess.TimeoutExpired: proc.kill(); proc.wait()
            for handle in handles: handle.close()


if __name__ == '__main__':
    main()
