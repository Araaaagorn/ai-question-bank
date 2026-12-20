#!/usr/bin/env python3
"""Collect C/Pi instances and deliver durable, deduplicated alert transitions."""
import argparse
import json
import os
import signal
import time
import sqlite3
import uuid
from pathlib import Path
from ai_runtime import control, endpoint, http


def collect_once(instances):
    for instance in instances:
        identity = instance['id']
        service = instance['service']
        sample = {'instance': identity, 'service': service, 'alive': False,
                  'queued': 0, 'running': 0, 'uptime_s': 0, 'boot_id': 'unknown'}
        try:
            health = http(endpoint(instance['url']) + ('/api/v1/health' if service == 'c' else '/health'))
            if health.get('status') != 'ok':
                raise RuntimeError('instance unavailable')
            jobs = health.get('jobs', {})
            worker = health.get('worker', {}) or {}
            sample.update(alive=True, uptime_s=max(0, int(health.get('uptime_s', 0))),
                          queued=max(0, int(jobs.get('queued', 0))),
                          running=max(0, int(worker.get('running', jobs.get('running', 0)))),
                          boot_id=str(health.get('boot_id', health.get('instance', identity))))
            if service == 'c':
                # Queue is globally shared: attach it once per C sample, never sum across C instances.
                stats = control('ops/summary', None)
                sample['queued'] = max(0, int(stats.get('queued', 0)))
                sample['running'] = max(0, int(stats.get('running', 0)))
            if health.get('transport') == 'streams' and service == 'pi' and not worker.get('connected', False):
                sample['alive'] = False
        except (OSError, ValueError, RuntimeError, KeyError):
            pass
        control('ops/samples', sample)


def deliver_once():
    url = os.environ.get('AI_ALERT_WEBHOOK_URL')
    if not url:
        return 0
    endpoint(url)
    notes = control('ops/notifications', {})['notifications']
    delivered = 0
    for note in notes:
        lease = note.pop('lease')
        http(url, note, os.environ.get('AI_ALERT_WEBHOOK_TOKEN'),
             headers={'Idempotency-Key': note['event_id']})
        control('ops/notified', {'event_id': note['event_id'], 'lease': lease})
        delivered += 1
    return delivered


def control_plane_alert(active):
    """Local durable fallback still alerts when *all* C control endpoints are down."""
    path = Path(os.environ.get('AI_MONITOR_STATE_DB', 'data/monitor-state.sqlite3'))
    path.parent.mkdir(parents=True, exist_ok=True)
    with sqlite3.connect(path, timeout=5) as db:
        db.execute('CREATE TABLE IF NOT EXISTS control_state(id INTEGER PRIMARY KEY,active INTEGER NOT NULL)')
        db.execute('CREATE TABLE IF NOT EXISTS notifications(id TEXT PRIMARY KEY,state TEXT NOT NULL,created INTEGER NOT NULL,delivered INTEGER NOT NULL DEFAULT 0)')
        row = db.execute('SELECT active FROM control_state WHERE id=1').fetchone()
        if not row or bool(row[0]) != active:
            db.execute('INSERT INTO control_state VALUES(1,?) ON CONFLICT(id) DO UPDATE SET active=excluded.active', (int(active),))
            if row or active:
                db.execute('INSERT INTO notifications(id,state,created) VALUES(?,?,?)',
                           (str(uuid.uuid4()), 'firing' if active else 'resolved', int(time.time())))
        db.commit()
        url = os.environ.get('AI_ALERT_WEBHOOK_URL')
        if not url:
            return
        for event_id, state, created in db.execute('SELECT id,state,created FROM notifications WHERE delivered=0 ORDER BY created,rowid').fetchall():
            http(endpoint(url), {'event_id': event_id, 'fingerprint': 'control:unavailable', 'state': state, 'created_at': created},
                 os.environ.get('AI_ALERT_WEBHOOK_TOKEN'), headers={'Idempotency-Key': event_id})
            db.execute('UPDATE notifications SET delivered=1 WHERE id=?', (event_id,))
            db.commit()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--instances', required=True, help='non-secret JSON inventory path')
    parser.add_argument('--once', action='store_true')
    args = parser.parse_args()
    instances = json.loads(open(args.instances, encoding='utf-8').read())
    if not isinstance(instances, list) or len({i['id'] for i in instances}) != len(instances):
        raise ValueError('instance identifiers must be unique')
    for i in instances:
        endpoint(i['url'])
        if i['service'] not in ('c', 'pi'):
            raise ValueError('invalid service')
    stopping = False
    def stop(*_):
        nonlocal stopping
        stopping = True
    signal.signal(signal.SIGTERM, stop)
    signal.signal(signal.SIGINT, stop)
    while not stopping:
        failed = False
        try:
            collect_once(instances)
        except (OSError, ValueError, RuntimeError, KeyError):
            failed = True
            print('monitor_unavailable', flush=True)
        try:
            control_plane_alert(failed)
            if not failed:
                deliver_once()
        except (OSError, ValueError, RuntimeError, sqlite3.Error):
            failed = True
            print('alert_delivery_unavailable', flush=True)
        if args.once:
            return int(failed)
        time.sleep(3)
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
