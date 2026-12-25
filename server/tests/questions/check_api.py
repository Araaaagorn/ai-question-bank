#!/usr/bin/env python3
"""题目接口回归：真实 HTTP + JSON 结构验证，不依赖 grep 匹配。"""
import json
import os
import sys
from pathlib import Path
from urllib.error import HTTPError
from urllib.parse import urlencode
from urllib.request import Request, urlopen

# 强制直连 localhost，绕过系统代理对 127.0.0.1 的重定向
import urllib.request
proxy_handler = urllib.request.ProxyHandler({})
urllib.request.install_opener(urllib.request.build_opener(proxy_handler))

base = "http://127.0.0.1:" + os.getenv("TEST_PORT", "8099")

def request(path, token=None, method="GET", data=None):
    headers = {}
    if token is not None:
        headers["Authorization"] = "Bearer " + token
    if data is not None:
        headers["Content-Type"] = "application/json"
        data = json.dumps(data).encode()
    req = Request(base + path, data=data, headers=headers, method=method)
    try:
        response = urlopen(req, timeout=5)
    except HTTPError as error:
        response = error
    with response:
        assert response.headers.get_content_type() == "application/json"
        return response.status, json.loads(response.read()), response.headers

def login(username):
    password = os.getenv("DEMO_" + username.upper() + "_PW", username + "123")
    status, body, _ = request("/api/v1/auth/login", method="POST",
                              data={"username": username, "password": password})
    assert status == 200, "登录失败"
    assert isinstance(body["token"], str) and body["token"]
    return body["token"]

def check_question(question):
    assert set(question) == {"id", "content", "options", "answer", "analysis",
                             "knowledge_points", "type", "status"}
    assert isinstance(question["id"], int) and question["id"] > 0
    for key in ("content", "answer", "analysis"):
        assert isinstance(question[key], str) and question[key]
    assert isinstance(question["knowledge_points"], list)
    assert question["knowledge_points"]
    assert all(isinstance(point, str) and point for point in question["knowledge_points"])
    assert isinstance(question["options"], list)
    assert question["type"] in ("single_choice", "short_answer")
    if question["type"] == "single_choice":
        assert len(question["options"]) == 4
        assert all(set(option) == {"label", "text"} for option in question["options"])
        assert all(isinstance(option["text"], str) and option["text"]
                   for option in question["options"])
        assert question["answer"] in {option["label"] for option in question["options"]}
    else:
        assert question["options"] == []

def list_questions(token):
    status, body, _ = request("/api/v1/questions", token)
    assert status == 200
    assert set(body) == {"questions"}
    return body["questions"]

def questions_with_status(token, status):
    status_code, body, _ = request("/api/v1/questions?status=" + status, token)
    assert status_code == 200
    assert set(body) == {"questions"}
    return body["questions"]

def register(username, password, role):
    status, body, _ = request("/api/v1/auth/register", method="POST", data={
        "username": username, "password": password,
        "confirm_password": password, "role": role,
    })
    assert status == 201, (status, body)
    assert isinstance(body["token"], str) and body["token"]
    return body["token"]

mode = sys.argv[1]
if mode == "list":
    admin_questions = list_questions(login("admin"))
    student_token = login("student")
    assert list_questions(student_token) == admin_questions
    assert len(admin_questions) == 5
    ids = [question["id"] for question in admin_questions]
    assert ids == sorted(set(ids))
    for question in admin_questions:
        check_question(question)
    status, body, _ = request("/api/v1/questions?page=1&search=ignored", student_token)
    assert status == 200 and body["questions"] == admin_questions
    print("PASS: admin/student 全量列表、字段结构、中文、题型与旧契约兼容")
elif mode == "detail":
    token = login("student")
    questions = list_questions(token)
    for question in questions:
        status, body, _ = request("/api/v1/questions/" + str(question["id"]), token)
        assert status == 200 and body == {"question": question}
    missing = str(max(question["id"] for question in questions) + 10000)
    for invalid in (missing, "0", "-1", "abc", "1.5", "%2B1", "1/extra", "",
                    "9223372036854775808", "1%20OR%201=1"):
        status, body, _ = request("/api/v1/questions/" + invalid, token)
        assert status == 404, (invalid, status)
        assert set(body) == {"error"} and isinstance(body["error"], str)
    print("PASS: 全部详情与列表一致；不存在、非法、溢出 ID 返回 JSON 404")
elif mode == "access":
    for path in ("/api/v1/questions", "/api/v1/questions/1"):
        for token in (None, "invalid-token"):
            status, body, _ = request(path, token)
            assert status == 401 and set(body) == {"error"}
    token = login("admin")
    for method in ("PATCH", "OPTIONS"):
        status, body, headers = request("/api/v1/questions", token, method=method)
        assert status == 405 and set(body) == {"error"}
        assert headers["Allow"] == "GET, POST, PUT, DELETE"
    status, _, _ = request("/api/v1/questionsXYZ", token)
    assert status == 404
    status, _, _ = request("/api/v1/auth/logout", token, method="POST")
    assert status == 200
    status, body, _ = request("/api/v1/questions", token)
    assert status == 401 and set(body) == {"error"}
    print("PASS: 缺失/无效/登出 token 返回 401；不支持的方法返回 405 + Allow")
elif mode == "storage_error":
    token = login("student")
    database = Path(os.environ["DATABASE_PATH"])
    backup = database.with_name(database.name + ".questions-backup")
    assert database.is_file() and not backup.exists()
    database.rename(backup)
    try:
        for path in ("/api/v1/questions", "/api/v1/questions/1"):
            status, body, _ = request(path, token)
            assert status == 500 and set(body) == {"error"}
        assert not database.exists(), "读接口不应偷偷创建空数据库"
    finally:
        backup.rename(database)
    assert len(list_questions(token)) == 5
    print("PASS: 数据库不可读返回 JSON 500；恢复后接口正常")
elif mode == "create":
    token = login("admin")
    created = []

    def make_question(payload):
        status, body, _ = request("/api/v1/questions", token, method="POST", data=payload)
        assert status == 201, (status, payload)
        question = body["question"]
        check_question(question)
        created.append(question["id"])
        return question

    before = list_questions(token)
    single = make_question({
        "content": "新增单选题：2 + 2 = ?",
        "type": "single_choice",
        "options": [{"label": "A", "text": "3"}, {"label": "B", "text": "4"},
                    {"label": "C", "text": "5"}, {"label": "D", "text": "6"}],
        "answer": "B",
        "analysis": "2 + 2 = 4。",
        "knowledge_points": ["加法"],
    })
    assert single["content"] == "新增单选题：2 + 2 = ?"
    assert single["type"] == "single_choice" and single["answer"] == "B"
    assert single["id"] not in {q["id"] for q in before}
    assert len(list_questions(token)) == len(before) + 1

    short = make_question({
        "content": "新增简答题：简述牛顿第一定律。",
        "type": "short_answer",
        "options": [],
        "answer": "惯性定律",
        "analysis": "物体在不受外力时保持静止或匀速直线运动。",
        "knowledge_points": ["力学"],
    })
    assert short["type"] == "short_answer"
    assert short["options"] == [] and short["answer"] == "惯性定律"

    # 非法负载 → 400
    bad_payloads = [
        {"type": "single_choice", "options": [{"label": "A", "text": "1"}], "answer": "A"},      # 缺 content
        {"content": "x", "type": "essay", "answer": "y"},                                         # type 非法
        {"content": "x", "type": "single_choice", "answer": "A"},                                 # 缺 options
        {"content": "x", "type": "single_choice", "options": [], "answer": "A"},                  # 空选项
        {"content": "x", "type": "single_choice",
         "options": [{"label": "A", "text": "1"}, {"label": "B", "text": "2"}], "answer": "C"},   # answer 不在选项
        {"content": "x", "type": "short_answer",
         "options": [{"label": "A", "text": "1"}], "answer": "y"},                                # 简答带选项
        {"content": "x", "type": "single_choice",
         "options": [{"label": "", "text": "1"}, {"label": "B", "text": "2"}], "answer": "B"},    # 空 label
        {"content": "x", "type": "single_choice", "options": "not-array", "answer": "A"},         # options 非数组
    ]
    for payload in bad_payloads:
        status, body, _ = request("/api/v1/questions", token, method="POST", data=payload)
        assert status == 400, (status, payload)
        assert set(body) == {"error"}
    status, body, _ = request("/api/v1/questions", token, method="POST", data={})
    assert status == 400

    # 清理创建的题目，保持共享测试库干净
    for qid in created:
        status, _, _ = request("/api/v1/questions/" + str(qid), token, method="DELETE")
        assert status == 200
    assert len(list_questions(token)) == len(before)
    print("PASS: 创建 single_choice/short_answer 成功；非法负载 400；用例自清理")
elif mode == "update":
    token = login("admin")
    status, body, _ = request("/api/v1/questions", token, method="POST", data={
        "content": "待更新题：1+1=?",
        "type": "single_choice",
        "options": [{"label": "A", "text": "1"}, {"label": "B", "text": "2"},
                    {"label": "C", "text": "3"}, {"label": "D", "text": "4"}],
        "answer": "B",
        "knowledge_points": ["加法"],
    })
    assert status == 201
    qid = body["question"]["id"]
    try:
        # 部分更新：只改 answer 与 analysis，其余字段保留
        status, body, _ = request("/api/v1/questions/" + str(qid), token, method="PUT",
                                  data={"answer": "D", "analysis": "新解析"})
        assert status == 200
        question = body["question"]
        assert question["id"] == qid
        assert question["answer"] == "D"
        assert question["analysis"] == "新解析"
        assert question["content"] == "待更新题：1+1=?"
        assert question["type"] == "single_choice"
        assert len(question["options"]) == 4
        # 整体改题型 → short_answer（options 必须为空）
        status, body, _ = request("/api/v1/questions/" + str(qid), token, method="PUT",
                                  data={"type": "short_answer", "options": [], "answer": "2"})
        assert status == 200 and body["question"]["type"] == "short_answer"
        assert body["question"]["options"] == []
        # 错误路径
        status, _, _ = request("/api/v1/questions/999999", token, method="PUT",
                               data={"content": "x"})
        assert status == 404
        status, _, _ = request("/api/v1/questions/" + str(qid), token, method="PUT", data={})
        assert status == 400
        # 一致性：answer 不在新选项 → 400
        status, _, _ = request("/api/v1/questions/" + str(qid), token, method="PUT",
                               data={"type": "single_choice",
                                     "options": [{"label": "A", "text": "1"},
                                                 {"label": "B", "text": "2"}],
                                     "answer": "Z"})
        assert status == 400
    finally:
        status, _, _ = request("/api/v1/questions/" + str(qid), token, method="DELETE")
        assert status == 200
    print("PASS: 部分更新保留未传字段；跨字段一致性校验；404/400 错误路径")
elif mode == "delete":
    token = login("admin")
    created = []
    try:
        for content in ("待删题1", "待删题2"):
            status, body, _ = request("/api/v1/questions", token, method="POST", data={
                "content": content, "type": "short_answer", "options": [],
                "answer": "答案", "knowledge_points": ["测试"],
            })
            assert status == 201
            created.append(body["question"]["id"])
        qid = created[0]
        before = list_questions(token)
        status, body, _ = request("/api/v1/questions/" + str(qid), token, method="DELETE")
        assert status == 200 and body == {"status": "ok"}
        status, _, _ = request("/api/v1/questions/" + str(qid), token)
        assert status == 404
        after = list_questions(token)
        assert len(after) == len(before) - 1
        assert qid not in {q["id"] for q in after}
        # 重复删除 → 404；非法 id → 404
        status, _, _ = request("/api/v1/questions/" + str(qid), token, method="DELETE")
        assert status == 404
        for invalid in ("0", "-1", "abc"):
            status, _, _ = request("/api/v1/questions/" + invalid, token, method="DELETE")
            assert status == 404
    finally:
        for qid in created:
            request("/api/v1/questions/" + str(qid), token, method="DELETE")
    print("PASS: 删除后不可读、列表减一、重复删除/非法 id 404；用例自清理")
elif mode == "permission":
    student = login("student")
    teacher = login("teacher")
    # student 仍不能 PUT/DELETE（403，权限检查先于 id 存在性）
    for method, path in (("PUT", "/api/v1/questions/1"),
                         ("DELETE", "/api/v1/questions/1")):
        status, body, _ = request(path, student, method=method,
                                  data={"content": "x", "type": "short_answer",
                                        "options": [], "answer": "y"})
        assert status == 403, (method, status)
        assert set(body) == {"error"}
    # student 现在可新增，但进入待审核（status=pending）
    status, body, _ = request("/api/v1/questions", student, method="POST", data={
        "content": "学生提交待审题", "type": "short_answer", "options": [],
        "answer": "ok", "analysis": "解析", "knowledge_points": ["权限"],
    })
    assert status == 201, status
    pending_id = body["question"]["id"]
    assert body["question"]["status"] == "pending"
    # student 不能审核（403）
    status, _, _ = request("/api/v1/questions/" + str(pending_id) + "/review",
                           student, method="POST", data={"action": "approve"})
    assert status == 403
    # 清理：教师删除该待审题
    status, _, _ = request("/api/v1/questions/" + str(pending_id), teacher, method="DELETE")
    assert status == 200
    # teacher 可创建（直接 active）与删除
    status, body, _ = request("/api/v1/questions", teacher, method="POST", data={
        "content": "teacher 创建题", "type": "short_answer", "options": [],
        "answer": "ok", "knowledge_points": ["权限"],
    })
    assert status == 201 and body["question"]["status"] == "active"
    qid = body["question"]["id"]
    status, _, _ = request("/api/v1/questions/" + str(qid), teacher, method="DELETE")
    assert status == 200
    # 未登录 → 401
    status, _, _ = request("/api/v1/questions", method="POST",
                           data={"content": "x", "type": "short_answer",
                                 "options": [], "answer": "y"})
    assert status == 401
    print("PASS: student 新增进待审、不能改删/审核；teacher 直接生效；未登录 401")
elif mode == "review":
    student = login("student")
    teacher = login("teacher")
    admin = login("admin")
    other = register("student2", "student2123", "student")
    baseline = list_questions(admin)

    def ids(questions):
        return {q["id"] for q in questions}

    def submit_student(content):
        status, body, _ = request("/api/v1/questions", student, method="POST", data={
            "content": content, "type": "short_answer", "options": [],
            "answer": "答案", "analysis": "解析", "knowledge_points": ["审核"],
        })
        assert status == 201, status
        assert body["question"]["status"] == "pending"
        return body["question"]["id"]

    pid = submit_student("待审核题-通过")
    rid = submit_student("待审核题-拒绝")
    edit_id = submit_student("待审核题-先改后过")

    # ── 学生提交（未审核，pending）的可见性 ──
    # 题目列表（默认 active）：学生视角看不到
    active_ids = ids(list_questions(student))
    assert pid not in active_ids and rid not in active_ids and edit_id not in active_ids
    assert len(active_ids) == len(baseline)
    # 待审核列表（?status=pending）：学生 403；教师能看到
    status, _, _ = request("/api/v1/questions?status=pending", student)
    assert status == 403
    pending_ids = ids(questions_with_status(teacher, "pending"))
    assert pid in pending_ids and rid in pending_ids and edit_id in pending_ids
    # 非法 status 值：教师 400（已通过权限检查）；学生 403（权限检查优先）
    status, _, _ = request("/api/v1/questions?status=bogus", teacher)
    assert status == 400
    status, _, _ = request("/api/v1/questions?status=bogus", student)
    assert status == 403

    # ── 详情收口：非 active 仅提交人本人/教师/管理员可读，他人 404 ──
    status, body, _ = request("/api/v1/questions/" + str(pid), student)
    assert status == 200 and body["question"]["status"] == "pending"
    status, _, _ = request("/api/v1/questions/" + str(pid), other)
    assert status == 404
    status, _, _ = request("/api/v1/questions/" + str(pid), teacher)
    assert status == 200

    # ── 教师提交直接生效（active），不进待审核 ──
    status, body, _ = request("/api/v1/questions", teacher, method="POST", data={
        "content": "教师直接生效题", "type": "short_answer", "options": [],
        "answer": "答案", "knowledge_points": ["审核"],
    })
    assert status == 201 and body["question"]["status"] == "active"
    tid = body["question"]["id"]
    assert tid in ids(list_questions(teacher))                          # 题目列表可见
    assert tid not in ids(questions_with_status(teacher, "pending"))     # 待审核列表不可见

    # ── 教师先 PUT 修改待审题、再 approve：修改应保留 ──
    status, body, _ = request("/api/v1/questions/" + str(edit_id), teacher, method="PUT",
                              data={"content": "待审核题-已修改", "answer": "新答案"})
    assert status == 200 and body["question"]["status"] == "pending"
    assert body["question"]["content"] == "待审核题-已修改"
    status, body, _ = request("/api/v1/questions/" + str(edit_id) + "/review",
                              teacher, method="POST", data={"action": "approve"})
    assert status == 200 and body["question"]["status"] == "active"
    assert body["question"]["content"] == "待审核题-已修改"
    assert body["question"]["answer"] == "新答案"

    # 非法 action / 缺 action → 400
    for payload in ({}, {"action": "ok"}):
        status, _, _ = request("/api/v1/questions/" + str(pid) + "/review",
                               teacher, method="POST", data=payload)
        assert status == 400, (payload, status)

    # 审核仅 teacher：admin 审核 → 403
    status, _, _ = request("/api/v1/questions/" + str(pid) + "/review",
                           admin, method="POST", data={"action": "approve"})
    assert status == 403

    # ── 通过 pid ──
    status, body, _ = request("/api/v1/questions/" + str(pid) + "/review",
                              teacher, method="POST", data={"action": "approve"})
    assert status == 200 and body["question"]["status"] == "active"
    # 通过后：题目列表可见，待审核列表不可见
    assert pid in ids(list_questions(teacher))
    assert pid not in ids(questions_with_status(teacher, "pending"))
    # 通过后为 active：详情对所有人可见
    status, _, _ = request("/api/v1/questions/" + str(pid), other)
    assert status == 200

    # ── 拒绝 rid ──
    status, body, _ = request("/api/v1/questions/" + str(rid) + "/review",
                              teacher, method="POST", data={"action": "reject"})
    assert status == 200 and body["question"]["status"] == "rejected"
    # 拒绝后：题目列表不可见、待审核列表不可见、rejected 列表可见
    assert rid not in ids(list_questions(teacher))
    assert rid not in ids(questions_with_status(teacher, "pending"))
    assert rid in ids(questions_with_status(teacher, "rejected"))
    # rejected 终态详情：提交人本人可读，他人 404
    status, body, _ = request("/api/v1/questions/" + str(rid), student)
    assert status == 200 and body["question"]["status"] == "rejected"
    status, _, _ = request("/api/v1/questions/" + str(rid), other)
    assert status == 404

    # 已审核题目不能再审（409）
    status, _, _ = request("/api/v1/questions/" + str(pid) + "/review",
                           teacher, method="POST", data={"action": "approve"})
    assert status == 409

    # 不存在/非法 id → 404；active 题目审核 → 409
    status, _, _ = request("/api/v1/questions/999999/review", teacher,
                           method="POST", data={"action": "approve"})
    assert status == 404
    status, _, _ = request("/api/v1/questions/abc/review", teacher,
                           method="POST", data={"action": "approve"})
    assert status == 404
    status, _, _ = request("/api/v1/questions/1/review", teacher,
                           method="POST", data={"action": "approve"})
    assert status == 409

    # 清理（管理员删除 pid/rid/edit_id/tid）
    for qid in (pid, rid, edit_id, tid):
        status, _, _ = request("/api/v1/questions/" + str(qid), admin, method="DELETE")
        assert status == 200
    assert len(list_questions(admin)) == len(baseline)
    print("PASS: 提交/审核各阶段在列表与详情的可见性、越权收口正确")
elif mode == "import":
    teacher = login("teacher")
    student = login("student")
    baseline = list_questions(teacher)
    created = []

    # 标题分题 markdown：5 题，混用 **加粗**/【】/裸词标记、A./A、分隔、多分隔符知识点、忽略难度
    five = """## 1. 导入单选：2 + 2 = ?
A. 3
B. 4
C. 5
D. 6
**答案：B**
**解析：基础加法运算。**
**知识点：加法，口算**
**难度：简单**

## 2. 导入单选：3 × 3 = ?
A、6
B、7
C、9
D、12
【答案】C

## 3. 导入简答：水的化学式是什么？
答案：H2O
解析：两个氢原子和一个氧原子。
知识点：化学式

## 4. 导入单选：光在真空中的速度约为？
A. 3×10^8 m/s
B. 3×10^6 m/s
答案：A

## 5. 导入简答：简述牛顿第一定律。
【答案】物体在不受外力时保持静止或匀速直线运动状态
【解析】惯性定律。
【知识点】力学；牛顿定律"""

    def do_import(payload, token=teacher):
        return request("/api/v1/questions/import", token, method="POST", data=payload)

    # ── dry_run：只解析校验不写库 ──
    status, body, _ = do_import({"format": "markdown", "text": five, "dry_run": True})
    assert status == 200, (status, body)
    assert body["dry_run"] is True and body["imported"] == 5 and body["failed"] == 0
    assert len(body["results"]) == 5
    for i, entry in enumerate(body["results"], 1):
        assert entry["index"] == i and entry["status"] == "ok"
        assert "question_id" not in entry
        check_question_fields = set(entry["question"]) == {
            "content", "type", "answer", "analysis", "options", "knowledge_points"}
        assert check_question_fields, entry
    first = body["results"][0]["question"]
    assert first["content"] == "1. 导入单选：2 + 2 = ?"
    assert first["type"] == "single_choice" and first["answer"] == "B"
    assert len(first["options"]) == 4 and first["options"][1] == {"label": "B", "text": "4"}
    assert first["knowledge_points"] == ["加法", "口算"]
    assert "难度" not in first["content"]
    second = body["results"][1]["question"]
    assert second["answer"] == "C" and second["analysis"] == ""
    assert second["options"][0] == {"label": "A", "text": "6"}
    fifth = body["results"][4]["question"]
    assert fifth["type"] == "short_answer" and fifth["options"] == []
    assert fifth["knowledge_points"] == ["力学", "牛顿定律"]
    assert len(list_questions(teacher)) == len(baseline), "dry_run 不应写库"

    try:
        # ── 真实导入（dry_run 缺省=false）→ 201 ──
        status, body, _ = do_import({"format": "markdown", "text": five})
        assert status == 201, (status, body)
        assert "dry_run" not in body
        assert body["imported"] == 5 and body["failed"] == 0
        ids = [entry["question_id"] for entry in body["results"]]
        assert len(set(ids)) == 5 and all(isinstance(i, int) and i > 0 for i in ids)
        assert all(entry["status"] == "ok" for entry in body["results"])
        created.extend(ids)
        after = list_questions(teacher)
        assert len(after) == len(baseline) + 5
        by_id = {q["id"]: q for q in after}
        for qid in ids:
            assert by_id[qid]["status"] == "active"
        # 完整结构校验跑带知识点的题（2/4 题无知识点标记，空数组合法）
        for i in (0, 2, 4):
            check_question(by_id[ids[i]])
        assert by_id[ids[0]]["content"] == "1. 导入单选：2 + 2 = ?"
        assert by_id[ids[1]]["knowledge_points"] == []
        assert by_id[ids[4]]["knowledge_points"] == ["力学", "牛顿定律"]

        # ── 部分失败隔离：第 3 题缺答案，其余 4 题入库 ──
        partial = five.replace("答案：H2O\n", "")
        status, body, _ = do_import({"format": "markdown", "text": partial})
        assert status == 201, (status, body)
        assert body["imported"] == 4 and body["failed"] == 1
        bad = body["results"][2]
        assert bad["index"] == 3 and bad["status"] == "error"
        assert "answer" in bad["reason"]
        good = [e["question_id"] for e in body["results"] if e["status"] == "ok"]
        assert len(good) == 4
        created.extend(good)

        # ── 空行分题（无标题 markdown）与 text 格式 ──
        blank_mode = "简答甲：1+0=？\n答案：1\n\n简答乙：2+0=？\n答案：2"
        status, body, _ = do_import({"format": "markdown", "text": blank_mode})
        assert status == 201 and body["imported"] == 2, (status, body)
        created.extend(e["question_id"] for e in body["results"])
        status, body, _ = do_import({"format": "text",
                                     "text": "简答丙：0+1=？\n【答案】1"})
        assert status == 201 and body["imported"] == 1, (status, body)
        created.extend(e["question_id"] for e in body["results"])

        # ── 权限与方法 ──
        status, body, _ = do_import({"format": "markdown", "text": five}, token=student)
        assert status == 403, status
        status, body, _ = do_import({"format": "markdown", "text": five}, token=None)
        assert status == 401, status
        status, body, headers = request("/api/v1/questions/import", teacher, method="GET")
        assert status == 405, status

        # ── 请求级 400：字段缺失/非法、格式不支持、空文本、解析为空 ──
        bad_payloads = [
            {"text": five},                                     # 缺 format
            {"format": "markdown"},                             # 缺 text
            {"format": "word", "text": five},                   # format 不支持
            {"format": "latex", "text": five},                  # 缺少 question 环境
            {"format": "markdown", "text": ""},                 # 空 text
            {"format": "markdown", "text": "  \n \n\t "},       # 全空白，解析为零题
            {"format": "markdown", "text": five, "extra": 1},   # 未允许字段
            {"format": "markdown", "text": five, "dry_run": "yes"},  # dry_run 非布尔
            {"format": 1, "text": five},                        # format 非字符串
        ]
        for payload in bad_payloads:
            status, body, _ = do_import(payload)
            assert status == 400, (status, payload)
        assert len(list_questions(teacher)) == len(baseline) + len(created), "400 不应写库"
    finally:
        for qid in created:
            status, _, _ = request("/api/v1/questions/" + str(qid), teacher, method="DELETE")
            assert status == 200, qid
    assert len(list_questions(teacher)) == len(baseline)
    print("PASS: dry_run 不写库；标题/空行分题；标记与选项解析；部分失败隔离；"
          "权限 401/403/405；请求级 400；用例自清理")
elif mode == "filters":
    teacher, student = login("teacher"), login("student")
    baseline = list_questions(teacher)
    created = []
    path = "/api/v1/questions"
    text = r"""\documentclass{article}
\begin{question}
求 $2^3$。

答案：8
解析：标记-Q2
标签：新题，测试
知识点：指数，基础
难度：2
\end{question}
\begin{question}
标记-Q2 求 $3^2$。
答案：9
标签：新题
知识点：指数
难度：3
\end{question}"""

    def search(expected=200, **params):
        status, body, _ = request(path + "?" + urlencode(params), student)
        assert status == expected, (status, body, params)
        return body

    try:
        payload = {"format": "latex", "text": text, "dry_run": True}
        status, body, _ = request(path + "/import", teacher, "POST", payload)
        assert status == 200 and body["imported"] == 2, body
        assert body["results"][0]["question"]["tags"] == ["新题", "测试"]
        assert list_questions(teacher) == baseline
        for invalid in [text[:-16], text + "\n\\end{question}", "\\begin{question}\n" + text]:
            status, _, _ = request(path + "/import", teacher, "POST", {**payload, "text": invalid})
            assert status == 400
        status, body, _ = request(path + "/import", teacher, "POST", {**payload, "dry_run": False})
        assert status == 201 and body["imported"] == 2, body
        created.extend(r["question_id"] for r in body["results"])
        result = search(keyword="标记-Q2", page_size=1, sort="-id")
        assert result["total"] == 2 and result["questions"][0]["id"] == created[1], result
        result = search(keyword="标记-Q2", type="short_answer", knowledge_point="基础,指数",
                        tags="测试,新题", difficulty=2, page_size=500)
        assert result["total"] == 1 and result["page_size"] == 100 and result["page"] == 1
        assert result["questions"][0]["id"] == created[0]
        assert not search(tags="新", keyword="标记-Q2")["questions"]
        assert not search(page=2147483647, page_size=100)["questions"]
        search(403, status="pending", keyword="标记-Q2")
        for invalid in ({"page": 0}, {"page_size": "-1"}, {"page": "a"}, {"sort": "x"},
                        {"type": "x"}, {"difficulty": 6}, {"difficulty": 0}):
            search(400, **invalid)
        target = path + "/" + str(created[0])
        for invalid in ({"difficulty": 2.5}, {"tags": [1]}, {"tags": [""]}):
            assert request(target, teacher, "PUT", invalid)[0] == 400
        status, body, _ = request(target, teacher, "PUT", {"content": "新题干"})
        assert status == 200 and body["question"]["difficulty"] == 2
        status, body, _ = request(target, teacher, "PUT", {"difficulty": None, "tags": []})
        assert status == 200 and not body["question"]["tags"] and body["question"]["difficulty"] is None
        assert search(keyword="标记-Q2", tags="新题")["total"] == 1
    finally:
        for qid in created:
            assert request(path + "/" + str(qid), teacher, "DELETE")[0] == 200
    assert list_questions(teacher) == baseline
    print("PASS: LaTeX 配对、标签、难度、权限与筛选分页")
else:
    raise ValueError(mode)
