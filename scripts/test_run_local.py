"""Start the actual launcher with a stale state-directory .env and an unusable route."""
import json
import os
from pathlib import Path
import secrets
import socket
import subprocess
import sys
import tempfile
import time
import urllib.request

ROOT = Path(__file__).resolve().parents[1]


def check(state):
    with socket.socket() as c, socket.socket() as pi, socket.socket() as unused:
        for sock in (c, pi, unused):
            sock.bind(('127.0.0.1', 0))
        port, pi_port, wrong = [sock.getsockname()[1] for sock in (c, pi, unused)]
        url = f'http://127.0.0.1:{port}/api/v1'
        stale = dict(INSTANCE_ID='stale-settings', AI_TRANSPORT='streams',
                     AI_SERVICE_URLS=f'http://127.0.0.1:{wrong}', AQB_SKIP_ENV_FILE='0')
        (state / '.env').write_text(''.join(f'{k}={v}\n' for k, v in stale.items()))
        http = urllib.request.build_opener(urllib.request.ProxyHandler({}))
        token = ''

        def api(path, body=None, method=None):
            req = urllib.request.Request(url + path, method=method,
                    data=json.dumps(body).encode() if body is not None else None,
                    headers={'Content-Type':'application/json'})
            if token:
                req.add_header('Authorization', 'Bearer ' + token)
            with http.open(req, timeout=4) as response:
                return json.load(response)

        c.close()
        pi.close()
        proc = subprocess.Popen([sys.executable, ROOT/'scripts/run_local.py', '--state', state,
                                 '--port', str(port), '--pi-port', str(pi_port)],
                                env={**os.environ, **stale}, cwd=ROOT)
        try:
            deadline = time.monotonic() + 25
            while time.monotonic() < deadline:
                if proc.poll() is not None:
                    raise RuntimeError('launcher exited early')
                try:
                    health = api('/health')
                    break
                except OSError:
                    time.sleep(.1)
            else:
                raise RuntimeError('launcher readiness timeout')
            assert health['instance'] == f'port-{port}', 'unexpected state .env or inherited environment'
            settings = json.loads((state/'local.json').read_text())
            token = api('/auth/login', {'username':'teacher', 'password':settings['teacher']})['token']
            api('/teacher/ai-api', {'api_key':secrets.token_hex(24), 'model':'deepseek-flash'}, 'PUT')
            question = api('/questions', dict(type='short_answer', content='1 + 1 = ?',
                           options=[], answer='2', analysis='1+1=2', knowledge_points=['math']))
            job = api('/chat', dict(question_id=question['question']['id'], message='Explain.'))
            for _ in range(100):
                status = api('/chat/' + job['job_id'])['status']
                if status not in ('queued', 'running'):
                    break
                time.sleep(.1)
            assert status == 'succeeded', 'expected the local HTTP Pi to complete this job'
            print('PASS stale .env isolated, local HTTP job completed')
        finally:
            if proc.poll() is None:
                proc.terminate()
            proc.wait(timeout=18)


if __name__ == '__main__':
    with tempfile.TemporaryDirectory(prefix='aqb-local-check-') as folder:
        check(Path(folder))
