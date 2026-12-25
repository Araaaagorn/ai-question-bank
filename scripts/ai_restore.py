#!/usr/bin/env python3
"""Restore into an empty directory only; validate everything before publishing it."""
import argparse
from contextlib import closing
import hmac
import json
import os
from pathlib import Path
import shutil
import sqlite3
import subprocess
import tempfile
from ai_backup import checksum, key_check, manifest_signature, verify_credentials, verify_database


def restore(bundle, destination, master_id, checker):
    bundle, destination = Path(bundle).resolve(), Path(destination).absolute()
    if destination.is_symlink() or (destination.exists() and (not destination.is_dir() or any(destination.iterdir()))):
        raise ValueError('restore destination must be empty')
    manifest = json.loads((bundle / 'manifest.json').read_text(encoding='utf-8'))
    if manifest.get('format') != 1 or not master_id or master_id != manifest.get('master_key_id'):
        raise ValueError('master key version mismatch')
    if not hmac.compare_digest(key_check(master_id), manifest.get('key_check', '')):
        raise ValueError('master key mismatch')
    if not hmac.compare_digest(manifest_signature(manifest), manifest.get('signature', '')):
        raise ValueError('backup manifest authentication failed')
    files = manifest.get('files', {})
    if set(files) - {'database.sqlite3', 'platform.json'} or 'database.sqlite3' not in files:
        raise ValueError('invalid manifest file list')
    for name, expected in files.items():
        source = bundle / name
        if source.is_symlink() or not source.is_file() or not hmac.compare_digest(checksum(source), expected):
            raise ValueError('backup checksum mismatch')
    destination.parent.mkdir(parents=True, exist_ok=True)
    stage = Path(tempfile.mkdtemp(prefix='.aqb-restore-', dir=destination.parent))
    stage.chmod(0o700)
    try:
        for name in files:
            shutil.copyfile(bundle / name, stage / name)
            (stage / name).chmod(0o600)
        database = stage / 'database.sqlite3'
        verify_database(database)
        count = verify_credentials(database, checker)
        with closing(sqlite3.connect(database)) as db, db:
            schema = db.execute('PRAGMA schema_version').fetchone()[0]
            if schema != manifest['schema_version']:
                raise ValueError('database schema version mismatch')
            tables = {r[0] for r in db.execute("SELECT name FROM sqlite_master WHERE type='table'")}
            if 'sessions' in tables:
                db.execute('DELETE FROM sessions')
            if 'ai_jobs' in tables:
                # Previously sent model calls cannot be safely resumed automatically.
                db.execute("UPDATE ai_jobs SET status='failed',error_code='AI_RECOVERY_REQUIRED',finished=strftime('%s','now') WHERE status='running' AND provider_started=1")
                db.execute("UPDATE ai_jobs SET status='queued',lease=NULL,lease_until=NULL,started=NULL WHERE status='running' AND provider_started=0")
                db.execute("UPDATE ai_conversations SET active_job=NULL WHERE active_job IN(SELECT id FROM ai_jobs WHERE status IN('failed','cancelled','succeeded'))")
                db.execute("UPDATE ai_job_outbox SET delivered=0,last_sent=0 WHERE job IN(SELECT id FROM ai_jobs WHERE status='queued')")
            if 'ai_alert_outbox' in tables:
                db.execute('UPDATE ai_alert_outbox SET lease=NULL,lease_until=NULL WHERE delivered=0')
            # The installer publishes the database without WAL sidecars. Commit
            # revocations and job recovery before returning a portable file.
            db.commit()
            if db.execute('PRAGMA wal_checkpoint(TRUNCATE)').fetchone()[0] != 0:
                raise ValueError('restore checkpoint incomplete')
        verify_database(database)
        report = {'status': 'restored', 'master_key_id': master_id, 'config_version': manifest['config_version'],
                  'verified_credentials': count, 'sessions_invalidated': True, 'production_started': False}
        (stage / 'restore-report.json').write_text(json.dumps(report, indent=2), encoding='utf-8')
        if destination.exists():
            destination.rmdir()  # Only an already verified empty directory can be removed.
        os.rename(stage, destination)
        return report
    finally:
        if stage.exists():
            shutil.rmtree(stage)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--backup', required=True)
    p.add_argument('--output', required=True)
    p.add_argument('--master-key-id', default=os.environ.get('AI_MASTER_KEY_ID'))
    p.add_argument('--credential-check', required=True)
    args = p.parse_args()
    try:
        print(json.dumps(restore(args.backup, args.output, args.master_key_id, args.credential_check)))
    except (OSError, ValueError, sqlite3.Error, subprocess.SubprocessError):
        print('restore_failed', flush=True)
        return 1
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
