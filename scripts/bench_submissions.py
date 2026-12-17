#!/usr/bin/env python3
"""双实例投稿审核压测，使用随机端口、临时共享库和真实 HTTP。

make -C server build
python3 scripts/bench_submissions.py --concurrency 64 --requests 5000

先让两个教师跨实例竞争同一份公共投稿。再让每个客户端循环执行投稿、
查待审队列、审核、查本人投稿、查入库题。混合负载计时包含连接、读取
和 JSON 解码，不计启动、登录、同稿竞争和最终核对。任何异常均非零退出。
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

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "server/tests/questions"))
from submission_http import instance, password


def question(i):
    return {"content": f"压测题 {i}：{i} + 1 = ?", "type": "short_answer",
            "options": [], "answer": str(i + 1), "analysis": "加一",
            "knowledge_points": ["加法"]}


def race(clients, student, teachers, concurrency):
    """竞争阶段只接受一次成功和其余针对同稿的 409。"""
    draft = clients[0].api("POST", "/submissions", student, question(0), 201)["submission"]
    assert draft["status"] == "pending"
    path = f"/submissions/{draft['id']}"
    gate = threading.Barrier(concurrency, timeout=10)

    def approve(i):
        client = clients[i % 2]
        token, uid = teachers[i % 2]
        gate.wait()
        status, body = client.request("POST", path + "/review", token, {"action": "approve"})
        if status == 409:
            assert body["code"] == "SUBMISSION_ALREADY_REVIEWED", body.get("code")
            return None
        assert status == 200, status
        row = body["submission"]
        assert row["id"] == draft["id"] and row["status"] == "approved"
        assert row["reviewer_id"] == row["owner_teacher_id"] == uid
        return row["approved_question_id"]

    with ThreadPoolExecutor(max_workers=concurrency) as pool:
        results = list(pool.map(approve, range(concurrency)))
    winners = [qid for qid in results if qid is not None]
    assert len(winners) == 1, f"同稿成功次数 {len(winners)}"
    for client in clients:
        detail = client.api("GET", path, student)["submission"]
        assert detail["status"] == "approved" and detail["approved_question_id"] == winners[0]
        questions = client.api("GET", "/questions", student)["questions"]
        assert [q["id"] for q in questions if q["content"] == question(0)["content"]] == winners
    print(json.dumps({"mode": "race", "instances": 2, "concurrency": concurrency,
                      "approved": 1, "conflicts": results.count(None), "errors": 0}))
    return winners[0]


def mixed(clients, student, teachers, concurrency, requests):
    gate = threading.Barrier(concurrency + 1, timeout=10)

    def worker(index):
        samples, published, failures = [], [], Counter()

        def measured(client, *args):
            start = time.perf_counter()
            try:
                return client.api(*args)
            finally:
                samples.append((time.perf_counter() - start) * 1000)

        gate.wait()
        for i in range(index + 1, requests // 5 + 1, concurrency):
            # 读写交错到两台实例，确保提交的内容能在另一进程立即读取、审核。
            a, b = clients[i % 2], clients[1 - i % 2]
            token, uid = teachers[(i // 2) % 2]
            data = question(i)
            try:
                draft = measured(a, "POST", "/submissions", student, data, 201)["submission"]
                assert draft["status"] == "pending"
                path = f"/submissions/{draft['id']}"
                page = measured(b, "GET", "/submissions?status=pending&page_size=5", token)
                rows = page["submissions"]
                assert len(rows) == min(page["total"], 5) and rows
                assert all(row["status"] == "pending" for row in rows)
                reviewed = measured(b, "POST", path + "/review", token, {"action": "approve"})
                qid = reviewed["submission"]["approved_question_id"]
                detail = measured(a, "GET", path, student)["submission"]
                assert detail["status"] == "approved" and detail["approved_question_id"] == qid
                assert detail["reviewer_id"] == detail["owner_teacher_id"] == uid
                item = measured(a, "GET", f"/questions/{qid}", student)["question"]
                assert item["id"] == qid and item["status"] == "active"
                assert all(item[k] == v for k, v in data.items())
                published.append(qid)
            except Exception as exc:
                failures[f"{type(exc).__name__}: {exc}"] += 1
        return samples, published, failures

    latencies, ids, errors = [], [], Counter()
    with ThreadPoolExecutor(max_workers=concurrency) as pool:
        tasks = [pool.submit(worker, i) for i in range(concurrency)]
        start = time.perf_counter()
        gate.wait()
        for task in tasks:
            samples, published, failures = task.result()
            latencies.extend(samples)
            ids.extend(published)
            errors.update(failures)
        elapsed = time.perf_counter() - start

    latencies.sort()
    count = len(latencies)
    print(json.dumps({
        "mode": "mixed", "instances": 2, "concurrency": concurrency,
        "requests": count, "published": len(ids), "elapsed_s": round(elapsed, 3),
        "rps": round(count / elapsed, 1),
        "p95_ms": round(latencies[math.ceil(count * .95) - 1], 2),
        "errors": sum(errors.values()), "failures": dict(errors.most_common(5)),
    }, ensure_ascii=False))
    if errors:
        raise SystemExit(1)
    assert count == requests and len(set(ids)) == requests // 5
    return set(ids)


def run(clients, concurrency, requests):
    a, b = clients
    student = a.login("student")
    admin = b.login("admin")
    pw = password()
    a.api("POST", "/admin/users", admin, {"username": "reviewer", "role": "teacher",
          "password": pw, "confirm_password": pw}, 201)
    teachers = [(token, b.api("GET", "/auth/me", token)["user"]["id"])
                for token in (b.login("teacher"), a.login("reviewer", pw))]
    assert teachers[0][1] != teachers[1][1]
    seeds = {q["id"] for q in a.api("GET", "/questions", student)["questions"]}
    first = race(clients, student, teachers, concurrency)
    published = mixed(clients, student, teachers, concurrency, requests)
    assert first not in published and not (seeds & (published | {first}))
    for client in clients:
        assert client.api("GET", "/submissions?status=pending", student)["total"] == 0
        assert client.api("GET", "/submissions?status=approved", student)["total"] == len(published) + 1
        actual = client.api("GET", "/questions", student)["questions"]
        assert {q["id"] for q in actual} == seeds | published | {first}
        assert client.api("GET", "/health")["db"]["acquire_failures"] == 0


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--concurrency", type=int, default=64)
    parser.add_argument("--requests", type=int, default=5000)
    args = parser.parse_args()
    if not __debug__:
        parser.error("需要启用 Python 断言")
    if args.requests % 5 or not 2 <= args.concurrency <= args.requests // 5:
        parser.error("混合请求数须为 5 的倍数，并发数在 2 和请求数的五分之一之间")
    with tempfile.TemporaryDirectory(prefix="submissions-bench-") as tmp:
        db = Path(tmp) / "shared.db"
        with instance(db) as left, instance(db) as right:
            run([left, right], args.concurrency, args.requests)
