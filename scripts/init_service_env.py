#!/usr/bin/env python3
"""Create matching C and Pi systemd EnvironmentFiles for a NEW installation."""
import argparse
import os
from pathlib import Path
import secrets
import sys

ROOT = Path(__file__).resolve().parents[1]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--root', type=Path, default=ROOT, help='installed application directory')
    parser.add_argument('--database', type=Path, default=Path('/var/lib/ai-question-bank/main.db'))
    parser.add_argument('--live', action='store_true', help='allow calls with teacher credentials')
    args = parser.parse_args()
    os.umask(0o077)
    root = args.root.resolve()
    database = args.database.resolve()
    server, pi = root / 'server/.env', root / 'ai-service/.env'
    if any(p.exists() or p.is_symlink() for p in (server, pi, database)):
        sys.exit('检测到原配置或数据库，已停止。升级或恢复请使用原有密钥。')
    if not all(p.is_dir() for p in (server.parent, pi.parent, root / 'web')):
        sys.exit('请先准备应用目录')
    if any(c.isspace() or c in """'"#$\\`""" for c in str(root) + str(database)):
        sys.exit('请使用不含空白或引号等特殊字符的安装路径')
    token = secrets.token_hex(32)
    common = f'AI_ROUTING_MODE=teacher\nAI_SERVICE_TOKEN={token}\n'
    config = (common + f'PORT=8000\nBIND_ADDRESS=127.0.0.1\nDATABASE_PATH={database}\n'
              f'WEB_ROOT={root / "web"}\nAI_SERVICE_URL=http://127.0.0.1:8001\n'
              f'AI_KEY_ENCRYPTION_KEY={secrets.token_hex(32)}\nAI_TRANSPORT=http\n'
              'AI_STUDENT_DAILY_LIMIT=20\nAI_DONATIONS_ENABLED=0\n')
    for role in ('ADMIN', 'TEACHER', 'STUDENT'):
        config += f'DEMO_{role}_PW={secrets.token_hex(14)}Aa1\n'
    with server.open('x', encoding='utf-8') as f:
        f.write(config)
    with pi.open('x', encoding='utf-8') as f:
        f.write(common + f'AI_MOCK={int(not args.live)}\nAI_MODEL=deepseek-flash\n')
    print('已创建', server, pi, '权限 600。请单独备份主密钥。')


if __name__ == '__main__':
    main()
