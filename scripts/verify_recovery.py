#!/usr/bin/env python3
"""Exercise trusted CLI, authenticated backup and isolated restore without production input."""
import json
import os
from pathlib import Path
import secrets
import shlex
import socket
import sqlite3
import subprocess
import tempfile
import time
import urllib.request
import urllib.error

ROOT = Path(__file__).resolve().parents[1]


def free_port():
    with socket.socket() as sock:
        sock.bind(('127.0.0.1', 0))
        return sock.getsockname()[1]


def main():
    os.umask(0o077)
    with tempfile.TemporaryDirectory(prefix='aqb-drill-') as td:
        run(Path(td))


def run(folder):
    port = free_port()
    base = f'http://127.0.0.1:{port}/api/v1'
    pwd = secrets.token_hex(14) + 'Aa8'
    env = dict(PATH=os.environ['PATH'], LANG='C.UTF-8', PORT=str(port),
               BIND_ADDRESS='127.0.0.1', WEB_ROOT=str(ROOT / 'web'),
               DEMO_TEACHER_PW=pwd, DEMO_ADMIN_PW=secrets.token_hex(20),
               DEMO_STUDENT_PW=secrets.token_hex(20), AI_ROUTING_MODE='teacher',
               AI_KEY_ENCRYPTION_KEY=secrets.token_hex(32), AI_MASTER_KEY_ID='legacy-1')
    db = folder / 'drill.db'
    session = ''

    def api(url, data=None, method=None):
        headers = {'Content-Type': 'application/json'}
        if session:
            headers['Authorization'] = 'Bearer ' + session
        body = None if data is None else json.dumps(data).encode()
        request = urllib.request.Request(base + url, data=body, method=method, headers=headers)
        with urllib.request.urlopen(request, timeout=5) as response:
            return json.load(response)

    def start(database):
        proc = subprocess.Popen([ROOT / 'server/ai-question-bank-server'], cwd=folder,
                                env=dict(env, DATABASE_PATH=str(database)), stderr=subprocess.DEVNULL)
        try:
            for _ in range(80):
                if proc.poll() is not None:
                    raise RuntimeError('test instance failed')
                try:
                    if api('/health')['status'] == 'ok':
                        return proc
                except OSError:
                    time.sleep(.1)
            raise RuntimeError('health timeout')
        except BaseException:
            stop(proc)
            raise

    def stop(proc):
        proc.terminate()
        proc.wait(timeout=10)

    def cli(*args):
        command = ['python3', *args]
        print('$', shlex.join(command).replace(str(folder), '$DRILL'), flush=True)
        result = subprocess.run(command, check=True, text=True, stdout=subprocess.PIPE, env=env, cwd=ROOT)
        print(result.stdout.strip(), flush=True)

    original = start(db)
    try:
        session = api('/auth/login', {'username':'teacher', 'password':pwd})['token']
        api('/teacher/ai-api', {'model':'deepseek-flash', 'api_key':secrets.token_hex(22)}, 'PUT')
        questions = api('/questions')['questions']
        print('GET /api/v1/health   OK   |   questions =', len(questions), flush=True)
        for command in ('grant', 'status', 'revoke'):
            extra = [] if command == 'status' else ['--reason', 'isolated-drill']
            cli('scripts/ai_access.py', '--db', str(db), command, '--username', 'student', *extra)
        cli('scripts/ai_backup.py', '--database', str(db), '--output', str(folder / 'backup'),
            '--credential-check', 'server/credential-check')
    finally:
        stop(original)
    cli('scripts/ai_restore.py', '--backup', str(folder / 'backup'), '--output', str(folder / 'restore'),
        '--credential-check', 'server/credential-check')
    restored = folder / 'restore/database.sqlite3'
    with sqlite3.connect(restored.as_uri() + '?mode=ro', uri=True) as con:
        if con.execute('PRAGMA integrity_check').fetchone() != ('ok',):
            raise RuntimeError('restore integrity failure')
    copy = start(restored)
    try:
        try:
            api('/auth/me')
        except urllib.error.HTTPError as error:
            if error.code != 401:
                raise
        else:
            raise RuntimeError('old session survived')
        session = ''
        session = api('/auth/login', {'username':'teacher', 'password':pwd})['token']
        if questions != api('/questions')['questions'] or not api('/teacher/ai-api')['api']['configured']:
            raise RuntimeError('restored content mismatch')
        print('PASS   integrity_check = ok   |   old token = 401   |   re-login = OK   |   data = OK')
    finally:
        stop(copy)


if __name__ == '__main__':
    main()
