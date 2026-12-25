"""真实 HTTP 跨实例回归。仅用 SQLite 构造旧库、模拟冻结到期、核对密码迁移与审计持久化。"""
import hashlib
import json
import sqlite3
import tempfile
import threading
import time
from concurrent.futures import ThreadPoolExecutor
from contextlib import closing
from pathlib import Path
from urllib.parse import quote

from account_http import DEMO, instance, password


USERS = "/admin/users"
LOGS = "/admin/audit-logs"
PROFILE = "/me/profile"
PASSWORD = "/me/password"
FIELDS = {"id", "username", "name", "role", "status", "created_at"}
DISPLAY = "学" * 49 + "🌟"
EXTRA = {"avatar": "rocket", "subject": "数" * 49 + "🌟", "bio": "目标" * 80}


def credentials(username, pw, role):
    return {"username": username, "password": pw, "confirm_password": pw, "role": role}


def stored_hash(db, username):
    with closing(sqlite3.connect(db)) as conn:
        return conn.execute("SELECT value FROM users WHERE key_name=? AND value_name='password_hash'",
                            (username,)).fetchone()[0]


def check_access(client, student, teacher):
    for token, status in ((None, 401), (student, 403), (teacher, 403)):
        for method, path, body in [
            ("GET", LOGS, None), ("GET", USERS, None), ("GET", USERS + "/1", None),
            ("POST", USERS, credentials("blocked", password(), "admin")),
            ("PATCH", USERS + "/1", {"role": "student"}),
            ("PATCH", USERS + "/1", {"freeze_hours": 24}),
            ("PUT", USERS + "/1/password", {"new_password": password()}),
        ]:
            client.api(method, path, token, body, status)
    client.api("GET", PROFILE, expect=401)
    client.api("PUT", PROFILE, body={"name": "test"}, expect=401)
    client.api("PUT", PASSWORD, body={}, expect=401)
    for role in ("teacher", "admin"):
        client.api("POST", "/auth/register", body=credentials("blocked", password(), role), expect=400)


def check_profile(a, b, student, new):
    other = a.login("student")
    current = a.api("GET", PROFILE, student)["user"]
    assert set(current) == FIELDS | EXTRA.keys() and current["id"] == 3 and current["status"] == "active"
    assert current["avatar"] == "books" and current["subject"] == current["bio"] == ""
    for name in ("  ", DISPLAY + "字", 42):
        a.api("PUT", PROFILE, student, {"name": name}, 400)
    a.api("PUT", PROFILE, student, {"name": "非法更改角色", "role": "admin"}, 400)
    for bad in ({"avatar": "https://example.invalid/user.png"}, {"avatar": "data:image/svg+xml,%3Csvg%3E"},
                {"avatar": "not-an-icon"}, {"subject": "字" * 51}, {"bio": "字" * 161},
                {"bio": "分\n行"}, {"bio": None}, {"avatar": 1}, {"id": 2}, {"username": "other"}):
        a.api("PUT", PROFILE, student, {"name": "未提交", **bad}, 400)
    a.api("PUT", PROFILE, student, {"avatar": "owl"}, 400)
    assert b.api("GET", PROFILE, other)["user"] == current
    saved = b.api("PUT", PROFILE, student, {"name": current["name"], **EXTRA})["user"]
    assert saved == {**current, **EXTRA}
    assert a.api("GET", PROFILE, other)["user"] == saved
    cleared = a.api("PUT", PROFILE, other, {"name": current["name"], "bio": ""})["user"]
    assert cleared == {**saved, "bio": ""}
    b.api("PUT", PROFILE, student, {"name": current["name"], "bio": EXTRA["bio"]})
    result = b.api("PUT", PROFILE, student, {"name": f" {DISPLAY} "})["user"]
    assert result == {**saved, "name": DISPLAY}
    assert a.api("GET", "/auth/me", other)["user"]["name"] == DISPLAY
    assert b.api("GET", PROFILE, other)["user"] == result

    body = {"old_password": DEMO["student"], "new_password": new, "confirm_password": new}
    a.api("PUT", PASSWORD, student, {**body, "confirm_password": password()}, 400)
    a.api("PUT", PASSWORD, student, {**body, "new_password": "123", "confirm_password": "123"}, 400)
    error = b.api("PUT", PASSWORD, student, {**body, "old_password": password()}, 401)
    assert error["code"] == "INVALID_OLD_PASSWORD"
    assert b.api("PUT", PASSWORD, student, body)["status"] == "ok"
    a.api("GET", PROFILE, student, expect=401)
    b.api("GET", "/auth/me", other, expect=401)
    a.login("student", expect=401)
    return b.login("student", new)


def check_management(a, b, admin):
    for patch in ({"role": "teacher"}, {"status": "disabled"}, {"freeze_hours": 24}):
        b.api("PATCH", USERS + "/1", admin, patch, 409)
    for patch in ({"role": "other"}, {"status": "deleted"}, {"role": "admin", "status": "disabled"},
                  {"freeze_hours": -1}, {"freeze_hours": "24"}, {"freeze_hours": 24.5},
                  {"frozen_until": 1}, {"freeze_hours": 24, "status": "active"}):
        a.api("PATCH", USERS + "/2", admin, patch, 400)
    for query in ("page=0", "page_size=101", "page=2a"):
        for path in (USERS, LOGS):
            a.api("GET", path + "?" + query, admin, expect=400)
    for query in ("actor_id=0", "from=2&to=1", "module=unknown", "action=%25"):
        b.api("GET", LOGS + "?" + query, admin, expect=400)
    b.api("GET", USERS + "/99999", admin, expect=404)

    pw, reset = password(), password()
    body = {**credentials("manager", pw, "admin"), "name": "账号助理"}
    created = a.api("POST", USERS, admin, body, 201)
    user = created["user"]
    assert set(user) == FIELDS and "token" not in created
    assert user["created_at"] > 0 and user["name"] == body["name"]
    path = f"{USERS}/{user['id']}"
    assert b.api("GET", path, admin)["user"] == user
    for keyword in ("助理", "nager"):
        query = "?role=admin&status=active&keyword=" + quote(keyword)
        result = b.api("GET", USERS + query, admin)
        assert result["users"] == [user] and result["total"] == 1
    assert b.api("GET", USERS + "?keyword=%25", admin)["total"] == 0
    first = a.api("GET", USERS + "?role=admin&page_size=1", admin)
    second = b.api("GET", USERS + "?role=admin&page_size=1&page=2", admin)
    assert first["total"] == second["total"] == 2 and second["page"] == 2
    assert first["page_size"] == 1 and first["page"] == 1
    assert {row["id"] for row in first["users"] + second["users"]} == {1, user["id"]}

    old = a.login("manager", pw)
    b.api("GET", LOGS, old)
    changed = a.api("PATCH", path, admin, {"role": "teacher"})["user"]
    assert changed == {**user, "role": "teacher"}
    b.api("GET", LOGS, old, expect=401)
    tokens = [c.login("manager", pw) for c in (a, b)]
    b.api("GET", LOGS, tokens[0], expect=403)
    b.api("PUT", path + "/password", admin, {"new_password": "weak"}, 400)
    assert a.api("PUT", path + "/password", admin, {"new_password": reset})["status"] == "ok"
    for token in tokens:
        b.api("GET", PROFILE, token, expect=401)
    a.login("manager", pw, 401)
    current = b.login("manager", reset)
    b.api("PATCH", path, admin, {"status": "disabled"})
    a.api("GET", PROFILE, current, expect=401)
    a.login("manager", reset, 401)
    assert a.api("GET", USERS + "?status=disabled", admin)["users"] == [{**changed, "status": "disabled"}]
    a.api("PATCH", path, admin, {"status": "active"})
    b.api("GET", PROFILE, current, expect=401)
    a.login("manager", reset)


def check_freeze(a, b, db, admin):
    name, pw = "temporary", password()
    user = a.api("POST", USERS, admin, credentials(name, pw, "student"), 201)["user"]
    path = f"{USERS}/{user['id']}"
    freeze = {"freeze_hours": 24}
    tokens = [c.login(name, pw) for c in (a, b)]
    before = int(time.time())
    frozen = b.api("PATCH", path, admin, freeze)["user"]
    until = frozen["frozen_until"]
    assert before + 86400 <= until <= int(time.time()) + 86400
    assert frozen == {**user, "status": "disabled", "frozen_until": until}
    assert a.api("GET", path, admin)["user"] == frozen
    assert a.api("GET", USERS + "?status=disabled", admin)["users"] == [frozen]
    a.api("PATCH", path, admin, freeze, 409)
    for token in tokens:
        b.api("GET", PROFILE, token, expect=401)
    a.login(name, pw, 401)
    assert b.api("PATCH", path, admin, {"status": "active"})["user"] == user
    for token in tokens:
        a.api("GET", PROFILE, token, expect=401)

    def deadline(text, count=1):
        # 仅在隔离测试库调整这一字段，服务端接口不接收客户端指定的时间戳。
        with closing(sqlite3.connect(db)) as conn, conn:
            cursor = conn.execute("UPDATE users SET value=? WHERE key_name=? AND value_name='freeze_until'",
                                  (text, name))
            assert cursor.rowcount == count

    # 临时禁用转永久，即使状态名没变也必须移除到期标记。永久禁用不能降级成限时冻结。
    old = b.login(name, pw)
    a.api("PATCH", path, admin, freeze)
    permanent = b.api("PATCH", path, admin, {"status": "disabled"})["user"]
    assert permanent == {**user, "status": "disabled"}
    deadline("1", 0)
    a.api("PATCH", path, admin, freeze, 409)
    a.login(name, pw, 401)
    b.api("PATCH", path, admin, {"status": "active"})

    # 异常值保守处理。仅规范、已到期的期限允许自动解冻，两个实例同时访问只记录一次。
    b.api("PATCH", path, admin, freeze)
    for value in ("1abc", "-1", "0"):
        deadline(value)
        a.login(name, pw, 401)
    deadline("1")
    with closing(sqlite3.connect(db)) as conn:
        conn.execute("""CREATE TRIGGER reject_thaw_audit BEFORE INSERT ON audit_logs
                        WHEN NEW.module='users' AND NEW.action='auto_unfreeze'
                        BEGIN SELECT RAISE(ABORT, 'audit unavailable'); END""")
        try:
            b.login(name, pw, 500)
            values = dict(conn.execute("SELECT value_name,value FROM users WHERE key_name=?", (name,)))
            assert values["status"] == "disabled" and values["freeze_until"] == "1"
        finally:
            conn.execute("DROP TRIGGER reject_thaw_audit")
    results = race(2, lambda i: (a, b)[i].login(name, pw))
    for token in results:
        assert b.api("GET", PROFILE, token)["user"]["status"] == "active"
    a.api("GET", PROFILE, old, expect=401)
    deadline("1", 0)

    a.api("PATCH", path, admin, freeze)
    deadline("1")
    assert b.api("GET", USERS + "?keyword=temporary&status=active", admin)["users"] == [user]
    assert a.api("GET", path, admin)["user"] == user
    for token in results:
        a.api("GET", PROFILE, token, expect=401)
    logs = a.api("GET", LOGS + "?module=users&action=auto_unfreeze", admin)["logs"]
    assert len(logs) == 2 and all(row["actor_id"] is None and row["target_id"] == str(user["id"]) for row in logs)
    return a.api("PATCH", path, admin, freeze)["user"]


def race(count, operation):
    gate = threading.Barrier(count, timeout=5)

    def run(index):
        gate.wait()
        return operation(index)

    with ThreadPoolExecutor(max_workers=count) as pool:
        return list(pool.map(run, range(count)))


def check_races(a, b, admin, new, current):
    # 管理端和自助注册同时抢占相同用户名，只允许一次成功，密码必须属于赢家。
    passwords = [password() for _ in range(6)]

    def create(i):
        body = credentials("contended", passwords[i], "student")
        if i % 2:
            return b.api("POST", "/auth/register", None, body, (201, 409))
        return a.api("POST", USERS, admin, body, (201, 409))

    outcomes = race(len(passwords), create)
    assert sum("error" in result for result in outcomes) == len(passwords) - 1
    winner, = [i for i, result in enumerate(outcomes) if "user" in result]
    result = b.api("GET", USERS + "?keyword=contended", admin)
    assert result["total"] == 1 and result["users"][0]["id"] == outcomes[winner]["user"]["id"]
    b.login("contended", passwords[winner])
    a.login("contended", passwords[winner - 1], 401)

    # 与管理重置并发的旧密码登录不能留下仍有效的令牌。
    target = result["users"][0]["id"]
    reset = password()

    def reset_or_login(i):
        if i == 0:
            b.api("PUT", f"{USERS}/{target}/password", admin, {"new_password": reset})
            return outcomes[winner].get("token")
        return a.login("contended", passwords[winner], (200, 401))

    for token in race(6, reset_or_login):
        if token:
            b.api("GET", PROFILE, token, expect=401)
    b.login("contended", passwords[winner], 401)
    a.login("contended", reset)

    # 登录若抢先提交，禁用须撤销其 token；若落后，则必须拒绝登录。
    def disable_or_login(i):
        if i == 0:
            a.api("PATCH", USERS + "/3", admin, {"status": "disabled"})
            return current
        return b.login("student", new, (200, 401))

    for token in race(5, disable_or_login):
        if token:
            a.api("GET", "/auth/me", token, expect=401)
            b.api("GET", PROFILE, token, expect=401)
    b.login("student", new, 401)


def check_business_audit(a, b, admin, student, teacher):
    marker = "仅用于检测请求体泄露-" + password()
    question = {"type": "short_answer", "options": [], "content": marker, "answer": marker}
    qid = a.api("POST", "/questions", student, question, 201)["question"]["id"]
    b.api("POST", f"/questions/{qid}/review", teacher, {"action": "approve"})
    eid = b.api("POST", "/exams", teacher, {"name": marker}, 201)["exam"]["id"]
    a.api("PUT", f"/exams/{eid}", teacher, {"description": marker})
    # 临时库 platform 模式未授予 AI 权限，不会访问 Pi 或外部模型。
    denied = b.api("POST", "/chat", student, {"question_id": qid, "message": marker}, 403)
    assert denied["code"] == "AI_ACCESS_REQUIRED"
    for module, action, actor, target, result in [
        ("questions", "create", 3, str(qid), "success"),
        ("questions", "review", 2, str(qid), "success"),
        ("exams", "create", 2, str(eid), "success"),
        ("exams", "update", 2, str(eid), "success"),
        ("ai", "submit", 3, None, "failure"),
    ]:
        page = a.api("GET", f"{LOGS}?module={module}&action={action}", admin)
        assert page["total"] == 1, (module, action)
        row, = page["logs"]
        assert (row["module"], row["action"], row["actor_id"]) == (module, action, actor)
        assert (row["target_id"], row["result"]) == (target, result)
        assert row["request_id"] and row["input_tokens"] is None and row["output_tokens"] is None
        assert marker not in json.dumps(row, ensure_ascii=False)
    return marker


def check_audit(client, db, admin, secrets):
    def logs(query):
        return client.api("GET", LOGS + "?" + query, admin)

    query = "module=auth&action=login"
    result = logs(query + "&page_size=100")
    rows = result["logs"]
    assert result["total"] == len(rows) and {row["result"] for row in rows} == {"success", "failure"}
    assert all(row["module"] == "auth" and row["action"] == "login" for row in rows)
    keys = [(row["created_at"], row["id"]) for row in rows]
    assert keys == sorted(keys, reverse=True) and len(set(keys)) == len(keys)
    page = logs(query + "&page=2&page_size=2")
    assert page["total"] == len(rows) and page["logs"] == rows[2:4]
    assert page["page"] == page["page_size"] == 2
    admins = logs(query + "&actor_id=1")["logs"]
    assert admins and admins == [row for row in rows if row["actor_id"] == 1]
    at = rows[0]["created_at"]
    assert logs(query + f"&from={at}&to={at}&page_size=100")["logs"] == [
        row for row in rows if row["created_at"] == at]
    assert logs(query + f"&from={at + 1}")["total"] == 0
    writes = logs("module=users&actor_id=1&page_size=100")["logs"]
    actions = {row["action"] for row in writes if row["result"] == "success"}
    assert {"role", "create", "reset_password", "status", "freeze_24h"} <= actions
    assert any(row["target_id"] == "3" and row["action"] == "status" for row in writes)
    own = logs("module=users&actor_id=3&page_size=100")["logs"]
    assert {"profile", "change_password"} <= {row["action"] for row in own if row["result"] == "success"}
    fields = {"id", "actor_id", "action", "module", "target_id", "result", "created_at",
              "request_id", "input_tokens", "output_tokens"}
    assert all(set(row) == fields and row["request_id"] for row in rows + writes)
    with closing(sqlite3.connect(db)) as conn:
        persisted = conn.execute("SELECT * FROM audit_logs").fetchall()
    text = json.dumps([persisted, rows, writes], ensure_ascii=False)
    for secret in [*secrets, *DEMO.values(), DISPLAY, EXTRA["bio"], EXTRA["subject"],
                   "$argon2id$", "password_hash", "Bearer "]:
        assert secret not in text, "审计数据含敏感信息"


def check_atomic_revocation(a, b, db, admin, teacher):
    # 最后一步审计写失败，禁用和会话删除都必须回滚。
    with closing(sqlite3.connect(db)) as conn:
        conn.execute("""CREATE TRIGGER reject_account_audit BEFORE INSERT ON audit_logs
                        WHEN NEW.module='users' AND NEW.action IN ('status','freeze_24h')
                        BEGIN SELECT RAISE(ABORT, 'audit unavailable'); END""")
        try:
            a.api("PATCH", USERS + "/2", admin, {"status": "disabled"}, 500)
            a.api("PATCH", USERS + "/2", admin, {"freeze_hours": 24}, 500)
            assert b.api("GET", USERS + "/2", admin)["user"]["status"] == "active"
            assert a.api("GET", PROFILE, teacher)["user"]["role"] == "teacher"
        finally:
            conn.execute("DROP TRIGGER reject_account_audit")


def check_failed_upgrade(client, db, old, digest):
    # kv_set 用 INSERT OR REPLACE，直接更新则用 UPDATE。两种写入都注入单语句失败。
    with closing(sqlite3.connect(db)) as conn:
        for op in ("INSERT", "UPDATE"):
            conn.execute(f"""CREATE TRIGGER block_{op} BEFORE {op} ON users
                WHEN NEW.key_name='teacher' AND NEW.value_name='password_hash'
                BEGIN SELECT RAISE(ABORT, 'test upgrade failure'); END""")
        before = client.api("GET", "/health")["sessions_active"]
        token = client.login("teacher", old)
        assert stored_hash(db, "teacher") == digest
        assert client.api("GET", PROFILE, token)["user"]["id"] == 2
        assert client.api("GET", "/health")["sessions_active"] == before + 1
        conn.executescript("DROP TRIGGER block_INSERT; DROP TRIGGER block_UPDATE;")


def check_restart(db, admin, new, frozen):
    # 模拟老版本 demo 教师账号：固定盐 SHA-256，缺少状态和创建时间。
    old = password()
    digest = hashlib.sha256(("ai-question-bank-demo-salt-2026" + old).encode()).hexdigest()
    with closing(sqlite3.connect(db)) as conn, conn:
        conn.execute("UPDATE users SET value=? WHERE key_name='teacher' AND value_name='password_hash'",
                     (digest,))
        conn.execute("DELETE FROM users WHERE key_name='teacher' AND value_name IN ('status','created_at')")
    with instance(db) as c:
        path = f"{USERS}/{frozen['id']}"
        assert c.api("GET", path, admin)["user"] == frozen
        with closing(sqlite3.connect(db)) as conn, conn:
            conn.execute("UPDATE users SET value='1' WHERE key_name=? AND value_name='freeze_until'",
                         (frozen["username"],))
        assert c.api("GET", path, admin)["user"]["status"] == "active"
        saved = c.api("GET", USERS + "/3", admin)["user"]
        assert set(saved) == FIELDS
        assert saved["status"] == "disabled" and saved["name"] == DISPLAY
        c.login("student", new, 401)
        c.api("PATCH", USERS + "/3", admin, {"status": "active"})
        c.login("student", expect=401)
        student = c.login("student", new)
        me = c.api("GET", PROFILE, student)["user"]
        assert all(me[key] == value for key, value in EXTRA.items())
        assert not EXTRA.keys() & c.api("GET", "/auth/me", student)["user"].keys()
        c.login("teacher", expect=401)
        assert stored_hash(db, "teacher") == digest
        check_failed_upgrade(c, db, old, digest)
        with instance(db) as other:
            tokens = race(4, lambda i: (c, other)[i % 2].login("teacher", old))
            assert len(set(tokens)) == 4
            for token in tokens:
                assert c.api("GET", PROFILE, token)["user"]["status"] == "active"
        upgraded = stored_hash(db, "teacher")
        assert upgraded.startswith("$argon2id$")
        c.login("teacher", old)
        assert stored_hash(db, "teacher") == upgraded


def main():
    with tempfile.TemporaryDirectory(prefix="accounts-api-") as tmp:
        db = Path(tmp) / "shared.db"
        with instance(db) as a, instance(db) as b:
            admin, student, teacher = a.login("admin"), b.login("student"), a.login("teacher")
            check_access(a, student, teacher)
            new = password()
            current = check_profile(a, b, student, new)
            assert stored_hash(db, "student").startswith("$argon2id$")
            check_atomic_revocation(a, b, db, admin, teacher)
            check_management(a, b, admin)
            frozen = check_freeze(a, b, db, admin)
            marker = check_business_audit(a, b, admin, current, teacher)
            check_races(a, b, admin, new, current)
            check_audit(b, db, admin, [admin, student, teacher, new, current, marker])
        check_restart(db, admin, new, frozen)
        print("PASS: 跨实例资料、改密、重置、禁用、冻结与自动解冻、撤权、并发建号、审计与旧库升级")


if __name__ == "__main__":
    main()
