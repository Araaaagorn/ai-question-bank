#!/usr/bin/env python3
"""正式二进制验收。只用私有临时库、随机凭据和本机 HTTP，无需 Pi 或供应商。"""

import json
import os
import secrets
import socket
import sqlite3
import subprocess
import sys
import tempfile
import time
from concurrent.futures import ThreadPoolExecutor
from contextlib import closing, contextmanager
from pathlib import Path
from urllib.error import HTTPError, URLError
from urllib.request import ProxyHandler, Request, build_opener

SERVER = Path(__file__).resolve().parents[1]
BINARY = (Path(sys.argv[1]) if len(sys.argv) > 1 else SERVER / 'ai-question-bank-release').resolve()
CLIENT = build_opener(ProxyHandler({}))


def password():
    return secrets.token_hex(16) + 'Aa1'


def init(target, name, secret):
    result = subprocess.run([BINARY, '--init-admin'], cwd=target.parent,
                            env={'DATABASE_PATH': str(target)},
                            input=f'{name}\n{secret}\n'.encode(), capture_output=True, timeout=15)
    assert secret.encode() not in result.stdout + result.stderr
    return result.returncode


def cannot_start(root, env, **overrides):
    result = subprocess.run([BINARY], cwd=root, env={**env, **overrides},
                            stdin=subprocess.DEVNULL, capture_output=True, timeout=10)
    assert result.returncode == 1, '未拒绝异常的正式版配置或数据库'


def check_database(root, env, expect=0, **overrides):
    result = subprocess.run([BINARY, '--check-database'], cwd=root, env={**env, **overrides},
                            stdin=subprocess.DEVNULL, capture_output=True, timeout=10)
    assert result.returncode == expect, (result.returncode, result.stderr.decode())


def api(base, path, token=None, body=None, expect=200, method=None):
    headers = {'Content-Type': 'application/json'}
    if token:
        headers['Authorization'] = 'Bearer ' + token
    encoded = json.dumps(body, ensure_ascii=False).encode() if body is not None else None
    req = Request(base + '/api/v1' + path, data=encoded, headers=headers, method=method)
    try:
        response = CLIENT.open(req, timeout=5)
    except HTTPError as exc:
        response = exc
    with response:
        assert response.status == expect, (path, response.status, expect)
        return json.load(response)


@contextmanager
def serve(root, env, crash=False):
    with socket.socket() as sock:
        sock.bind(('127.0.0.1', 0))
        port = sock.getsockname()[1]
    base = f'http://127.0.0.1:{port}'
    tag = secrets.token_hex(8)
    proc = subprocess.Popen([BINARY], cwd=root, stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
                            env={**env, 'PORT': str(port), 'INSTANCE_ID': tag})
    try:
        deadline = time.monotonic() + 10
        while True:
            assert proc.poll() is None and time.monotonic() < deadline, '服务启动失败'
            try:
                health = api(base, '/health')
                assert health['instance'] == tag and health['status'] == 'ok'
                break
            except URLError:
                time.sleep(0.05)
        yield base
    finally:
        if proc.poll() is None:
            proc.kill() if crash else proc.terminate()
        try:
            proc.wait(timeout=10)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait()
            raise
    assert proc.returncode == (-9 if crash else 0), proc.returncode


def credentials(name, secret, role):
    return {'username': name, 'password': secret, 'confirm_password': secret, 'role': role}


def login(base, name, secret, role):
    result = api(base, '/auth/login', body={'username': name, 'password': secret})
    assert result['user']['role'] == role
    return result['token']


def check(root):
    env = {
        'LANG': 'C.UTF-8', 'WEB_ROOT': str(root / 'web'),
        'DATABASE_PATH': str(root / 'bank.db'), 'BIND_ADDRESS': '127.0.0.1',
        'AI_KEY_ENCRYPTION_KEY': secrets.token_hex(32), 'AI_SERVICE_TOKEN': secrets.token_hex(32),
        'DEMO_ADMIN_PW': password(), 'DEMO_TEACHER_PW': password(), 'DEMO_STUDENT_PW': password()
    }
    (root / 'web').mkdir()
    (root / 'web/index.html').write_text('OK', encoding='utf-8')
    (root / '.env').write_text('AI_ROUTING_MODE=platform\n', encoding='utf-8')
    db = root / 'bank.db'
    owner = '校务管理_🌱'
    first, changed, student_pw, teacher_pw = (password() for _ in range(4))
    first += r'\u0000'  # 六个普通字符，与 JSON 的 NUL 转义有别
    test_key = secrets.token_hex(24)
    cannot_start(root, env)
    cannot_start(root, env, DATABASE_PATH='bank.db')
    check_database(root, env, 1)
    assert not db.exists()
    for name, secret in (('', first), (' ' + owner, first), ('字' * 51, first),
                         (owner, first[:5]), (owner, 'x' * 512 + '0'), (owner, 'x' * 15),
                         (owner, '1' * 14), (first, first)):
        assert init(db, name, secret) == 2 and not db.exists()
    stale = root / 'orphan.db-wal'
    stale.write_bytes(b'preserve')
    assert init(root / 'orphan.db', owner, first) == 1 and stale.read_bytes() == b'preserve'
    foreign = root / 'foreign.db'
    with closing(sqlite3.connect(foreign)) as connection:
        connection.execute('CREATE TABLE unrelated(id)')
    original = foreign.read_bytes()
    assert init(foreign, owner, first) == 1
    cannot_start(root, env, DATABASE_PATH=str(foreign))
    assert original == foreign.read_bytes()

    with ThreadPoolExecutor(max_workers=2) as pool:
        codes = list(pool.map(lambda _: init(db, owner, first), range(2)))
    assert sorted(codes) == [0, 1] and db.stat().st_mode & 0o777 == 0o600
    assert not list(root.glob('bank.db.init.*'))
    with closing(sqlite3.connect(db)) as connection:
        assert connection.execute("SELECT key_name,value FROM users WHERE value_name='role'").fetchall() == [(owner, 'admin')]
        assert connection.execute("SELECT value FROM users WHERE value_name='password_hash'").fetchone()[0].startswith('$argon2id$')
        assert connection.execute('SELECT COUNT(*) FROM qdata').fetchone()[0] == 0
    initial = db.read_bytes()
    check_database(root, env)
    assert db.read_bytes() == initial  # 尚未首次启动，不能建业务表或变更日志模式。
    invalid = root / 'invalid.db'
    for sql in ("INSERT INTO aqb_install VALUES(2)", "DROP TABLE qdata",
                "DROP TABLE teacher_ai_credentials", "DROP TABLE ai_quota_debits",
                "DELETE FROM kv_tables WHERE namespace='users'",
                "UPDATE users SET value='disabled' WHERE value_name='status'",
                "DELETE FROM users WHERE value_name='id'",
                "UPDATE users SET value='$argon2id$' WHERE value_name='password_hash'"):
        invalid.write_bytes(initial)
        with closing(sqlite3.connect(invalid)) as connection, connection:
            connection.execute(sql)
        damaged = invalid.read_bytes()
        check_database(root, env, 1, DATABASE_PATH=str(invalid))
        cannot_start(root, env, DATABASE_PATH=str(invalid))
        assert invalid.read_bytes() == damaged
    print('PASS 只读预检与启动一致拒绝异常版本、核心表缺失和无有效管理员的数据库')
    cannot_start(root, env, WEB_ROOT=str(root))
    cannot_start(root, env, AI_SERVICE_TOKEN='')
    cannot_start(root, env, AI_KEY_ENCRYPTION_KEY='')
    print('PASS 仅首次安装可创建数据库，冲突、残留日志和错误路径均被拒绝')

    with serve(root, env) as url:
        admin = login(url, owner, first, 'admin')
        assert api(url, '/admin/users', admin)['total'] == 1
        assert api(url, '/questions', admin)['questions'] == []
        for role in ('teacher', 'admin'):
            api(url, '/auth/register', body=credentials('越权申请', student_pw, role), expect=400)
        # 学生选用旧演示账号名也不得提权。教师 ID 不依赖任何预设顺序。
        student = api(url, '/auth/register', body=credentials('admin', student_pw, 'student'), expect=201)
        assert student['user']['role'] == 'student'
        teacher = credentials('教研组长', teacher_pw, 'teacher')
        api(url, '/admin/users', student['token'], teacher, expect=403)
        created = api(url, '/admin/users', admin, teacher, expect=201)['user']
        assert created['role'] == 'teacher' and created['id'] != 2
        token = login(url, '教研组长', teacher_pw, 'teacher')
        metadata = api(url, '/teacher/ai-api', token, {'api_key': test_key}, method='PUT')['api']
        assert metadata['configured'] and metadata['masked_key'].endswith(test_key[-4:])
        check_database(root, env, PORT=url.rsplit(':', 1)[1])
        check_database(root, env, 1, AI_KEY_ENCRYPTION_KEY=secrets.token_hex(32))
        question = {'content': '持久化回归', 'type': 'short_answer', 'answer': '保存',
                    'analysis': '停机后重新读取', 'knowledge_points': ['存储'], 'options': []}
        saved = api(url, '/questions', token, question, expect=201)['question']
        assert saved['id'] == 1
        api(url, '/me/password', admin, {'old_password': first, 'new_password': changed,
            'confirm_password': changed}, method='PUT')
    print('PASS 空站点、自定义管理员、自助注册限制、开通教师、建题和改密')

    original = db.read_bytes()
    assert init(db, '新管理员', password()) == 1 and original == db.read_bytes()
    cannot_start(root, env, AI_KEY_ENCRYPTION_KEY=secrets.token_hex(32))
    elsewhere = root / 'different-cwd'
    elsewhere.mkdir()
    with serve(elsewhere, env, crash=True) as url:
        api(url, '/auth/login', body={'username': owner, 'password': first}, expect=401)
        admin = login(url, owner, changed, 'admin')
        assert api(url, '/admin/users', admin)['total'] == 3
        token = login(url, '教研组长', teacher_pw, 'teacher')
        assert api(url, '/teacher/ai-api', token)['api']['masked_key'].endswith(test_key[-4:])
        learner = login(url, 'admin', student_pw, 'student')
        assert api(url, '/questions', learner)['questions'][0]['content'] == question['content']
        api(url, '/questions', token, {**question, 'content': '异常退出后恢复'}, expect=201)

    with serve(root, env) as url:
        learner = login(url, 'admin', student_pw, 'student')
        labels = {q['content'] for q in api(url, '/questions', learner)['questions']}
        assert labels == {question['content'], '异常退出后恢复'}
    with closing(sqlite3.connect(db)) as connection:
        assert connection.execute('PRAGMA integrity_check').fetchone() == ('ok',)
        assert connection.execute('PRAGMA journal_mode').fetchone() == ('wal',)
    files = b''.join(p.read_bytes() for p in root.glob('bank.db*'))
    assert all(value.encode() not in files for value in (first, changed, teacher_pw, student_pw, test_key))
    print('PASS 正常停机、改工作目录、错误主密钥保护、强制退出与 WAL 数据恢复')


if __name__ == '__main__':
    if not __debug__:
        raise SystemExit('请勿用 Python 优化模式跳过验收断言')
    blob = BINARY.read_bytes()
    for marker in (b'demo-linear-equation', b'DEMO_ADMIN_PW', b'DEMO_TEACHER_PW', b'DEMO_STUDENT_PW',
                   b'admin123', b'teacher123', b'student123', b'ai-question-bank-demo-salt'):
        assert marker not in blob, '正式二进制含开发模式数据或旧口令兼容逻辑'
    with tempfile.TemporaryDirectory(prefix='aqb-release-') as directory:
        check(Path(directory).resolve())
