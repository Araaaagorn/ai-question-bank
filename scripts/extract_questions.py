#!/usr/bin/env python3
"""离线提取 Word、PDF 和图片中的题目，输出需人工校对的 Markdown。"""
import argparse
import os
from pathlib import Path
import re
import subprocess
import sys
from xml.etree import ElementTree
from zipfile import ZipFile, BadZipFile

MIB = 1024 * 1024
MAX_PAGES = 30
NUMBER = re.compile(r"^(?:第\s*\d+\s*题[：:]?|\d+\s*[.、．](?!\d)|#{1,6}\s+)")
ANSWER = re.compile(r"^(?:【答案】|答案\s*[：:])\s*(.*)")
MARKER = re.compile(r"^(?:【(?:答案|解析|知识点|标签|难度)】|(?:答案|解析|知识点|标签|难度)\s*[：:])")
OPTION = re.compile(r"[A-Z]\s*[.．、：:]")


def run(command, data=None):
    """不经 shell，不传递平台环境变量给外部识别工具。"""
    env = {key: os.environ[key] for key in
           ("PATH", "SystemRoot", "TEMP", "TMP", "TESSDATA_PREFIX") if key in os.environ}
    env["LC_ALL"] = "C"
    env["OMP_THREAD_LIMIT"] = "2"
    try:
        result = subprocess.run(command, input=data, stdout=subprocess.PIPE,
                                stderr=subprocess.PIPE, timeout=45, env=env, check=True)
    except FileNotFoundError as exc:
        raise ValueError(f"未找到 {command[0]}，请参照 docs/questions.md 安装依赖") from exc
    except subprocess.TimeoutExpired as exc:
        raise ValueError(f"{command[0]} 单页处理超过 45 秒，请缩小文件") from exc
    except subprocess.CalledProcessError as exc:
        hint = "请检查图像和 chi_sim、eng 语言包" if command[0] == "tesseract" else "请检查 PDF 是否损坏或加密"
        raise ValueError(f"{command[0]} 失败，{hint}") from exc
    return result.stdout


def word_paragraphs(path):
    """只读取正文，忽略外链、宏和嵌入对象，不解压到磁盘。"""
    with ZipFile(path) as doc:
        try:
            member = doc.getinfo("word/document.xml")
        except KeyError as exc:
            raise ValueError("Word 文档缺少正文") from exc
        if member.file_size > 8 * MIB or member.flag_bits & 1:
            raise ValueError("Word 正文超过 8 MiB 或已加密")
        xml = doc.read(member).decode("utf-8-sig")
    if "<!DOCTYPE" in xml or "<!ENTITY" in xml:
        raise ValueError("不支持含实体声明的 Word 文档")
    root = ElementTree.fromstring(xml)
    for index, p in enumerate(root.iterfind(".//{*}p"), 1):
        parts = []
        for child in p.iter():
            name = child.tag.rsplit("}", 1)[-1]
            if name == "t":
                parts.append(child.text or "")
            elif name in ("br", "cr", "tab"):
                parts.append(" " if name == "tab" else "\n")
        yield f"第 {index} 段", "".join(parts)


def ocr(image, source):
    # 确保 Tesseract 读的是图像字节，避免把路径列表误当作待识别文件。
    if not image.startswith((b"\x89PNG\r\n\x1a\n", b"\xff\xd8\xff")):
        raise ValueError("图像格式与后缀不符，仅支持 PNG 或 JPEG")
    print(f"{source} 使用 OCR，请人工核对题目、数字和答案。", file=sys.stderr)
    text = run(["tesseract", "stdin", "stdout", "-l", "chi_sim+eng", "--psm", "6"], image)
    return re.sub(r"(?<=[\u3400-\u9fff])[ \t]+(?=[\u3400-\u9fff])", "", text.decode("utf-8"))


def pages(path, force_ocr=False):
    if not path.is_file() or not 0 < path.stat().st_size <= 20 * MIB:
        raise ValueError("请选择非空且不超过 20 MiB 的文件")
    ext = path.suffix.lower()
    if ext == ".docx":
        yield from word_paragraphs(path)
    elif ext in (".jpg", ".jpeg", ".png"):
        yield "图片", ocr(path.read_bytes(), "图片")
    elif ext == ".pdf":
        filename = str(path.resolve())
        match = re.search(rb"^Pages:\s*(\d+)", run(["pdfinfo", filename]), re.M)
        if not match or not 1 <= int(match[1]) <= MAX_PAGES:
            raise ValueError("无法读取 PDF 页数，或超过 30 页")
        for page in range(1, int(match[1]) + 1):
            source = f"第 {page} 页"
            limits = ["-f", str(page), "-l", str(page)]
            text = "" if force_ocr else run(
                ["pdftotext", *limits, "-enc", "UTF-8", "-nopgbrk", filename, "-"]
            ).decode("utf-8")
            if not text.strip():
                png = run(["pdftoppm", *limits, "-singlefile", "-png", "-scale-to", "2400", filename])
                text = ocr(png, source)
            if not text.strip():
                print(f"{source} 未识别出文字，请人工核对。", file=sys.stderr)
            yield source, text
    else:
        raise ValueError("文件须为 .docx、.pdf、.jpg、.jpeg 或 .png")


def draft(sections):
    """以题号和答案后的新题起点分组，单行多选项转成逐行文本。"""
    blocks = []
    current = None
    answered = False
    total_chars = 0
    for source, text in sections:
        total_chars += len(text)
        if total_chars > MIB:
            raise ValueError("正文超过 100 万字符，请分批处理")
        for line in text.splitlines():
            line = line.strip()
            if not line:
                continue
            numbered = NUMBER.match(line)
            if not current or numbered or (answered and not MARKER.match(line) and not OPTION.match(line)):
                if len(blocks) == 500:
                    raise ValueError("识别出超过 500 个题块，请分批处理")
                current = []
                blocks.append((source, current))
                answered = False
                line = re.sub(r"^#{1,6}\s+", "", line)
            if ANSWER.match(line):
                answered = True
            items = [line] if MARKER.match(line) else re.split(r"\s+(?=[A-Z]\s*[.．、:：])", line)
            for item in items:
                current.append(re.sub(r"^([A-Z])\s+([.．、:：])", r"\1\2", item))
    if not blocks:
        raise ValueError("没有提取到文字，请检查文件或尝试 PDF 的 --ocr 选项")
    for n, (source, lines) in enumerate(blocks, 1):
        found = [m.group(1) for line in lines if (m := ANSWER.match(line))]
        note = "" if len(found) == 1 and found[0] else "，答案缺失或重复，需补正"
        print(f"题目 {n} 来自{source}{note}", file=sys.stderr)
    return "\n\n".join("## " + "\n".join(lines) for _, lines in blocks) + "\n"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("file", type=Path)
    parser.add_argument("-o", "--output", type=Path, required=True, help="新建的 .md 文件")
    parser.add_argument("--ocr", action="store_true", help="对全部 PDF 页面强制文字识别")
    args = parser.parse_args()
    if args.output.suffix.lower() != ".md":
        parser.error("输出文件扩展名应为 .md")
    if args.output.exists():
        parser.error("输出路径已存在，请指定新文件")
    try:
        markdown = draft(pages(args.file, args.ocr))
        with args.output.open("x", encoding="utf-8", newline="\n") as out:
            out.write(markdown)
        if len(markdown.encode("utf-8")) > 60000:
            print("草稿较大。预览前请按题分批，保证每次 JSON 请求不超过 64 KiB。", file=sys.stderr)
    except (OSError, ValueError, BadZipFile, ElementTree.ParseError, NotImplementedError) as exc:
        parser.error(f"提取失败，{exc}")


if __name__ == "__main__":
    main()
