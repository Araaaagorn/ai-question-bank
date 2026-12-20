#!/usr/bin/env python3
"""Shared standard-library HTTP/RESP transport for trusted operational processes."""
import json
import os
import socket
import ssl
import urllib.error
import urllib.parse
import urllib.request


class NoRedirect(urllib.request.HTTPRedirectHandler):
    def redirect_request(self, req, fp, code, msg, headers, newurl):
        raise RuntimeError('redirect refused')


def endpoint(url, schemes=('https', 'http')):
    u = urllib.parse.urlsplit(url)
    if u.scheme not in schemes or not u.hostname or u.username or u.password or u.fragment:
        raise ValueError('invalid service endpoint')
    if u.scheme == 'http' and u.hostname not in ('127.0.0.1', 'localhost', '::1'):
        raise ValueError('plain HTTP is only allowed on loopback')
    return url.rstrip('/')


def http(url, value=None, token=None, method=None, headers=None):
    endpoint(url)
    h = {'Content-Type': 'application/json', **(headers or {})}
    if token:
        h['Authorization'] = 'Bearer ' + token
    request = urllib.request.Request(url, data=None if value is None else json.dumps(value).encode(),
                                     headers=h, method=method or ('POST' if value is not None else 'GET'))
    opener = urllib.request.build_opener(urllib.request.ProxyHandler({}), NoRedirect())
    with opener.open(request, timeout=4) as response:
        data = response.read(1048577)
        if len(data) > 1048576:
            raise RuntimeError('service response too large')
        return json.loads(data)


def control(path, body, urls=None):
    urls = urls or os.environ.get('AI_CONTROL_URLS', 'http://127.0.0.1:8000').split(',')
    token = os.environ.get('AI_SERVICE_TOKEN', '')
    if len(token) < 32:
        raise ValueError('AI_SERVICE_TOKEN is required')
    for base in urls:
        try:
            return http(endpoint(base.strip()) + '/internal/v1/' + path, body, token)
        except urllib.error.HTTPError as e:
            if e.code < 500:
                raise RuntimeError('control request rejected') from None
        except (OSError, ValueError, RuntimeError):
            continue
    raise RuntimeError('control service unavailable')


def redis(address, *args):
    u = urllib.parse.urlsplit(address)
    if u.scheme not in ('redis', 'rediss') or not u.hostname:
        raise ValueError('invalid AI_REDIS_URL')
    raw = socket.create_connection((u.hostname, u.port or 6379), timeout=4)
    stream_socket = ssl.create_default_context().wrap_socket(raw, server_hostname=u.hostname) if u.scheme == 'rediss' else raw
    def command(parts, f):
        chunks = [str(x).encode() for x in parts]
        stream_socket.sendall(b'*%d\r\n' % len(chunks) + b''.join(b'$%d\r\n' % len(c) + c + b'\r\n' for c in chunks))
        def read(depth=0):
            if depth > 10:
                raise RuntimeError('invalid redis response')
            line = f.readline(1048577)
            if not line.endswith(b'\r\n'):
                raise RuntimeError('redis unavailable')
            kind, value = line[:1], line[1:-2]
            if kind == b'-':
                raise RuntimeError('redis command rejected')
            if kind == b'+':
                return value.decode()
            n = int(value)
            if n < -1 or n > 1048576:
                raise RuntimeError('invalid redis response')
            if kind == b':':
                return n
            if n == -1:
                return None
            if kind == b'$':
                data = f.read(n)
                if len(data) != n or f.read(2) != b'\r\n':
                    raise RuntimeError('invalid redis response')
                return data.decode()
            if kind == b'*':
                return [read(depth + 1) for _ in range(n)]
            raise RuntimeError('invalid redis response')
        return read()
    try:
        with stream_socket.makefile('rb') as f:
            if u.password:
                auth = ['AUTH'] + ([urllib.parse.unquote(u.username)] if u.username else []) + [urllib.parse.unquote(u.password)]
                command(auth, f)
            if u.path not in ('', '/', '/0'):
                command(['SELECT', u.path[1:]], f)
            return command(args, f)
    finally:
        stream_socket.close()
