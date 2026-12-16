#!/usr/bin/env python3
"""双 C 实例共用临时库，压测已登录用户请求。先运行 make -C server build。

python3 scripts/bench_accounts.py --concurrency 32 --requests 2000
python3 scripts/bench_accounts.py --mode login --concurrency 32 --requests 256
混合负载每五次操作含查询本人、用户列表、用户详情、审计列表和修改显示名各一次。
登录负载逐次进行 Argon2id 验证和会话签发。计时均包含 HTTP 新建连接、读取和校验
JSON，不计实例启动、预先登录与最终的跨实例一致性检查。
"""
import argparse
import json
import math
import sys
import tempfile
import threading
import time
from collections import Counter
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "server/tests/accounts"))
from account_http import instance


def run(clients, concurrency, requests, mode):
    admin = clients[0].login("admin")
    student = clients[1].login("student")
    uid = clients[0].api("GET", "/me/profile", student)["user"]["id"]
    logs = f"/admin/audit-logs?module=users&actor_id={uid}&page_size=5"
    if mode == "login":
        logs = f"/admin/audit-logs?module=auth&action=login&actor_id={uid}"
    before = clients[0].api("GET", logs, admin)["total"]
    gate = threading.Barrier(concurrency + 1, timeout=10)

    def operation(i):
        if mode == "login":
            token = clients[i % 2].login("student")
            assert token and len(token) == 64
            return token
        api = clients[i % 2].api
        kind = i % 5
        if kind == 0:
            self_info = api("GET", "/me/profile", student)["user"]
            assert self_info["id"] == uid and self_info["role"] == "student"
        elif kind == 1:
            users = api("GET", "/admin/users?role=student", admin)["users"]
            assert [user["id"] for user in users] == [uid]
        elif kind == 2:
            detail = api("GET", f"/admin/users/{uid}", admin)["user"]
            assert detail["id"] == uid and detail["status"] == "active"
        elif kind == 3:
            page = api("GET", logs, admin)
            rows = page["logs"]
            # total 与当前页必须来自同一个快照，即使别的请求正在提交写入。
            assert len(rows) == min(5, page["total"])
            assert all(row["actor_id"] == uid and row["module"] == "users" and
                       row["result"] == "success" for row in rows)
        else:
            name = f"压测{i}"
            user = api("PUT", "/me/profile", student, {"name": name})["user"]
            assert user["id"] == uid and user["name"] == name

    def worker(index):
        samples, failures, issued = [], Counter(), []
        gate.wait()
        for i in range(index, requests, concurrency):
            start = time.perf_counter()
            try:
                token = operation(i)
                if token:
                    issued.append(token)
            except Exception as exc:
                failures[f"{type(exc).__name__}: {exc}"] += 1
            samples.append((time.perf_counter() - start) * 1000)
        return samples, failures, issued

    latencies, errors, tokens = [], Counter(), []
    with ThreadPoolExecutor(max_workers=concurrency) as pool:
        tasks = [pool.submit(worker, index) for index in range(concurrency)]
        start = time.perf_counter()
        gate.wait()
        for task in tasks:
            samples, failures, issued = task.result()
            tokens.extend(issued)
            latencies.extend(samples)
            errors.update(failures)
        elapsed = time.perf_counter() - start

    failed = sum(errors.values())
    latencies.sort()
    writes = requests if mode == "login" else requests // 5
    print(json.dumps({
        "mode": mode,
        "instances": 2, "concurrency": concurrency, "requests": requests,
        "writes": writes, "elapsed_s": round(elapsed, 3),
        "rps": round(requests / elapsed, 1),
        "p95_ms": round(latencies[math.ceil(requests * .95) - 1], 2),
        "errors": failed, "error_rate_pct": round(100 * failed / requests, 4),
        "failures": errors,
    }, ensure_ascii=False))
    if failed:
        raise SystemExit(1)
    if mode == "login":
        assert len(set(tokens)) == requests
        for client in clients:
            assert client.api("GET", "/health")["sessions_active"] == requests + 2
            for token in tokens[::max(1, requests // 10)]:
                assert client.api("GET", "/auth/me", token)["user"]["id"] == uid
    final = clients[0].api("GET", "/me/profile", student)["user"]
    assert clients[1].api("GET", "/auth/me", student)["user"]["name"] == final["name"]
    for client in clients:
        assert client.api("GET", logs, admin)["total"] - before == writes
        assert client.api("GET", "/health")["db"]["acquire_failures"] == 0


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--concurrency", type=int, default=32)
    parser.add_argument("--mode", choices=("mixed", "login"), default="mixed")
    parser.add_argument("--requests", type=int, default=2000)
    args = parser.parse_args()
    if not __debug__:
        parser.error("需要启用 Python 断言")
    if args.requests < 5 or not 1 <= args.concurrency <= args.requests:
        parser.error("请求数至少为 5，并发数应在 1 和请求数之间")
    with tempfile.TemporaryDirectory(prefix="accounts-bench-") as tmp:
        db = Path(tmp) / "shared.db"
        with instance(db) as a, instance(db) as b:
            run([a, b], args.concurrency, args.requests, args.mode)
