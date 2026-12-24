"""离线提取回归。DOCX 使用真实压缩文件，外部 OCR/Poppler 的调用参数用替身校验。"""
import contextlib
import io
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch
from zipfile import ZipFile

import extract_questions as extract


class ExtractTest(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        self.messages = io.StringIO()
        stderr = contextlib.redirect_stderr(self.messages)
        stderr.__enter__()
        self.addCleanup(stderr.__exit__, None, None, None)

    def test_word(self):
        path = self.root / "source.docx"
        lines = ["1. 选择偶数", "A. 3  B. 4", "答案：B", "解析：可被 2 整除", "第2题 求和", "答案：10"]
        xml = "<x xmlns:w='urn:w'>" + "".join(
            f"<w:p><w:r><w:t>{s}</w:t></w:r></w:p>" for s in lines
        ) + "</x>"
        with ZipFile(path, "w") as doc:
            doc.writestr("word/document.xml", xml)
        md = extract.draft(extract.pages(path))
        self.assertIn("A. 3\nB. 4\n答案：B", md)
        self.assertEqual(md.count("## "), 2)
        self.assertIn("第 5 段", self.messages.getvalue())

    def test_pdf(self):
        path = self.root / "sample.pdf"
        path.write_bytes(b"%PDF-1.4")
        with patch.object(extract, "run", side_effect=[
            b"Pages: 2\n", "1. 简答\n答案：8".encode(), b"\n",
            b"\x89PNG\r\n\x1a\n", "2. 简答\n答 案：10".encode()
        ]) as run:
            result = extract.draft(extract.pages(path))
        self.assertEqual(result, "## 1. 简答\n答案：8\n\n## 2. 简答\n答案：10\n")
        self.assertEqual([call.args[0][0] for call in run.call_args_list],
                         ["pdfinfo", "pdftotext", "pdftotext", "pdftoppm", "tesseract"])
        self.assertIn("第 2 页 使用 OCR", self.messages.getvalue())

    def test_image(self):
        path = self.root / "source.png"
        path.write_bytes(b"\x89PNG\r\n\x1a\n")
        with patch.object(extract, "run", return_value="第三题".encode()):
            self.assertEqual(extract.draft(extract.pages(path)), "## 第三题\n")
        self.assertIn("答案缺失", self.messages.getvalue())
        path.write_bytes(b"bad")
        with self.assertRaises(ValueError):
            list(extract.pages(path))

    def test_limits(self):
        with self.assertRaises(ValueError):
            extract.draft([])
        path = self.root / "oversized.pdf"
        path.write_bytes(b"%PDF-1.4")
        with patch.object(extract, "run", return_value=b"Pages: 31"):
            with self.assertRaises(ValueError):
                list(extract.pages(path))
        with path.open("wb") as f:
            f.truncate(21 * extract.MIB)
        with self.assertRaises(ValueError):
            list(extract.pages(path))


if __name__ == "__main__":
    unittest.main()
