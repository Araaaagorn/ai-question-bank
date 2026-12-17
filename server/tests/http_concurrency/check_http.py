"""Isolated HTTP regression for MHD scheduling and exclusive curl reuse."""
from concurrent.futures import ThreadPoolExecutor
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from urllib.error import HTTPError
from urllib.request import Request, ProxyHandler, build_opener
import json
import os
import secrets
import sys
import socket
import subprocess
import tempfile
import threading
import time

repo = Path(__file__).resolve().parents[3]
client = build_opener(ProxyHandler({}))
job_id = '11111111-1111-4111-8111-111111111111'
service_token = secrets.token_hex(24)


class Pi(ThreadingHTTPServer):
    daemon_threads = True

    def __init__(self):
        super().__init__(('127.0.0.1', 0), Handler)
        self.accepted = 0
        self.lock = threading.Condition()
        self.slow = False
        self.active = 0
        self.peak = 0
        self.fault = None
        self.calls = []

    def get_request(self):
        connection = super().get_request()
        with self.lock:
            self.accepted += 1
        return connection


class Handler(BaseHTTPRequestHandler):
    protocol_version = 'HTTP/1.1'

    def log_message(self, *args):
        pass

    def handle(self):
        try:
            super().handle()
        except (ConnectionResetError, BrokenPipeError):
            pass

    def respond(self):
        body = self.rfile.read(int(self.headers.get('Content-Length', '0')))
        pi = self.server
        with pi.lock:
            pi.calls.append((self.command, self.headers.get('X-User-Id'), body))
            pi.active += 1
            pi.peak = max(pi.peak, pi.active)
            pi.lock.notify_all()
        try:
            assert self.headers['Authorization'] == 'Bearer ' + service_token
            if pi.fault == 'timeout':
                time.sleep(2.2)
            elif pi.slow:
                time.sleep(.6)
            result = {
                'job_id': job_id, 'conversation_id': job_id, 'question_id': 6,
                'status': 'succeeded', 'reply': self.headers['X-User-Id'],
                'model': 'mock', 'usage': {},
            }
            status = 202 if self.command == 'POST' else 200
            payload = json.dumps(result).encode()
            if pi.fault == 'close':
                self.close_connection = True
            if pi.fault == 'auth':
                status, payload = 401, b'private internal auth detail'
            elif pi.fault == 'json':
                payload = b'not json'
            elif pi.fault == 'large':
                payload = b'x' * 70000
            self.send_response(status)
            if self.close_connection:
                self.send_header('Connection', 'close')
            self.send_header('Content-Type', 'application/json')
            self.send_header('Content-Length', str(len(payload)))
            self.end_headers()
            self.wfile.write(payload)
        except (BrokenPipeError, ConnectionResetError):
            pass
        finally:
            with pi.lock:
                pi.active -= 1
                pi.lock.notify_all()

    do_GET = respond
    do_POST = respond
    do_DELETE = respond


def request(base, path, method='GET', body=None, token=None, expected=200):
    headers = {'Content-Type': 'application/json'}
    if token:
        headers['Authorization'] = 'Bearer ' + token
    req = Request(base + path, method=method, headers=headers,
                  data=json.dumps(body).encode() if body is not None else None)
    try:
        response = client.open(req, timeout=8)
    except HTTPError as error:
        response = error
    with response:
        data = json.loads(response.read())
        assert response.status == expected, (path, response.status, data)
        return data


def check(mode, threads):
    pi = Pi()
    threading.Thread(target=pi.serve_forever, daemon=True).start()
    with tempfile.TemporaryDirectory(prefix='aqb-t1-fg-') as temp:
        temp = Path(temp)
        with socket.socket() as sock:
            sock.bind(('127.0.0.1', 0))
            port = sock.getsockname()[1]
        base = 'http://127.0.0.1:' + str(port)
        env = {
            **os.environ, 'AQB_SKIP_ENV_FILE': '1', 'PORT': str(port),
            'DATABASE_PATH': str(temp / 'test.db'), 'WEB_ROOT': str(repo / 'web'),
            'AI_ROUTING_MODE': 'teacher', 'AI_SERVICE_TOKEN': service_token,
            'AI_SERVICE_URL': 'http://127.0.0.1:' + str(pi.server_port),
            'AI_KEY_ENCRYPTION_KEY': secrets.token_hex(32),
            'MHD_MODE': mode, 'MHD_THREADS': str(threads), 'DB_POOL_SIZE': str(threads),
            'MHD_CONNECTION_LIMIT': '64', 'AI_REQUEST_TIMEOUT_MS': '2000',
            'DEMO_TEACHER_PW': 'teacher123', 'DEMO_STUDENT_PW': 'student123',
        }
        log_path = temp / 'server.log'
        with log_path.open('w') as log:
            process = subprocess.Popen([str(repo / 'server/ai-question-bank-server')], cwd=temp,
                                       env=env, stdout=log, stderr=log)
        try:
            for _ in range(100):
                try:
                    request(base, '/api/v1/health')
                    break
                except OSError:
                    assert process.poll() is None, log_path.read_text()
                    time.sleep(.03)
            teacher = request(base, '/api/v1/auth/login', 'POST',
                              {'username': 'teacher', 'password': 'teacher123'})['token']
            student = request(base, '/api/v1/auth/login', 'POST',
                              {'username': 'student', 'password': 'student123'})['token']
            path = '/api/v1/chat/' + job_id
            for i in range(12):
                result = request(base, path, token=teacher if i % 2 else student)
                assert result['reply'] == ('2' if i % 2 else '3')
            if mode == 'thread_pool':
                assert pi.accepted <= threads, (pi.accepted, threads)
            # POST -> GET -> DELETE must reset method, body and user headers.
            request(base, '/api/v1/teacher/ai-api', 'PUT',
                    {'api_key': 'fake-t1-fg-key-123456'}, teacher)
            question = request(base, '/api/v1/questions', 'POST', {
                'content': '2+3', 'type': 'short_answer', 'options': [], 'answer': '5',
            }, teacher, expected=201)['question']['id']
            request(base, '/api/v1/chat', 'POST', {'question_id': question, 'message': 'solve'}, teacher, 202)
            request(base, path, token=student)
            request(base, path, 'DELETE', token=teacher)
            assert [entry[0] for entry in pi.calls[-3:]] == ['POST', 'GET', 'DELETE']
            assert pi.calls[-2][1:] == ('3', b'') and pi.calls[-1][1:] == ('2', b'')
            for fault, code in [('auth', 503), ('json', 502), ('large', 502)]:
                pi.fault = fault
                request(base, path, token=teacher, expected=code)
                pi.fault = None
                assert request(base, path, token=student)['reply'] == '3'
            accepted = pi.accepted
            pi.fault = 'close'
            request(base, path, token=teacher)
            pi.fault = None
            request(base, path, token=student)
            assert pi.accepted > accepted
            if mode == 'thread_pool' and threads == 4:
                pi.fault = 'timeout'
                request(base, path, token=teacher, expected=504)
                pi.fault = None
                request(base, path, token=student)
                with pi.lock:
                    assert pi.lock.wait_for(lambda: pi.active == 0, timeout=3)
            # A slow internal call must not monopolize the multi-worker daemon.
            pi.slow = True
            with ThreadPoolExecutor(max_workers=8) as pool:
                slow = pool.submit(request, base, path, token=teacher)
                with pi.lock:
                    assert pi.lock.wait_for(lambda: pi.active > 0, timeout=3)
                started = time.monotonic()
                request(base, '/api/v1/health')
                latency = time.monotonic() - started
                slow.result()
                assert latency < .3, latency
                results = list(pool.map(lambda i: request(base, path, token=teacher if i % 2 else student), range(8)))
                assert all(r['reply'] == ('2' if i % 2 else '3') for i, r in enumerate(results))
            if mode == 'thread_pool':
                assert pi.peak <= 32, pi.peak
            pi.slow = False
            # Interrupted response cannot leave DB or curl capacity leased.
            with socket.create_connection(('127.0.0.1', port)) as connection:
                connection.sendall(('GET ' + path + ' HTTP/1.1\r\nHost: localhost\r\nAuthorization: Bearer '
                                    + teacher + '\r\n\r\n').encode())
            assert request(base, path, token=student)['reply'] == '3'
            print(f'PASS {mode} threads={threads}: reuse, identity/method isolation, errors, abort; '
                  f'health under slow chat={latency * 1000:.1f}ms, peak upstream={pi.peak}')
        finally:
            if sys.exc_info()[0]:
                print(log_path.read_text(), flush=True)
            process.terminate()
            try:
                process.wait(timeout=5)
            except subprocess.TimeoutExpired:
                process.kill()
                process.wait()
            pi.shutdown()
            pi.server_close()
        log = log_path.read_text()
        assert 'private internal auth detail' not in log and service_token not in log
        assert process.returncode == 0, log


for mode, threads in [('thread_pool', 1), ('thread_pool', 4), ('thread_per_connection', 4)]:
    check(mode, threads)
