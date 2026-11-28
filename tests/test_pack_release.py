"""发布包工具（tools/pack_release.py）的回归测试。

锁住三种真机踩过的坏包：伪 PE（HTML 页面）、0 字节 exe、前端部分包，
以及打包路径（dist/ → 包根目录）。
"""
from __future__ import annotations

import hashlib
import json
import os
import shutil
import struct
import sys
import tempfile
import unittest
import zipfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, "tools"))

import pack_release as P  # noqa: E402


def make_pe(path: str, payload: bytes = b"body") -> None:
    data = bytearray(b"MZ" + b"\0" * 62)
    struct.pack_into("<I", data, 0x3C, 0x40)
    data.extend(b"\0" * (0x40 - len(data)))
    data.extend(b"PE\0\0")
    data.extend(payload)
    with open(path, "wb") as f:
        f.write(bytes(data))


class TestCheck(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp(prefix="pack-")

    def tearDown(self):
        shutil.rmtree(self.tmp, ignore_errors=True)

    def _zip(self, name: str, files: dict[str, bytes]) -> str:
        p = os.path.join(self.tmp, name)
        with zipfile.ZipFile(p, "w", zipfile.ZIP_DEFLATED) as zf:
            for k, v in files.items():
                zf.writestr(k, v)
        return p

    def _check(self, path: str) -> tuple[int, dict]:
        ns = P.argparse.Namespace(package=path, version="1.0.1", logs="",
                                  link="", json=True)
        import contextlib
        import io
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            rc = P.cmd_check(ns)
        return rc, json.loads(out.getvalue())

    def test_html_masquerading_as_exe_is_rejected(self):
        p = self._zip("html.zip", {"XFlySimClient.exe": b"<html>404</html>"})
        rc, rep = self._check(p)
        self.assertEqual(rc, 2)
        self.assertTrue(rep["exe_member"])
        self.assertFalse(rep["has_exe"])
        self.assertTrue(any("不是有效 PE" in x for x in rep["problems"]))

    def test_zero_byte_exe_is_rejected(self):
        p = self._zip("zero.zip", {"XFlySimClient.exe": b""})
        rc, rep = self._check(p)
        self.assertEqual(rc, 2)
        self.assertTrue(any("0 字节" in x for x in rep["problems"]))

    def test_partial_package_passes_with_hint(self):
        p = self._zip("ui.zip", {"webui/dist/index.html": b"x"})
        rc, rep = self._check(p)
        self.assertEqual(rc, 0)
        self.assertTrue(rep["partial"])
        self.assertFalse(rep["problems"])

    def test_good_package_includes_md5_and_pe(self):
        exe = os.path.join(self.tmp, "ok.exe")
        make_pe(exe)
        with open(exe, "rb") as f:
            body = f.read()
        p = self._zip("good.zip", {"XFlySimClient.exe": body,
                                   "webui/dist/index.html": b"ui"})
        rc, rep = self._check(p)
        self.assertEqual(rc, 0)
        self.assertTrue(rep["has_exe"])
        with open(p, "rb") as f:
            self.assertEqual(rep["release"]["md5"],
                             hashlib.md5(f.read()).hexdigest())

    def test_zip_slip_member_is_flagged(self):
        p = self._zip("slip.zip", {"../../evil.exe": b"x",
                                   "XFlySimClient.exe": b""})
        rc, rep = self._check(p)
        self.assertEqual(rc, 2)
        self.assertTrue(any("路径穿越" in x for x in rep["problems"]))


class TestPack(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp(prefix="pack-build-")
        self.old_root = P.ROOT
        P.ROOT = self.tmp
        os.makedirs(os.path.join(self.tmp, "dist"))
        os.makedirs(os.path.join(self.tmp, "webui", "dist", "assets"))
        make_pe(os.path.join(self.tmp, "dist", "XFlySimClient.exe"), b"new")
        with open(os.path.join(self.tmp, "webui", "dist", "index.html"),
                  "w", encoding="utf-8") as f:
            f.write("ui")
        with open(os.path.join(self.tmp, "webui", "dist", "assets", "a.js"),
                  "w", encoding="utf-8") as f:
            f.write("js")

    def tearDown(self):
        P.ROOT = self.old_root
        shutil.rmtree(self.tmp, ignore_errors=True)

    def test_pack_puts_exe_at_root_and_webui_under_webui_dist(self):
        out = os.path.join(self.tmp, "out.zip")
        ns = P.argparse.Namespace(version="1.0.2", logs="", link="",
                                  out=out, out_dir="", only_exe=False)
        import contextlib
        import io
        buf = io.StringIO()
        with contextlib.redirect_stdout(buf):
            rc = P.cmd_pack(ns)
        self.assertEqual(rc, 0)
        with zipfile.ZipFile(out) as zf:
            names = set(zf.namelist())
        self.assertIn("XFlySimClient.exe", names)
        self.assertIn("webui/dist/index.html", names)
        self.assertIn("webui/dist/assets/a.js", names)
        # 包内不得出现 dist/ 前缀（否则 exe 会落到子目录）
        self.assertFalse(any(n.startswith("dist/") for n in names))

    def test_pack_refuses_missing_or_broken_exe(self):
        os.remove(os.path.join(self.tmp, "dist", "XFlySimClient.exe"))
        ns = P.argparse.Namespace(version="1", logs="", link="", out="",
                                  out_dir="", only_exe=False)
        import contextlib
        import io
        with contextlib.redirect_stderr(io.StringIO()):
            self.assertEqual(P.cmd_pack(ns), 2)


if __name__ == "__main__":
    unittest.main()