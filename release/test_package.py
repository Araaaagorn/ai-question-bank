#!/usr/bin/env python3
"""Black-box Linux release check. Run against a trusted, unpacked package."""
import argparse
import contextlib
import errno
import ipaddress
import json
import os
from pathlib import Path
import pty
import secrets
import select
import shutil
import signal
import socket
import sqlite3
import subprocess
import tempfile
import time
from contextlib import ExitStack, contextmanager
from http.client import HTTPConnection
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
        answers = [] if '--access' in options else [('访问方式 [1]：', '')]
        answers.extend([('账号：', username), ('数字）：', secret), ('输入密码：', secret)])
        for prompt, reply in answers:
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


def lan_address():
    if not shutil.which('ip') or not shutil.which('nginx'):
        return None
    networks = [ipaddress.ip_network(s) for s in ('10.0.0.0/8', '172.16.0.0/12', '192.168.0.0/16')]
    links = json.loads(subprocess.check_output(['ip', '-j', '-4', 'addr', 'show', 'up']))
    for link in links:
        for addr in link['addr_info']:
            if any(ipaddress.ip_address(addr['local']) in network for network in networks):
                return addr['local']


def check_lan(installer, root):
    address = lan_address()
    if not address:
        print('SKIP 局域网实测需要 nginx、ip 和已启用的私有 IPv4 地址', flush=True)
        return
    options = arguments(root)
    ctl = root/'bankctl'
    settings = root/'etc/settings.json'
    lan = ['--access', 'lan', '--lan-ip', address, '--allow', address + '/32']
    command(installer, '--check', *options, *lan)
    for sources in ('private', 'all', '10.0.0.1,192.168.0.0/16', '203.0.113.0/24'):
        command(installer, '--check', *options, *lan[:-1], sources)
    for bad in ('all,10.0.0.1', '192.168.1.2/24', '::/0', '10.0.0.1,'):
        command(installer, '--check', *options, *lan[:-1], bad, success=False)
    for flag, value in [('--allow', '0.0.0.0/0'), ('--allow', 'bad;'), ('--lan-ip', '0.0.0.0'),
                        ('--lan-ip', '127.0.0.1'), ('--lan-ip', '203.0.113.1')]:
        invalid = lan.copy()
        invalid[invalid.index(flag) + 1] = value
        command(installer, '--check', *options, *invalid, success=False)
    assert not root.exists()
    user = dict(username='站点管理员', password=secrets.token_hex(16) + 'Aa1')
    interactive_install(installer, options + lan, user['username'], user['password'])
    cfg = json.loads(settings.read_text())
    port = cfg['port']
    url = f'http://{address}:{port}'
    assert cfg['access'] == 'lan' and cfg['lan_ip'] == address and cfg['allow'] == [address + '/32']

    def not_listening(number):
        with socket.socket() as sock:
            sock.settimeout(2)
            assert sock.connect_ex((address, number)) != 0, f'unexpected LAN listener on {number}'

    with running(root):
        for number in (cfg['ai_port'], cfg['search_port']):
            not_listening(number)
        assert api(url, '/health')['status'] == 'ok'
        for route in ('/', '/js/app.js'):
            with HTTP.open(url + route, timeout=5) as response:
                assert response.headers.get('X-AQB-Access') == 'lan' and response.read(1)
        for route in ('/internal', '/internal/probe', '/etc/keys.json'):
            with contextlib.closing(HTTPConnection(address, port, timeout=5)) as conn:
                conn.request('GET', route)
                assert conn.getresponse().status in (403, 404), route
        # The peer address must take priority over a client-supplied forwarding header.
        with contextlib.closing(HTTPConnection(address, port, source_address=('127.0.0.1', 0), timeout=5)) as conn:
            conn.request('GET', '/api/v1/health', headers={'X-Forwarded-For': address})
            assert conn.getresponse().status == 403
        command(ctl, 'access', '--access', 'local', success=False)
        command(ctl, 'restart')
        assert api(url, '/auth/login', body=user)['user']['role'] == 'admin'
    not_listening(port)
    previous = settings.read_bytes()
    command(ctl, 'access', *lan, '--nginx', '/missing/nginx', success=False)
    assert settings.read_bytes() == previous
    command(ctl, 'access', '--access', 'local')
    with running(root) as local:
        not_listening(port)
        assert api(local, '/auth/login', body=user)['user']['role'] == 'admin'
    command(ctl, 'access', *lan)
    with running(root):
        assert api(url, '/health')['status'] == 'ok'
        conf, = (root/'run').glob('nginx-*/nginx.conf')
        assert f'listen {address}:{port};' in conf.read_text()
    not_listening(port)
    print('PASS 局域网安装、来源限制、内部接口隔离、重启和停服切换访问模式', flush=True)


def check_incomplete_site(package, work):
    """SQLite integrity alone cannot tell whether the application can start."""
    root, restored = work/'incomplete', work/'incomplete restore'
    installer = package/'install.sh'
    options = arguments(root)
    interactive_install(installer, options, '独立测试管理员', secrets.token_hex(16) + 'Aa1')
    ctl, db = root/'bankctl', root/'data/bank.db'
    settings, keys = root/'etc/settings.json', root/'etc/keys.json'
    original = settings.read_bytes()
    settings.write_text(json.dumps({**json.loads(original), 'access': 'unknown'}))
    command(ctl, 'verify', success=False)
    command(installer, '--upgrade', '--check', *options, success=False)
    settings.write_bytes(original)
    with contextlib.closing(sqlite3.connect(db)) as conn, conn:
        conn.execute('DROP TABLE qdata')
        assert conn.execute('PRAGMA integrity_check').fetchall() == [('ok',)]
    current = (root/'current').readlink()
    before = db.read_bytes()
    command(ctl, 'verify', success=False)
    command(ctl, 'backup', work/'invalid backup', success=False)
    command(installer, '--upgrade', '--check', *options, success=False)
    command(installer, '--upgrade', *options, success=False)
    assert not (work/'invalid backup').exists() and not any((root/'backups').iterdir())
    assert (root/'current').readlink() == current and db.read_bytes() == before

    # A legacy backup can be authentic and intact but missing a required table.
    backup = work/'legacy incomplete'
    env = dict(ENV, AI_KEY_ENCRYPTION_KEY=json.loads(keys.read_bytes())['master'],
               AI_MASTER_KEY_ID='installation-1', AI_PLATFORM_CONFIG_FILE=str(root/'etc/platform.json'))
    subprocess.run(['python3', '-EsB', package/'scripts/ai_backup.py', '--database', db,
                    '--output', backup, '--credential-check', package/'bin/credential-check'],
                   env=env, capture_output=True, check=True, timeout=90)
    command(installer, *arguments(restored), '--restore', backup, '--keys', keys, success=False)
    assert not restored.exists()
    print('PASS 访问配置错误、核心表缺失及不完整旧快照均被拒绝，原站点和版本保持不变', flush=True)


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
    assert json.loads(previous)['access'] == 'local'
    for key, value in [('student_daily_limit', True), ('micro_cny_per_token', 1.2)]:
        settings.write_text(json.dumps({**json.loads(previous), key: value}))
        command(ctl, 'verify', success=False)
    # Installations prior to LAN support have no network settings.
    legacy = json.loads(previous)
    for key in ('access', 'lan_ip', 'allow', 'nginx'):
        legacy.pop(key, None)
    settings.write_text(json.dumps(legacy))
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
    assert json.loads((copy/'etc/settings.json').read_text())['access'] == 'local'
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
    check_incomplete_site(package, work)
    check_lan(installer, work/'LAN site')


if __name__ == '__main__':
    if not __debug__:
        raise SystemExit('请开启 Python 断言')
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('package', type=Path)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix='aqb-release-check-') as folder:
        check(args.package.resolve(strict=True), Path(folder).resolve())
