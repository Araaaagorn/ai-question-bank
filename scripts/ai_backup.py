#!/usr/bin/env python3
"""Online consistent SQLite backup. Master key and service token never enter the bundle."""
import argparse
from contextlib import closing
import hashlib
import hmac
import json
import os
from pathlib import Path
import shutil
import sqlite3
import subprocess
import tempfile
import time


def key_check(master_id):
    raw = os.environ.get('AI_KEY_ENCRYPTION_KEY', '')
    try:
        key = bytes.fromhex(raw)
    except ValueError:
        raise ValueError('invalid master key') from None
    if len(key) != 32:
        raise ValueError('AI_KEY_ENCRYPTION_KEY is required')
    return hmac.new(key, ('aqb-backup-v1:' + master_id).encode(), hashlib.sha256).hexdigest()


def manifest_signature(manifest):
    value = {k: v for k, v in manifest.items() if k != 'signature'}
    canonical = json.dumps(value, sort_keys=True, separators=(',', ':'), ensure_ascii=False).encode()
    return hmac.new(bytes.fromhex(os.environ['AI_KEY_ENCRYPTION_KEY']), b'aqb-manifest-v1:' + canonical, hashlib.sha256).hexdigest()


def checksum(path):
    h = hashlib.sha256()
    with open(path, 'rb') as f:
        for part in iter(lambda: f.read(1024 * 1024), b''):
            h.update(part)
    return h.hexdigest()


def connect_read(path):
    return sqlite3.connect(Path(path).resolve().as_uri() + '?mode=ro', uri=True, timeout=5)


def verify_database(path):
    with closing(connect_read(path)) as db:
        if db.execute('PRAGMA integrity_check').fetchall() != [('ok',)]:
            raise ValueError('database integrity check failed')
        if db.execute('PRAGMA foreign_key_check').fetchone():
            raise ValueError('database foreign key check failed')


def verify_credentials(path, checker):
    env = {**os.environ, 'AQB_SKIP_ENV_FILE': '1'}
    result = subprocess.run([str(Path(checker).resolve()), str(Path(path).resolve())], env=env,
                            stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=30)
    if result.returncode:
        raise ValueError('credential decryption failed')
    return json.loads(result.stdout)['verified_credentials']


def backup(database, destination, master_id, config=None, checker=None, timeout=60):
    config = config or os.environ.get('AI_PLATFORM_CONFIG_FILE')
    database, destination = Path(database).resolve(), Path(destination).absolute()
    if not master_id or destination.exists():
        raise ValueError('backup destination must not exist and master key id is required')
    if not database.is_file():
        raise ValueError('source database not found')
    proof = key_check(master_id)
    destination.parent.mkdir(parents=True, exist_ok=True)
    stage = Path(tempfile.mkdtemp(prefix='.aqb-backup-', dir=destination.parent))
    stage.chmod(0o700)
    try:
        target = stage / 'database.sqlite3'
        deadline = time.monotonic() + timeout
        with closing(connect_read(database)) as source, closing(sqlite3.connect(target)) as output:
            # Pin a WAL read snapshot. Writers continue while pages are copied.
            source.execute('BEGIN')
            source.execute('SELECT name FROM sqlite_master').fetchall()
            schema = source.execute('PRAGMA schema_version').fetchone()[0]
            def progress(*_):
                if time.monotonic() > deadline:
                    raise TimeoutError('online backup deadline exceeded')
            source.backup(output, pages=128, progress=progress, sleep=0.01)
            source.rollback()
        target.chmod(0o600)
        verify_database(target)
        with closing(connect_read(target)) as snapshot:
            snapshot_schema = snapshot.execute('PRAGMA schema_version').fetchone()[0]
            has_runtime = snapshot.execute("SELECT 1 FROM sqlite_master WHERE type='table' AND name='ai_runtime_config'").fetchone()
            runtime = snapshot.execute('SELECT version,master_key_id FROM ai_runtime_config ORDER BY seen_at DESC').fetchall() if has_runtime else []
        if runtime and runtime[0][1] != master_id:
            raise ValueError('master key id does not match the database deployment')
        verified = verify_credentials(target, checker) if checker else None
        config_version = 'builtin-1'
        if runtime and runtime[0][0] != 'builtin-1' and not config:
            raise ValueError('custom platform configuration must accompany the database backup')
        files = {'database.sqlite3': checksum(target)}
        if config:
            value = json.loads(Path(config).read_text(encoding='utf-8'))
            def no_secrets(v):
                if isinstance(v, dict):
                    for k, item in v.items():
                        if k.lower() in ('api_key', 'password', 'token', 'secret', 'ai_key_encryption_key', 'ai_service_token'):
                            raise ValueError('configuration contains inline secrets; use environment references')
                        no_secrets(item)
                elif isinstance(v, list):
                    for item in v:
                        no_secrets(item)
            no_secrets(value)
            config_version = value['version']
            if runtime and config_version not in {row[0] for row in runtime}:
                raise ValueError('configuration version not present in database snapshot')
            (stage / 'platform.json').write_text(json.dumps(value, ensure_ascii=False, indent=2), encoding='utf-8')
            files['platform.json'] = checksum(stage / 'platform.json')
        release = Path(__file__).resolve().parents[1] / 'release.json'
        if release.is_file():
            revision = json.loads(release.read_text(encoding='utf-8'))['version']
        else:
            try:
                revision = subprocess.check_output(['git', 'rev-parse', 'HEAD'], cwd=release.parent,
                                                   stderr=subprocess.DEVNULL).decode().strip()
            except (OSError, subprocess.CalledProcessError):
                revision = 'unknown'
        manifest = {'format': 1, 'created_at': int(time.time()), 'schema_version': snapshot_schema,
                    'source_schema_version': schema,
                    'runtime_config_versions': [dict(version=row[0], master_key_id=row[1]) for row in runtime],
                    'runtime_environment': {name: os.environ[name] for name in (
                        'AI_TRANSPORT','AI_ROUTING_MODE','AI_JOB_LIMIT','AI_LEASE_SECONDS','AI_STUDENT_DAILY_LIMIT',
                        'AI_REQUEST_TIMEOUT_MS','AI_CONNECT_TIMEOUT_MS','SESSION_TTL_HOURS','MHD_MODE','MHD_THREADS',
                        'DB_POOL_SIZE','SQLITE_BUSY_TIMEOUT_MS') if name in os.environ},
                    'config_version': config_version, 'master_key_id': master_id, 'key_check': proof,
                    'revision': revision, 'verified_credentials': verified, 'files': files,
                    'secrets': 'external_channels_only', 'sessions_on_restore': 'invalidate',
                    'queue_recovery': 'replay_queued_from_sqlite_no_blind_provider_retry'}
        manifest['signature'] = manifest_signature(manifest)
        (stage / 'manifest.json').write_text(json.dumps(manifest, ensure_ascii=False, indent=2), encoding='utf-8')
        os.rename(stage, destination)
        return manifest
    finally:
        if stage.exists():
            shutil.rmtree(stage)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--database', required=True)
    p.add_argument('--output', required=True)
    p.add_argument('--master-key-id', default=os.environ.get('AI_MASTER_KEY_ID'))
    p.add_argument('--config')
    p.add_argument('--credential-check', required=True)
    args = p.parse_args()
    try:
        result = backup(args.database, args.output, args.master_key_id, args.config, args.credential_check)
        print(json.dumps({'status': 'ok', 'created_at': result['created_at'], 'config_version': result['config_version']}))
    except (OSError, ValueError, sqlite3.Error, subprocess.SubprocessError, TimeoutError):
        print('backup_failed', flush=True)
        return 1
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
