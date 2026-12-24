#!/usr/bin/env python3
"""Run with python3 -B scripts/test_duplicate_search.py."""
from http.client import HTTPConnection
import json
import secrets
from threading import Thread
import unittest

import duplicate_search as ds


def item(qid, content):
    return {"question_id": qid, "content": content}


class VectorTests(unittest.TestCase):
    def test_math_and_synonyms(self):
        cases = [
            ("求解一元一次方程：2x + 3 = 11", "Solve the linear equation: 2*x + 3 = 11."),
            ("计算 3×12−2²", "Calculate 3*12-2^2."),
            ("请计算２加上４", "Compute 2 + 4."),
            ("求解 x²−2x+1=0", r"Solve x**2 - 2\cdot x + 1 = 0"),
            ("求解 2x 不小于 8", r"Solve 2x \geq 8"),
            ("求三角形面积", "Find the area of a triangle"),
        ]
        for left, right in cases:
            with self.subTest(query=left):
                matches = ds.search(left, [item(17, right)])
                self.assertEqual([17], [result["question_id"] for result in matches])
                self.assertTrue(0.8 <= matches[0]["score"] <= 1)

    def test_distinct_questions(self):
        query = "Solve the linear equation: 2*x + 3 = 11."
        for different in ("求解一元一次方程：2x - 3 = 11", "求解一元一次方程：2x + 3 = 12", "证明勾股定理"):
            self.assertEqual(ds.search(query, [item(1, different)]), [])
        self.assertNotEqual(ds.features("a+3"), ds.features("+3"))
        self.assertNotEqual(ds.features("x+2"), ds.features("2+x"))

    def test_ties_are_stable_and_limited(self):
        candidates = [item(qid, "求三角形面积") for qid in range(30, 0, -1)]
        results = ds.search("求三角形面积", candidates)
        self.assertEqual(list(range(1, 21)), [result["question_id"] for result in results])
        self.assertEqual([], ds.search("求三角形面积", []))
        self.assertEqual([], ds.search("。。。", candidates))


class HTTPTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.token = secrets.token_urlsafe(32)
        cls.server = ds.make_server(0, cls.token)
        cls.thread = Thread(target=cls.server.serve_forever, daemon=True)
        cls.thread.start()

    @classmethod
    def tearDownClass(cls):
        cls.server.shutdown()
        cls.server.server_close()
        cls.thread.join(timeout=2)

    def request(self, payload=None, *, method="POST", path="/semantic", token=None,
                media="application/json", content_length=None):
        headers = {"Content-Type": media}
        if token is None:
            token = self.token
        if token:
            headers["Authorization"] = "Bearer " + token
        if content_length is not None:
            headers["Content-Length"] = str(content_length)
        data = payload if isinstance(payload, bytes) else json.dumps(payload, ensure_ascii=False).encode()
        conn = HTTPConnection(*self.server.server_address, timeout=3)
        try:
            conn.request(method, path, data, headers)
            response = conn.getresponse()
            self.assertEqual(response.getheader("Cache-Control"), "no-store")
            return response.status, json.loads(response.read())
        finally:
            conn.close()

    def test_loopback_and_auth(self):
        self.assertEqual("127.0.0.1", self.server.server_address[0])
        with self.assertRaises(ValueError):
            ds.make_server(0, "")
        for token in ("", secrets.token_urlsafe(32)):
            self.assertEqual(401, self.request(token=token)[0])
            self.assertEqual(401, self.request(method="GET", path="/health", token=token)[0])
        self.assertEqual((200, {"status": "ok"}), self.request(method="GET", path="/health"))

    def test_no_foreign_candidates_or_text_in_response(self):
        query = "Solve the linear equation: 2*x + 3 = 11."
        candidate = "求解一元一次方程：2x + 3 = 11"
        for qid in (11, 92):
            payload = {"query": query, "candidates": [item(qid, candidate), item(18, "历史课练习题")]}
            self.assertEqual((200, {"matches": [{"question_id": qid, "score": 1.0}]}),
                             self.request(payload))
        self.assertEqual((200, {"matches": []}), self.request({"query": query, "candidates": []}))

    def test_wrong_shape_and_limits(self):
        self.assertEqual(404, self.request(path="/wrong")[0])
        self.assertEqual(415, self.request(media="text/plain")[0])
        self.assertEqual(413, self.request(content_length=ds.MAX_BYTES + 1)[0])
        for bad in [b'{"query":"a","query":"b","candidates":[]}', b"\xff", b"null", {}]:
            self.assertEqual(400, self.request(bad)[0])
        for items in ([item(0, "题目")], [item(True, "题目")], [item(1, "")], [item(1, "x" * 65537)],
                      [item(3, "甲"), item(3, "乙")], [item(1, "a") | {"answer": "private"}]):
            self.assertEqual((400, {"error": "invalid_request"}),
                             self.request({"query": "甲", "candidates": items}))


if __name__ == "__main__":
    unittest.main(verbosity=2)
