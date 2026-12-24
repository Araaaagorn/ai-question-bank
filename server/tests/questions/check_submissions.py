"""用真实 HTTP 和跨进程共享 WAL 验证投稿审核。SQL 仅用于构造夹具、故障注入及核账。"""
import json
import sqlite3
import tempfile
import threading
from concurrent.futures import ThreadPoolExecutor
from contextlib import closing
from pathlib import Path

from submission_http import instance, password


SUB = "/submissions"
POLICY = "/teacher/submission-policy"
TEACHERS = "/submission-teachers"
APPROVE = {"action": "approve"}
REJECT = {"action": "reject", "comment": "请补充推导过程"}
MANUAL = {"allow_submission": True, "require_review": True}
AUTO = {"allow_submission": True, "require_review": False}


def question(content, **fields):
    return {"content": content, "type": "short_answer", "options": [], "answer": "2",
            "analysis": "1 + 1 = 2", "knowledge_points": ["加法"], **fields}


def seed_legacy(db):
    """模拟升级前已存在的三种投稿，以及一条教师直接创建的题目。"""
    db.execute("""CREATE TABLE qdata (
        key_name TEXT NOT NULL, value_name TEXT NOT NULL, value TEXT,
        created_at TEXT DEFAULT (datetime('now')), updated_at TEXT DEFAULT (datetime('now')),
        PRIMARY KEY (key_name, value_name))""")
    for qid, status in [(31, "pending"), (32, "rejected"), (33, "active"), (34, "active")]:
        row = question(f"旧题{qid}", submitted_by="2" if qid == 34 else "3",
                       teacher_id="2" if status == "active" else "", status=status)
        if qid in (32, 33):
            row["reviewed_by"] = "2"
        db.executemany("INSERT INTO qdata(key_name,value_name,value) VALUES(?,?,?)",
                       [(str(qid), k, json.dumps(v) if isinstance(v, list) else v)
                        for k, v in row.items()])


def race(count, action):
    barrier = threading.Barrier(count, timeout=5)

    def worker(i):
        barrier.wait()
        return action(i)

    with ThreadPoolExecutor(max_workers=count) as pool:
        return list(pool.map(worker, range(count)))


class ReviewTests:
    def __init__(self, db, a, b):
        self.db, self.a, self.b = db, a, b
        self.admin = a.login("admin")
        self.student, self.teacher = a.login("student"), b.login("teacher")
        self.peer, self.peer_id = self.create_user("student")
        self.second, self.second_id = self.create_user("teacher")

    def create_user(self, role):
        name, pw = role + "2", password()
        body = {"username": name, "password": pw, "confirm_password": pw, "role": role}
        result = self.a.api("POST", "/admin/users", self.admin, body, 201)
        return self.b.login(name, pw), result["user"]["id"]

    def submit(self, content, **fields):
        row = self.a.api("POST", SUB, self.student, question(content, **fields), 201)["submission"]
        return f"{SUB}/{row['id']}"

    def detail(self, path):
        return self.b.api("GET", path, self.student)["submission"]

    def review(self, path, body=APPROVE, expect=200):
        return self.a.api("POST", path + "/review", self.teacher, body, expect)

    def active(self, content):
        return [q["id"] for q in self.b.api("GET", "/questions", self.student)["questions"]
                if q["content"] == content]

    def check_legacy(self):
        result = self.a.api("GET", SUB, self.student)
        assert result["total"] == 3
        by_name = {r["content"]: r for r in result["submissions"]}
        assert by_name["旧题33"]["approved_question_id"] == 33
        assert by_name["旧题33"]["status"] == "approved" and self.active("旧题33") == [33]
        assert by_name["旧题32"]["status"] == "rejected"
        old = f"{SUB}/{by_name['旧题31']['id']}"
        assert self.detail(old)["status"] == "pending"
        assert self.review(old)["submission"]["approved_question_id"] == 31
        self.b.api("POST", "/questions/31/review", self.teacher, APPROVE, 409)
        assert self.active("旧题31") == [31]

        # 旧入口创建的稿件，复核闸门也必须覆盖旧审核和新审核入口。
        qid = self.a.api("POST", "/questions", self.student, question("旧入口"), 201)["question"]["id"]
        pending = self.b.api("GET", SUB + "?status=pending", self.student)
        assert pending["total"] == 1
        sid = pending["submissions"][0]["id"]
        self.db.execute("""INSERT INTO moderation_reviews(target_type,target_id,attempt,status)
                           VALUES('submission',?,1,'pending')""", (sid,))
        self.review(f"{SUB}/{sid}", expect=409)
        legacy = f"/questions/{qid}/review"
        self.b.api("POST", legacy, self.teacher, APPROVE, 409)
        assert self.active("旧入口") == []
        self.db.execute("UPDATE moderation_reviews SET status='approved' WHERE target_id=?", (sid,))
        self.b.api("POST", legacy, self.teacher, APPROVE)
        self.review(f"{SUB}/{sid}", expect=409)
        assert self.detail(f"{SUB}/{sid}")["approved_question_id"] == qid
        assert self.active("旧入口") == [qid]
        # 旧窗口先行改稿后，另一教师不能从旧详情直接通过从未读过的修订。
        qid = self.a.api("POST", "/questions", self.student, question("旧窗口改稿"), 201)["question"]["id"]
        entry = self.b.api("GET", SUB + "?status=pending", self.student)["submissions"][0]
        self.a.api("PUT", f"/questions/{qid}", self.teacher, {"answer": "5"})
        self.b.api("POST", f"/submissions/{entry['id']}/review", self.second,
                   {**APPROVE, "attempt": entry["attempt"]}, 409)
        self.b.api("DELETE", f"/submissions/{entry['id']}", self.student)
        print("PASS 旧库幂等迁移，新旧审核共用状态和复核条件")

    def check_access(self):
        a, b = self.a, self.b
        for path in (SUB, TEACHERS, POLICY):
            a.api("GET", path, expect=401)
        for token in (self.student, self.admin):
            a.api("GET", POLICY, token, expect=403)
            b.api("PUT", POLICY, token, AUTO, 403)
        for token in (self.teacher, self.admin):
            a.api("POST", SUB, token, question("越权"), 403)
        for query in ("status=bogus", "page=0", "page_size=101", "student_id=-1"):
            a.api("GET", SUB + "?" + query, self.teacher, expect=400)
        for fields in ({"type": "other"}, {"answer": ""}, {"target_teacher_id": 1.5}):
            a.api("POST", SUB, self.student, question("非法", **fields), 400)
        for teacher_id in (1, 3, 99999):
            a.api("POST", SUB, self.student, question("无效教师", target_teacher_id=teacher_id),
                  (400, 409))

        prior = a.api("GET", SUB, self.student)["total"]
        path = self.submit("定向投稿", target_teacher_id=2)
        assert self.detail(path)["student_id"] == 3
        b.api("GET", path, self.admin)
        for token in (self.student, self.admin):
            b.api("POST", path + "/review", token, APPROVE, 403)
        a.api("GET", path, self.peer, expect=404)
        a.api("DELETE", path, self.peer, expect=404)
        a.api("GET", path, self.second, expect=404)
        a.api("POST", path + "/review", self.second, APPROVE, 404)
        assert b.api("GET", SUB, self.peer)["total"] == 0
        assert b.api("GET", SUB + "?status=pending", self.second)["total"] == 0
        assert a.api("GET", SUB + "?status=pending&student_id=3", self.teacher)["total"] == 1
        assert a.api("GET", SUB + f"?student_id={self.peer_id}", self.admin)["total"] == 0
        pages = [b.api("GET", SUB + f"?page_size=1&page={i}", self.student) for i in (1, 2)]
        assert all(p["page_size"] == 1 and p["total"] == prior + 1 for p in pages)
        assert len({p["submissions"][0]["id"] for p in pages}) == 2
        self.review(path, {"action": "bad"}, 400)
        self.review(path, {"action": "reject", "comment": "   "}, 400)
        self.review(path, {**APPROVE, "comment": "字" * 1001}, 400)
        self.review(path, {**APPROVE, "question": question("非法题型", type="other")}, 400)
        a.api("PUT", path, self.student, {"answer": "3"}, 409)
        self.review(path, REJECT)
        row = self.detail(path)
        assert row["status"] == "rejected" and row["review_comment"] == REJECT["comment"]
        assert row["reviewer_id"] == 2 and not self.active("定向投稿")
        a.api("DELETE", path + "?attempt=1&status=pending", self.student, expect=409)
        b.api("PUT", path, self.peer, {"answer": "3"}, 404)
        b.api("PUT", path, self.student, {"answer": "3", "attempt": 1})
        row = self.detail(path)
        assert row["attempt"] == 2 and row["status"] == "pending" and row["answer"] == "3"
        assert row["reviewer_id"] is None and not row["review_comment"]
        self.review(path, {**APPROVE, "attempt": 1}, 409)
        a.api("DELETE", path + "?attempt=1", self.student, expect=409)
        self.review(path, {**APPROVE, "attempt": 2, "comment": "校正题干", "question": question("修订版")})
        row = self.detail(path)
        assert row["review_comment"] == "校正题干" and row["owner_teacher_id"] == 2
        assert self.active("修订版") == [row["approved_question_id"]]
        a.api("DELETE", path, self.student, expect=409)
        a.api("PUT", path, self.student, {"answer": "4"}, 409)
        for rejected in (False, True):
            path = self.submit("撤回")
            if rejected:
                self.review(path, REJECT)
            b.api("DELETE", path, self.student)
            a.api("GET", path, self.student, expect=404)
        print("PASS 分页、跨账号隔离、管理员只读、修改后通过、撤回与轮次校验")

    def check_policy(self):
        a, b = self.a, self.b
        assert a.api("GET", POLICY, self.teacher) == MANUAL
        retry = self.submit("策略调整前", target_teacher_id=2)
        self.review(retry, REJECT)
        b.api("PUT", POLICY, self.teacher, {**MANUAL, "require_review": 1}, 400)
        closed = {**MANUAL, "allow_submission": False}
        a.api("PUT", POLICY, self.teacher, closed)
        assert b.api("GET", POLICY, self.teacher) == closed
        assert b.api("GET", POLICY, self.second) == MANUAL
        rows = b.api("GET", TEACHERS, self.student)["teachers"]
        assert {r["id"] for r in rows} == {2, self.second_id}
        assert not next(r for r in rows if r["id"] == 2)["allow_submission"]
        payload = question("已关闭投稿", target_teacher_id=2)
        assert b.api("POST", SUB, self.student, payload, 403)["code"] == "SUBMISSION_CLOSED"
        b.api("POST", "/questions", self.student, payload, 403)
        b.api("PUT", retry, self.student, {"answer": "4"}, 403)
        assert self.detail(retry)["attempt"] == 1
        a.api("PUT", POLICY, self.teacher, AUTO)
        b.api("PUT", retry, self.student, {"content": "按新策略重提"})
        retried = self.detail(retry)
        assert retried["status"] == "approved" and retried["attempt"] == 2
        assert retried["reviewer_id"] is None and not retried["review_comment"]
        assert self.active("按新策略重提") == [retried["approved_question_id"]]
        auto = b.api("POST", SUB, self.student, question("自动通过", target_teacher_id=2), 201)
        row = auto["submission"]
        assert row["status"] == "approved" and row["reviewer_id"] is None
        assert row["owner_teacher_id"] == 2
        assert self.active("自动通过") == [row["approved_question_id"]]
        self.review(f"{SUB}/{row['id']}", expect=409)
        assert self.detail(self.submit("公共队列"))["status"] == "pending"

        # A2 尚未合入，直接构造禁用状态，确保真实用户存在但不可被指定。
        self.db.execute("INSERT OR REPLACE INTO users(key_name,value_name,value) "
                        "VALUES('teacher','status','disabled')")
        b.api("POST", SUB, self.student, question("教师已禁用", target_teacher_id=2), (400, 409))
        assert self.active("教师已禁用") == []
        self.db.execute("UPDATE users SET value='active' WHERE key_name='teacher' AND value_name='status'")
        a.api("PUT", POLICY, self.teacher, MANUAL)
        print("PASS 指定教师校验、关闭投稿、自动通过及公共队列保留人工审核")

    def check_moderation(self):
        # 模拟 M4/M5 在投稿事务中写入当轮复核结果，覆盖首次自动通过和重提路径。
        self.a.api("PUT", POLICY, self.teacher, AUTO)
        for name, event, guard in [("first", "INSERT", ""),
                                   ("retry", "UPDATE OF attempt", "WHEN NEW.attempt <> OLD.attempt")]:
            self.db.execute(f"""CREATE TRIGGER flag_{name} AFTER {event} ON submissions {guard}
                    BEGIN INSERT INTO moderation_reviews(target_type,target_id,attempt,status)
                    VALUES('submission', NEW.id, NEW.attempt, 'pending'); END""")
        path = self.submit("复核中", target_teacher_id=2)
        for attempt in (1, 2):
            row = self.detail(path)
            assert row["attempt"] == attempt and row["status"] == "pending"
            assert row["moderation_status"] == "pending" and not row["approved_question_id"]
            assert self.active(row["content"]) == []
            for action in (APPROVE, REJECT):
                assert self.review(path, action, 409)["code"] == "MODERATION_PENDING"
            changed = self.db.execute("""UPDATE moderation_reviews SET status='approved'
                                         WHERE target_id=? AND attempt=?""", (row["id"], attempt))
            assert changed.rowcount == 1
            if attempt == 1:
                self.review(path, REJECT)
                self.b.api("PUT", path, self.student, {"content": "复核中第二轮"})
        self.review(path)
        assert self.active("复核中第二轮") == [self.detail(path)["approved_question_id"]]
        self.db.executescript("DROP TRIGGER flag_first; DROP TRIGGER flag_retry;")
        self.a.api("PUT", POLICY, self.teacher, MANUAL)
        print("PASS 复核拦截自动通过与人工审核，重提不沿用上一轮复核结果")

    def check_atomicity(self):
        path = self.submit("人工审核回滚")
        self.b.api("PUT", POLICY, self.teacher, AUTO)

        def snapshot():
            return [self.db.execute(f"SELECT * FROM {table} ORDER BY rowid").fetchall()
                    for table in ("qdata", "submissions", "submission_events")]

        before = snapshot()
        self.db.execute("""CREATE TRIGGER fail_write AFTER INSERT ON qdata
                           WHEN NEW.value_name='analysis'
                           BEGIN SELECT RAISE(ABORT, 'test: interrupt question write'); END""")
        self.review(path, expect=500)
        assert self.detail(path)["status"] == "pending" and snapshot() == before
        payload = question("自动通过回滚", target_teacher_id=2)
        error = self.b.api("POST", SUB, self.student, payload, 500)
        assert error["code"] == "SUBMISSION_STORE_FAILED" and snapshot() == before
        self.db.execute("DROP TRIGGER fail_write")
        # 题目已经写完，但结果事件入队失败时，不能留下已入库的题目。
        self.db.execute("""CREATE TRIGGER fail_event BEFORE INSERT ON submission_events
                           BEGIN SELECT RAISE(ABORT, 'test: interrupt event insert'); END""")
        self.review(path, expect=500)
        assert snapshot() == before
        self.db.execute("DROP TRIGGER fail_event")
        self.b.api("PUT", POLICY, self.teacher, MANUAL)
        self.review(path)
        assert self.active("人工审核回滚") == [self.detail(path)["approved_question_id"]]
        print("PASS 题目写入中断时手动与自动路径均无残留，恢复后可重试")

    def check_question_owners(self):
        a, b = self.a, self.b
        qid = a.api("POST", "/questions", self.teacher, question("教师归属校验"), 201)["question"]["id"]
        target = f"/questions/{qid}"
        page = "/questions?sort=-id&page_size=1"
        mine = a.api("GET", page, self.teacher)["questions"][0]
        other = b.api("GET", page, self.second)["questions"][0]
        assert mine["id"] == other["id"] == qid and mine["can_edit"] and not other["can_edit"]
        assert "teacher_id" not in mine
        b.api("PUT", target, self.second, {"answer": "4", "teacher_id": self.second_id}, 403)
        b.api("DELETE", target, self.second, expect=403)
        assert a.api("GET", target, self.student)["question"]["answer"] == "2"
        b.api("PUT", target, self.admin, {"answer": "3", "version": 1})
        statuses = race(2, lambda i: (a, b)[i].request(
            "PUT", target, self.teacher, {"version": 2, "answer": str(i + 5)})[0])
        assert sorted(statuses) == [200, 409], statuses
        a.api("DELETE", target, self.admin)
        # 管理员后建题目不得通过伪造 seed_key 获得共享权限。
        qid = a.api("POST", "/questions", self.admin,
                    question("管理员单独维护", seed_key="demo-derivative"), 201)["question"]["id"]
        target = f"/questions/{qid}"
        b.api("PUT", target, self.teacher, {"answer": "8"}, 403)
        b.api("DELETE", target, self.teacher, expect=403)
        a.api("POST", SUB, self.student, question("修改建议", target_question_id=qid), 403)
        a.api("DELETE", target, self.admin)
        print("PASS 跨教师只读、管理员代管、相同版本并发写互斥、非演示题拒绝公共修改")

    def check_versions(self):
        a, b = self.a, self.b
        qid = a.api("POST", "/questions", self.teacher, question("原题"), 201)["question"]["id"]
        target = f"/questions/{qid}"

        def current():
            return b.api("GET", target + "?include_version=1", self.student)["question"]

        version = current()["version"]
        first = self.submit("建议甲", target_question_id=qid, base_question_version=version)
        second = self.submit("建议乙", target_question_id=qid)
        assert self.detail(first)["base_question_version"] == self.detail(second)["base_question_version"] == version
        assert self.review(first)["submission"]["approved_question_id"] == qid
        assert self.detail(second)["base_question"]["content"] == "原题"
        assert self.review(second, expect=409)["code"] == "SUBMISSION_VERSION_CONFLICT"
        assert current()["content"] == "建议甲" and current()["version"] == version + 1
        a.api("PUT", target, self.teacher, {"version": version, "answer": "旧窗口内容"}, 409)
        self.review(second, REJECT)
        assert current()["content"] == "建议甲"
        stale = question("过期表单", target_question_id=qid, base_question_version=version)
        a.api("POST", SUB, self.student, stale, 409)
        a.api("PUT", second, self.student, {"content": "建议乙重提"})
        updated = self.detail(second)
        assert updated["base_question"]["content"] == "建议甲"
        assert updated["base_question_version"] == version + 1 and updated["attempt"] == 2
        b.api("PUT", target, self.teacher, {"answer": "3"})
        assert self.review(second, expect=409)["code"] == "SUBMISSION_VERSION_CONFLICT"
        assert current()["answer"] == "3" and current()["version"] == version + 2
        owner = self.db.execute("SELECT value FROM qdata WHERE key_name=? AND value_name='teacher_id'",
                                (str(qid),)).fetchone()
        assert owner == ("2",)
        deleted = self.submit("原题已删除", target_question_id=qid)
        b.api("DELETE", target, self.teacher)
        self.review(deleted, expect=404)
        assert self.detail(deleted)["status"] == "pending" and not self.active("原题已删除")
        b.api("GET", target, self.student, expect=404)
        print("PASS 建议快照、并发版本冲突、普通题目更新、删除与归属")

    def check_races(self):
        a, b = self.a, self.b
        path = self.submit("同稿竞审")

        def approve(i):
            client, token = (a, self.teacher) if i % 2 else (b, self.second)
            return client.request("POST", path + "/review", token, APPROVE)[0]

        results = race(24, approve)
        assert sorted(results) == [200] + [409] * 23, results
        row = self.detail(path)
        assert row["reviewer_id"] == row["owner_teacher_id"] in (2, self.second_id)
        assert self.active("同稿竞审") == [row["approved_question_id"]]
        events = self.db.execute("""SELECT attempt,status,student_id,reviewer_id,approved_question_id
                                    FROM submission_events WHERE submission_id=?""", (row["id"],))
        assert events.fetchall() == [(1, "approved", 3, row["reviewer_id"], row["approved_question_id"])]

        path = self.submit("同时撤回和通过")
        statuses = race(2, lambda i: approve(i) if i else b.request("DELETE", path, self.student)[0])
        if statuses == [200, 404]:
            a.api("GET", path, self.student, expect=404)
            assert not self.active("同时撤回和通过")
        else:
            assert statuses == [409, 200], statuses
            assert self.active("同时撤回和通过") == [self.detail(path)["approved_question_id"]]

        path = self.submit("竞争重提")
        self.review(path, REJECT)
        statuses = race(8, lambda i: (a, b)[i % 2].request(
            "PUT", path, self.student, {"content": f"重提{i}", "attempt": 1})[0])
        assert sorted(statuses) == [200] + [409] * 7, statuses
        assert self.detail(path)["attempt"] == 2
        assert self.detail(path)["content"] == f"重提{statuses.index(200)}"
        path = self.submit("撤回与驳回同时到达")
        statuses = race(2, lambda i: a.request("POST", path + "/review", self.teacher, REJECT)[0]
                        if i else b.request("DELETE", path + "?status=pending&attempt=1", self.student)[0])
        assert statuses in ([200, 404], [409, 200]), statuses
        print("PASS 双实例 24 路竞审只写一题一事件，撤回与通过互斥，并发重提仅一次生效")


def main():
    with tempfile.TemporaryDirectory() as tmp:
        path = Path(tmp) / "review.db"
        with closing(sqlite3.connect(path, isolation_level=None)) as db:
            seed_legacy(db)
            with instance(path) as a, instance(path) as b:
                tests = ReviewTests(db, a, b)
                tests.check_legacy()
                tests.check_access()
                tests.check_policy()
                tests.check_moderation()
                tests.check_atomicity()
                tests.check_question_owners()
                tests.check_versions()
                tests.check_races()
                deleted = tests.submit("已删除的种子题", target_question_id=1)
                a.api("DELETE", "/questions/1", tests.teacher)
                revised = tests.submit("修订种子题", target_question_id=2)
                tests.review(revised)
                before = a.api("GET", SUB, tests.student)["total"]
            with instance(path) as restarted:
                after = restarted.api("GET", SUB, restarted.login("student"))["total"]
                assert after == before, (before, after)
                teacher = restarted.login("teacher")
                restarted.api("POST", deleted + "/review", teacher, APPROVE, 404)
                restarted.api("GET", "/questions/1", teacher, expect=404)
                assert restarted.api("GET", "/questions/2", teacher)["question"]["content"] == "修订种子题"
                assert db.execute("PRAGMA integrity_check").fetchall() == [("ok",)]
                assert not db.execute("PRAGMA foreign_key_check").fetchall()
            print("PASS 重启后稿件未重复迁移，数据库完整")


if __name__ == "__main__":
    main()
