#!/usr/bin/env python3
"""Local, stateless duplicate_search adapter. Only the caller's candidates are scored."""
import argparse
from collections import Counter
import hmac
from http.server import BaseHTTPRequestHandler, HTTPServer
import json
import math
import os
import re
import unicodedata

MAX_BYTES = 2 * 1024 * 1024
MAX_CANDIDATES = 10000
THRESHOLD = 0.8
MAX_MATCHES = 20

# Literal variants only. Preserve signs, numbers, units, variable names and order.
GROUPS = {
    "": ("请", "试", "下列", "以下", "下面", "的", "这个", "下述",
         "please", "the", "an", "of", "following", "this", "for"),
    "solve": ("求解", "解出", "解", "求出", "求", "计算", "算出", "calculate", "compute", "find", "evaluate"),
    "equation": ("方程式", "方程", "equations"),
    "linear": ("一元一次", "线性"),
    "quadratic": ("一元二次", "二次"),
    "simplify": ("化简", "简化"),
    "prove": ("证明", "证实", "show"),
    "triangle": ("三角形", "triangles"),
    "circle": ("圆形", "圆", "circles"),
    "rectangle": ("长方形", "矩形", "rectangles"),
    "area": ("面积",),
    "perimeter": ("周长",),
    "volume": ("体积",),
    "radius": ("半径",),
    "diameter": ("直径",),
    "mean": ("平均数", "平均值", "average"),
    "derivative": ("导数", "微商"),
    "+": ("加上", "加", "plus"),
    "-": ("减去", "减", "minus", "−"),
    "*": ("乘以", "乘", "×", "·", "⋅", "times", r"\times", r"\cdot"),
    "/": ("除以", "÷", r"\div"),
    "=": ("等于", "equals"),
    ">=": ("≥", r"\geq", r"\ge", "大于等于", "不小于"),
    "<=": ("≤", r"\leq", r"\le", "小于等于", "不大于"),
    "!=": ("≠", r"\ne", r"\neq", "不等于"),
    ">": ("大于",),
    "<": ("小于",),
    "^": ("**",),
    "(": ("{",),
    ")": ("}",),
    "π": (r"\pi", "pi"),
    "sqrt": ("√", r"\sqrt"),
}
ALIASES = {variant: canonical for canonical, variants in GROUPS.items() for variant in variants}
# Prefer longer Chinese phrases. Match Latin words as complete tokens before lookup.
PHRASES = sorted((k for k in ALIASES if not k.isascii() or not k.isalpha()), key=len, reverse=True)
TOKEN = re.compile("|".join(map(re.escape, PHRASES)) +
                   r"|>=|<=|!=|\d+(?:\.\d+)?|[a-z]+|[^\W_]|[+\-*/^=><()%_!]")
SUPERSCRIPT = str.maketrans("⁰¹²³⁴⁵⁶⁷⁸⁹", "0123456789")


def features(text):
    """Word/character unigrams and adjacent pairs, including mathematical operators."""
    text = re.sub(r"[⁰¹²³⁴⁵⁶⁷⁸⁹]+", lambda m: "^" + m[0].translate(SUPERSCRIPT), text)
    text = unicodedata.normalize("NFKC", text).casefold()
    tokens = []
    for token in TOKEN.findall(text):
        word = ALIASES.get(token, token)
        if not word:
            continue
        if word in {"circle", "triangle", "rectangle"} and tokens and tokens[-1] == "a":
            tokens.pop()  # English article, but keep the variable a in expressions.
        # 2x, 2*x, 2×x and 2\cdot x share a representation.
        if (len(word) == 1 and word.isascii() and word.isalpha()
                and tokens and tokens[-1][0].isdigit()):
            tokens.append("*")
        tokens.append(word)
    vector = Counter(tokens)
    vector.update(zip(tokens, tokens[1:]))
    return vector


def search(query, candidates):
    """Sublinear term frequency, smoothed IDF and cosine over this request only."""
    query_terms = features(query)
    if not query_terms or not candidates:
        return []
    documents = [(q["question_id"], features(q["content"])) for q in candidates]
    df = Counter(query_terms.keys())
    for _, terms in documents:
        df.update(terms.keys())
    idf = {term: 1 + math.log((len(documents) + 2) / (count + 1))
           for term, count in df.items()}

    def weights(terms):
        vector = {}
        for term, count in terms.items():
            value = (1 + math.log(count)) * idf[term]
            # Keep mathematical adjacency important, but allow differing word
            # order in e.g. "area of the triangle" and "三角形的面积".
            if isinstance(term, tuple) and all(len(w) > 1 and w.isalpha() for w in term):
                value *= 0.35
            elif isinstance(term, str) and (term[0].isdigit() or term in {"+", "-", "=", "<", ">"}):
                value *= 1.6
            vector[term] = value
        return vector

    def norm(vector):
        return math.sqrt(sum(x * x for x in vector.values()))

    q = weights(query_terms)
    qnorm = norm(q)
    results = []
    for qid, terms in documents:
        if not terms:
            continue
        v = weights(terms)
        dot = sum(value * q.get(term, 0) for term, value in v.items())
        score = min(1.0, dot / (qnorm * norm(v)))
        if score >= THRESHOLD:
            results.append({"question_id": qid, "score": round(score, 6)})
    results.sort(key=lambda match: (-match["score"], match["question_id"]))
    return results[:MAX_MATCHES]


def unique_keys(pairs):
    result = dict(pairs)
    if len(result) != len(pairs):
        raise ValueError("duplicate key")
    return result


def parse_request(raw):
    def valid_text(value):
        return (isinstance(value, str) and value.strip() and "\0" not in value
                and len(value.encode("utf-8")) <= 65536)

    data = json.loads(raw.decode("utf-8"), object_pairs_hook=unique_keys)
    if not isinstance(data, dict) or data.keys() != {"query", "candidates"}:
        raise ValueError("bad shape")
    items = data["candidates"]
    if not valid_text(data["query"]) or not isinstance(items, list) or len(items) > MAX_CANDIDATES:
        raise ValueError("bad request")
    seen = set()
    for item in items:
        if not isinstance(item, dict) or item.keys() != {"question_id", "content"}:
            raise ValueError("bad candidate")
        qid = item["question_id"]
        if type(qid) is not int or not 0 < qid <= 2147483647 or qid in seen or not valid_text(item["content"]):
            raise ValueError("bad candidate")
        seen.add(qid)
    return data["query"], items


class Handler(BaseHTTPRequestHandler):
    timeout = 2

    def log_message(self, *args):
        pass  # No questions, credentials, paths or requests in logs.

    def reply(self, status, data):
        raw = json.dumps(data, separators=(",", ":")).encode()
        self.send_response(status)
        self.send_header("Content-Type", "application/json")
        self.send_header("Cache-Control", "no-store")
        self.send_header("Content-Length", str(len(raw)))
        self.end_headers()
        self.wfile.write(raw)

    def authorized(self):
        values = self.headers.get_all("Authorization", [])
        return len(values) == 1 and hmac.compare_digest(values[0].encode("latin1"), self.server.bearer)

    def do_GET(self):
        if not self.authorized():
            return self.reply(401, {"error": "unauthorized"})
        if self.path != "/health":
            return self.reply(404, {"error": "not_found"})
        self.reply(200, {"status": "ok"})

    def do_POST(self):
        if not self.authorized():
            return self.reply(401, {"error": "unauthorized"})
        if self.path != "/semantic":
            return self.reply(404, {"error": "not_found"})
        if self.headers.get_content_type() != "application/json":
            return self.reply(415, {"error": "json_required"})
        lengths = self.headers.get_all("Content-Length", [])
        if ("Transfer-Encoding" in self.headers or len(lengths) != 1
                or not re.fullmatch(r"[0-9]{1,10}", lengths[0])):
            return self.reply(400, {"error": "invalid_length"})
        length = int(lengths[0])
        if length > MAX_BYTES:
            return self.reply(413, {"error": "too_large"})
        try:
            raw = self.rfile.read(length)
            if len(raw) != length:
                raise ValueError("incomplete body")
            query, items = parse_request(raw)
        except (ValueError, RecursionError, TimeoutError):
            return self.reply(400, {"error": "invalid_request"})
        self.reply(200, {"matches": search(query, items)})


def make_server(port, token):
    if not re.fullmatch(r"[!-~]{32,256}", token):
        raise ValueError("AI_DUPLICATE_TOKEN 须为 32 至 256 个非空格可打印 ASCII 字符")
    server = HTTPServer(("127.0.0.1", port), Handler)
    server.bearer = ("Bearer " + token).encode("ascii")
    return server


def main():
    parser = argparse.ArgumentParser(description="仅监听本机的题干文本向量查重服务")
    parser.add_argument("--port", default=18349, type=int)
    args = parser.parse_args()
    if not 1 <= args.port <= 65535:
        parser.error("端口超出范围")
    try:
        token = os.getenv("AI_DUPLICATE_TOKEN", os.getenv("DUPLICATE_SEARCH_TOKEN", ""))
        server = make_server(args.port, token)
    except ValueError as error:
        parser.error(str(error))
    with server:
        print(f"duplicate_search listening on 127.0.0.1:{server.server_port}", flush=True)
        try:
            server.serve_forever()
        except KeyboardInterrupt:
            pass


if __name__ == "__main__":
    main()
