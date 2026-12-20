#!/usr/bin/env python3
"""Scheduled backup wrapper; never prints secret configuration."""
import datetime
import json
import os
from pathlib import Path
import uuid
from ai_backup import backup


def main():
    root = Path(os.environ['AI_BACKUP_ROOT']).resolve()
    name = datetime.datetime.now(datetime.timezone.utc).strftime('%Y%m%dT%H%M%SZ') + '-' + uuid.uuid4().hex[:8]
    repository = Path(__file__).resolve().parents[1]
    result = backup(os.environ['DATABASE_PATH'], root / name, os.environ['AI_MASTER_KEY_ID'],
                    os.environ.get('AI_PLATFORM_CONFIG_FILE'), repository / 'server/credential-check')
    print(json.dumps({'status':'ok','backup':name,'created_at':result['created_at']}))


if __name__ == '__main__':
    try:
        main()
    except Exception:
        print('scheduled_backup_failed', flush=True)
        raise SystemExit(1)
