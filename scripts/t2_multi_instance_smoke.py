#!/usr/bin/env python3
"""T2-C 多实例冒烟验证：两个 C 实例 + 一个 Pi 服务，共享同一 SQLite 库。

验证的不变量（M3 验收口径）：
  1. 两个 C 实例都起来且 /health 报告的 INSTANCE_ID 不同；
  2. 会话跨实例共享：在 A 登录拿到的 token 在 B 上有效，反之亦然；
  3. 登出跨实例立即生效（B 上登出后 A 立刻 401）；
  4. 任务跨实例可见：经 A 提交的 chat job，可以在 B 上轮询到终态
     —— 依赖 T2-B 的 user_id 粘性路由：两个 C 实例把同一用户送到同一 Pi 实例；
  5. /health 暴露 T2-D 指标（db 池、活跃会话、AI 句柄池）。

用法（需先 make build，Node 侧已 npm ci）：
    python3 scripts/t2_multi_instance_smoke.py
端口可通过 --base-port 调整，默认 8101(Pi)/8102(C-A)/8103(C-B)。
不访问真实模型：AI_MOCK=1。
"""
import argparse
import json
import os
import shutil
import signal
import subprocess
import sys
import tempfile
import time
import urllib.error
import urllib.request

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
TOKEN = 'smoke-internal-token-0123456789abcdefghijklmn'


def http(url, method='GET', body=None, token=None, timeout=5):
    headers = {}
    if token:
        headers['Authorization'] = 'Bearer ' + token
    data = json.dumps(body).encode() if body is not None else None
    if data is not None:
        headers['Content-Type'] = 'application/json'
    request = urllib.request.Request(url, data=data, headers=headers, method=method)
    opener = urllib.request.build_opener(urllib.request.ProxyHandler({}))
    try:
        with opener.open(request, timeout=timeout) as response:
            return response.status, json.loads(response.read())
    except urllib.error.HTTPError as error:
        with error:
            raw = error.read()
            try:
                return error.status, json.loads(raw)
            except json.JSONDecodeError:
                return error.status, {'raw': raw.decode('utf-8', 'replace')}


def wait_health(base, proc, deadline=20, path='/api/v1/health'):
    until = time.monotonic() + deadline
    while time.monotonic() < until:
        if proc.poll() is not None:
            raise SystemExit('实例退出（code=%s）：%s' % (proc.returncode, base))
        try:
            status, body = http(base + path, timeout=2)
            if status == 200:
                return body
        except (urllib.error.URLError, ConnectionError, OSError):
            pass
        time.sleep(0.1)
    raise SystemExit('等待 %s 超时：%s' % (path, base))


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--base-port', type=int, default=8101)
    args = parser.parse_args()
    pi_port, a_port, b_port = args.base_port, args.base_port + 1, args.base_port + 2
    pi2_port = args.base_port + 3

    server_bin = os.path.join(ROOT, 'server', 'ai-question-bank-server')
    if not os.path.exists(server_bin):
        raise SystemExit('未找到 %s，请先在 server/ 执行 make build' % server_bin)
    dist_entry = os.path.join(ROOT, 'ai-service', 'dist', 'src', 'server.js')
    if not os.path.exists(dist_entry):
        raise SystemExit('未找到 %s，请先在 ai-service/ 执行 npm ci && npm run build' % dist_entry)

    workdir = tempfile.mkdtemp(prefix='t2-smoke-')
    db_path = os.path.join(workdir, 'shared.db')
    common = dict(os.environ)
    common.update({
        'AI_MOCK': '1', 'AI_MOCK_DELAY_MS': '40', 'AI_ROUTING_MODE': 'platform',
        'AI_SERVICE_TOKEN': TOKEN, 'AQB_SKIP_ENV_FILE': '1',
        'DEMO_ADMIN_PW': 'admin123', 'DEMO_TEACHER_PW': 'teacher123',
        'DEMO_STUDENT_PW': 'student123',
    })
    a_base = 'http://127.0.0.1:%d' % a_port
    b_base = 'http://127.0.0.1:%d' % b_port
    urls = 'http://127.0.0.1:%d,http://127.0.0.1:%d' % (pi_port, pi2_port)
    procs = []
    logs = []

    try:
        for port in (pi_port, pi2_port):
            pi_log = open(os.path.join(workdir, 'pi-%d.log' % port), 'wb')
            logs.append(pi_log)
            procs.append(subprocess.Popen(
                ['node', 'dist/src/server.js'],
                cwd=os.path.join(ROOT, 'ai-service'),
                env={**common, 'AI_SERVICE_PORT': str(port), 'AI_SERVICE_HOST': '127.0.0.1',
                     'INSTANCE_ID': 'pi-%d' % port},
                stdout=pi_log, stderr=subprocess.STDOUT))
        # Pi 先就绪，否则 C 的 chat 转发会拿到 503
        for index, port in enumerate((pi_port, pi2_port)):
            wait_health('http://127.0.0.1:%d' % port, procs[index], path='/health')

        health = {}
        for port in (a_port, b_port):
            log = open(os.path.join(workdir, 'c-%d.log' % port), 'wb')
            logs.append(log)
            proc = subprocess.Popen(
                [server_bin],
                cwd=os.path.join(ROOT, 'server'),
                env={**common, 'PORT': str(port), 'DATABASE_PATH': db_path,
                     'WEB_ROOT': os.path.join(ROOT, 'web'), 'AI_SERVICE_URLS': urls,
                     'AI_SERVICE_URL': urls, 'INSTANCE_ID': 'c-%d' % port},
                stdout=log, stderr=subprocess.STDOUT)
            procs.append(proc)
            health[port] = wait_health('http://127.0.0.1:%d' % port, proc)

        # 1. 实例标识与 T2-D 指标
        assert health[a_port]['instance'] == 'c-%d' % a_port, health[a_port]
        assert health[b_port]['instance'] == 'c-%d' % b_port, health[b_port]
        assert health[a_port]['instance'] != health[b_port]['instance']
        assert health[a_port]['ai']['instances'] == 2, health[a_port]['ai']
        sample = health[a_port]
        for field in ('uptime_s', 'sessions_active', 'mhd', 'db', 'ai'):
            assert field in sample, '缺少 health.%s：%s' % (field, sample)
        for field in ('pool_size', 'in_use', 'waits', 'acquire_failures', 'busy_events'):
            assert field in sample['db'], '缺少 health.db.%s' % field
        for field in ('instances', 'handles', 'in_flight', 'served', 'busy_rejections'):
            assert field in sample['ai'], '缺少 health.ai.%s' % field
        print('[1/5] 两实例健康检查通过：%s / %s，db.pool_size=%s，ai.instances=%s'
              % (sample['instance'], health[b_port]['instance'],
                 sample['db']['pool_size'], sample['ai']['instances']))

        # 2. 会话跨实例共享
        status, login = http(a_base + '/api/v1/auth/login', 'POST',
                             {'username': 'student', 'password': 'student123'})
        assert status == 200, login
        token = login['token']
        status, me = http(b_base + '/api/v1/auth/me', token=token)
        assert status == 200 and me['user']['role'] == 'student', (status, me)
        status, login2 = http(b_base + '/api/v1/auth/login', 'POST',
                              {'username': 'teacher', 'password': 'teacher123'})
        assert status == 200, login2
        status, me2 = http(a_base + '/api/v1/auth/me', token=login2['token'])
        assert status == 200 and me2['user']['role'] == 'teacher', (status, me2)
        print('[2/5] 会话跨实例共享：A 登录的 token 在 B 有效，B 登录的 token 在 A 有效')

        # 3. 任务跨实例可见（T2-B 粘性路由）
        subprocess.run([sys.executable, os.path.join(ROOT, 'scripts', 'ai_access.py'),
                        '--db', db_path, 'grant', '--username', 'student',
                        '--reason', 't2 multi-instance smoke'],
                       check=True, stdout=subprocess.DEVNULL, env={**common, 'DATABASE_PATH': db_path})
        status, listing = http(a_base + '/api/v1/questions', token=token)
        assert status == 200 and listing['questions'], (status, listing)
        qid = listing['questions'][0]['id']
        status, job = http(a_base + '/api/v1/chat', 'POST',
                           {'question_id': qid, 'message': '请解释这道题'}, token=token)
        assert status == 202 and job.get('job_id'), (status, job)
        deadline = time.monotonic() + 10
        final = None
        while time.monotonic() < deadline:
            status, polled = http(b_base + '/api/v1/chat/' + job['job_id'], token=token)
            assert status == 200, (status, polled)
            if polled['status'] not in ('queued', 'running'):
                final = polled
                break
            time.sleep(0.05)
        assert final is not None, 'B 实例轮询不到终态'
        assert final['status'] == 'succeeded', final
        # 两个 Pi 上报的 job 总数应为 1，且只落在一个实例上：证明两个 C 实例
        # 对同一 user_id 算出了同一个 Pi 下标（否则 B 的轮询会 404）。
        holders = []
        for port in (pi_port, pi2_port):
            _, pi_health = http('http://127.0.0.1:%d/health' % port)
            holders.append((pi_health['instance'], pi_health['jobs']['jobs']))
        assert sum(count for _, count in holders) == 1, holders
        print('[3/5] 任务跨实例可见：A 提交 job=%s，B 轮询到 status=%s；'
              'job 只落在 %s（两个 C 实例路由一致）'
              % (job['job_id'], final['status'],
                 [name for name, count in holders if count][0]))

        # 4. 登出跨实例立即生效
        status, _ = http(b_base + '/api/v1/auth/logout', 'POST', token=token)
        assert status == 200, status
        status, body = http(a_base + '/api/v1/auth/me', token=token)
        assert status == 401, (status, body)
        print('[4/5] 登出跨实例生效：B 上登出后 A 立刻 401')

        # 5. 指标会随请求增长
        _, after = http(a_base + '/api/v1/health')
        assert after['sessions_active'] >= 1, after['sessions_active']
        assert after['ai']['served'] >= 1, after['ai']
        print('[5/5] 指标更新：sessions_active=%s，ai.served=%s，db.waits=%s，db.busy_events=%s'
              % (after['sessions_active'], after['ai']['served'],
                 after['db']['waits'], after['db']['busy_events']))
        print('\n全部通过：多实例会话共享、任务粘性路由、跨实例登出与可观测性指标均符合预期。')
        return 0
    finally:
        for proc in reversed(procs):
            if proc.poll() is None:
                proc.send_signal(signal.SIGTERM)
        for proc in procs:
            try:
                proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                proc.kill()
        for log in logs:
            log.close()
        if os.environ.get('T2_SMOKE_KEEP'):
            print('保留现场：' + workdir)
        else:
            shutil.rmtree(workdir, ignore_errors=True)


if __name__ == '__main__':
    sys.exit(main())