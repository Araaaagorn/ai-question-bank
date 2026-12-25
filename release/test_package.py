#!/usr/bin/env python3
"""Black-box Linux release check. Run against a trusted, unpacked package."""
import argparse
import sqlite3
import contextlib
import errno
import json
import os
from pathlib import Path
import pty
import secrets
import select
import signal
import socket
import subprocess
import tempfile
import time
from contextlib import ExitStack, contextmanager
from urllib.error import HTTPError
from urllib.request import ProxyHandler, Request, build_opener


HTTP = build_opener(ProxyHandler({}))
ENV = {'LANG': 'C.UTF-8', 'PATH': os.environ['PATH']}


def command(*args, success=True):
    proc = subprocess.run(args, env=ENV, stdin=subprocess.DEVNULL, capture_output=True, timeout=90)
    if (proc.returncode == 0) != success:
        raise AssertionError(f'{Path(args[0]).name} {args[1]} unexpected exit {proc.returncode}')
    return proc.stdout


def arguments(root):
    args = ['--prefix', str(root)]
    with ExitStack() as stack:
        for option in ('--port', '--ai-port', '--search-port'):
            sock = stack.enter_context(socket.socket())
            sock.bind(('127.0.0.1', 0))
            args.extend([option, str(sock.getsockname()[1])])
    return args


def interactive_install(installer, options, username, secret):
    """Use a real controlling terminal. Never print the transcript, even on failure."""
    pid, fd = pty.fork()
    if not pid:
        try:
            os.execve(installer, [str(installer), *options], ENV)
        finally:
            os._exit(127)
    transcript = bytearray()
    deadline = time.monotonic() + 45

    def read_until(prompt=None):
        start = len(transcript)
        while prompt is None or prompt.encode() not in transcript[start:]:
            remaining = deadline - time.monotonic()
            if remaining <= 0 or not select.select([fd], [], [], remaining)[0]:
                raise TimeoutError('installer prompt timeout')
            try:
                chunk = os.read(fd, 4096)
            except OSError as exc:
                if exc.errno != errno.EIO:
                    raise
                chunk = b''
            if not chunk:
                assert prompt is None, 'installer ended before prompt'
                break
            transcript.extend(chunk)
            assert secret.encode() not in transcript, 'password appeared on the terminal'

    try:
        for prompt, reply in [('账号：', username), ('数字）：', secret), ('输入密码：', secret)]:
            read_until(prompt)
            os.write(fd, (reply + '\n').encode())
        read_until()
    except BaseException:
        try:
            os.kill(pid, signal.SIGKILL)
        except ProcessLookupError:
            pass
        raise
    finally:
        os.close(fd)
        status = os.waitpid(pid, 0)[1]
    assert status == 0, 'interactive installation failed'


def api(base, path, token=None, body=None, expected=200, method=None):
    req = Request(base + '/api/v1' + path, method=method,
                  data=json.dumps(body).encode() if body is not None else None,
                  headers={'Content-Type': 'application/json'})
    if token:
        req.add_header('Authorization', 'Bearer ' + token)
    try:
        result = HTTP.open(req, timeout=8)
    except HTTPError as exc:
        result = exc
    with result:
        assert result.status == expected, (path, result.status, expected)
        return json.load(result)


@contextmanager
def running(root):
    ctl = root/'bankctl'
    settings = json.loads((root/'etc/settings.json').read_text())
    url = f"http://127.0.0.1:{settings['port']}"
    try:
        command(ctl, 'start')
        command(ctl, 'status')
        assert api(url, '/health')['status'] == 'ok'
        yield url
    finally:
        command(ctl, 'stop')
    command(ctl, 'status', success=False)


def check(package, work):
    installer = package/'install.sh'
    root, copy, snapshot = work/'first site', work/'restored site', work/'snapshot'
    options = arguments(root)
    owner, teacher, student = '站点负责人', '理科教师', '选课学生'
    passwords = {name: secrets.token_hex(16) + 'Aa1' for name in (owner, teacher, student)}
    fake_key = secrets.token_hex(24)

    def credentials(name):
        return dict(username=name, password=passwords[name], confirm_password=passwords[name])

    def login(base, name, role):
        response = api(base, '/auth/login', body=dict(username=name, password=passwords[name]))
        assert response['user']['role'] == role
        return response['token']

    command(installer, '--check', *options)
    assert not root.exists()
    interactive_install(installer, options, owner, passwords[owner])
    ctl, db, keys = root/'bankctl', root/'data/bank.db', root/'etc/keys.json'
    assert root.stat().st_mode & 0o777 == 0o700
    assert all(p.stat().st_mode & 0o777 == 0o600 for p in (db, keys))
    original_keys = keys.read_bytes()
    command(ctl, 'verify')
    command(ctl, 'backup', work/'before-first-start')
    with running(root) as url:
        admin = login(url, owner, 'admin')
        assert api(url, '/admin/users', admin)['total'] == 1
        assert api(url, '/questions', admin)['questions'] == []
        for role in ('teacher', 'admin'):
            api(url, '/auth/register', body=dict(credentials(student), role=role), expected=400)
        learner = api(url, '/auth/register', body=credentials(student), expected=201)
        assert learner['user']['role'] == 'student'
        payload = dict(credentials(teacher), role='teacher')
        api(url, '/admin/users', learner['token'], payload, expected=403)
        api(url, '/admin/users', admin, payload, expected=201)
        token = login(url, teacher, 'teacher')
        api(url, '/teacher/ai-api', token, dict(api_key=fake_key, model='deepseek-flash'), method='PUT')
        task = dict(type='short_answer', content='停服后检验数据', options=[], answer='确认',
                    analysis='重启后可读', knowledge_points=['验收'])
        saved = api(url, '/questions', token, task, expected=201)['question']
        assert saved['id'] == 1
        command(installer, '--upgrade', *options, success=False)
    print('PASS 交互式密码不回显、空库、单管理员、学生自助注册、管理员开通教师、在线升级保护', flush=True)

    settings = root/'etc/settings.json'
    previous = settings.read_bytes()
    for key, value in [('student_daily_limit', True), ('micro_cny_per_token', 1.2)]:
        settings.write_text(json.dumps({**json.loads(previous), key: value}))
        command(ctl, 'verify', success=False)
    settings.write_bytes(previous)
    command(installer, '--upgrade', '--check', *options)
    original_db = db.read_bytes()
    command(installer, *options, success=False)
    command(installer, '--upgrade', *options)
    assert db.read_bytes() == original_db and keys.read_bytes() == original_keys
    for path in (db, keys):
        held = path.with_suffix('.held')
        path.rename(held)
        try:
            command(ctl, 'start', success=False)
            assert not path.exists(), 'missing file silently regenerated'
        finally:
            held.rename(path)

    # Simulate loss of the supervisor only. Children must release all ports.
    supervisor = subprocess.Popen([ctl, 'run'], env=ENV, stdin=subprocess.DEVNULL,
                                  stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    try:
        for _ in range(160):
            if subprocess.run([ctl, 'status'], env=ENV, capture_output=True).returncode == 0:
                break
            assert supervisor.poll() is None
            time.sleep(.1)
        else:
            raise TimeoutError('supervisor did not become ready')
        supervisor.kill()
        supervisor.wait(timeout=10)
        for _ in range(100):
            if subprocess.run([installer, '--check', *options], env=ENV, capture_output=True).returncode == 0:
                break
            time.sleep(.1)
        else:
            raise TimeoutError('orphaned service retained its port')
    finally:
        if supervisor.poll() is None:
            supervisor.terminate()
            supervisor.wait(timeout=40)

    def confirm(base):
        admin = login(base, owner, 'admin')
        assert api(base, '/admin/users', admin)['total'] == 3
        tutor = login(base, teacher, 'teacher')
        assert api(base, '/teacher/ai-api', tutor)['api']['masked_key'].endswith(fake_key[-4:])
        reader = login(base, student, 'student')
        rows = api(base, '/questions', reader)['questions']
        assert [(r['id'], r['content']) for r in rows] == [(saved['id'], task['content'])]
        return reader

    with running(root) as url:
        before = confirm(url)
        command(ctl, 'backup', snapshot)
        command(ctl, 'verify')
    print('PASS 重复安装保护、同版本升级、缺库与缺密钥拒绝、守护进程强制退出、重启后原账号与题目可用、在线备份', flush=True)

    wrong = work/'wrong.json'
    wrong.write_text(json.dumps(dict(master=secrets.token_hex(32))))
    wrong.chmod(0o600)
    restore = [installer, *arguments(copy), '--restore', snapshot, '--settings', root/'etc/settings.json']
    command(*restore, '--keys', wrong, success=False)
    assert not copy.exists()
    command(*restore, '--keys', keys)
    # Validate the primary file alone before first launch or a WAL replay.
    with contextlib.closing(sqlite3.connect((copy/'data/bank.db').as_uri() + '?immutable=1', uri=True)) as db:
        assert db.execute('SELECT COUNT(*) FROM sessions').fetchone() == (0,)
    with running(copy) as url:
        api(url, '/auth/me', before, expected=401)
        confirm(url)
        command(copy/'bankctl', 'verify')
    for folder in (root/'etc', root/'logs', root/'data', snapshot):
        for path in folder.rglob('*'):
            if path.is_file():
                data = path.read_bytes()
                assert all(s.encode() not in data for s in (*passwords.values(), fake_key))
    print('PASS 错误主密钥拒绝、异目录恢复、旧令牌失效、三个角色重新登录与教师凭据校验', flush=True)


if __name__ == '__main__':
    if not __debug__:
        raise SystemExit('请开启 Python 断言')
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('package', type=Path)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix='aqb-release-check-') as folder:
        check(args.package.resolve(strict=True), Path(folder).resolve())
