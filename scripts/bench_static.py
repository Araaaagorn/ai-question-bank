#!/usr/bin/env python3
"""静态资源与网关压测脚本（T1-H / T3-C 验收用）。

与 docs/压测基线报告.md（T0-1）同一原则：纯 Python 标准库、零外部依赖，
支持对「C 服务直连」与「经 nginx」两种拓扑分别测量，输出可直接贴进 PR。

场景：
  static  轮流 GET /、/css/style.css、/js/api.js、/js/chat.js（T1-H 主指标）
  health  GET /api/v1/health——代理链路冒烟检查（默认并发 4，只验证
          反代可用性与大致延迟，不是压测基准；需要负载观测请自行调大）
  rate    固定 120 个并发快速请求 /api/v1/health，统计 429 比例（T3-C 验证）

用法：
  python3 scripts/bench_static.py --url http://127.0.0.1:8000 --scenario static \
      --concurrency 16 --duration 10
  python3 scripts/bench_static.py --url http://127.0.0.1:8080 --scenario rate --concurrency 12
"""
import argparse
import json
import socket
import sys
import threading
import time
import urllib.error
import urllib.request

STATIC_PATHS = ["/", "/css/style.css", "/js/api.js", "/js/chat.js"]


def make_request(url, timeout):
    """返回 (status, latency_ms)；网络异常按 status=0 计。"""
    start = time.perf_counter()
    try:
        with urllib.request.urlopen(url, timeout=timeout) as resp:
            resp.read()
            status = resp.status
    except urllib.error.HTTPError as e:
        e.read()
        status = e.code
    except Exception:
        status = 0
    return status, (time.perf_counter() - start) * 1000.0


def percentile(sorted_values, p):
    if not sorted_values:
        return 0.0
    idx = min(len(sorted_values) - 1, int(len(sorted_values) * p / 100.0))
    return sorted_values[idx]


def run(url, paths, concurrency, duration, requests, timeout, mode):
    latencies = []
    status_counts = {}
    lock = threading.Lock()
    stop_at = time.time() + duration if duration else None
    target = requests
    done = [0]
    counter = [0]

    def worker(worker_id):
        nonlocal latencies, status_counts
        while True:
            with lock:
                if stop_at is None and done[0] >= target:
                    return
                if stop_at is not None and time.time() >= stop_at:
                    return
                seq = counter[0]
                counter[0] += 1
                done[0] += 1
            path = paths[seq % len(paths)]
            status, ms = make_request(url.rstrip("/") + path, timeout)
            with lock:
                latencies.append(ms)
                status_counts[status] = status_counts.get(status, 0) + 1

    threads = [threading.Thread(target=worker, args=(i,)) for i in range(concurrency)]
    start = time.time()
    for t in threads:
        t.start()
    for t in threads:
        t.join()
    elapsed = time.time() - start

    total = len(latencies)
    ok = status_counts.get(200, 0)
    lat_sorted = sorted(latencies)
    result = {
        "url": url,
        "mode": mode,
        "concurrency": concurrency,
        "elapsed_s": round(elapsed, 2),
        "total": total,
        "qps": round(total / elapsed, 1) if elapsed > 0 else 0,
        "status_counts": {str(k): v for k, v in sorted(status_counts.items())},
        "latency_ms": {
            "avg": round(sum(latencies) / total, 1) if total else 0,
            "p50": round(percentile(lat_sorted, 50), 1),
            "p95": round(percentile(lat_sorted, 95), 1),
            "p99": round(percentile(lat_sorted, 99), 1),
        },
    }
    if mode == "rate":
        limited = status_counts.get(429, 0)
        result["rate_limited_ratio"] = round(limited / total * 100, 1) if total else 0
    return result


def main():
    ap = argparse.ArgumentParser(description="T1-H/T3-C 压测与限流验证")
    ap.add_argument("--url", required=True, help="被测入口，如 http://127.0.0.1:8080")
    ap.add_argument("--scenario", choices=["static", "health", "rate"], default="static")
    ap.add_argument("--concurrency", type=int, default=None)
    ap.add_argument("--duration", type=float, default=10.0)
    ap.add_argument("--requests", type=int, default=0, help=">0 时按请求数而非时长结束")
    ap.add_argument("--timeout", type=float, default=5.0)
    args = ap.parse_args()

    # health 场景默认低并发（冒烟检查语义）；其余场景默认 16
    if args.concurrency is None:
        args.concurrency = 4 if args.scenario == "health" else 16
    if args.concurrency < 1:
        sys.exit("--concurrency 必须 >= 1")

    if args.scenario == "static":
        paths, mode = STATIC_PATHS, "static"
    elif args.scenario == "health":
        paths, mode = ["/api/v1/health"], "health"
    else:
        paths, mode = ["/api/v1/health"], "rate"
        if not args.requests:
            args.requests = 120  # rate 场景默认固定请求数

    duration = None if args.requests > 0 else args.duration
    result = run(args.url, paths, args.concurrency, duration, args.requests or 0,
                 args.timeout, mode)
    print(json.dumps(result, ensure_ascii=False, indent=2))


if __name__ == "__main__":
    main()
