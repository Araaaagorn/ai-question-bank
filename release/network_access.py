"""Loopback service with an optional per-site IPv4 LAN reverse proxy."""
import contextlib
from ipaddress import IPv4Address, IPv4Network
import json
import os
from pathlib import Path
import shutil
import socket
import subprocess
import sys
import tempfile

LOCAL = '127.0.0.1'
PRIVATE = tuple(map(IPv4Network, ('10.0.0.0/8', '172.16.0.0/12', '192.168.0.0/16')))
FIELDS = ('access', 'lan_ip', 'allow', 'nginx')


def arguments(parser):
    parser.add_argument('--access', choices=['local', 'lan'], help='local 仅本机，lan 开放指定内网地址')
    parser.add_argument('--lan-ip', help='本机的私有 IPv4 地址')
    parser.add_argument('--allow', action='append', help='来源 IPv4、CIDR、private 或 all，可重复指定')
    parser.add_argument('--nginx', help='Nginx 可执行文件的绝对路径')


def lan(settings):
    return settings.get('access', 'local') == 'lan'


def addresses(settings):
    result = f'http://{LOCAL}:{settings["port"]}/'
    if lan(settings):
        result += f'  局域网 http://{settings["lan_ip"]}:{settings["port"]}/'
    return result


def private_ip(value):
    if isinstance(value, str):
        try:
            address = IPv4Address(value)
            if any(address in net for net in PRIVATE):
                return str(address)
        except ValueError:
            pass
    raise ValueError('请指定服务器的私有 IPv4 地址，不能为公网、回环或通配地址')


def networks(values):
    if not isinstance(values, list) or not 1 <= len(values) <= 64:
        raise ValueError('局域网模式需指定 1 至 64 个允许访问的设备或网段')
    if values == ['all']:
        return ['all']
    result = []
    for item in values:
        if item == 'private':
            result.extend(str(net) for net in PRIVATE if str(net) not in result)
            continue
        try:
            if not isinstance(item, str):
                raise ValueError()
            net = IPv4Network(item.strip(), strict=True)
            if net.prefixlen == 0:
                raise ValueError()
        except ValueError:
            raise ValueError('请填写 IPv4、CIDR、private 或单独填写 all，不接受 0.0.0.0/0') from None
        if str(net) not in result:
            result.append(str(net))
    if len(result) > 64:
        raise ValueError('允许列表展开后最多 64 项')
    return result


def validate(settings):
    if not lan(settings):
        if settings.get('access', 'local') != 'local' or any(k in settings for k in FIELDS[1:]):
            raise ValueError('本机模式不接受局域网参数')
        return
    private_ip(settings['lan_ip'])
    networks(settings['allow'])
    path = settings['nginx']
    if not path or not os.path.isabs(path) or not os.path.isfile(path) or not os.access(path, os.X_OK):
        raise ValueError('局域网模式需要 Nginx，请安装 nginx-core 或用 --nginx 指定绝对路径')


def detect():
    """Prefer the SSH destination on multihomed hosts. Never add the client silently."""
    result = {}
    ip = shutil.which('ip') or '/usr/sbin/ip'
    ssh = os.environ.get('SSH_CONNECTION', '').split()
    try:
        output = subprocess.check_output([ip, '-j', '-4', 'addr', 'show', 'up'],
                                         timeout=5, stderr=subprocess.DEVNULL)
        for interface in json.loads(output):
            for entry in interface.get('addr_info', []):
                host = entry['local']
                if any(IPv4Address(host) in net for net in PRIVATE):
                    result[host] = str(IPv4Network((host, entry['prefixlen']), strict=False))
    except (OSError, subprocess.SubprocessError, ValueError, KeyError):
        pass
    preferred = ssh[2] if len(ssh) == 4 and ssh[2] in result else next(iter(result), '')
    return preferred, result


def prompt_access():
    print('1  仅本机访问（默认）    2  允许局域网访问（Nginx）')
    while True:
        answer = input('访问方式 [1]：').strip()
        if answer in ('', '1', '2'):
            return 'lan' if answer == '2' else 'local'
        print('请输入 1 或 2。')


def select(args, prompt):
    mode = args.access
    if prompt and not sys.stdin.isatty() and not mode:
        raise ValueError('请选择访问方式，请使用交互终端或显式指定 --access')
    mode = mode or (prompt_access() if prompt else 'local')
    if mode == 'local':
        if any(v is not None for v in (args.lan_ip, args.allow, args.nginx)):
            raise ValueError('局域网参数需配合 --access lan 使用')
        return dict(access=mode)
    print('局域网使用明文 HTTP，仅限可信网络。提交密钥请使用本机、SSH 隧道或 HTTPS。')
    host, allow = args.lan_ip, args.allow
    if prompt and sys.stdin.isatty() and (host is None or allow is None):
        preferred, found = detect()
        if host is None:
            if len(found) > 1:
                print('可选地址', '、'.join(found))
            host = input(f'服务器内网 IPv4 [{preferred}]：').strip() or preferred
        host = private_ip(host)
        if allow is None:
            default = found.get(host, host + '/32')
            ssh = os.environ.get('SSH_CONNECTION', '').split()
            if len(ssh) == 4:
                try:
                    client = private_ip(ssh[0])
                    if IPv4Address(client) not in IPv4Network(default):
                        print(f'当前 SSH 来源 {client} 跨网段，如需访问请将它加入允许列表。')
                except ValueError:
                    pass
            print('可填 IPv4、CIDR、private（全部私网）或 all（不限来源，含公网经转发的访问）。')
            allow = (input(f'允许的设备或网段，逗号分隔 [{default}]：').strip() or default).split(',')
    binary = args.nginx if args.nginx is not None else (
        shutil.which('nginx') or shutil.which('nginx', path='/usr/sbin:/usr/local/sbin')
        or shutil.which('nginx', path=str(Path.home()/'.local/share/ai-question-bank/nginx-ubuntu/usr/sbin')))
    if allow:
        allow = [part.strip() for item in allow for part in item.split(',')]
    settings = dict(access=mode, lan_ip=private_ip(host), allow=networks(allow), nginx=binary)
    if settings['allow'] == ['all']:
        print('警告：任何可达该地址的设备均可访问，学生可自助注册。请确认外围网络限制。')
    validate(settings)
    settings['nginx'] = str(Path(binary).resolve(strict=True))
    print('开放地址', settings['lan_ip'], '允许来源', ', '.join(settings['allow']))
    return settings


def proxy_config(settings):
    validate(settings)
    host, port = settings['lan_ip'], settings['port']
    if type(port) is not int or not 1024 <= port <= 65535:
        raise ValueError('无效端口')
    allowed = networks(settings['allow'])
    if allowed != ['all'] and not any(IPv4Address(host) in IPv4Network(net) for net in allowed):
        allowed.append(host + '/32')
    rules = '\n        '.join(f'allow {net};' for net in allowed)
    # All file paths are relative to the private -p directory. No global
    # configuration, pid files, access logs or privileged service manager.
    if allowed != ['all']:
        rules += '\n        deny all;'
    return f"""daemon off;
master_process off;
pid nginx.pid;
error_log stderr crit;
events {{ worker_connections 1024; }}
http {{
    access_log off;
    server_tokens off;
    client_body_temp_path client;
    proxy_temp_path proxy;
    fastcgi_temp_path fastcgi;
    scgi_temp_path scgi;
    uwsgi_temp_path uwsgi;
    server {{
        listen {host}:{port};
        {rules}
        add_header X-AQB-Access lan always;
        client_max_body_size 10m;
        proxy_read_timeout 120s;
        proxy_buffering off;
        proxy_http_version 1.1;
        proxy_set_header Connection "";
        proxy_set_header Host $host;
        proxy_set_header X-Real-IP $remote_addr;
        proxy_set_header X-Forwarded-For $remote_addr;
        proxy_set_header X-Forwarded-Proto http;
        proxy_set_header Forwarded "";
        # Forward only the normalized public URI space, never internal RPC.
        location = / {{ proxy_pass http://127.0.0.1:{port}/; }}
        location = /index.html {{ proxy_pass http://127.0.0.1:{port}/index.html; }}
        location /api/v1/ {{ proxy_pass http://127.0.0.1:{port}/api/v1/; }}
        location /js/ {{ proxy_pass http://127.0.0.1:{port}/js/; }}
        location /css/ {{ proxy_pass http://127.0.0.1:{port}/css/; }}
        location /vendor/ {{ proxy_pass http://127.0.0.1:{port}/vendor/; }}
        location / {{ return 404; }}
    }}
}}
"""


@contextlib.contextmanager
def proxy(settings, directory=None):
    if not lan(settings):
        validate(settings)
        yield None
        return
    config = proxy_config(settings)
    with tempfile.TemporaryDirectory(prefix='nginx-', dir=directory) as tmp:
        prefix = Path(tmp).resolve()
        (prefix / 'logs').mkdir()
        (prefix / 'nginx.conf').write_text(config, encoding='utf8')
        cmd = [settings['nginx'], '-p', str(prefix) + '/', '-c', 'nginx.conf']
        usage = subprocess.run([settings['nginx'], '-h'], capture_output=True, timeout=5)
        if b'-e filename' in usage.stderr + usage.stdout:
            cmd.extend(['-e', 'stderr'])
        check = subprocess.run([*cmd, '-t'], capture_output=True, timeout=10)
        if check.returncode:
            raise ValueError('Nginx 配置检查失败：' + check.stderr.decode('utf8', 'replace')[-400:])
        yield cmd


def preflight(settings):
    validate(settings)
    if lan(settings):
        host, port = settings['lan_ip'], settings['port']
        try:
            with socket.socket() as sock:
                sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
                sock.bind((host, port))
        except OSError:
            raise ValueError(f'无法绑定 {host}:{port}，请核对本机地址和端口占用') from None
        with proxy(settings):
            pass
