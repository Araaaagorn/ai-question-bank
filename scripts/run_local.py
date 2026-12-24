#!/usr/bin/env python3
"""Run a single, loopback-only C + Pi instance with a private persistent database."""
import argparse
import json
import os
from pathlib import Path
import secrets
import signal
import subprocess
import sys
import time
import urllib.request

ROOT = Path(__file__).resolve().parents[1]
ROLES = ('admin', 'teacher', 'student')


def init(state):
    state.mkdir(parents=True, exist_ok=True, mode=0o700)
    if state.stat().st_mode & 0o077:
        sys.exit('请使用仅自己可读写的目录，权限 700')
    path = state / 'local.json'
    if not path.exists():
        if (state / 'bank.db').exists():
            sys.exit('缺少原 local.json，请从备份恢复配置，不能替换主密钥')
        settings = {role: secrets.token_hex(10) + 'Aa1' for role in ROLES}
        settings.update(token=secrets.token_hex(32), master=secrets.token_hex(32))
        with path.open('x', encoding='utf-8') as f:
            json.dump(settings, f, indent=2)
    if path.stat().st_mode & 0o077:
        sys.exit('local.json 须为 600')
    return json.loads(path.read_text(encoding='utf-8'))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--state', type=Path, default=ROOT / 'data/local')
    parser.add_argument('--port', type=int, default=8000)
    parser.add_argument('--pi-port', type=int, default=8001)
    parser.add_argument('--live', action='store_true', help='启用真实教师 API，可能产生用量')
    parser.add_argument('--init-only', action='store_true')
    parser.add_argument('--platform-config', type=Path, help='管理员维护的规则 JSON')
    args = parser.parse_args()
    if args.port == args.pi_port or not all(1 <= n <= 65535 for n in (args.port, args.pi_port)):
        parser.error('须提供不同的有效端口')
    os.umask(0o077)
    state = args.state.resolve()
    config = init(state)
    print('私有配置路径', state / 'local.json', flush=True)
    if args.init_only:
        return
    binary = ROOT / 'server/ai-question-bank-server'
    pi = ROOT / 'ai-service/dist/src/server.js'
    if not binary.exists() or not pi.exists():
        sys.exit('请先构建 C 与 Pi，见 docs/deployment.md')
    # Neither process imports an existing .env. In particular, Pi never inherits the master key.
    common = {'PATH': os.environ['PATH'], 'LANG': 'C.UTF-8', 'AI_ROUTING_MODE': 'teacher',
              'AI_SERVICE_TOKEN': config['token'], 'AI_TRANSPORT': 'http',
              'AQB_SKIP_ENV_FILE': '1'}
    pi_env = dict(common, AI_SERVICE_PORT=str(args.pi_port), AI_SERVICE_HOST='127.0.0.1',
                  AI_MOCK='0' if args.live else '1', AI_MOCK_DELAY_MS='850')
    server_env = dict(common, BIND_ADDRESS='127.0.0.1', PORT=str(args.port),
                      WEB_ROOT=str(ROOT / 'web'), DATABASE_PATH=str(state / 'bank.db'),
                      AI_SERVICE_URL=f'http://127.0.0.1:{args.pi_port}',
                      AI_KEY_ENCRYPTION_KEY=config['master'],
                      **{f'DEMO_{r.upper()}_PW': config[r] for r in ROLES})
    for key in ('AI_DONATIONS_ENABLED', 'AI_BUDGET_MICRO_CNY_PER_TOKEN', 'AI_STUDENT_DAILY_LIMIT',
                'AI_MODERATION_TOKEN', 'AI_DUPLICATE_TOKEN'):
        if key in os.environ:
            server_env[key] = os.environ[key]
    if args.platform_config:
        server_env['AI_PLATFORM_CONFIG_FILE'] = str(args.platform_config.resolve(strict=True))
    local_http = urllib.request.build_opener(urllib.request.ProxyHandler({}))
    children = []
    def stop(*_):
        raise KeyboardInterrupt
    signal.signal(signal.SIGTERM, stop)
    try:
        node = subprocess.check_output(['bash', ROOT / 'scripts/find_ai_node.sh'], text=True).strip()
        children.append(subprocess.Popen([node, str(pi)], cwd=ROOT / 'ai-service', env=pi_env))
        # Wait for Pi before accepting teacher keys. Refuse to continue after a bind failure.
        for _ in range(100):
            if children[0].poll() is not None:
                sys.exit('Pi 启动失败')
            try:
                with local_http.open(server_env['AI_SERVICE_URL'] + '/health', timeout=.3) as response:
                    if json.load(response).get('status') == 'ok':
                        break
            except OSError:
                time.sleep(.1)
        else:
            sys.exit('Pi 启动超时')
        time.sleep(.2)
        if children[0].poll() is not None:
            sys.exit('Pi 启动失败，请检查端口')
        children.append(subprocess.Popen([str(binary)], cwd=state, env=server_env))
        print('真实模型' if args.live else '离线模拟模型', f'http://127.0.0.1:{args.port}', flush=True)
        while all(proc.poll() is None for proc in children):
            time.sleep(.3)
        sys.exit('子进程意外退出，请检查日志')
    except KeyboardInterrupt:
        pass
    finally:
        for proc in reversed(children):
            if proc.poll() is None:
                proc.terminate()
            try:
                proc.wait(timeout=6)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait()


if __name__ == '__main__':
    main()
