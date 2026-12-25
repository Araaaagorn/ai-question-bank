"""Real MHD + local HTTP/1.1 Pi: bounded asynchronous lifecycle and quotas."""
from concurrent.futures import ThreadPoolExecutor
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from urllib.error import HTTPError
from urllib.request import Request, ProxyHandler, build_opener
import json
import os
import secrets
import sys
import signal
import socket
import sqlite3
import subprocess
import tempfile
import threading
import time
import uuid

repo = Path(__file__).resolve().parents[3]
http = build_opener(ProxyHandler({}))


class Pi(ThreadingHTTPServer):
    daemon_threads = True

    def __init__(self):
        super().__init__(('127.0.0.1', 0), Handler)
        self.token = secrets.token_hex(24)
        self.condition = threading.Condition()
        self.release = threading.Event()
        self.calls = []
        self.jobs = {}
        self.polling = threading.Event()
        self.active = 0
        self.peak = 0
        self.accepted = 0

    def get_request(self):
        connection = super().get_request()
        with self.condition:
            self.accepted += 1
        return connection

    def wait_for(self, count):
        with self.condition:
            assert self.condition.wait_for(lambda: len(self.calls) >= count, 4)


class Handler(BaseHTTPRequestHandler):
    protocol_version = 'HTTP/1.1'

    def log_message(self, *args):
        pass

    def handle(self):
        try:
            super().handle()
        except (ConnectionResetError, BrokenPipeError):
            pass

    def do_GET(self):
        pi = self.server
        assert self.headers['Authorization'] == 'Bearer ' + pi.token
        job = self.path.rsplit('/', 1)[1]
        queued, owner = pi.jobs[job]
        assert self.headers['X-User-Id'] == str(owner)
        pi.polling.set()
        pi.release.wait(5)
        body = dict(queued, status='succeeded', reply='5', model='test',
                    usage={'input_tokens': owner + 30, 'output_tokens': 7})
        raw = json.dumps(body).encode()
        self.send_response(200)
        self.send_header('Content-Type', 'application/json')
        self.send_header('Content-Length', str(len(raw)))
        self.end_headers()
        self.wfile.write(raw)

    def do_POST(self):
        payload = json.loads(self.rfile.read(int(self.headers['Content-Length'])))
        assert self.headers['Authorization'] == 'Bearer ' + self.server.token
        assert str(payload['user_id']) == self.headers['X-User-Id']
        pi = self.server
        with pi.condition:
            pi.calls.append(payload)
            pi.active += 1
            pi.peak = max(pi.peak, pi.active)
            pi.condition.notify_all()
        try:
            message = payload['message']
            if message == 'hold':
                pi.release.wait(5)
            status = 202
            body = {
                'job_id': str(uuid.uuid4()), 'conversation_id': str(uuid.uuid4()),
                'question_id': payload['question']['id'], 'status': 'queued', 'mode': 'solve',
            }
            if message == 'reject':
                status, body = 409, {'error': 'invalid conversation', 'code': 'CONVERSATION_LIMIT'}
            if message == 'busy':
                status, body = 503, {'error': 'busy', 'code': 'AI_BUSY'}
            if message == 'auth':
                status, body = 401, {'error': 'private service credentials', 'code': 'UNAUTHORIZED'}
            if status == 202:
                pi.jobs[body['job_id']] = (body, payload['user_id'])
            raw = b'bad upstream JSON' if message == 'invalid' else json.dumps(body).encode()
            self.send_response(status)
            self.send_header('Content-Type', 'application/json')
            self.send_header('Content-Length', str(len(raw)))
            self.end_headers()
            self.wfile.write(raw)
        except (BrokenPipeError, ConnectionResetError):
            pass
        finally:
            with pi.condition:
                pi.active -= 1
                pi.condition.notify_all()


class Fixture:
    def __init__(self, concurrency=4, queue=8, budget=1500, threads=1):
        self.temp = tempfile.TemporaryDirectory(prefix='aqb-async-')
        self.path = Path(self.temp.name)
        self.pi = Pi()
        threading.Thread(target=self.pi.serve_forever, daemon=True).start()
        with socket.socket() as sock:
            sock.bind(('127.0.0.1', 0))
            port = sock.getsockname()[1]
        self.base = 'http://127.0.0.1:' + str(port)
        self.port = port
        self.db = self.path / 'c.db'
        self.fake_key = 'fake-key-' + secrets.token_hex(24)
        env = {
            **os.environ, 'AQB_SKIP_ENV_FILE': '1', 'PORT': str(port), 'BIND_ADDRESS': '127.0.0.1',
            'DATABASE_PATH': str(self.db), 'WEB_ROOT': str(repo / 'web'),
            'AI_ROUTING_MODE': 'teacher', 'AI_SERVICE_TOKEN': self.pi.token,
            'AI_SERVICE_URL': 'http://127.0.0.1:' + str(self.pi.server_port),
            'AI_KEY_ENCRYPTION_KEY': secrets.token_hex(32), 'AI_STUDENT_DAILY_LIMIT': '100',
            'AI_REQUEST_TIMEOUT_MS': str(budget), 'MHD_MODE': 'thread_pool',
            'MHD_THREADS': str(threads), 'DB_POOL_SIZE': str(threads),
            'SQLITE_BUSY_TIMEOUT_MS': '300', 'MHD_CONNECTION_LIMIT': '128',
            'AI_PROXY_CONCURRENCY': str(concurrency), 'AI_PROXY_QUEUE_LIMIT': str(queue),
            'AI_PROXY_WORKERS': '2', 'DEMO_TEACHER_PW': 'teacher123',
            'DEMO_STUDENT_PW': 'student123',
        }
        self.log = self.path / 'c.log'
        with self.log.open('w') as stream:
            self.process = subprocess.Popen([os.environ.get('AQB_TEST_SERVER', str(repo / 'server/ai-question-bank-server'))],
                cwd=self.path, env=env, stdout=stream, stderr=stream)
        for _ in range(100):
            try:
                self.request('/api/v1/health')
                break
            except OSError:
                assert self.process.poll() is None, self.log.read_text()
                time.sleep(.03)
        self.teacher = self.request('/api/v1/auth/login', 'POST',
            {'username': 'teacher', 'password': 'teacher123'})[1]['token']
        self.student = self.request('/api/v1/auth/login', 'POST',
            {'username': 'student', 'password': 'student123'})[1]['token']
        self.request('/api/v1/teacher/ai-api', 'PUT', {'api_key': self.fake_key}, self.teacher)
        self.question = self.create_question()

    def request(self, path, method='GET', body=None, token=None):
        headers = {'Content-Type': 'application/json'}
        if token:
            headers['Authorization'] = 'Bearer ' + token
        try:
            response = http.open(Request(self.base + path, method=method, headers=headers,
                data=json.dumps(body).encode() if body is not None else None), timeout=6)
        except HTTPError as error:
            response = error
        with response:
            raw = response.read().decode()
            assert self.fake_key not in raw
            return response.status, json.loads(raw)

    def create_question(self):
        status, data = self.request('/api/v1/questions', 'POST', {
            'content': '2+3', 'answer': '5', 'type': 'short_answer', 'options': [],
        }, self.teacher)
        assert status == 201, data
        return data['question']['id']

    def send(self, message):
        return self.request('/api/v1/chat', 'POST', {
            'question_id': self.question, 'message': message,
        }, self.student)

    def used(self):
        with sqlite3.connect(self.db) as db:
            return db.execute('SELECT coalesce(sum(used),0) FROM teacher_ai_usage').fetchone()[0]

    def wait_used(self, expected):
        for _ in range(200):
            if self.used() == expected:
                return
            time.sleep(.01)
        raise AssertionError((self.used(), expected))

    def stop(self):
        self.process.terminate()
        self.process.wait(timeout=4)
        assert self.process.returncode == 0, self.log.read_text()

    def close(self):
        if sys.exc_info()[0]:
            print(self.log.read_text(), flush=True)
        if self.process.poll() is None:
            self.stop()
        self.pi.release.set()
        self.pi.shutdown()
        self.pi.server_close()
        log = self.log.read_text()
        assert self.pi.token not in log and self.fake_key not in log
        assert 'private service credentials' not in log
        self.temp.cleanup()


def multiplex():
    fixture = Fixture()
    try:
        with ThreadPoolExecutor(max_workers=8) as pool:
            jobs = [pool.submit(fixture.send, 'hold') for _ in range(4)]
            fixture.pi.wait_for(4)
            status, health = fixture.request('/api/v1/health')
            assert status == 200
            assert health['ai']['in_flight'] == 4, health
            assert health['ai']['served'] >= 4, health
            assert health['ai']['handles'] >= 4, health
            latencies = []
            for _ in range(20):
                started = time.monotonic()
                assert fixture.request('/api/v1/health')[0] == 200
                assert fixture.request('/api/v1/questions', token=fixture.student)[0] == 200
                latencies.append(time.monotonic() - started)
            fixture.create_question()
            assert max(latencies) < .25, latencies
            assert fixture.pi.peak == 4
            fixture.pi.release.set()
            assert all(job.result()[0] == 202 for job in jobs)
        fixture.wait_used(4)
        for message, status in [('reject', 409), ('busy', 503)]:
            assert fixture.send(message)[0] == status
            fixture.wait_used(4)
        assert fixture.send('invalid')[0] == 502
        assert fixture.send('auth')[0] == 503
        fixture.wait_used(6)
        accepted = fixture.pi.accepted
        for _ in range(10):
            assert fixture.send('normal')[0] == 202
        assert fixture.pi.accepted <= accepted + 1
        print(f'PASS async multiplex: 1 MHD/1 DB, 4 upstream; '
              f'health+question max={max(latencies)*1000:.1f}ms, identity/refund/reuse')
    finally:
        fixture.close()


def bounded_shutdown():
    fixture = Fixture(concurrency=1, queue=1, budget=3000)
    try:
        with ThreadPoolExecutor(max_workers=2) as pool:
            active = pool.submit(fixture.send, 'hold')
            fixture.pi.wait_for(1)
            queued = pool.submit(fixture.send, 'hold')
            fixture.wait_used(2)
            assert fixture.send('normal')[0] == 503
            health = fixture.request('/api/v1/health')[1]
            assert health['ai']['busy_rejections'] >= 1, health
            fixture.wait_used(2)
            assert len(fixture.pi.calls) == 1
            started = time.monotonic()
            fixture.stop()
            assert time.monotonic() - started < 2.5
            for future in (active, queued):
                try:
                    assert future.result()[0] == 503
                except OSError:
                    pass  # HTTP shutdown may close a resumed response first.
        fixture.wait_used(1)  # Active result uncertain; queued item was never sent.
        assert len(fixture.pi.calls) == 1
        print('PASS saturation+shutdown: bounded queue, no duplicate dispatch, queued refund, active charge retained')
    finally:
        fixture.close()


def deadline_and_disconnect():
    fixture = Fixture(concurrency=1, queue=16, budget=250, threads=4)
    try:
        with ThreadPoolExecutor(max_workers=16) as pool:
            active = pool.submit(fixture.send, 'hold')
            fixture.pi.wait_for(1)
            queued = [pool.submit(fixture.send, 'hold') for _ in range(12)]
            fixture.wait_used(13)
            time.sleep(.03)
            fixture.process.send_signal(signal.SIGSTOP)
            try:
                time.sleep(.35)
            finally:
                fixture.process.send_signal(signal.SIGCONT)
            results = [active.result()] + [future.result() for future in queued]
            assert all(status == 504 for status, _ in results), results
        assert len(fixture.pi.calls) < 13
        assert len(fixture.pi.calls) <= fixture.used() < 13
        fixture.pi.release.set()
        assert fixture.send('normal')[0] == 202
        # A fully closed frontend socket remains bounded by the proxy deadline.
        with socket.create_connection(('127.0.0.1', fixture.port)) as connection:
            payload = json.dumps({'question_id': fixture.question, 'message': 'normal'}).encode()
            connection.sendall(('POST /api/v1/chat HTTP/1.1\r\nHost: localhost\r\n'
                'Content-Type: application/json\r\nAuthorization: Bearer ' + fixture.student +
                '\r\nContent-Length: ' + str(len(payload)) + '\r\n\r\n').encode() + payload)
        assert fixture.send('normal')[0] == 202
        fixture.stop()
        print('PASS end-to-end deadline+disconnect: unsent queue expires/refunds, active timeout bounded, capacity recovers')
    finally:
        fixture.close()


def completion_stress():
    fixture = Fixture(concurrency=8, queue=32, budget=2000, threads=4)
    try:
        with ThreadPoolExecutor(max_workers=16) as pool:
            for _ in range(4):
                assert all(result[0] == 202 for result in pool.map(fixture.send, ['normal'] * 16))
        fixture.wait_used(64)
        assert len(fixture.pi.calls) == 64
        fixture.stop()
        print('PASS completion stress: 64 concurrent submissions finalize exactly once without deadlock')
    finally:
        fixture.close()


def abandoned_receipts():
    fixture = Fixture(budget=3000)
    try:
        jobs = []
        for token in (fixture.student, fixture.teacher):
            code, result = fixture.request('/api/v1/chat', 'POST', {
                'question_id': fixture.question, 'message': 'leave',
            }, token)
            assert code == 202
            jobs.append(result['job_id'])
        # Skip the age threshold without polling the public chat API.
        with sqlite3.connect(fixture.db) as db:
            db.execute("UPDATE conversation_nodes SET created_at=created_at-10")
        assert fixture.pi.polling.wait(5)
        try:
            # The mock GET is blocked while our only DB connection serves health.
            assert fixture.request('/api/v1/health')[0] == 200
        finally:
            fixture.pi.release.set()
        with sqlite3.connect(fixture.db) as db:
            for _ in range(100):
                rows = db.execute("SELECT d.job_id,c.student_id,c.teacher_id,d.input_tokens,d.output_tokens "
                                  "FROM ai_quota_debits d JOIN teacher_ai_charges c ON c.id=d.charge_id "
                                  "JOIN conversation_nodes n ON n.job_id=d.job_id AND n.role='assistant' "
                                  "WHERE c.released=0 ORDER BY c.id").fetchall()
                if len(rows) == 2:
                    break
                time.sleep(.05)
        teacher = fixture.pi.jobs[jobs[1]][1]
        expected = []
        for job in jobs:
            owner = fixture.pi.jobs[job][1]
            expected.append((job, owner, teacher, 30 + owner, 7))
        assert rows == expected, (rows, expected)
        assert fixture.used() == 1 and len(fixture.pi.calls) == 2
        print('PASS reconciliation: abandoned student and teacher jobs settle original usage without recharging')
    finally:
        fixture.close()


if __name__ == '__main__':
    multiplex()
    completion_stress()
    bounded_shutdown()
    deadline_and_disconnect()
    abandoned_receipts()
