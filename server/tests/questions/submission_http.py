"""投稿回归及压测共用 HTTP 客户端。进程只使用临时库及随机测试凭据。"""
import http.client
import json
import secrets
import socket
import subprocess
import time
from contextlib import contextmanager
from pathlib import Path


SERVER = Path(__file__).resolve().parents[2] / "ai-question-bank-server"


def password():
    return "Aa2" + secrets.token_hex(10)


DEMO = {role: password() for role in ("admin", "teacher", "student")}


class Client:
    def __init__(self, port):
        self.port = port

    def request(self, method, path, token=None, body=None):
        headers = {"Content-Type": "application/json"}
        if token:
            headers["Authorization"] = "Bearer " + token
        data = json.dumps(body, ensure_ascii=False).encode() if body is not None else None
        conn = http.client.HTTPConnection("127.0.0.1", self.port, timeout=10)
        try:
            conn.request(method, "/api/v1" + path, data, headers)
            response = conn.getresponse()
            assert response.headers.get_content_type() == "application/json", (method, path)
            return response.status, json.loads(response.read())
        finally:
            conn.close()

    def api(self, method, path, token=None, body=None, expect=200):
        status, payload = self.request(method, path, token, body)
        allowed = (expect,) if isinstance(expect, int) else expect
        if status not in allowed:
            raise AssertionError(f"{method} {path} received {status} {payload.get('code')}, "
                                 f"expected {allowed}")
        if status >= 400:
            assert payload.get("error") and "token" not in payload
        else:
            assert "error" not in payload
        return payload

    def login(self, username, credential=None, expect=200):
        body = {"username": username, "password": credential or DEMO[username]}
        result = self.api("POST", "/auth/login", body=body, expect=expect)
        return None if "error" in result else result["token"]


@contextmanager
def instance(db):
    with socket.socket() as sock:
        sock.bind(("", 0))
        port = sock.getsockname()[1]
    client = Client(port)
    tag = "submissions-" + secrets.token_hex(6)
    env = {"DATABASE_PATH": str(db), "PORT": str(port), "INSTANCE_ID": tag,
           "AQB_SKIP_ENV_FILE": "1", "AI_ROUTING_MODE": "platform",
           **{f"DEMO_{role.upper()}_PW": pw for role, pw in DEMO.items()}}
    proc = subprocess.Popen([SERVER], cwd=db.parent, env=env, stdout=subprocess.DEVNULL)
    try:
        deadline = time.monotonic() + 10
        while time.monotonic() < deadline and proc.poll() is None:
            try:
                health = client.api("GET", "/health")
            except ConnectionRefusedError:
                time.sleep(0.05)
                continue
            if health["instance"] != tag:
                raise RuntimeError("端口冲突")
            yield client
            return
        raise RuntimeError(f"C 实例未就绪，退出码 {proc.poll()}")
    finally:
        if proc.poll() is None:
            proc.terminate()
            try:
                proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait()
                raise
        if proc.returncode != 0:
            raise RuntimeError(f"测试实例异常退出，退出码 {proc.returncode}")
