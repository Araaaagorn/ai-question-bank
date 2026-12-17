#!/usr/bin/env python3
"""Durable SQLite outbox → Redis Streams. Message bodies contain only job IDs."""
import argparse
import os
import signal
import time
from ai_runtime import control, redis, endpoint, http


def finalize_budgets_once():
    pending = control('queue/budget-outbox', {})['reservations']
    for item in pending:
        url = os.environ.get('AI_BUDGET_URL')
        if not url:
            raise RuntimeError('budget adapter unavailable')
        result = http(endpoint(url) + '/finalize', item, os.environ.get('AI_BUDGET_TOKEN'),
                      headers={'Idempotency-Key': item['request_id']})
        if result.get('finalized') is not True:
            raise RuntimeError('budget finalization not acknowledged')
        control('queue/budget-finalized', {'job_id': item['request_id']})


def dispatch_once():
    jobs = control('queue/outbox', {})['jobs']
    for job in jobs:
        redis(os.environ['AI_REDIS_URL'], 'XADD', os.environ.get('AI_REDIS_STREAM', 'aqb:jobs'),
              'MAXLEN', '~', '100000', '*', 'job_id', job)
        # Lost acknowledgments cause duplicates, which the C job lease fences.
        control('queue/published', {'job_id': job})
    finalize_budgets_once()
    return len(jobs)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--once', action='store_true')
    args = parser.parse_args()
    stopping = False
    def stop(*_):
        nonlocal stopping
        stopping = True
    signal.signal(signal.SIGTERM, stop)
    signal.signal(signal.SIGINT, stop)
    while not stopping:
        try:
            dispatch_once()
        except (OSError, ValueError, RuntimeError, KeyError):
            print('dispatcher_unavailable', flush=True)
            if args.once:
                return 1
        if args.once:
            return 0
        time.sleep(0.5)
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
